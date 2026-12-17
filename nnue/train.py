"""
Train the evaluation network.

    .venv2/Scripts/python nnue/train.py --epochs 5
    .venv2/Scripts/python nnue/train.py --resume nnue/net.pt --epochs 2 --lr 1e-4

    # the lichess dump plus the engine's own games, results blended in
    .venv2/Scripts/python nnue/train.py \
        --source "nnue/data/shard*.bin" --source "nnue/selfplay/sp*.bin:0.4" \
        --wdl 0.4 --kb-layout kb8 --factorise --epochs 5

The target is the reference score put through a sigmoid, and the loss is taken
in that space rather than on centipawns directly.  That is deliberate: the
difference between +300 and +400 hardly changes who wins, while the difference
between 0 and +100 decides games, and a squared error on centipawns would
spend most of its gradient on the first kind.  The sigmoid puts the weight
where the games are.

A record that carries a game result (the engine's own games, see
`ce.exe datagen`) is trained towards a blend: `--wdl` of the target is the
result from the side to move's point of view and the rest is the score.  The
lichess dump has no results, so its records are always trained on the score.

`--source` takes a glob and an optional share of every batch after a colon;
without one, the sources share each batch by their sizes.  An epoch is the
total size of all the sources, so with shares that differ from the sizes a
source can be seen more or less than once per epoch.

Validation uses a shard the training run never sees, so the number it reports
is over positions from a different part of the dump rather than a reshuffle of
the training part.  Alongside the loss it reports the correlation between the
net's output and the reference score, which is the same measure the
hand-crafted evaluation is scored on in testsuite/tools/eval_fit.py, so the
two are directly comparable.  `--valid-sp` adds a held-out file of the
engine's own games, scored against its search score and against the result.
"""
from __future__ import annotations

import argparse
import math
import os
import sys
import time

import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import arch                                                   # noqa: E402
from arch import L1, OUTPUT_BUCKETS, SCALE, NnueNet           # noqa: E402
from data import Mixer, Source, decode_gpu, load_raw          # noqa: E402


def load_state(path: str, device: torch.device) -> tuple[dict, dict]:
    obj = torch.load(path, map_location=device)
    if isinstance(obj, dict) and "state" in obj and "meta" in obj:
        return obj["state"], obj["meta"]
    return obj, {"kb_layout": "kb4", "factorise": False}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--data", default=os.path.join(HERE, "data", "shard*.bin"),
                    help="the dump shards, used when no --source is given")
    ap.add_argument("--source", action="append", default=[],
                    help="glob[:share]; repeatable")
    ap.add_argument("--valid-shard", default=os.path.join(HERE, "data", "shard6.bin"),
                    help="held out of training entirely")
    ap.add_argument("--valid-sp", default="",
                    help="a held-out file of the engine's own games")
    ap.add_argument("--out", default=os.path.join(HERE, "net.pt"))
    ap.add_argument("--resume", default="")
    ap.add_argument("--epochs", type=float, default=4)
    ap.add_argument("--batch", type=int, default=16384)
    ap.add_argument("--lr", type=float, default=1e-3)
    ap.add_argument("--final-lr-frac", type=float, default=0.02)
    ap.add_argument("--wd", type=float, default=0.0)
    ap.add_argument("--cap", type=int, default=2000,
                    help="clamp the reference score to this many centipawns")
    ap.add_argument("--wdl", type=float, default=0.0,
                    help="share of the target taken from the game result, "
                         "for records that have one")
    ap.add_argument("--l1", type=int, default=L1)
    ap.add_argument("--buckets", type=int, default=OUTPUT_BUCKETS)
    ap.add_argument("--kb-layout", default="kb4", choices=sorted(arch.KB_LAYOUTS))
    ap.add_argument("--factorise", action="store_true")
    ap.add_argument("--valid-batches", type=int, default=120)
    ap.add_argument("--report-every", type=int, default=500)
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()

    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    print(f"device {device}  "
          f"{torch.cuda.get_device_name(0) if device.type == 'cuda' else ''}")
    torch.manual_seed(args.seed)
    print("args:", " ".join(sys.argv[1:]), flush=True)

    specs = args.source or [args.data]
    valid_name = os.path.basename(args.valid_shard)
    sources, shares = [], []
    for k, spec in enumerate(specs):
        pattern, share = spec, None
        head, sep, tail = spec.rpartition(":")
        if sep and tail.replace(".", "", 1).isdigit() and head:
            pattern, share = head, float(tail)
        print(f"loading source {k}: {pattern}")
        raw = load_raw(pattern, exclude=valid_name)
        sources.append(Source(pattern, raw, args.seed + 17 * k))
        shares.append(share)
    sizes = [len(s.raw) for s in sources]
    if all(s is None for s in shares):
        shares = [float(n) for n in sizes]
    elif any(s is None for s in shares):
        raise SystemExit("give every --source a share, or none of them")
    mixer = Mixer(sources, shares, args.batch)
    for s, c in zip(sources, mixer.counts):
        print(f"  {s.name}: {c} of every {args.batch}")

    print("loading the held-out shard:")
    valid_raw = load_raw(args.valid_shard)[:2_000_000]
    valid_sp = load_raw(args.valid_sp)[:2_000_000] if args.valid_sp else None

    kb_layout = args.kb_layout
    n_kb = arch.king_bucket_count(kb_layout)
    net = NnueNet(args.l1, args.buckets, n_kb, args.factorise).to(device)
    if args.resume:
        sd, meta = load_state(args.resume, device)
        if meta.get("kb_layout", "kb4") != kb_layout or \
                bool(meta.get("factorise")) != args.factorise:
            raise SystemExit(f"--resume net has {meta}, not this layout")
        net.load_state_dict(sd)
        print(f"resumed from {args.resume}")
    kb_table = torch.tensor(arch.king_bucket_table(kb_layout), device=device)
    params = sum(p.numel() for p in net.parameters())
    print(f"net ({n_kb} x 768 -> {args.l1}) x2 -> 1, layout {kb_layout}"
          f"{' factorised' if args.factorise else ''}, "
          f"{args.buckets} output buckets, {params / 1e6:.2f}M parameters")

    opt = torch.optim.AdamW(net.parameters(), lr=args.lr, weight_decay=args.wd)
    per_epoch = sum(sizes) // args.batch
    total_steps = max(1, int(per_epoch * args.epochs))
    sched = torch.optim.lr_scheduler.OneCycleLR(
        opt, max_lr=args.lr, total_steps=total_steps, pct_start=0.02,
        final_div_factor=1.0 / args.final_lr_frac, anneal_strategy="cos")
    print(f"{per_epoch:,} batches per epoch, {total_steps:,} steps total, "
          f"wdl {args.wdl}", flush=True)

    inv = 1.0 / SCALE
    cap = float(args.cap)

    def batch_of(raw: torch.Tensor, wdl: float):
        iu, it, bk, score, result, has = decode_gpu(raw, kb_table, n_kb,
                                                    net.pad_index)
        p = torch.sigmoid(score.clamp(-cap, cap) * inv)
        if wdl > 0:
            p = torch.where(has, (1 - wdl) * p + wdl * result, p)
        return iu, it, bk, p, score, result

    @torch.no_grad()
    def validate(raw_all: np.ndarray, with_result: bool) -> dict:
        net.eval()
        rng = np.random.default_rng(12345)
        tot_s = tot_r = 0.0
        n = 0
        xs, ys = [], []
        for _ in range(args.valid_batches):
            j = np.sort(rng.integers(0, len(raw_all), args.batch))
            raw = torch.from_numpy(raw_all[j]).to(device)
            iu, it, bk, p, score, result = batch_of(raw, 0.0)
            pred = net(iu, it, bk)
            q = torch.sigmoid(pred)
            tot_s += float(((q - p) ** 2).sum())
            if with_result:
                tot_r += float(((q - result) ** 2).sum())
            n += len(p)
            xs.append((pred * SCALE).float().cpu())
            ys.append(score.clamp(-cap, cap).float().cpu())
        net.train()
        x = torch.cat(xs).numpy()
        y = torch.cat(ys).numpy()
        out = {"loss": tot_s / n, "corr": float(np.corrcoef(x, y)[0, 1])}
        if with_result:
            out["result_loss"] = tot_r / n
        return out

    def report_valid(tag: str) -> dict:
        v = validate(valid_raw, False)
        line = f"{tag}  held-out loss {v['loss']:.6f}  corr {v['corr']:.4f}"
        if valid_sp is not None:
            w = validate(valid_sp, True)
            line += (f"  | self-play: score loss {w['loss']:.6f} "
                     f"result loss {w['result_loss']:.6f} corr {w['corr']:.4f}")
        print(line, flush=True)
        return v

    def save(path: str) -> None:
        torch.save({"state": net.state_dict(),
                    "meta": {"kb_layout": kb_layout, "factorise": args.factorise,
                             "l1": args.l1, "buckets": args.buckets,
                             "wdl": args.wdl, "args": sys.argv[1:]}}, path)

    step = 0
    t0 = time.perf_counter()
    tick = t0
    run = torch.zeros((), device=device)
    epoch_steps = per_epoch if per_epoch else total_steps
    epoch = 0
    while step < total_steps:
        raw = mixer.next_raw(device)
        iu, it, bk, target, _, _ = batch_of(raw, args.wdl)
        pred = net(iu, it, bk)
        loss = ((torch.sigmoid(pred) - target) ** 2).mean()
        opt.zero_grad(set_to_none=True)
        loss.backward()
        opt.step()
        net.clip_weights()
        if step < total_steps - 1:
            sched.step()
        run += loss.detach()
        step += 1
        if step % args.report_every == 0:
            dt = time.perf_counter() - tick
            print(f"  step {step:>8,}/{total_steps:,}  "
                  f"loss {float(run) / args.report_every:.6f}  "
                  f"lr {sched.get_last_lr()[0]:.2e}  "
                  f"{args.report_every * args.batch / dt / 1000:.0f}k pos/s",
                  flush=True)
            run.zero_()
            tick = time.perf_counter()
        if step % epoch_steps == 0 or step == total_steps:
            epoch += 1
            mins = (time.perf_counter() - t0) / 60
            report_valid(f"epoch {epoch} ({step:,} steps, {mins:.1f} min)")
            save(args.out.replace(".pt", f"_e{epoch}.pt"))
            tick = time.perf_counter()

    save(args.out)
    print(f"saved {args.out}")
    passes = ", ".join(f"{s.name} {s.passes + s.pos / len(s.raw):.2f}"
                       for s in sources)
    print(f"passes over each source: {passes}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
