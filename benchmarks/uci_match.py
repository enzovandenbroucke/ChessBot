"""Parallel UCI head-to-head match & SPRT runner (zero external dependencies beyond python-chess).

Works with any UCI engines or two different UCI option sets of the same engine
(e.g. ChessBot NNUE vs ChessBot HCE, or ChessBot NNUE vs Stockfish).

Examples:
  # ChessBot NNUE vs HCE (40 color pairs = 80 games at 1.5s + 30ms):
  python bitboards/benchmarks/uci_match.py ^
      --engine1 bitboards/build/Release/chessbot.exe --name1 NNUE --opt1 UseNNUE=true --opt1 EvalFile=bitboards/resources/nnue.bin ^
      --engine2 bitboards/build/Release/chessbot.exe --name2 HCE  --opt2 UseNNUE=false ^
      --pairs 40 --base-ms 1500 --inc-ms 30 --jobs 4

  # ChessBot NNUE vs Stockfish 3000:
  python bitboards/benchmarks/uci_match.py ^
      --engine1 bitboards/build/Release/chessbot.exe --name1 CB-NNUE --opt1 UseNNUE=true --opt1 EvalFile=bitboards/resources/nnue.bin ^
      --engine2 bitboards/stockfish.exe --name2 SF-3000 --opt2 Threads=1 --opt2 UCI_LimitStrength=true --opt2 UCI_Elo=3000 --opt2 "Move Overhead=50" ^
      --pairs 30 --base-ms 1500 --inc-ms 30 --jobs 4
"""
from __future__ import annotations

import argparse
import concurrent.futures
import math
import random
import subprocess
import sys
import time
from pathlib import Path

import chess


class UciClient:
    def __init__(self, path: Path, options: dict[str, str]):
        self.proc = subprocess.Popen(
            [str(path)],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
            bufsize=1,
        )
        self.send("uci")
        self.wait_for("uciok")
        for k, v in options.items():
            self.send(f"setoption name {k} value {v}")
        self.send("isready")
        self.wait_for("readyok")

    def send(self, cmd: str) -> None:
        self.proc.stdin.write(cmd + "\n")
        self.proc.stdin.flush()

    def wait_for(self, prefix: str) -> str:
        while True:
            line = self.proc.stdout.readline()
            if not line:
                raise RuntimeError("UCI engine exited unexpectedly")
            line = line.strip()
            if line.startswith(prefix):
                return line

    def new_game(self) -> None:
        self.send("ucinewgame")
        self.send("isready")
        self.wait_for("readyok")

    def go(self, start_fen: str, moves: list[str], wms: float, bms: float, inc_ms: int) -> str:
        if moves:
            self.send(f"position fen {start_fen} moves " + " ".join(moves))
        else:
            self.send(f"position fen {start_fen}")
        self.send(f"go wtime {max(1, int(wms))} btime {max(1, int(bms))} winc {inc_ms} binc {inc_ms}")
        line = self.wait_for("bestmove ")
        return line.split()[1]

    def close(self) -> None:
        try:
            self.send("quit")
            self.proc.wait(timeout=5)
        except Exception:
            self.proc.kill()


def parse_options(raw_list: list[str] | None) -> dict[str, str]:
    opts: dict[str, str] = {"Hash": "32"}
    for item in raw_list or []:
        if "=" not in item:
            raise ValueError(f"Expected Key=Value option, got: {item}")
        k, v = item.split("=", 1)
        opts[k.strip()] = v.strip()
    return opts


def play_pair(
    pair_idx: int,
    fen: str,
    e1_path: Path,
    e1_opts: dict[str, str],
    e2_path: Path,
    e2_opts: dict[str, str],
    base_ms: int,
    inc_ms: int,
    max_plies: int,
):
    e1 = UciClient(e1_path, e1_opts)
    e2 = UciClient(e2_path, e2_opts)
    pair_results = []
    try:
        for e1_white in (True, False):
            e1.new_game()
            e2.new_game()
            board = chess.Board(fen)
            moves: list[str] = []
            clocks = {chess.WHITE: float(base_ms), chess.BLACK: float(base_ms)}
            score = None
            reason = "NORMAL"

            while not board.is_game_over(claim_draw=True) and len(moves) < max_plies:
                e1_turn = (board.turn == chess.WHITE) == e1_white
                eng = e1 if e1_turn else e2
                t0 = time.perf_counter()
                uci_mv = eng.go(fen, moves, clocks[chess.WHITE], clocks[chess.BLACK], inc_ms)
                dt = (time.perf_counter() - t0) * 1000.0
                clocks[board.turn] -= dt
                if clocks[board.turn] <= 0.0:
                    reason = "TIME_FORFEIT_E1" if e1_turn else "TIME_FORFEIT_E2"
                    score = 0.0 if e1_turn else 1.0
                    break
                clocks[board.turn] += inc_ms

                try:
                    mv = chess.Move.from_uci(uci_mv)
                except ValueError:
                    mv = None
                if mv is None or mv not in board.legal_moves:
                    reason = "ILLEGAL_E1" if e1_turn else "ILLEGAL_E2"
                    score = 0.0 if e1_turn else 1.0
                    break
                board.push(mv)
                moves.append(uci_mv)

            if score is None:
                res = board.result(claim_draw=True)
                if res == "1-0":
                    score = 1.0 if e1_white else 0.0
                elif res == "0-1":
                    score = 0.0 if e1_white else 1.0
                else:
                    score = 0.5
                out = board.outcome(claim_draw=True)
                reason = out.termination.name if out else "MAX_PLIES_DRAW"
            pair_results.append((score, reason))
    finally:
        e1.close()
        e2.close()
    return pair_idx, pair_results


def elo_from_score(score: float) -> float:
    if score <= 0.0:
        return -999.0
    if score >= 1.0:
        return 999.0
    return -400.0 * math.log10(1.0 / score - 1.0)


def bootstrap_ci(pair_scores: list[float], samples: int = 4000, seed: int = 42) -> tuple[float, float]:
    rng = random.Random(seed)
    n = len(pair_scores)
    means = []
    for _ in range(samples):
        s = sum(pair_scores[rng.randrange(n)] for _ in range(n)) / (2.0 * n)
        means.append(s)
    means.sort()
    lo = means[int(0.025 * samples)]
    hi = means[int(0.975 * samples)]
    return elo_from_score(lo), elo_from_score(hi)


def main() -> None:
    parser = argparse.ArgumentParser(description="Parallel UCI head-to-head match runner.")
    parser.add_argument("--engine1", type=Path, required=True)
    parser.add_argument("--name1", default="Engine1")
    parser.add_argument("--opt1", action="append", default=[])
    parser.add_argument("--engine2", type=Path, required=True)
    parser.add_argument("--name2", default="Engine2")
    parser.add_argument("--opt2", action="append", default=[])
    parser.add_argument("--openings", type=Path, default=Path("bitboards/test_pos_dataset_opening.txt"))
    parser.add_argument("--pairs", type=int, default=40)
    parser.add_argument("--base-ms", type=int, default=1500)
    parser.add_argument("--inc-ms", type=int, default=30)
    parser.add_argument("--max-plies", type=int, default=300)
    parser.add_argument("--jobs", type=int, default=4)
    args = parser.parse_args()

    e1_opts = parse_options(args.opt1)
    e2_opts = parse_options(args.opt2)
    fens = [
        l.strip()
        for l in args.openings.read_text(encoding="utf-8").splitlines()
        if l.strip() and not l.strip().startswith("#")
    ]
    if not fens:
        raise ValueError(f"No openings found in {args.openings}")
    selected = [fens[i % len(fens)] for i in range(args.pairs)]

    t0 = time.perf_counter()
    wins = draws = losses = 0
    reasons: dict[str, int] = {}
    pair_totals: list[float] = []
    done_pairs = 0

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
        futs = [
            ex.submit(
                play_pair,
                i,
                fen,
                args.engine1.resolve(),
                e1_opts,
                args.engine2.resolve(),
                e2_opts,
                args.base_ms,
                args.inc_ms,
                args.max_plies,
            )
            for i, fen in enumerate(selected)
        ]
        for fut in concurrent.futures.as_completed(futs):
            _, results = fut.result()
            pair_sum = 0.0
            for sc, rsn in results:
                pair_sum += sc
                if sc == 1.0:
                    wins += 1
                elif sc == 0.5:
                    draws += 1
                else:
                    losses += 1
                reasons[rsn] = reasons.get(rsn, 0) + 1
            pair_totals.append(pair_sum)
            done_pairs += 1
            if done_pairs % 10 == 0 or done_pairs == args.pairs:
                g = wins + draws + losses
                pct = (wins + 0.5 * draws) / g * 100.0
                print(
                    f"  [{done_pairs:3d}/{args.pairs}] {args.name1} vs {args.name2}: "
                    f"+{wins} ={draws} -{losses} ({pct:.1f}%)",
                    flush=True,
                )

    games = wins + draws + losses
    score = (wins + 0.5 * draws) / games
    elo = elo_from_score(score)
    ci_lo, ci_hi = bootstrap_ci(pair_totals)
    elapsed = time.perf_counter() - t0
    print(f"\n=== {args.name1} vs {args.name2} ({args.base_ms}+{args.inc_ms}ms, {games} games, {elapsed:.1f}s) ===")
    print(f"  W={wins} D={draws} L={losses} | Score={score*100:.1f}% | Elo={elo:+.1f} (95% CI: {ci_lo:+.1f} to {ci_hi:+.1f})")
    print(f"  Terminations: {reasons}")


if __name__ == "__main__":
    main()
