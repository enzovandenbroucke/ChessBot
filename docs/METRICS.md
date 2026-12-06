# Version benchmarks

I compare v10–v17 using paired games and fixed-budget searches. All versions
share the current board and evaluation modules, so these measurements compare
the included implementations rather than reconstructing their original ratings.
v10 has no measured predecessor here because v9 isn't included.

## Published results

I use my first complete run, measured on **October 2–3, 2026**, as the published
comparison: [tables and data](../results/2026-10-02/README.md). It covers all eight
versions, fixed and adjusted Stockfish, predecessor matches and performance.
Matches used **3 s + 50 ms, without an opening book**.

v17's fixed-SF estimate is **2691 Elo** (95% interval: 2668–2715), and its gain
against v16 is **+95 Elo** (68–122). The data include CSV/JSON summaries,
fixed-budget samples, compressed games and configuration/file hashes. Local
paths in the published metadata are normalized; the measured values are preserved.

## Run the benchmarks

With Python and MinGW-w64 GCC installed, run from the repository root:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\setup-benchmarks.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File .\metrics.ps1 -Mode performance
```

Setup installs `chess==1.11.2` in `build/metrics-venv/` and only needs to run once.
The launcher builds one native executable per version with `-O3`, without
`-march=native`. Pass `-Compiler 'C:\path\to\gcc.exe'` if needed, and keep the
compiler's runtime DLLs on PATH.

For matches, put `stockfish.exe` in the repository root or pass `-Stockfish`:

**Matches run without an opening book by default**, including when
`CHESSBOT_BOOK` is set for other native programs. Pass `-Book` explicitly to
enable one. The first two examples below reproduce this book-free setup.

```powershell
# Performance and 500 games per comparison, with adjusted Stockfish as well.
powershell -NoProfile -ExecutionPolicy Bypass -File .\metrics.ps1 -Mode all -Pairs 250 -Adjusted

# A smaller experiment for v17 only, using existing compiled adapters.
powershell -NoProfile -ExecutionPolicy Bypass -File .\metrics.ps1 -Mode strength -Versions 17 -Pairs 50 -Adjusted -SkipBuild

# Only Stockfish matches, with my external opening book and newest versions first.
powershell -NoProfile -ExecutionPolicy Bypass -Command "& .\metrics.ps1 -Mode strength -StockfishOnly -Adjusted -Book 'C:\path\to\komodo.bin' -PriorityVersions 17,16 -Versions 17,16,15,14,13,12,11,10"
```

`-SkipBuild` reuses the binaries, so use it only when they match the sources you
want to measure. Full multi-version runs take a long time. The settings are
configurable through `metrics.ps1` and `benchmarks/run.py --help`.

## Compare two builds of the same version

Build the baseline and candidate with the same compiler and optimization flags. Use
`build-benchmarks.ps1 -Versions 17 -OutDir <directory>` from each source snapshot
and keep the executables in separate directories. Run the following commands
from `bitboards` with the benchmark Python interpreter. The MSYS virtual
environment uses `bin/python.exe` in place of `Scripts/python.exe`.

```powershell
$benchmarkPython = '.\build\metrics-venv\Scripts\python.exe'
& $benchmarkPython .\benchmarks\ab.py match --baseline-binary .\build\ab-baseline\v17.exe --candidate-binary .\build\ab-candidate\v17.exe --pairs 250 --time-control 3000+50 --time-control 30000+300
& $benchmarkPython .\benchmarks\ab.py diagnostics --baseline-binary .\build\ab-baseline\v17.exe --candidate-binary .\build\ab-candidate\v17.exe --nodes 20000 --nodes 200000
```

The match runner plays both colors from the same openings at each cadence.
Use `--fixed-ms 100` in place of `--time-control` to give both builds the same
per-move budget and remove the effect of clock allocation. To measure transfer
to an external opponent, add `--stockfish .\stockfish.exe --sf-elo 2770`.
Omit `--sf-elo` for full-strength Stockfish. Each Stockfish comparison uses
the same openings and cadence as the direct match and has its own score and
paired confidence interval.

Diagnostics require both binaries to support `search nodes`. They clear the
search caches before each position and record the legal move, counted nodes,
completed depth, search time and last completed score from each build. The
score is from the perspective of the side to move. Use `--positions` to select
a set of diagnostic FENs. With the same binary on both sides, move, node count,
completed depth and score should repeat. Wall time can vary.

Both commands disable the opening book, save binary and dataset hashes in
`metadata.json`, and write `summary.json` alongside the raw game or diagnostic
records. Compiler settings are recorded when a build's directory contains
`build-info.json`. The default output directory is a new timestamp under
`build/ab/`. Use `--out` to choose a new result directory.

## Indicators

| Metric | Definition |
| --- | --- |
| W/D/L and score | Wins/draws/losses; score = `(wins + draws / 2) / games` |
| ΔElo | `400 log10(score / (1 − score))` against the opponent |
| Stockfish fixed | Same configured Stockfish Elo for every version |
| Stockfish adjusted | Tune its Elo on pilot games, freeze it, then measure fresh games |
| Calibrated Elo | Configured Stockfish Elo + measured ΔElo |
| Nodes/s | Total counted nodes divided by total measured search time |
| Mean/median depth | Last fully completed iteration at a fixed time budget |
| Depth/s | Mean of completed depth divided by actual search time |

I interpret depth at a fixed budget alongside throughput: depth grows nonlinearly
and depends on pruning, while a higher nodes/s count doesn't necessarily mean
stronger play. The Stockfish-based Elo is specific to the calibration protocol,
not a tournament rating. At 0% or 100%, no finite ΔElo can be estimated.

## Protocol

Performance uses eight mixed positions, three repetitions and **1000 ms per
search**. Warm-up searches are excluded, and TT, pawn cache, PV and killers are
cleared between measurements. Nodes include quiescence and interrupted-iteration
work counted by the existing engine counter. The timer measures search duration
at high resolution. v17's soft time-management stop is disabled only for these
fixed-budget measurements.

For matches I use **3 seconds + 50 ms per move**, serial games,
and Stockfish at **2700 Elo with one thread and 32 MiB hash**. ChessBot's search
TT is also 32 MiB; its shared allocator additionally reserves an unused 128 MiB
global TT. Openings come from `test_pos_dataset_opening.txt`, shuffled with a
recorded seed. Each position is played with both color assignments.

I enable my external Polyglot book with `-Book`; the book is not distributed in
this repository. Without this option, matches use normal search throughout.
Performance searches always exclude the book. A requested book must load
successfully before play starts. Results record its hash and the number of
actual book moves. Each color pair uses the same recorded book-selection seed;
the engine stops consulting the book after its first miss, until the next game.

`-Mode strength -StockfishOnly` skips performance measurements and matches
against previous versions. Version order follows `-Versions`. With
`-PriorityVersions 17,16`, both fixed-Stockfish results are saved first, then
their adjusted-Stockfish results, before moving to the remaining versions.

v17 uses its dynamic time management. For older versions, the adapter allocates
`remaining / 25 + increment / 2`, capped at 75% of remaining time. ChessBot clocks
charge native search duration; Stockfish clocks include the UCI round trip.
This difference matters near a time forfeit. The opening seed doesn't control
Stockfish's internal randomness.

I use python-chess as an independent referee, automatically claiming available
threefold/fifty-move draws. It also checks legal moves, mate, stalemate and
insufficient material. Games reaching the 512-ply cap remain unfinished (`*`);
their whole color pair is excluded from the rating summary. Time losses, illegal
moves and search-process failures are recorded separately in the results.

The approximate 95% interval resamples complete color pairs with a percentile
bootstrap. When all pair scores coincide, a conservative Hoeffding interval
avoids reporting zero uncertainty. Sample size and opening diversity still matter.

Adjusted Stockfish uses three pilot rounds of ten pairs by default, seeking a
score near 50%. Each adjustment is capped at 150 Elo and Stockfish's supported
range. Pilot openings are separate from the final sample, and pilot scores never
enter the final estimate. This avoids some extreme scores but doesn't guarantee
lower variance.

## Result files

Each run creates a new directory under `build/metrics/`:

| Files | Contents |
| --- | --- |
| `summary.md`, `.csv`, `.json` | Table and numeric summaries |
| `performance.jsonl` | Position, move, depth, nodes and time for every search |
| `games.jsonl`, `game-searches.jsonl`, `games.pgn` | Outcomes, search telemetry and replayable games |
| `metadata.json` | Settings, selected positions, compiler/system information, book/file hashes and completion status |

I keep raw results with the table so a score can be traced back to its games.
Local outputs are ignored by Git; selected results can be copied into `results/`
for publication. CPU model, power settings and competing workloads should be
recorded alongside the automatic metadata.

## Tooling tests

Statistics tests need only Python:

```powershell
python .\tests\benchmark_tests.py
```

For native adapter integration, use the benchmark environment after building:

```powershell
$env:CHESSBOT_BENCH_INTEGRATION = '1'
.\build\metrics-venv\Scripts\python.exe .\tests\benchmark_tests.py
Remove-Item Env:CHESSBOT_BENCH_INTEGRATION
```

MSYS Python uses `bin/python.exe` instead of `Scripts/python.exe`. These tests
cover statistics, color pairing, forfeits, unfinished games and adapter telemetry.
Engine coverage is described in [TESTING.md](TESTING.md).
