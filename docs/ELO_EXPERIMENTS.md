# v17 Elo experiments

Run the commands below from `bitboards` in PowerShell with MinGW GCC and the
benchmark Python environment. Use a separate output directory per build so each
match compares the intended binaries.

## 1. Fit the classical evaluation

```powershell
.\build-benchmarks.ps1 -Versions 17 -OutDir build/elo/baseline
.\build-benchmarks.ps1 -Versions 17 -EvalTuner -OutDir build/elo/collector
python benchmarks/tune_eval.py results/2026-10-02/games.pgn.gz --engine 17 --opponent Stockfish `
  --collector build/elo/collector/v17.exe --out-header build/elo/weights.h
.\build-benchmarks.ps1 -Versions 17 -EvalWeights build/elo/weights.h -OutDir build/elo/tuned
```

The collector exposes 23 existing weights. It excludes checked or terminal
positions, positions with a legal promotion and positions with a capture that
the SEE rates as profitable. The fitter learns integer weights within zero to
twice the default, penalizes deviation from the defaults and minimizes the
mean squared error between the predicted and observed White score. It holds
out whole opening groups and removes positions shared with the holdout from
training. The adjacent JSON report records sample counts and the original and
fitted loss on both sets. Use a different opening suite for the match that
decides whether to adopt the weights.

Pass your own PGNs in place of the archive as more games become available.
`--max-games 100` makes a quick pipeline check. A lower holdout error is an
offline diagnostic. The match determines the effect on playing strength.

For a separate mobility experiment, build with `-MinorMobility` and its own
output directory. This includes the existing knight and bishop mobility terms
in `evalNew`. Combine it with fitted weights only after testing each change.

## 2. Test staged move ordering

```powershell
.\build-benchmarks.ps1 -Versions 17 -StagedPicker -OutDir build/elo/staged
python benchmarks/ab.py diagnostics --baseline-binary build/elo/baseline/v17.exe `
  --candidate-binary build/elo/staged/v17.exe --nodes 10000 --nodes 100000
```

The staged build tries the preferred moves first, then classifies tactical moves,
orders quiet moves and visits losing tactical moves. Stages run only when the
search needs them. Move generation and quiescence are shared with the baseline.
Diagnostics record the last completed depth and side-to-move score. The `match`
command also accepts `--fixed-ms 100` for a fixed elapsed budget on every move.

To measure strength, start with one short time control. Use `--jobs` to play
several opening pairs concurrently. Each worker has a separate single-threaded
Stockfish process for external matches. Choose a worker count that leaves CPU
capacity for the search processes and keep it fixed across comparable runs.
Use `--stockfish-only` to compare the builds against Stockfish and skip the
direct match. Substitute either `staged` or `tuned` as the candidate.

```powershell
python benchmarks/ab.py match --baseline-binary build/elo/baseline/v17.exe `
  --candidate-binary build/elo/tuned/v17.exe --stockfish ./stockfish.exe --sf-elo 2770 `
  --openings test_pos_dataset_normal.txt --stockfish-only `
  --time-control 3000+50 --pairs 100 --jobs 4
```

`summary.json` reports the candidate's score difference against the common
Stockfish opponent with a 95% interval over jointly completed opening pairs.
With these options the run schedules 400 games. Increase `--pairs` if the
interval is too wide. Use `--time-control 15000+250` in a separate run to confirm
a candidate at a longer cadence. Set `--jobs 1` to play sequentially.

## 3. Diagnose endgames with Syzygy

Use [the endgame audit](ENDGAMES.md) on the archive or on a PGN from a new
match. It reports endgame coverage without tables. Supply a local directory of
Syzygy files to see which games were still drawable or winning at entry and,
with `--trace`, the first recorded WDL drop on a ChessBot move.
