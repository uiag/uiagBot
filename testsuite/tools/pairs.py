r"""
Play two UCI engines against each other in game pairs and decide with an SPRT.

    python testsuite/tools/pairs.py \
        --e1 "engine/ce_cand.exe|EvalMode=blend,ThreatOrder=100" \
        --e2 "engine/ce_cand.exe|EvalMode=blend" \
        --tc nodes=25000 --pairs 1500 -j 7 --elo0 0 --elo1 5

    python testsuite/tools/pairs.py --e1 "engine/ce_new.exe|EvalMode=blend" \
        --e2 "engine/ce_old.exe|EvalMode=blend" --tc 10+0.1 --pairs 600 -j 5 \
        --elo1 10

An engine is `path [args]|Option=value,Option=value`, relative to the
repository root; it runs in its own directory, so `engine/ce.exe` finds
net3.bin.  Threads and Hash are forced on both sides (`--threads`, `--hash`).

How it differs from tools/duel.py, which it does not replace:

* Games come in **pairs** -- one opening, each engine White once -- and each
  pair is scored as one of five outcomes.  That pentanomial count is what the
  SPRT and the error bar are computed from, which is both correct (the two
  games of a pair are not independent) and tighter: a change that only
  occasionally alters a game shows up as many 1-1 pairs and a small variance.
* Results arrive **as they are played**: worker processes take one pair at a
  time from a shared queue and keep both engines alive across games, and the
  main process reports every `--every` pairs.  duel.py reports a worker's
  slice only when the whole slice is done.
* The run **stops as soon as the SPRT decides** (alpha = beta = 0.05 by
  default), or when a file named by `--stop-file` appears.

About 80 games a minute at 25k nodes with seven workers on an 8-core machine,
and 10 a minute at 10+0.1 with five.

Adjudication is symmetric so that it cannot favour either side: a game is
resigned when both engines have agreed for four moves each that one side is
`--resign` units down (700, about four pawns in this engine's units), drawn
after ply 80 when twelve consecutive plies score within 8, and drawn at ply
400.  On a clock a side whose time runs out by more than 150 ms loses, and the
final line reports each engine's time forfeits.
"""
from __future__ import annotations

import argparse
import math
import multiprocessing as mp
import os
import random
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))


# ----------------------------------------------------------------- engine
class Engine:
    def __init__(self, spec: str, threads: int, hash_mb: int, tag: str):
        self.tag = tag
        path, _, opts = spec.partition("|")
        args = path.split()
        exe = args[0] if os.path.isabs(args[0]) else os.path.join(ROOT, args[0])
        self.proc = subprocess.Popen([exe] + args[1:], cwd=os.path.dirname(exe),
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.DEVNULL, text=True, bufsize=1)
        self.send("uci")
        self.wait("uciok")
        options = {"Threads": str(threads), "Hash": str(hash_mb)}
        for kv in filter(None, opts.split(",")):
            k, _, v = kv.partition("=")
            options[k.strip()] = v.strip()
        for k, v in options.items():
            self.send(f"setoption name {k} value {v}")
        self.send("isready")
        self.wait("readyok")

    def send(self, s: str) -> None:
        self.proc.stdin.write(s + "\n")
        self.proc.stdin.flush()

    def wait(self, token: str) -> list[str]:
        lines = []
        while True:
            line = self.proc.stdout.readline()
            if not line:
                raise RuntimeError("engine died")
            line = line.strip()
            lines.append(line)
            if line.startswith(token):
                return lines

    def new_game(self) -> None:
        self.send("ucinewgame")
        self.send("isready")
        self.wait("readyok")

    def go(self, fen: str, moves: list[str], go: str) -> tuple[str, int | None]:
        self.send(f"position fen {fen}" + (" moves " + " ".join(moves) if moves else ""))
        self.send("go " + go)
        score = None
        while True:
            line = self.proc.stdout.readline()
            if not line:
                raise RuntimeError("engine died")
            if line.startswith("info") and " score " in line:
                t = line.split()
                i = t.index("score")
                if t[i + 1] == "cp":
                    score = int(t[i + 2])
                elif t[i + 1] == "mate":
                    score = 30000 if int(t[i + 2]) > 0 else -30000
            elif line.startswith("bestmove"):
                return line.split()[1], score

    def quit(self) -> None:
        try:
            self.send("quit")
            self.proc.wait(timeout=5)
        except Exception:                               # noqa: BLE001
            self.proc.kill()


# ------------------------------------------------------------------- game
def play_game(white: Engine, black: Engine, fen: str, tc: dict, adj: dict,
              flags: list[str]) -> float:
    """One game from `fen`; the score for White (1, 0.5 or 0)."""
    import chess
    board = chess.Board(fen)
    moves: list[str] = []
    engines = {chess.WHITE: white, chess.BLACK: black}
    clock = {chess.WHITE: tc.get("base", 0.0), chess.BLACK: tc.get("base", 0.0)}
    inc = tc.get("inc", 0.0)
    white.new_game()
    black.new_game()
    low = {chess.WHITE: 0, chess.BLACK: 0}     # consecutive own scores <= -R
    high = {chess.WHITE: 0, chess.BLACK: 0}    # consecutive own scores >= +R
    draw_run = 0
    ply = 0
    while True:
        if board.is_checkmate():
            return 0.0 if board.turn == chess.WHITE else 1.0
        if (board.is_stalemate() or board.is_insufficient_material()
                or board.halfmove_clock >= 100 or board.is_repetition(3)):
            return 0.5
        if ply >= adj["max_plies"]:
            return 0.5
        side = board.turn
        eng = engines[side]
        if "nodes" in tc:
            go = f"nodes {tc['nodes']}"
        else:
            go = (f"wtime {max(1, int(clock[chess.WHITE] * 1000))} "
                  f"btime {max(1, int(clock[chess.BLACK] * 1000))} "
                  f"winc {int(inc * 1000)} binc {int(inc * 1000)}")
        t0 = time.perf_counter()
        mv, score = eng.go(fen, moves, go)
        dt = time.perf_counter() - t0
        if "base" in tc:
            clock[side] -= dt
            if clock[side] < -tc["grace"]:
                flags.append(eng.tag)
                return 0.0 if side == chess.WHITE else 1.0
            clock[side] = max(clock[side], 0.0) + inc
        try:
            move = chess.Move.from_uci(mv)
        except ValueError:
            return 0.0 if side == chess.WHITE else 1.0
        if move not in board.legal_moves:
            return 0.0 if side == chess.WHITE else 1.0
        board.push(move)
        moves.append(mv)
        ply += 1
        if score is None:
            low[side] = high[side] = 0
            draw_run = 0
            continue
        R = adj["resign_score"]
        low[side] = low[side] + 1 if score <= -R else 0
        high[side] = high[side] + 1 if score >= R else 0
        N = adj["resign_moves"]
        if low[side] >= N and high[not side] >= N:
            return 0.0 if side == chess.WHITE else 1.0
        if high[side] >= N and low[not side] >= N:
            return 1.0 if side == chess.WHITE else 0.0
        if ply >= adj["draw_after"] and abs(score) <= adj["draw_score"]:
            draw_run += 1
            if draw_run >= adj["draw_plies"]:
                return 0.5
        else:
            draw_run = 0


# ----------------------------------------------------------------- worker
def worker(wid: int, args: argparse.Namespace, jobs: mp.Queue, results: mp.Queue) -> None:
    e1 = Engine(args.e1, args.threads, args.hash, "e1")
    e2 = Engine(args.e2, args.threads, args.hash, "e2")
    tc = parse_tc(args.tc)
    adj = {"max_plies": 400, "resign_score": args.resign, "resign_moves": 4,
           "draw_after": 80, "draw_score": 8, "draw_plies": 12}
    try:
        while True:
            job = jobs.get()
            if job is None:
                break
            idx, fen = job
            flags: list[str] = []
            a = play_game(e1, e2, fen, tc, adj, flags)          # e1 White
            b = 1.0 - play_game(e2, e1, fen, tc, adj, flags)    # e1 Black
            results.put((idx, a, b, tuple(flags)))
    except Exception as ex:                             # noqa: BLE001
        results.put(("error", wid, repr(ex)))
    finally:
        e1.quit()
        e2.quit()


def parse_tc(s: str) -> dict:
    if s.startswith("nodes="):
        return {"nodes": int(s.split("=")[1])}
    base, _, inc = s.partition("+")
    return {"base": float(base), "inc": float(inc or 0), "grace": 0.15}


# ------------------------------------------------------------------ stats
def penta_stats(p: list[int]) -> tuple[int, float, float]:
    """Pairs, mean score per pair and its variance, over the five outcomes."""
    n = sum(p)
    sc = [0.0, 0.25, 0.5, 0.75, 1.0]
    mu = sum(c * s for c, s in zip(p, sc)) / n
    var = sum(c * (s - mu) ** 2 for c, s in zip(p, sc)) / n
    return n, mu, var


def elo(mu: float) -> float:
    mu = min(max(mu, 1e-6), 1 - 1e-6)
    return -400 * math.log10(1 / mu - 1)


def llr(p: list[int], elo0: float, elo1: float) -> float:
    """The generalised SPRT's log-likelihood ratio, normal approximation."""
    n, mu, var = penta_stats(p)
    if var <= 0:
        return 0.0
    s0 = 1 / (1 + 10 ** (-elo0 / 400))
    s1 = 1 / (1 + 10 ** (-elo1 / 400))
    return n * (s1 - s0) * (2 * mu - s0 - s1) / (2 * var)


def report(p: list[int], w: int, d: int, l: int, args, t0: float) -> str:
    n, mu, var = penta_stats(p)
    sd = math.sqrt(var / n) if n else 0
    lo, hi = elo(mu - 1.96 * sd), elo(mu + 1.96 * sd)
    return (f"{2 * n:5d} games +{w} ={d} -{l}  {100 * mu:5.2f}%  "
            f"Elo {elo(mu):+6.1f} +/- {(hi - lo) / 2:4.1f}  "
            f"LLR {llr(p, args.elo0, args.elo1):+.2f} [{args.lower:.2f},{args.upper:.2f}]  "
            f"penta {p}  {(time.time() - t0) / 60:.1f} min")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--e1", required=True, help="the candidate")
    ap.add_argument("--e2", required=True, help="the baseline")
    ap.add_argument("--tc", default="nodes=25000", help='"nodes=N" or "base+inc" in seconds')
    ap.add_argument("--pairs", type=int, default=1500, help="most game pairs to play")
    ap.add_argument("-j", "--jobs", type=int, default=7)
    ap.add_argument("--threads", type=int, default=1)
    ap.add_argument("--hash", type=int, default=64)
    ap.add_argument("--elo0", type=float, default=0.0)
    ap.add_argument("--elo1", type=float, default=5.0)
    ap.add_argument("--alpha", type=float, default=0.05)
    ap.add_argument("--beta", type=float, default=0.05)
    ap.add_argument("--book", default=os.path.join(ROOT, "testsuite", "suites", "openings_big.epd"))
    ap.add_argument("--seed", type=int, default=1, help="opening shuffle")
    ap.add_argument("--resign", type=int, default=700)
    ap.add_argument("--no-stop", action="store_true", help="play every pair")
    ap.add_argument("--every", type=int, default=50, help="report every N pairs")
    ap.add_argument("--stop-file", default="", help="stop when this file appears")
    args = ap.parse_args()
    args.lower = math.log(args.beta / (1 - args.alpha))
    args.upper = math.log((1 - args.beta) / args.alpha)

    fens = [l.split(";")[0].strip() for l in open(args.book, encoding="utf-8")
            if l.strip() and not l.startswith("#")]
    random.Random(args.seed).shuffle(fens)
    order = [(i, fens[i % len(fens)]) for i in range(args.pairs)]

    jobs: mp.Queue = mp.Queue()
    results: mp.Queue = mp.Queue()
    for j in order:
        jobs.put(j)
    for _ in range(args.jobs):
        jobs.put(None)
    procs = [mp.Process(target=worker, args=(i, args, jobs, results), daemon=True)
             for i in range(args.jobs)]
    for p in procs:
        p.start()

    print(f"e1 = {args.e1}\ne2 = {args.e2}\ntc {args.tc}, up to {args.pairs} pairs, "
          f"{args.jobs} workers, SPRT[{args.elo0}, {args.elo1}]", flush=True)
    t0 = time.time()
    penta = [0, 0, 0, 0, 0]
    w = d = l = 0
    flags: dict[str, int] = {}
    done = 0
    verdict = "pairs exhausted"
    while done < args.pairs:
        r = results.get()
        if r[0] == "error":
            print(f"worker {r[1]} error: {r[2]}", flush=True)
            if not any(p.is_alive() for p in procs):
                break
            continue
        _, a, b, fl = r
        for f in fl:
            flags[f] = flags.get(f, 0) + 1
        for x in (a, b):
            if x == 1.0:
                w += 1
            elif x == 0.5:
                d += 1
            else:
                l += 1
        penta[int(round((a + b) * 2))] += 1
        done += 1
        if done % args.every == 0:
            print(report(penta, w, d, l, args, t0), flush=True)
        if args.stop_file and os.path.exists(args.stop_file):
            os.remove(args.stop_file)
            verdict = "stopped by hand"
            break
        if not args.no_stop and done >= 100:
            v = llr(penta, args.elo0, args.elo1)
            if v >= args.upper:
                verdict = "H1 accepted"
                break
            if v <= args.lower:
                verdict = "H0 accepted"
                break
    print("FINAL " + report(penta, w, d, l, args, t0) + f"  -> {verdict}"
          + (f"  time forfeits {flags}" if flags else ""), flush=True)
    for p in procs:
        p.terminate()
    # The pairs nobody played are still buffered in the job queue's feeder
    # thread, and a normal exit would wait for them to drain into a pipe that
    # no one reads any more.
    sys.stdout.flush()
    os._exit(0)


if __name__ == "__main__":
    mp.freeze_support()
    sys.exit(main())
