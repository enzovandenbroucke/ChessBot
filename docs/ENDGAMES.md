# Endgame audit

Replay archived games before deciding whether to add Syzygy to the engine. Run
the following from `bitboards` with the dependencies in
[`benchmarks/requirements.txt`](../benchmarks/requirements.txt).

```powershell
python benchmarks/syzygy_audit.py results/2026-10-02/games.pgn.gz --games-jsonl results/2026-10-02/games.jsonl.gz --series v17:sf-fixed --engine 17 --opponent Stockfish --details v17-fixed-endgames.jsonl
```

The exact series comes from the JSONL game IDs. The tool checks the PGN against
the JSONL and excludes both games in a pair if either was unfinished. Use
`v17:sf-adjusted` for the separate adjusted-Stockfish comparison. For a standalone
PGN, omit `--games-jsonl` and `--series` and pass the exact player name as
`--engine`. `--details` creates a new file and records the first eligible FEN,
material, ply, remaining plies and probe status for each threshold in every game.
The thresholds are cumulative and include both kings. A position with castling
rights is outside Syzygy's coverage.

## Coverage in the published archive

| Series | Included games | Reached ≤5 | Reached ≤6 | Reached ≤7 |
| --- | ---: | ---: | ---: | ---: |
| v17 vs Stockfish 2700 | 498 | 143 | 173 | 203 |
| v17 vs Stockfish 2612 | 500 | 111 | 145 | 177 |

The same counts before the final PGN position are 143, 172 and 202 for the
fixed comparison, and 110, 145 and 177 for the adjusted comparison. Those
counts measure how often the games enter the scope of possible probing.

## Probe local tables

Add `--tables 'path/to/tables'` for each directory containing local `.rtbw` or
`.rtbz` files. Start with the complete set through five pieces so probes can
follow captures and promotions into other material configurations. You can
run the coverage audit without tables. The result then leaves the points gap
unset.

WDL is reported from the selected engine's perspective. A raw Syzygy WDL of
`+1` or `-1` is counted as a draw under the fifty-move rule. For a raw WDL
of `+2` or `-2` with a nonzero halfmove clock, the audit also probes DTZ.
It records a separate status if a required file is missing or if the clock
plus the absolute DTZ is exactly 100 plies, where rounding can matter.
Syzygy does not track repetition history. The audit honors the referee's
recorded repetition and fifty-move adjudications when replay reaches them.
[python-chess Syzygy documentation](https://python-chess.readthedocs.io/en/latest/syzygy.html)

Use `--trace` with tables to identify the first move by the selected engine
that lowered its WDL within each threshold. Only positions with known
evaluations on both sides of the move count. The summary's `entry_points_gap`
adds the positive differences between entry WDL and the recorded result. It
excludes positions with no further moves and administrative results such as
time forfeits. Use the FENs and traced moves to check whether the engine missed
conversions or defenses before measuring any effect in a fresh A/B match.

Run `python -B tests/syzygy_audit_tests.py` to validate archive selection and
probing logic without installing tablebase files.
