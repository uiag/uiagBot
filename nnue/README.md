# The evaluation network

A perspective NNUE for the engine in [`../engine`](../engine/README.md), with
the data pipeline that trains it.

```
(8 x 768 -> 1024) x 2  ->  1    SCReLU, 8 output buckets by piece count,
                                8 king buckets, files folded onto a-d
```

The engine loads `engine/net4.bin` (uiagBot 1.5). `net3.bin`, the network of
1.4, and `net2.bin` before it still load with `--net`, and the testsuite keeps
net3 as an opponent.

## What net4 was trained on

From the training log of the run that produced it
(`p3_sp30_lr05_e8`, byte-identical to `engine/net4.bin`):

| | Lichess evaluation database | uiagBot's own games |
| --- | --- | --- |
| positions | 247,881,086 | 55,134,041, from 619,345 games |
| target | **Stockfish's** score: the deepest evaluation's best line, computed in the Lichess analysis board | **uiagBot's own** search score, 5,000 nodes a move |
| share of every batch | 70% (11,469 of 16,384) | 30% (4,915 of 16,384) |
| samples over the 8 epochs | 1.70 G, each position about 6.8 times | 0.73 G, each position about 13.2 times |

The dump has no games and no results; each line is a position with
Stockfish's analysis of it, so its records are always trained towards that
score. The engine's own records carry the game result as well, but net4 does
not use it (`--wdl 0`): blending it in did not help, see below. By volume, then, net4
is mostly trained on Stockfish's scores. The self-play share is smaller, but
it was the largest single gain in 1.5: its first 10% was worth more than the
whole new dump. Every earlier network (net2, net3) was trained on the dump
alone.

## What changed in 1.5

The shape of the network barely moved. What changed is what it was trained on
and how: a newer lichess dump, the engine's own games, a different bucket map
and half the learning rate. Each step was measured against the network before
it, at 25k nodes a move with one thread in `blend`, game pairs from
`openings_big.epd` scored pentanomially, so that only the file differs. The
first two rows are both against net3, every later one against the row before
(a 30% self-play net, +0.9 over the 20% one, sits between the 20% row and the
learning rate):

| step | Elo at 25k nodes |
| --- | --- |
| 8 king buckets with a factoriser, on the old dump | +2.6 +/- 10.2 (2300 games) |
| the same on the December 2026 dump, against net3 | **+32.4 +/- 18.9** (SPRT H1) |
| 10% of every batch from the engine's own games | **+41.8 +/- 22.1** (SPRT H1) |
| 20% of every batch from them | +8.7 +/- 10.2 |
| learning rate 5e-4 instead of 1e-3 | **+28.2 +/- 19.3** (SPRT H1) |
| 8 epochs instead of 5 | **+6.8 +/- 9.4** (SPRT H1, 2340 games) |

Played directly against net3 in the same conditions, the result is
**+62.2 +/- 15.4** (1000 games): about half of what the rows add up to. Each
step was kept because it won its own match, which flatters it a little, and
gains measured one against the next do not stack exactly.

Against 1.4 on a clock, `blend` on both sides: **+47.2 +/- 12.4** over 1000
games at 10+0.1, +35.7 +/- 19.4 over 400 at 30+0.3, and +57.3 +/- 17.2
over 600 with four threads a side at 200k nodes a move.

And what did not help, measured the same way:

| tried | result |
| --- | --- |
| 12 king buckets instead of 8 | held-out loss 0.008453 against 0.008401; not played |
| 10 epochs instead of 5, on the dump alone | held-out loss 0.008280 against 0.008247; not played |
| the game result blended into the target, 50% | +8.5 +/- 10.7 over the net before, where the same data at 0% won +41.8 |
| the game result blended in, 25% | +5.9 +/- 10.3, then -9.2 +/- 11.1 at a larger share |
| 35% self-play instead of 20% | +1.2 +/- 10.7 (2000 games) |
| 30% of a larger self-play set (47 M) | +0.9 +/- 10.4 (2000 games) |
| self-play at 10k nodes a move instead of 5k, 10% of every batch | -4.3 +/- 10.1 (2000 games) |
| learning rate 2.5e-4 | -21.6 +/- 16.8 (SPRT H0) |
| learning rate 2e-3 | held-out loss 0.008262 against 0.008117; not played |
| L1 1536 instead of 1024 | +10.9 +/- 10.6 at fixed nodes, against 13-15% of the speed |
| 12 epochs instead of 8 | -2.1 +/- 9.4 (2500 games) |
| weight decay 0.01 | +0.5 +/- 9.9 (2000 games) |
| `BlendNnueWeight` 112 instead of 96, with net4 | -10.4 +/- 11.6 (SPRT H0) |
| `nnue` instead of `blend` with net4, 10+0.1 | -17.4 +/- 16.1 (600 games); -1.7 +/- 15.8 with an earlier candidate |

Two things in that table are worth more than their rows.

The first is that the held-out loss stopped predicting games. The learning
rate of 5e-4 has a *worse* held-out loss than 1e-3 (0.008148 against 0.008117)
and won by 28 Elo. The held-out shard is from the old dump, positions people
asked lichess to analyse, and once a third of the training comes from the
engine's own games the network is being fitted to something that shard does
not contain. The self-play validation set (below) follows the games better,
but not well enough to decide anything either: the 10k-node data improved both
of its numbers and won nothing, and 2.5e-4 improved its score loss and lost
by 22. Every row above that says "not played" was rejected on a loss
that was clearly worse, never accepted on one that was better.

The second is the plateau. The first 10% of the engine's own games was worth
more than the whole new dump; the next 10% was worth a fifth of that, and
after 20% nothing -- more of the same data, a larger share, deeper searches
behind the labels. What the self-play positions teach seems to be *which
positions occur in the engine's own games*, and that is learned from the first
few million of them.

## King buckets

Each king region gets its own copy of the 768 planes, and the board is folded
onto files a-d by the perspective's own king file. A bucket is only worth its
weights if enough positions land in it, so the map follows where kings
actually stand, not where the board looks symmetric. Rows are relative ranks,
columns the folded files:

```
            a/h  b/g  c/f  d/e              a/h  b/g  c/f  d/e
   rank 1    2    0    2    1    rank 1      0    1    2    3
   rank 2    2    2    2    2    rank 2      4    4    5    5
   rank 3+   3    3    3    3    rank 3      6    6    6    6
                                 rank 4+     7    7    7    7
        net3 (kb4)                     net4 (kb8)
```

kb8 gives each back-rank file its own bucket and splits the second rank into
wing and centre. Its thin buckets are what the **factoriser** is for: during
training a ninth, shared copy of the 768 planes is added to every bucket's, so
a bucket that sees few positions starts from what the others have learned
instead of from nothing, and learns only how it differs. At export the shared
copy is folded into each bucket, so the engine never sees it and pays nothing
for it. Weights are clipped to half the bound on each side, so that the
folded sum never exceeds it.

On the old dump, kb8 with the factoriser reached a held-out loss of 0.008401
against net3's 0.008580 and kb12's 0.008453, and played **+2.6 +/- 10.2**
against net3 over 2300 games: a better loss, and nothing in games. It is kept
because it costs nothing (the same cycles per node as net3, within 2%) and
because everything after it was built on it; the loss alone would not have
justified it.

`arch.py` holds the maps by name. A CEN4 file carries the 64-entry map it was
trained with, after the CEN3 header, so the engine needs no copy of it and
checks only that every entry is a bucket the file has. CEN3 files still load
with the kb4 map built in. Only the king's own side is affected by its
bucket, so a king move that changes bucket or fold rebuilds that half of the
accumulator and the other half still updates by difference -- the easiest
thing here to get wrong, and what the king-walk positions in `verify.py` are
for.

## Why not the old one

`../evaluationModel/` trains a 769 -> 256 -> 1 network, and the engine's own
notes record that it lost to the hand-crafted evaluation 21-3 and carried a
~450 cp side-to-move bias. That is not a size problem, it is three structural
ones:

* **One view of the board.** All 12 piece-colour planes shared one set of
  features, so "my knight on f6" and "the enemy knight on f3" were unrelated
  inputs and every pattern had to be learned twice. Here the board is encoded
  twice, once from each player's point of view, with colours relabelled
  own/enemy and the squares flipped for Black. The halves are read own-side
  first, so the side to move is structural rather than input 768 — which is
  all the old net had, and a single input can only express a constant offset,
  which is exactly the bias it showed.
* **ReLU.** `clamp(x,0,1)^2` lets the first layer express conjunctions —
  "these two pieces, together" — which a plain rectifier cannot. It is worth
  more than doubling the width.
* **One output layer** for a queen middlegame and a king-and-pawn endgame.
  There are now eight, chosen by piece count.

The accumulator is also updated by difference rather than recomputed, which is
what makes a 1024-wide first layer affordable at all: a full refresh at every
node would cost several times what it does.

Updating by difference is not the whole story, though, and the part that was
missing turned out to be most of the cost. The chain breaks whenever the
position one ply up was never evaluated — which the search arranges constantly,
because a node that takes its static evaluation from the transposition table
never computes an accumulator — and 46% of all evaluations were therefore
rebuilding both halves from scratch. Each view now caches the last accumulator
built in it and the board it belongs to, so a rebuild pays only for the squares
that differ: 4.6 feature rows instead of 22.6, and **+31.7% nodes per second**
at identical node counts. The engine's README has the numbers; `verify.py`
checks the cache against a build that does not use one.

## The data

Every record is the same 32 bytes, whichever source it comes from: the
occupancy bitboard, the piece codes as nibbles, the score from White's point
of view in centipawns, the side to move, both king squares, a flag for a mate
score, and 16 spare bits that the engine's own games use for the result. A
fixed size is what lets the trainer hold everything in memory and index into
it.

### The lichess evaluation dump

The dump (<https://database.lichess.org/#evals>, CC0) is positions with
Stockfish's analysis of each: *"produced by, and for, the Lichess analysis
board, running various flavours of Stockfish within user browsers"*. It holds
no games and no results. `extract.c` turns it into records, keeping the
deepest evaluation and its first line, so the score a dump record carries,
and the one the network is trained towards, is Stockfish's.

```
python nnue/make_random_net.py       # a random net, for the verifier
sh nnue/run_extract.sh 7             # ~13 min, 241 M positions, 7.7 GB
IN=evaluationModel/lichess_db_eval_2026-12.jsonl OUTDIR=nnue/data2/raw \
    sh nnue/run_extract.sh 4
```

It links only the engine's attack tables, not its `Position`: `set_fen` zeroes
2048 StateInfos on every call, about 230 KB, which over two hundred million
positions is tens of terabytes of pointless memset. Parsing straight into
bitboards instead runs at 200 MB/s, which is faster than the disk.

Three filters, and the counts they removed from the first dump's 354.6 M
lines (68.1% survive):

| filter | why | removed |
| --- | --- | --- |
| side to move is in check | the score belongs to the forced sequence, not to where the pieces stand | 29.7 M |
| the best move is a capture or a promotion | the number is about the capture | 83.5 M |
| malformed, or more than 32 men | the dump has a few of each | 0.05 M |

The December 2026 dump (115 GB, 419 M lines) is the old one with many
evaluations deepened and new positions added, in the same order. Through the
same filters it gives 286.2 M records. Cut into shards by byte range, though,
its boundaries fall elsewhere, so the positions held out of all training
(`data/shard6.bin`) would be spread over the new shards, and training on them
would make the held-out loss meaningless and incomparable with every network
before. `holdout.py` removes them by position -- occupancy, pieces and side to
move, whatever the score -- which drops 38.3 M records and leaves **247.9 M**
in `data2/train0.bin` .. `train6.bin`. That one step, same network, same
recipe, was worth +32.4 Elo.

```
.venv2/Scripts/python nnue/holdout.py nnue/data/shard6.bin \
    "nnue/data2/raw/shard*.bin" nnue/data2/train
```

### The engine's own games

```
sh nnue/datagen.sh 1 7                         # seeds 1..7, one process each
NET=../nnue/work/nets/x.bin sh nnue/datagen.sh 8 7 nodes=10000
touch nnue/selfplay/sp_3.bin.stop              # stop one after its game
```

`ce.exe datagen` (`engine/datagen.c`) plays the engine against itself in
`blend` at a fixed 5000 nodes a move, one thread and a 16 MB table per
process. Each game starts from a random line of `openings_big.epd` plus two to
six uniformly random plies, and is dropped before it starts if the engine
already scores it beyond 400. Games are adjudicated: a win after six plies
beyond 1600 for the same side, a draw after twelve plies within 15 of zero
from ply 80 on. Every quiet position of the game is written -- by the dump's
own filters, plus no mate scores -- with the search's score converted back to
network centipawns (undoing `NnueScale`) and the game's result in the spare
bits. A game is written only when it is finished, in one call, so a stopped
generator never leaves half a game behind.

One process makes about 130 positions a second at 5000 nodes, so seven make
about 3 M an hour. The set behind net4 is
**55,134,041 positions from 619,345 games**, generated by four successive
networks -- net3, then each new candidate as it won. A further 16.6 M
positions at 10 000 nodes (`spd_*.bin`) came from the last two candidates;
net4 does not use them, because training on them gained nothing (below).
`selfplay/valid/sp_valid.bin` (12 000 games, 1.08 M
positions, net3, a seed no generator uses) is held out of all of it.

None of this set uses another engine. The scores are uiagBot's own search,
the results its own games. The only outside data in training is the lichess
dump above, whose scores are Stockfish's. The networks that played these games
were themselves trained mostly on that dump.

## Training

```
.venv2/Scripts/python nnue/train.py \
    --source "nnue/data2/train*.bin:0.7" --source "nnue/selfplay/sp_*.bin:0.3" \
    --kb-layout kb8 --factorise --lr 5e-4 --epochs 8 \
    --valid-sp nnue/selfplay/valid/sp_valid.bin --out nnue/net.pt
```

The target is the reference score through a sigmoid and the loss is taken in
that space, not on centipawns: the difference between +300 and +400 hardly
changes who wins, while the difference between 0 and +100 decides games, and a
squared error on centipawns would spend most of its gradient on the first
kind.

`--source` takes a glob and the share of every batch it fills, so the dump and
the engine's games are mixed in fixed proportions whatever their sizes; an
epoch is the size of all sources together. `--wdl` blends the game result into
the target for records that carry one -- it is 0 for net4, see the table
above. The schedule is one cycle: 2% of the steps warming up to the peak,
then a cosine down to nearly nothing. The records stay in memory as raw bytes
and are decoded on the GPU, at about 260k positions a second on an RTX 3070,
so net4's eight epochs of 300 M records each took about 160 minutes.

`data/shard6.bin` is never trained on, so the held-out loss is over positions
from a different part of the dump rather than a reshuffle of the training
part. Alongside the loss the run reports the correlation with the reference
score, which is the measure the hand-crafted evaluation is scored on in
`testsuite/tools/eval_fit.py` — so the two are directly comparable.
`--valid-sp` adds the held-out self-play set, scored against the search's
score and against the result. As the table above says, neither number decides
anything any more; games do.

Weights are clipped to 127/QB after every step (half that per side with the
factoriser). That is not regularisation, it is what keeps the quantised
network identical to the trained one: the export refuses to write a net whose
accumulator could overflow an int16, and the clip is what guarantees it never
can.

## Export, and checking it

```
.venv2/Scripts/python nnue/export.py            # net.pt -> engine/net4.bin
python nnue/verify.py                           # the accumulator is correct
python nnue/test_data.py nnue/data/shard0.bin   # the decoders are correct
```

A wrong accumulator delta is the quietest bug available: the evaluation comes
out a few centipawns off, but only in positions reached by one particular kind
of move, so the engine still plays, still benchmarks and still passes perft.
`verify.py` builds the engine with `-DCE_NNUE_VERIFY`, which recomputes the
first layer from scratch after every incremental update and aborts on the
first disagreement, then drives it through the move types the delta has to
special-case — castling moves two pieces, en passant removes a pawn from a
square the move never names, a promotion removes one piece and adds another.

It does not need a *good* network to do that, only a network, which is what
`make_random_net.py` is for; `make_random_net.py out.bin kb8` writes one in
the CEN4 format.

A wrong feature index is the quietest bug on the training side: it trains a
network that is merely worse. `test_data.py` checks both decoders against
python-chess square by square, and checks that with the factoriser an empty
slot still lands on the padding row. An earlier version pointed it at the
first *shared* plane, and the network trained happily on a piece the engine
never sees.

## Using it

```yaml
# config.yml
engine:
  homemade_options:
    EvalMode: blend      # hce | nnue | blend
```

or `setoption name EvalMode value blend` over UCI. The engine loads
`engine/net4.bin` and falls back to the hand-crafted evaluation when it is not
there, so a checkout without a trained network still plays.

`NnueScale` puts the network on the same scale as the hand-crafted
evaluation — whose units are about twice a centipawn, and which every search
margin in `tune.h` was tuned against. Without it, changing `EvalMode` would
quietly change the meaning of every margin in the search as well. For net4
it stays at 154: `testsuite/tools/eval_compare.py` puts the network's
multiplier from engine units to centipawns at 0.512, net3's too, where the
hand-crafted evaluation's is 0.523. `BlendNnueWeight` stays at 96, measured in games
again: 112 lost -31.1 +/- 20.1 and 80 -6.9 +/- 10.6 with the first new
network, and 112 -10.4 +/- 11.6 with net4 itself.

## Files

| file | contents |
| --- | --- |
| `arch.py` | the shape, the king-bucket maps, the factoriser, and the one place that knows how it is quantised |
| `data.py` | records to batches, on the CPU and on the GPU, and the mixer over sources |
| `train.py` | the training loop |
| `export.py` | `net.pt` -> `engine/net4.bin` (CEN4), with the overflow checks |
| `extract.c` | the lichess dump -> packed records |
| `run_extract.sh` | shard the dump across N processes |
| `holdout.py` | drop the held-out positions from a newer dump |
| `datagen.sh` | start N self-play generators (`engine/datagen.c`) |
| `test_data.py` | the decoders, against python-chess |
| `verify.py` | the incremental accumulator, against a full refresh |
| `make_random_net.py` | a network for the verifier to use |
