"""Validate a ChessBot NNUE v1 or v2 `quantised.bin` network in Python and against C.

Auto-detects architecture by file size:
  - v1 (789,506..789,568 bytes)   : (768 -> 512)x2 -> 1 SCReLU
  - v2 (4,744,720..4,744,768 bytes): (768x4hm -> 768)x2 -> 8 SCReLU
"""
from __future__ import annotations

import argparse
import re
import subprocess
from pathlib import Path

import numpy as np

BASE_INPUTS = 768
V1_HIDDEN = 512
V2_INPUT_BUCKETS = 4
V2_INPUTS = BASE_INPUTS * V2_INPUT_BUCKETS  # 3072
V2_HIDDEN = 768
V2_OUT_BUCKETS = 8

QA = 255
QB = 64
SCALE = 400

V1_RAW_BYTES = (BASE_INPUTS * V1_HIDDEN + V1_HIDDEN + 2 * V1_HIDDEN + 1) * 2
V2_RAW_BYTES = (V2_INPUTS * V2_HIDDEN + V2_HIDDEN + V2_OUT_BUCKETS * 2 * V2_HIDDEN + V2_OUT_BUCKETS) * 2

KING_BUCKET = [
    0, 0, 1, 1, 1, 1, 0, 0,
    0, 0, 1, 1, 1, 1, 0, 0,
    2, 2, 2, 2, 2, 2, 2, 2,
    2, 2, 2, 2, 2, 2, 2, 2,
    3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3,
]

PIECE_MAP = {
    "P": 0, "N": 1, "B": 2, "R": 3, "Q": 4, "K": 5,
    "p": 6, "n": 7, "b": 8, "r": 9, "q": 10, "k": 11,
}

DEFAULT_FENS = [
    ("Startpos", "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1"),
    ("After 1.e4 e5 (b)", "rnbqkbnr/pppp1ppp/8/4p3/4P3/8/PPPP1PPP/RNBQKBNR b KQkq - 0 2"),
    ("White up a Queen", "rnb1kbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1"),
    ("Black up a Rook", "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/1NBQKBNR w KQkq - 0 1"),
    ("Kiwipete", "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1"),
    ("Endgame (6 pcs)", "4k3/4p3/8/8/4P3/8/3R4/4K1r1 w - - 0 1"),
]


def padded64(n: int) -> int:
    return ((n + 63) // 64) * 64


def load_quantised_bin(path: Path):
    data = path.read_bytes()
    if V1_RAW_BYTES <= len(data) <= padded64(V1_RAW_BYTES):
        version, num_inputs, hidden, out_buckets = 1, BASE_INPUTS, V1_HIDDEN, 1
    elif V2_RAW_BYTES <= len(data) <= padded64(V2_RAW_BYTES):
        version, num_inputs, hidden, out_buckets = 2, V2_INPUTS, V2_HIDDEN, V2_OUT_BUCKETS
    else:
        raise ValueError(
            f"Unexpected network size: {len(data)} bytes "
            f"(expected v1={V1_RAW_BYTES}..{padded64(V1_RAW_BYTES)} "
            f"or v2={V2_RAW_BYTES}..{padded64(V2_RAW_BYTES)})"
        )

    off = 0

    def take(count: int) -> np.ndarray:
        nonlocal off
        arr = np.frombuffer(data, dtype="<i2", count=count, offset=off)
        off += count * 2
        return arr

    ft_w = take(num_inputs * hidden).reshape(num_inputs, hidden)
    ft_b = take(hidden)
    out_w = take(out_buckets * 2 * hidden).reshape(out_buckets, 2, hidden)
    out_b = take(out_buckets)
    return {
        "version": version,
        "num_inputs": num_inputs,
        "hidden": hidden,
        "out_buckets": out_buckets,
        "ft_w": ft_w,
        "ft_b": ft_b,
        "out_w": out_w,
        "out_b": out_b,
    }


def eval_fen_python(net: dict, fen: str) -> int:
    ft_w, ft_b, out_w, out_b = net["ft_w"], net["ft_b"], net["out_w"], net["out_b"]
    is_v2 = net["version"] == 2

    board, stm = fen.split()[:2]
    rank, file_idx = 7, 0
    pieces = []
    w_king = b_king = 0
    for ch in board:
        if ch == "/":
            rank -= 1
            file_idx = 0
        elif ch.isdigit():
            file_idx += int(ch)
        else:
            sq = rank * 8 + file_idx
            p = PIECE_MAP[ch]
            if ch == "K":
                w_king = sq
            elif ch == "k":
                b_king = sq
            pieces.append((sq, p))
            file_idx += 1

    w_flip = 7 if (is_v2 and (w_king & 7) > 3) else 0
    b_ksq_rel = b_king ^ 56
    b_flip = 7 if (is_v2 and (b_ksq_rel & 7) > 3) else 0
    w_bucket_off = (KING_BUCKET[w_king] * 768) if is_v2 else 0
    b_bucket_off = (KING_BUCKET[b_ksq_rel] * 768) if is_v2 else 0

    acc_w = ft_b.astype(np.int64).copy()
    acc_b = ft_b.astype(np.int64).copy()
    for sq, p in pieces:
        color = 1 if p >= 6 else 0
        pt = p % 6
        fw = w_bucket_off + ((color * 384 + pt * 64 + sq) ^ w_flip)
        fb = b_bucket_off + (((color ^ 1) * 384 + pt * 64 + (sq ^ 56)) ^ b_flip)
        acc_w += ft_w[fw]
        acc_b += ft_w[fb]

    us, them = (acc_w, acc_b) if stm == "w" else (acc_b, acc_w)
    cu = np.clip(us, 0, QA)
    ct = np.clip(them, 0, QA)

    bucket = min(V2_OUT_BUCKETS - 1, max(0, (len(pieces) - 2) // 4)) if is_v2 else 0
    total = int(
        np.sum(cu * cu * out_w[bucket, 0].astype(np.int64))
        + np.sum(ct * ct * out_w[bucket, 1].astype(np.int64))
    )

    div_qa = int(total / QA)
    return int((div_qa + int(out_b[bucket])) * SCALE / (QA * QB))


def eval_fens_engine(engine_path: Path, net_path: Path, fens: list[str]) -> list[int]:
    proc = subprocess.Popen(
        [str(engine_path)],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        text=True,
        bufsize=1,
    )
    scores = []
    try:
        def send(cmd: str):
            proc.stdin.write(cmd + "\n")
            proc.stdin.flush()

        def read_until(prefix: str) -> str:
            while True:
                line = proc.stdout.readline()
                if not line:
                    raise RuntimeError("Engine exited unexpectedly")
                line = line.strip()
                if line.startswith(prefix):
                    return line

        send("uci")
        read_until("uciok")
        send(f"setoption name EvalFile value {net_path.resolve()}")
        loaded_line = read_until("info string ")
        if "Loaded NNUE" not in loaded_line:
            raise RuntimeError(f"Engine failed to load network: {loaded_line}")

        for fen in fens:
            send(f"position fen {fen}")
            send("eval")
            ev_line = read_until("Eval (NNUE, stm):")
            m = re.search(r"Eval \(NNUE, stm\): (-?\d+) cp", ev_line)
            if not m:
                raise RuntimeError(f"Unexpected eval output: {ev_line}")
            scores.append(int(m.group(1)))

        send("quit")
        proc.wait(timeout=5)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    return scores


def main() -> None:
    parser = argparse.ArgumentParser(description="Inspect and verify a ChessBot NNUE v1/v2 quantised.bin file.")
    parser.add_argument("network", type=Path, help="Path to quantised.bin / nnue.bin")
    parser.add_argument("--engine", type=Path, default=None, help="Optional chessbot.exe to verify exact C parity")
    args = parser.parse_args()

    net = load_quantised_bin(args.network)
    ft_w, ft_b, out_w, out_b = net["ft_w"], net["ft_b"], net["out_w"], net["out_b"]
    max_out_w = int(np.max(np.abs(out_w)))

    arch = (
        f"(768 -> {V1_HIDDEN})x2 -> 1"
        if net["version"] == 1
        else f"(768x{V2_INPUT_BUCKETS}hm -> {V2_HIDDEN})x2 -> {V2_OUT_BUCKETS}"
    )
    print(f"Loaded NNUE v{net['version']} [{arch}]: {args.network} ({args.network.stat().st_size:,} bytes)")
    print(f"  ftW  : min={ft_w.min():6d} max={ft_w.max():6d} std={ft_w.std():.1f}")
    print(f"  ftB  : min={ft_b.min():6d} max={ft_b.max():6d} std={ft_b.std():.1f}")
    print(
        f"  outW : min={out_w.min():6d} max={out_w.max():6d} max|w|={max_out_w} "
        f"({'AVX2 fast-path OK' if max_out_w <= 128 else 'scalar fallback'})"
    )
    biases_cp = ", ".join(f"b{i}={int(b) * SCALE / (QA * QB):+.1f}cp" for i, b in enumerate(out_b))
    print(f"  outB : {biases_cp}")

    c_scores = None
    if args.engine:
        c_scores = eval_fens_engine(args.engine, args.network, [fen for _, fen in DEFAULT_FENS])

    print("\nEvaluation checks (STM perspective):")
    for idx, (label, fen) in enumerate(DEFAULT_FENS):
        py_cp = eval_fen_python(net, fen)
        if c_scores is not None:
            c_cp = c_scores[idx]
            status = "OK" if py_cp == c_cp else f"MISMATCH (C={c_cp})"
            print(f"  {label:20s}: Py={py_cp:+5d} cp | C={c_cp:+5d} cp [{status}]")
            assert py_cp == c_cp, f"Parity mismatch on {label}"
        else:
            print(f"  {label:20s}: {py_cp:+5d} cp")


if __name__ == "__main__":
    main()
