"""Validate a ChessBot (768->512)x2->1 SCReLU `quantised.bin` network in Python and against C."""
from __future__ import annotations

import argparse
import re
import subprocess
from pathlib import Path

import numpy as np

INPUTS = 768
HIDDEN = 512
QA = 255
QB = 64
SCALE = 400
RAW_BYTES = (INPUTS * HIDDEN + HIDDEN + 2 * HIDDEN + 1) * 2  # 789,506 bytes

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
]


def load_quantised_bin(path: Path):
    data = path.read_bytes()
    max_padded = ((RAW_BYTES + 63) // 64) * 64
    if not (RAW_BYTES <= len(data) <= max_padded):
        raise ValueError(f"Unexpected network size: {len(data)} bytes (expected {RAW_BYTES}..{max_padded})")

    off = 0
    def take(count: int) -> np.ndarray:
        nonlocal off
        arr = np.frombuffer(data, dtype="<i2", count=count, offset=off)
        off += count * 2
        return arr

    ft_w = take(INPUTS * HIDDEN).reshape(INPUTS, HIDDEN)
    ft_b = take(HIDDEN)
    out_w = take(2 * HIDDEN).reshape(2, HIDDEN)
    out_b = int(take(1)[0])
    return ft_w, ft_b, out_w, out_b


def eval_fen_python(weights, fen: str) -> int:
    ft_w, ft_b, out_w, out_b = weights
    board, stm = fen.split()[:2]
    rank, file_idx = 7, 0
    w_feats, b_feats = [], []
    for ch in board:
        if ch == "/":
            rank -= 1
            file_idx = 0
        elif ch.isdigit():
            file_idx += int(ch)
        else:
            sq = rank * 8 + file_idx
            p = PIECE_MAP[ch]
            color = 1 if p >= 6 else 0
            pt = p % 6
            w_feats.append(color * 384 + pt * 64 + sq)
            b_feats.append((color ^ 1) * 384 + pt * 64 + (sq ^ 56))
            file_idx += 1

    acc_w = ft_b.astype(np.int64).copy()
    acc_b = ft_b.astype(np.int64).copy()
    for f in w_feats:
        acc_w += ft_w[f]
    for f in b_feats:
        acc_b += ft_w[f]

    us, them = (acc_w, acc_b) if stm == "w" else (acc_b, acc_w)
    cu = np.clip(us, 0, QA)
    ct = np.clip(them, 0, QA)
    total = int(np.sum(cu * cu * out_w[0].astype(np.int64)) + np.sum(ct * ct * out_w[1].astype(np.int64)))

    # Match C integer truncation toward zero
    div_qa = int(total / QA)
    return int((div_qa + out_b) * SCALE / (QA * QB))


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
    parser = argparse.ArgumentParser(description="Inspect and verify a ChessBot NNUE quantised.bin file.")
    parser.add_argument("network", type=Path, help="Path to quantised.bin / nnue.bin")
    parser.add_argument("--engine", type=Path, default=None, help="Optional chessbot.exe to verify exact C parity")
    args = parser.parse_args()

    weights = load_quantised_bin(args.network)
    ft_w, ft_b, out_w, out_b = weights
    max_out_w = int(np.max(np.abs(out_w)))

    print(f"Loaded: {args.network} ({args.network.stat().st_size:,} bytes)")
    print(f"  ftW  : min={ft_w.min():6d} max={ft_w.max():6d} std={ft_w.std():.1f}")
    print(f"  ftB  : min={ft_b.min():6d} max={ft_b.max():6d} std={ft_b.std():.1f}")
    print(f"  outW : min={out_w.min():6d} max={out_w.max():6d} max|w|={max_out_w} "
          f"({'AVX2 fast-path OK' if max_out_w <= 128 else 'scalar fallback'})")
    print(f"  outB : {out_b} ({out_b * SCALE / (QA * QB):+.1f} cp)")

    c_scores = None
    if args.engine:
        c_scores = eval_fens_engine(args.engine, args.network, [fen for _, fen in DEFAULT_FENS])

    print("\nEvaluation checks (STM perspective):")
    for idx, (label, fen) in enumerate(DEFAULT_FENS):
        py_cp = eval_fen_python(weights, fen)
        if c_scores is not None:
            c_cp = c_scores[idx]
            status = "OK" if py_cp == c_cp else f"MISMATCH (C={c_cp})"
            print(f"  {label:20s}: Py={py_cp:+5d} cp | C={c_cp:+5d} cp [{status}]")
            assert py_cp == c_cp, f"Parity mismatch on {label}"
        else:
            print(f"  {label:20s}: {py_cp:+5d} cp")


if __name__ == "__main__":
    main()
