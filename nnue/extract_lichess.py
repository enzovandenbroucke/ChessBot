"""Stream, quiet-filter, shuffle, and pack Lichess Stockfish evals for Bullet & PyTorch.

Improvements over raw Lichess extraction:
  1. Picks the deepest evaluation entry in each JSON line.
  2. Filters out non-quiet positions:
       - side to move in check (`board.is_check()`)
       - best PV move is a capture or promotion (`is_capture` / `promotion`)
       - mate scores, extreme scores (`|cp| > max_cp`), or < 4 pieces
  3. Writes directly to Bullet's compact 32-byte `ChessBoard` binary format (`.data`,
     ~800 MB for 25M positions) and optionally Bullet text format (`FEN | cp | 0.5`).
  4. Includes fast random shuffling (`--shuffle`) because `lichess_db_eval` is NOT
     randomly ordered and sequential GPU training requires shuffled data.

Usage examples:
  # Extract 25M quiet positions directly to shuffled Bullet .data format:
  python bitboards/nnue/extract_lichess.py --target 25000000 --output bitboards/nnue/data/lichess_quiet.data --shuffle

  # Quick offline self-test (no network needed):
  python bitboards/nnue/extract_lichess.py --self-test
"""
from __future__ import annotations

import argparse
import io
import json
import os
import struct
import sys
import time
from pathlib import Path

import chess
import numpy as np

LICHESS_EVAL_URL = "https://database.lichess.org/lichess_db_eval.jsonl.zst"

# python-chess piece_type is 1..6 (PAWN..KING); Bullet uses 0..5.
# Bullet ChessBoard layout (32 bytes, #[repr(C)], STM-relative):
#   occ     : uint64  (8 bytes) - occupied bitboard (flipped ^ 56 if Black to move)
#   pcs     : uint8[16] (16 bytes) - 4-bit nibbles (low first): (rel_color << 3) | pt
#   score   : int16   (2 bytes) - centipawns relative to side to move
#   result  : uint8   (1 byte)  - 0=loss, 1=draw, 2=win relative to STM (1 for eval-only)
#   ksq     : uint8   (1 byte)  - STM king square (STM perspective)
#   opp_ksq : uint8   (1 byte)  - opponent king square (NTM perspective)
#   extra   : uint8[3] (3 bytes) - zero padding
RECORD_STRUCT = struct.Struct("<Q16shBBB3x")
assert RECORD_STRUCT.size == 32


def pack_bullet_chessboard(board: chess.Board, cp_white: int, result_white: float = 0.5) -> bytes:
    """Pack a python-chess Board + White-relative cp/result into Bullet's 32-byte ChessBoard."""
    stm_white = board.turn == chess.WHITE
    flip = 0 if stm_white else 56

    occ = 0
    piece_list: list[tuple[int, int]] = []
    for sq, piece in board.piece_map().items():
        rel_sq = sq ^ flip
        occ |= 1 << rel_sq
        pt = piece.piece_type - 1  # 0=P, 1=N, 2=B, 3=R, 4=Q, 5=K
        rel_color = 0 if (piece.color == board.turn) else 1
        piece_list.append((rel_sq, (rel_color << 3) | pt))

    # Bullet reads nibbles in ascending bit order of `occ`.
    piece_list.sort(key=lambda item: item[0])
    pcs = bytearray(16)
    for idx, (_, nibble) in enumerate(piece_list):
        byte_idx = idx >> 1
        if idx & 1:
            pcs[byte_idx] |= nibble << 4
        else:
            pcs[byte_idx] |= nibble

    score_stm = int(cp_white if stm_white else -cp_white)
    score_stm = max(-32000, min(32000, score_stm))

    if result_white > 0.75:
        res_stm = 2 if stm_white else 0
    elif result_white < 0.25:
        res_stm = 0 if stm_white else 2
    else:
        res_stm = 1

    stm_king = board.king(board.turn)
    opp_king = board.king(not board.turn)
    ksq = (stm_king ^ flip) if stm_king is not None else 0
    opp_ksq = (opp_king ^ (56 if stm_white else 0)) if opp_king is not None else 0

    return RECORD_STRUCT.pack(occ, bytes(pcs), score_stm, res_stm, ksq, opp_ksq)


def is_quiet_record(data: dict, min_depth: int, max_cp: int) -> tuple[chess.Board, int] | None:
    """Return (board, cp_white) if the Lichess eval JSON entry passes quiet & quality filters."""
    fen = data.get("fen")
    evals = data.get("evals")
    if not fen or not evals:
        return None

    best_eval = max(evals, key=lambda e: e.get("depth", 0))
    depth = best_eval.get("depth", 0)
    if depth < min_depth:
        return None

    pvs = best_eval.get("pvs")
    if not pvs:
        return None
    pv0 = pvs[0]
    if pv0.get("mate") is not None:
        return None
    cp = pv0.get("cp")
    if cp is None or abs(cp) > max_cp:
        return None

    line = pv0.get("line", "")
    if not line:
        return None
    first_uci = line.split(" ", 1)[0]

    try:
        board = chess.Board(fen)
    except ValueError:
        return None

    # Reject trivial tablebase endgames (< 4 pieces), illegal >32-piece study FENs,
    # missing kings, and in-check positions.
    piece_count = bin(board.occupied).count("1")
    if piece_count < 4 or piece_count > 32:
        return None
    if board.king(chess.WHITE) is None or board.king(chess.BLACK) is None:
        return None
    if board.is_check():
        return None

    # Reject tactical positions where Stockfish's best move is a capture or promotion.
    try:
        best_move = chess.Move.from_uci(first_uci)
    except ValueError:
        return None
    if best_move not in board.legal_moves:
        return None
    if board.is_capture(best_move) or best_move.promotion is not None:
        return None

    return board, int(cp)


def shuffle_bullet_file(path: Path, seed: int = 42, chunk_records: int = 5_000_000) -> None:
    """Randomly shuffle a 32-byte Bullet .data file (in-RAM if <= 40M records, chunked otherwise)."""
    file_size = path.stat().st_size
    if file_size == 0 or file_size % 32 != 0:
        raise ValueError(f"Invalid Bullet .data file size: {file_size}")
    total = file_size // 32
    print(f"Shuffling {total:,} records ({file_size / (1024**2):.1f} MiB) in {path}...")
    t0 = time.perf_counter()
    rng = np.random.default_rng(seed)

    # For <= 40M records (~1.28 GB), a direct in-memory permutation takes only a few seconds.
    if total <= 40_000_000:
        raw = np.fromfile(path, dtype=np.dtype("V32"))
        perm = rng.permutation(total)
        tmp = path.with_suffix(path.suffix + ".shuffled")
        raw[perm].tofile(tmp)
        os.replace(tmp, path)
    else:
        # External 2-pass bucket shuffle for very large datasets (> 1.3 GB).
        n_buckets = max(16, (total + chunk_records - 1) // chunk_records)
        bucket_paths = [path.with_suffix(f".bucket{i}") for i in range(n_buckets)]
        bucket_files = [open(bp, "wb") for bp in bucket_paths]
        try:
            with open(path, "rb") as src:
                remaining = total
                while remaining > 0:
                    take = min(chunk_records, remaining)
                    arr = np.frombuffer(src.read(take * 32), dtype=np.dtype("V32"))
                    assign = rng.integers(0, n_buckets, size=take)
                    for b in range(n_buckets):
                        mask = assign == b
                        if np.any(mask):
                            bucket_files[b].write(arr[mask].tobytes())
                    remaining -= take
        finally:
            for bf in bucket_files:
                bf.close()

        tmp = path.with_suffix(path.suffix + ".shuffled")
        with open(tmp, "wb") as dst:
            for bp in bucket_paths:
                arr = np.fromfile(bp, dtype=np.dtype("V32"))
                if len(arr):
                    dst.write(arr[rng.permutation(len(arr))].tobytes())
                bp.unlink(missing_ok=True)
        os.replace(tmp, path)

    print(f"Shuffle completed in {time.perf_counter() - t0:.1f}s.")


def extract(args: argparse.Namespace) -> None:
    import requests
    import zstandard as zstd

    out_path = Path(args.output)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    text_out = open(args.text_output, "w", encoding="utf-8") if args.text_output else None

    dctx = zstd.ZstdDecompressor()
    kept = 0
    seen = 0
    t0 = time.perf_counter()

    def open_raw_stream():
        if args.input_zst:
            return open(args.input_zst, "rb")
        resp = requests.get(args.url, stream=True, timeout=60)
        resp.raise_for_status()
        return resp.raw

    print(f"Source: {args.input_zst or args.url}")
    print(f"Target: {args.target:,} quiet positions (depth >= {args.min_depth}, |cp| <= {args.max_cp})")

    buf = bytearray()
    flush_bytes = 4 * 1024 * 1024  # 4 MiB write buffer

    with open_raw_stream() as raw_stream, \
         dctx.stream_reader(raw_stream) as zstd_reader, \
         open(out_path, "wb") as bin_out:
        text_stream = io.TextIOWrapper(zstd_reader, encoding="utf-8")
        try:
            for line in text_stream:
                seen += 1
                try:
                    data = json.loads(line)
                except json.JSONDecodeError:
                    continue

                res = is_quiet_record(data, args.min_depth, args.max_cp)
                if res is None:
                    continue
                board, cp_white = res

                buf.extend(pack_bullet_chessboard(board, cp_white, 0.5))
                if len(buf) >= flush_bytes:
                    bin_out.write(buf)
                    buf.clear()

                if text_out is not None:
                    text_out.write(f"{board.fen()} | {cp_white} | 0.5\n")

                kept += 1
                if kept % 100_000 == 0:
                    dt = time.perf_counter() - t0
                    rate = kept / max(dt, 1e-6)
                    keep_pct = (kept / max(seen, 1)) * 100.0
                    eta_s = (args.target - kept) / max(rate, 1e-6)
                    print(
                        f"  Kept {kept:,} / {args.target:,} "
                        f"(seen {seen:,}, keep={keep_pct:.1f}%, {rate:,.0f} pos/s, ETA {eta_s/60:.1f}m)",
                        flush=True,
                    )
                if kept >= args.target:
                    break
        finally:
            if buf:
                bin_out.write(buf)
            if text_out is not None:
                text_out.close()

    dt = time.perf_counter() - t0
    print(f"Done: {kept:,} quiet positions written to {out_path} in {dt:.1f}s.")
    if args.shuffle and kept > 0:
        shuffle_bullet_file(out_path, seed=args.seed)


def run_self_test() -> None:
    """Verify quiet-position filter and Bullet 32-byte ChessBoard packing offline."""
    # 1. Quiet position -> accepted
    quiet_entry = {
        "fen": "rnbqkbnr/pppp1ppp/8/4p3/4P3/5N2/PPPP1PPP/RNBQKB1R b KQkq - 1 2",
        "evals": [{"depth": 22, "pvs": [{"cp": 25, "line": "b8c6 f1b5 a7a6"}]}],
    }
    res = is_quiet_record(quiet_entry, min_depth=18, max_cp=1500)
    assert res is not None, "Expected quiet position to pass"
    board, cp_white = res
    rec = pack_bullet_chessboard(board, cp_white, 0.5)
    assert len(rec) == 32
    occ, pcs, score, result, ksq, opp_ksq = RECORD_STRUCT.unpack(rec)
    assert score == -25, f"Black to move must negate cp: got {score}"
    assert result == 1
    assert bin(occ).count("1") == 32
    assert ksq == (chess.E8 ^ 56)  # Black king on e8 flipped to e1 (4)
    assert opp_ksq == chess.E1     # White king on e1 in White's perspective (4)

    # Verify nibble unpacking recovers every piece identically
    unpacked = {}
    tmp_occ = occ
    idx = 0
    while tmp_occ:
        lsb = tmp_occ & -tmp_occ
        sq = lsb.bit_length() - 1
        tmp_occ ^= lsb
        b = pcs[idx >> 1]
        nib = (b >> 4) if (idx & 1) else (b & 0x0F)
        unpacked[sq] = nib
        idx += 1
    # Black knight on b8 (flipped -> b1 = 1) should be STM (0) | KNIGHT (1) = 1
    assert unpacked[chess.B8 ^ 56] == 1
    # White knight on f3 (flipped -> f6 = 45) should be NTM (8) | KNIGHT (1) = 9
    assert unpacked[chess.F3 ^ 56] == 9

    # 2. Tactical capture as best move -> rejected
    capture_entry = {
        "fen": "rnbqkbnr/ppp1pppp/8/3p4/4P3/8/PPPP1PPP/RNBQKBNR w KQkq d6 0 2",
        "evals": [{"depth": 22, "pvs": [{"cp": 35, "line": "e4d5 d8d5"}]}],
    }
    assert is_quiet_record(capture_entry, 18, 1500) is None, "Capture PV must be rejected"

    # 3. In check -> rejected
    check_entry = {
        "fen": "rnbqk1nr/pppp1ppp/8/4p3/1b2P3/3P4/PPP2PPP/RNBQKBNR w KQkq - 1 3",
        "evals": [{"depth": 22, "pvs": [{"cp": -10, "line": "c2c3 b4e7"}]}],
    }
    assert is_quiet_record(check_entry, 18, 1500) is None, "In-check position must be rejected"

    # 4. Promotion -> rejected
    promo_entry = {
        "fen": "4k3/P7/8/8/8/8/4p3/4K3 w - - 0 1",
        "evals": [{"depth": 22, "pvs": [{"cp": 500, "line": "a7a8q e8f7"}]}],
    }
    assert is_quiet_record(promo_entry, 18, 1500) is None, "Promotion PV must be rejected"

    # 5. >32 pieces (Lichess study/custom FEN) -> rejected instead of IndexError
    over32_entry = {
        "fen": "rnbqkbnr/pppppppp/8/8/4Q3/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
        "evals": [{"depth": 22, "pvs": [{"cp": 900, "line": "e4e5 b8c6"}]}],
    }
    assert is_quiet_record(over32_entry, 18, 1500) is None, ">32 pieces FEN must be rejected"

    print("extract_lichess.py self-test passed (quiet filter + 32-byte Bullet packing verified).")


def main() -> None:
    parser = argparse.ArgumentParser(description="Extract quiet Lichess evals into Bullet .data format.")
    parser.add_argument("--url", default=LICHESS_EVAL_URL, help="Lichess JSONL.zst URL")
    parser.add_argument("--input-zst", default=None, help="Optional local .jsonl.zst file instead of streaming")
    parser.add_argument("--output", default="bitboards/nnue/data/lichess_quiet.data", help="Output Bullet .data path")
    parser.add_argument("--text-output", default=None, help="Optional Bullet text output (FEN | cp | 0.5)")
    parser.add_argument("--target", type=int, default=25_000_000, help="Number of quiet positions to extract")
    parser.add_argument("--min-depth", type=int, default=18, help="Minimum Stockfish eval depth")
    parser.add_argument("--max-cp", type=int, default=1500, help="Maximum absolute centipawn score")
    parser.add_argument("--shuffle", action="store_true", help="Shuffle the output .data file after extraction")
    parser.add_argument("--seed", type=int, default=42, help="Random seed for shuffling")
    parser.add_argument("--self-test", action="store_true", help="Run offline unit self-test and exit")
    args = parser.parse_args()

    if args.self_test:
        run_self_test()
        return
    extract(args)


if __name__ == "__main__":
    main()
