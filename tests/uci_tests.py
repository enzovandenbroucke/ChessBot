"""Automated UCI protocol integration tests for ChessBot."""
import os
import re
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ENGINE = ROOT / "build" / "Release" / "chessbot.exe"

PIECE_MAP = {"P": 0, "N": 1, "B": 2, "R": 3, "Q": 4, "K": 5,
             "p": 6, "n": 7, "b": 8, "r": 9, "q": 10, "k": 11}


def python_screlu_ref(ft_w, ft_b, out_w, out_b, fen):
    """Pure-Python reference matching Bullet Chess768 (768->512)x2->1 SCReLU."""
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

    acc_w = list(ft_b)
    acc_b = list(ft_b)
    for f in w_feats:
        row = ft_w[f]
        for h in range(512):
            acc_w[h] += row[h]
    for f in b_feats:
        row = ft_w[f]
        for h in range(512):
            acc_b[h] += row[h]

    us, them = (acc_w, acc_b) if stm == "w" else (acc_b, acc_w)
    total = 0
    for h in range(512):
        cu = max(0, min(255, us[h]))
        ct = max(0, min(255, them[h]))
        total += cu * cu * out_w[0][h] + ct * ct * out_w[1][h]

    # C truncating division toward zero
    div_qa = int(total / 255)
    scaled = (div_qa + out_b) * 400
    return int(scaled / (255 * 64))


def write_synthetic_nnue(path):
    rng = 0x12345678
    def next_u32():
        nonlocal rng
        rng = (1664525 * rng + 1013904223) & 0xFFFFFFFF
        return rng

    ft_w = [[((next_u32() >> 24) - 128) for _ in range(512)] for _ in range(768)]
    ft_b = [(((next_u32() >> 25) & 0x7F) - 32) for _ in range(512)]
    out_w = [[((next_u32() >> 24) % 253) - 126 for _ in range(512)] for _ in range(2)]
    out_b = -315

    with open(path, "wb") as f:
        for row in ft_w:
            f.write(struct.pack("<512h", *row))
        f.write(struct.pack("<512h", *ft_b))
        for row in out_w:
            f.write(struct.pack("<512h", *row))
        f.write(struct.pack("<h", out_b))

    return ft_w, ft_b, out_w, out_b


def start_engine(path=ENGINE):
    return subprocess.Popen(
        [str(path)],
        cwd=ROOT,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )


def send(proc, cmd):
    proc.stdin.write(cmd + "\n")
    proc.stdin.flush()


def read_until(proc, prefix, timeout=10.0):
    lines = []
    deadline = time.perf_counter() + timeout
    while time.perf_counter() < deadline:
        line = proc.stdout.readline()
        if not line:
            break
        line = line.strip()
        lines.append(line)
        if line.startswith(prefix):
            return lines
    raise AssertionError(f"Timed out waiting for '{prefix}', got: {lines[-10:]}")


def run_tests():
    assert ENGINE.is_file(), f"Missing UCI binary: {ENGINE}"
    proc = start_engine()
    try:
        # 1. Handshake
        send(proc, "uci")
        lines = read_until(proc, "uciok")
        assert any(l.startswith("id name ChessBot") for l in lines), lines
        assert any(l.startswith("id author ") for l in lines), lines
        assert any("option name Hash " in l for l in lines), lines
        assert any("option name Move Overhead " in l for l in lines), lines
        assert any("option name UseNNUE " in l for l in lines), lines
        assert any("option name EvalFile " in l for l in lines), lines

        # 2. Options + isready
        send(proc, "setoption name Hash value 16")
        send(proc, "setoption name Move Overhead value 15")
        send(proc, "setoption name Clear Hash")
        send(proc, "isready")
        read_until(proc, "readyok")

        # 3. Perft divide from startpos
        send(proc, "position startpos")
        send(proc, "go perft 3")
        lines = read_until(proc, "Nodes searched:")
        assert "Nodes searched: 8902 " in lines[-1], lines[-1]

        # 4. Mate-in-1 detection and UCI mate score formatting
        send(proc, "ucinewgame")
        send(proc, "position fen 7k/5Q2/6K1/8/8/8/8/8 w - - 0 1")
        send(proc, "go depth 3")
        lines = read_until(proc, "bestmove ")
        info_lines = [l for l in lines if l.startswith("info ")]
        assert any("score mate 1" in l for l in info_lines), info_lines
        best = lines[-1].split()[1]
        assert best in ("f7g7", "f7f8", "f7h7", "f7e8"), f"Expected mate-in-1 move, got {best}"

        # 5. Move list replay + fixed depth search
        send(proc, "ucinewgame")
        send(proc, "position startpos moves e2e4 e7e5 g1f3 b8c6")
        send(proc, "go depth 6")
        lines = read_until(proc, "bestmove ")
        info_lines = [l for l in lines if l.startswith("info depth 6 ")]
        assert info_lines, lines
        assert " pv " in info_lines[-1], info_lines[-1]
        best = lines[-1].split()[1]
        assert re.fullmatch(r"[a-h][1-8][a-h][1-8][nbrq]?", best), best

        # 6. Fixed nodes budget
        send(proc, "go nodes 10000")
        lines = read_until(proc, "bestmove ")
        best = lines[-1].split()[1]
        assert re.fullmatch(r"[a-h][1-8][a-h][1-8][nbrq]?", best), best

        # 7. Fixed movetime budget
        t0 = time.perf_counter()
        send(proc, "go movetime 150")
        lines = read_until(proc, "bestmove ")
        dt = (time.perf_counter() - t0) * 1000.0
        assert dt < 600.0, f"go movetime 150 took {dt:.1f} ms"

        # 8. Clock search (wtime/btime/winc/binc)
        send(proc, "go wtime 3000 btime 3000 winc 50 binc 50")
        lines = read_until(proc, "bestmove ")
        best = lines[-1].split()[1]
        assert re.fullmatch(r"[a-h][1-8][a-h][1-8][nbrq]?", best), best

        # 9. Infinite search interrupted cleanly by stop (and isready mid-search)
        send(proc, "position startpos")
        send(proc, "go infinite")
        time.sleep(0.15)
        send(proc, "isready")
        send(proc, "stop")
        lines = read_until(proc, "bestmove ", timeout=5.0)
        assert any(l == "readyok" for l in lines), f"Expected readyok during search, got {lines}"
        assert any(l.startswith("info depth ") for l in lines), lines

        # 10. NNUE loading, exact Python-vs-C SCReLU parity, search, and HCE toggle
        with tempfile.TemporaryDirectory() as tmpdir:
            net_path = os.path.join(tmpdir, "test_quantised.bin")
            ft_w, ft_b, out_w, out_b = write_synthetic_nnue(net_path)
            send(proc, f"setoption name EvalFile value {net_path}")
            lines = read_until(proc, "info string Loaded NNUE")
            assert any("Loaded NNUE" in l for l in lines), lines

            test_fens = [
                "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
                "rnbqkbnr/pppp1ppp/8/4p3/4P3/8/PPPP1PPP/RNBQKBNR b KQkq - 0 2",
                "rnb1kbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
                "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
            ]
            for fen in test_fens:
                send(proc, f"position fen {fen}")
                send(proc, "eval")
                ev_line = read_until(proc, "Eval (NNUE, stm):")[-1]
                m = re.search(r"Eval \(NNUE, stm\): (-?\d+) cp", ev_line)
                assert m, ev_line
                got_cp = int(m.group(1))
                exp_cp = python_screlu_ref(ft_w, ft_b, out_w, out_b, fen)
                assert got_cp == exp_cp, f"NNUE mismatch on {fen}: C={got_cp}, Python={exp_cp}"

            # Search runs cleanly with NNUE active
            send(proc, "position startpos")
            send(proc, "go depth 5")
            lines = read_until(proc, "bestmove ")
            assert re.fullmatch(r"[a-h][1-8][a-h][1-8][nbrq]?", lines[-1].split()[1]), lines[-1]

            # Also test NNUE v2 (768x4hm -> 768)x2 -> 8 loading and exact Python-vs-C parity!
            sys.path.insert(0, str(ROOT / "nnue"))
            import validate_nnue as vn
            v2_path = Path(tmpdir) / "test_v2_quantised.bin"
            rng_v2 = 0x9E3779B9
            def next_v2():
                nonlocal rng_v2
                rng_v2 = (1664525 * rng_v2 + 1013904223) & 0xFFFFFFFF
                return rng_v2
            with open(v2_path, "wb") as f:
                for _ in range(vn.V2_INPUTS):
                    row = [((next_v2() >> 24) - 128) for _ in range(vn.V2_HIDDEN)]
                    f.write(struct.pack(f"<{vn.V2_HIDDEN}h", *row))
                fb = [(((next_v2() >> 25) & 0x7F) - 32) for _ in range(vn.V2_HIDDEN)]
                f.write(struct.pack(f"<{vn.V2_HIDDEN}h", *fb))
                for _ in range(vn.V2_OUT_BUCKETS * 2):
                    row = [((next_v2() >> 24) % 253) - 126 for _ in range(vn.V2_HIDDEN)]
                    f.write(struct.pack(f"<{vn.V2_HIDDEN}h", *row))
                ob = [200 - b * 55 for b in range(vn.V2_OUT_BUCKETS)]
                f.write(struct.pack(f"<{vn.V2_OUT_BUCKETS}h", *ob))

            net_v2 = vn.load_quantised_bin(v2_path)
            send(proc, f"setoption name EvalFile value {v2_path}")
            lines = read_until(proc, "info string Loaded NNUE v2")
            assert any("Loaded NNUE v2" in l for l in lines), lines

            v2_fens = [
                "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",
                "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
                "4k3/4p3/8/8/4P3/8/3R4/4K1r1 b - - 0 1",
            ]
            for fen in v2_fens:
                send(proc, f"position fen {fen}")
                send(proc, "eval")
                ev_line = read_until(proc, "Eval (NNUE, stm):")[-1]
                m = re.search(r"Eval \(NNUE, stm\): (-?\d+) cp", ev_line)
                assert m, ev_line
                got_cp = int(m.group(1))
                exp_cp = vn.eval_fen_python(net_v2, fen)
                assert got_cp == exp_cp, f"NNUE v2 mismatch on {fen}: C={got_cp}, Python={exp_cp}"

            # Search runs cleanly with NNUE v2 active
            send(proc, "position startpos")
            send(proc, "go depth 5")
            lines = read_until(proc, "bestmove ")
            assert re.fullmatch(r"[a-h][1-8][a-h][1-8][nbrq]?", lines[-1].split()[1]), lines[-1]

            # Toggling UseNNUE off switches back to HCE
            send(proc, "setoption name UseNNUE value false")
            send(proc, "eval")
            ev_line = read_until(proc, "Eval (HCE, stm):")[-1]
            assert "Eval (HCE, stm):" in ev_line, ev_line
            send(proc, "setoption name EvalFile value none")
            read_until(proc, "info string NNUE unloaded")

        # 11. Clean quit
        send(proc, "quit")
        rc = proc.wait(timeout=5.0)
        assert rc == 0, f"Non-zero exit code: {rc}"
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()

    print("All UCI protocol tests passed.")


if __name__ == "__main__":
    run_tests()
