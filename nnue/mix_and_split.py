"""Mix, verify, shuffle, and train/val split Bullet 32-byte `.data` datasets.

Examples:
  # Verify a newly generated self-play dataset:
  python bitboards/nnue/mix_and_split.py --verify bitboards/nnue/data/selfplay_v18.data

  # Mix self-play + Lichess, shuffle, and create train + unseen validation split:
  python bitboards/nnue/mix_and_split.py `
      --input bitboards/nnue/data/selfplay_v18.data `
      --input bitboards/nnue/data/lichess_quiet.data `
      --train-output bitboards/nnue/data/train_v2.data `
      --val-output bitboards/nnue/data/val_v2.data `
      --val-count 250000

  # Pure self-play train/val split (recommended once selfplay >= 25M positions):
  python bitboards/nnue/mix_and_split.py `
      --input bitboards/nnue/data/selfplay_v18.data `
      --train-output bitboards/nnue/data/train_v2.data `
      --val-output bitboards/nnue/data/val_v2.data `
      --val-count 250000
"""
from __future__ import annotations

import argparse
import os
import struct
import time
from pathlib import Path

import numpy as np

RECORD_BYTES = 32
RECORD_STRUCT = struct.Struct("<Q16shBBB3x")
assert RECORD_STRUCT.size == RECORD_BYTES

POPCNT_LUT = np.array([bin(i).count("1") for i in range(256)], dtype=np.uint8)
KING_BUCKET_LUT = np.array(
    [
        0, 0, 1, 1, 1, 1, 0, 0,
        0, 0, 1, 1, 1, 1, 0, 0,
        2, 2, 2, 2, 2, 2, 2, 2,
        2, 2, 2, 2, 2, 2, 2, 2,
        3, 3, 3, 3, 3, 3, 3, 3,
        3, 3, 3, 3, 3, 3, 3, 3,
        3, 3, 3, 3, 3, 3, 3, 3,
        3, 3, 3, 3, 3, 3, 3, 3,
    ],
    dtype=np.uint8,
)


def parse_input_spec(spec: str) -> tuple[Path, int | None]:
    """Parse '<path>' or '<path>:<max_records>' while preserving Windows drive letters (C:\\...)."""
    if ":" in spec:
        head, tail = spec.rsplit(":", 1)
        if tail.isdigit() and head:
            return Path(head), int(tail)
    return Path(spec), None


def verify_records(path: Path, sample_count: int = 5000) -> None:
    """Strictly verify Bullet 32-byte record layout, king squares, pieces, scores, and WDL."""
    sz = path.stat().st_size
    if sz == 0 or sz % RECORD_BYTES != 0:
        raise ValueError(f"{path}: invalid file size {sz} (must be a non-zero multiple of 32)")
    total = sz // RECORD_BYTES
    n = min(total, sample_count)
    raw = path.read_bytes()[: n * RECORD_BYTES]

    scores = []
    results = []
    for i in range(n):
        occ, pcs, score, res, ksq, opp_ksq = RECORD_STRUCT.unpack_from(raw, i * RECORD_BYTES)
        pc = bin(occ).count("1")
        if pc < 4 or pc > 32:
            raise AssertionError(f"Record {i}: invalid piece count {pc}")
        if res not in (0, 1, 2):
            raise AssertionError(f"Record {i}: invalid result {res}")
        if ksq >= 64 or opp_ksq >= 64:
            raise AssertionError(f"Record {i}: invalid king square ksq={ksq}, opp_ksq={opp_ksq}")

        stm_kings = []
        opp_kings = []
        stm_non_king = 0
        opp_non_king = 0
        tmp = occ
        idx = 0
        while tmp:
            lsb = tmp & -tmp
            sq = lsb.bit_length() - 1
            tmp ^= lsb
            b = pcs[idx >> 1]
            nib = (b >> 4) if (idx & 1) else (b & 0x0F)
            rel_color = nib >> 3
            pt = nib & 7
            if pt > 5:
                raise AssertionError(f"Record {i}: invalid piece type {pt}")
            if pt == 5:
                if rel_color == 0:
                    stm_kings.append(sq)
                else:
                    opp_kings.append(sq)
            else:
                if rel_color == 0:
                    stm_non_king += 1
                else:
                    opp_non_king += 1
            idx += 1

        if len(stm_kings) != 1 or len(opp_kings) != 1:
            raise AssertionError(f"Record {i}: expected 1 king per side, got {stm_kings} / {opp_kings}")
        if stm_kings[0] != ksq:
            raise AssertionError(f"Record {i}: ksq={ksq} != unpacked stm_king={stm_kings[0]}")
        if (opp_kings[0] ^ 56) != opp_ksq:
            raise AssertionError(f"Record {i}: opp_ksq={opp_ksq} != unpacked opp_king^56={opp_kings[0]^56}")
        if stm_non_king == 0 or opp_non_king == 0:
            pass  # Legal 4+ piece bare-king endgames (e.g. K+2P vs K) may exist in Lichess data.

        scores.append(score)
        results.append(res)

    s_arr = np.array(scores, dtype=float)
    r_arr = np.array(results, dtype=float) / 2.0
    corr = float(np.corrcoef(s_arr, r_arr)[0, 1]) if np.std(r_arr) > 0 else 0.0
    print(f"Verified {n:,} / {total:,} records in {path}: 100% valid Bullet ChessBoard layout.")
    print(f"  Score-vs-WDL correlation: r = {corr:+.4f} (expected > +0.55 for self-play)")


def print_dataset_stats(path: Path, max_sample: int = 2_000_000) -> None:
    """Print piece-count bucket, king-bucket, score, and WDL distribution."""
    total = path.stat().st_size // RECORD_BYTES
    n = min(total, max_sample)
    raw = np.fromfile(path, dtype=np.uint8, count=n * RECORD_BYTES).reshape(-1, RECORD_BYTES)
    pc = POPCNT_LUT[raw[:, 0:8]].sum(axis=1)
    ob = np.clip((pc.astype(np.int32) - 2) // 4, 0, 7)
    scores = raw[:, 24:26].view(np.int16).ravel()
    res = raw[:, 26]
    ksq = raw[:, 27]
    opp_ksq = raw[:, 28]

    print(f"\nDataset stats for {path} ({total:,} total records, sampled {n:,}):")
    print(
        f"  WDL (STM): loss={100*np.mean(res==0):.1f}%  draw={100*np.mean(res==1):.1f}%  win={100*np.mean(res==2):.1f}% | "
        f"mean|cp|={np.mean(np.abs(scores)):.1f}  p95|cp|={np.percentile(np.abs(scores), 95):.0f}"
    )
    print("  Output buckets:")
    for b in range(8):
        m = ob == b
        cnt = int(m.sum())
        pct = 100.0 * cnt / n
        mean_abs = float(np.mean(np.abs(scores[m]))) if cnt else 0.0
        decisive = float(100.0 * np.mean(res[m] != 1)) if cnt else 0.0
        print(f"    b{b} ({2+4*b:2d}-{5+4*b:2d} pcs): {pct:5.2f}% | mean|cp|={mean_abs:5.1f} | decisive WDL={decisive:5.1f}%")
    kb_str = "  ".join(
        f"kb{k}={50.0*(np.mean(KING_BUCKET_LUT[ksq]==k)+np.mean(KING_BUCKET_LUT[opp_ksq]==k)):4.1f}%"
        for k in range(4)
    )
    print(f"  King buckets: {kb_str}")


def mix_shuffle_split(
    inputs: list[tuple[Path, int | None]],
    train_out: Path,
    val_out: Path | None,
    val_count: int,
    seed: int,
    chunk_records: int = 5_000_000,
) -> None:
    t0 = time.perf_counter()
    rng = np.random.default_rng(seed)

    # Compute exact total record count
    plan: list[tuple[Path, int]] = []
    total = 0
    for path, limit in inputs:
        sz = path.stat().st_size
        if sz == 0 or sz % RECORD_BYTES != 0:
            raise ValueError(f"Invalid .data file size for {path}: {sz}")
        avail = sz // RECORD_BYTES
        take = min(avail, limit) if limit is not None else avail
        plan.append((path, take))
        total += take
        print(f"  Input: {path} -> taking {take:,} / {avail:,} records ({take*32/(1024**2):.1f} MiB)")

    if val_out is not None and val_count >= total:
        raise ValueError(f"val_count ({val_count}) must be smaller than total records ({total})")

    train_out.parent.mkdir(parents=True, exist_ok=True)
    if val_out is not None:
        val_out.parent.mkdir(parents=True, exist_ok=True)

    # In-RAM path for <= 45M records (~1.44 GB)
    if total <= 45_000_000:
        print(f"In-RAM shuffle of {total:,} records ({total*32/(1024**2):.1f} MiB)...")
        combined = np.empty(total, dtype=np.dtype("V32"))
        pos = 0
        for path, take in plan:
            arr = np.fromfile(path, dtype=np.dtype("V32"), count=take)
            combined[pos : pos + take] = arr
            pos += take

        perm = rng.permutation(total)
        shuffled = combined[perm]
        del combined, perm

        if val_out is not None and val_count > 0:
            shuffled[:val_count].tofile(val_out)
            shuffled[val_count:].tofile(train_out)
            print(f"Wrote val={val_count:,} -> {val_out} and train={total - val_count:,} -> {train_out}")
        else:
            shuffled.tofile(train_out)
            print(f"Wrote train={total:,} -> {train_out}")
    else:
        # External 2-pass bucket shuffle for very large datasets (> 1.44 GB)
        n_buckets = max(24, (total + chunk_records - 1) // chunk_records)
        print(f"External {n_buckets}-bucket shuffle of {total:,} records ({total*32/(1024**3):.2f} GiB)...")
        bucket_paths = [train_out.with_suffix(f".mixbucket{i}") for i in range(n_buckets)]
        bucket_files = [open(bp, "wb") for bp in bucket_paths]
        try:
            for path, take in plan:
                with open(path, "rb") as src:
                    rem = take
                    while rem > 0:
                        step = min(chunk_records, rem)
                        arr = np.frombuffer(src.read(step * RECORD_BYTES), dtype=np.dtype("V32"))
                        assign = rng.integers(0, n_buckets, size=step)
                        for b in range(n_buckets):
                            mask = assign == b
                            if np.any(mask):
                                bucket_files[b].write(arr[mask].tobytes())
                        rem -= step
        finally:
            for bf in bucket_files:
                bf.close()

        val_rem = val_count if (val_out is not None and val_count > 0) else 0
        val_fp = open(val_out, "wb") if val_rem > 0 else None
        train_written = 0
        val_written = 0
        try:
            with open(train_out, "wb") as train_fp:
                for bp in bucket_paths:
                    arr = np.fromfile(bp, dtype=np.dtype("V32"))
                    if len(arr):
                        arr = arr[rng.permutation(len(arr))]
                        if val_rem > 0 and val_fp is not None:
                            take_val = min(val_rem, len(arr))
                            val_fp.write(arr[:take_val].tobytes())
                            val_written += take_val
                            val_rem -= take_val
                            if take_val < len(arr):
                                train_fp.write(arr[take_val:].tobytes())
                                train_written += len(arr) - take_val
                        else:
                            train_fp.write(arr.tobytes())
                            train_written += len(arr)
                    bp.unlink(missing_ok=True)
        finally:
            if val_fp is not None:
                val_fp.close()
        print(f"Wrote val={val_written:,} -> {val_out} and train={train_written:,} -> {train_out}")

    print(f"Completed in {time.perf_counter() - t0:.1f}s.")


def main() -> None:
    parser = argparse.ArgumentParser(description="Verify, mix, shuffle, and split Bullet .data files.")
    parser.add_argument("--verify", type=Path, default=None, help="Verify a single .data file and print stats")
    parser.add_argument("--input", action="append", default=[], help="Input .data file (optional :max_records suffix)")
    parser.add_argument("--train-output", type=Path, default=None, help="Shuffled training .data output path")
    parser.add_argument("--val-output", type=Path, default=None, help="Unseen validation .data output path")
    parser.add_argument("--val-count", type=int, default=250_000, help="Number of unseen validation positions")
    parser.add_argument("--seed", type=int, default=42, help="Random seed")
    args = parser.parse_args()

    if args.verify is not None:
        verify_records(args.verify)
        print_dataset_stats(args.verify)
        return

    if not args.input or args.train_output is None:
        parser.error("Provide --verify <file> OR at least one --input and --train-output")

    parsed = [parse_input_spec(s) for s in args.input]
    for p, _ in parsed:
        verify_records(p, sample_count=2000)

    mix_shuffle_split(parsed, args.train_output, args.val_output, args.val_count, args.seed)
    print_dataset_stats(args.train_output)


if __name__ == "__main__":
    main()
