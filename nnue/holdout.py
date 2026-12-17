"""
Drop every record whose position is in the held-out shard.

    .venv2/Scripts/python nnue/holdout.py nnue/data/shard6.bin "nnue/data2/shard*.bin" nnue/data2/train

A newer lichess dump is the old one with its evaluations deepened and new
positions added, in the same order -- but cut into shards by byte range, its
boundaries fall elsewhere, so the positions that were held out of training
(`shard6.bin`) would be spread over the new training shards.  Training on them
would make the held-out loss meaningless and stop it being comparable with
every network trained before.  This removes them by position (occupancy,
pieces and side to move), whatever their score, and writes what is left as
`<prefix>0.bin`, `<prefix>1.bin`, ... of at most 40 M records each.
"""
from __future__ import annotations

import glob
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from data import load_raw    # noqa: E402

CHUNK = 40_000_000


def keys(raw: np.ndarray) -> np.ndarray:
    """A 64-bit key per record over occupancy, pieces and side to move."""
    w = raw[:, :24].copy().view("<u8")          # occ, pieces[0:8], pieces[8:16]
    k = w[:, 0] * np.uint64(0x9E3779B97F4A7C15)
    k ^= (w[:, 1] + np.uint64(0x632BE59BD9B4E019)) * np.uint64(0xC2B2AE3D27D4EB4F)
    k ^= (w[:, 2] + np.uint64(0x165667B19E3779F9)) * np.uint64(0x27D4EB2F165667C5)
    k ^= raw[:, 26].astype(np.uint64) * np.uint64(0xD6E8FEB86659FD93)
    return k


def main() -> int:
    if len(sys.argv) != 4:
        print(__doc__)
        return 1
    held, pattern, prefix = sys.argv[1:]
    print(f"held out: {held}")
    hk = np.unique(keys(load_raw(held, quiet=True)))
    print(f"  {len(hk):,} distinct positions")
    kept_total = dropped_total = 0
    out_i, buf, buffered = 0, [], 0

    def flush(final: bool = False) -> None:
        nonlocal out_i, buf, buffered
        while buffered >= CHUNK or (final and buffered):
            a = np.concatenate(buf) if len(buf) > 1 else buf[0]
            n = min(CHUNK, len(a))
            path = f"{prefix}{out_i}.bin"
            a[:n].tofile(path)
            print(f"  wrote {path}: {n:,} records", flush=True)
            out_i += 1
            rest = a[n:]
            buf, buffered = ([rest], len(rest)) if len(rest) else ([], 0)

    for p in sorted(glob.glob(pattern)):
        raw = load_raw(p, quiet=True)
        k = keys(raw)
        drop = np.isin(k, hk)
        kept = raw[~drop]
        kept_total += len(kept)
        dropped_total += int(drop.sum())
        print(f"  {os.path.basename(p)}: {len(raw):,} records, "
              f"{int(drop.sum()):,} held out", flush=True)
        buf.append(kept)
        buffered += len(kept)
        flush()
    flush(final=True)
    print(f"kept {kept_total:,}, dropped {dropped_total:,}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
