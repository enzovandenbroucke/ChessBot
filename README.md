# ChessBot

A chess engine I built in C to learn about game-tree search, data representation,
SIMD optimization and neural evaluation. The current version, **v18**, ships as a
native **UCI** engine powered by a custom **NNUE v2** network (estimated
**~3317 CCRL Blitz**, 95% CI: 3272–3363), and can also be played directly in the
browser through WebAssembly (using the classical HCE evaluator).

## Why I built it

I started ChessBot in Java after watching Sebastian Lague's chess programming
videos. I wanted to practice object-oriented programming on a project I could
visualize and improve through experiments: make two versions play against each
other and compare their results.

Moving to C gave me a reason to learn more about memory locality, fixed arrays,
allocation costs and the work done inside the search loop. Move generation was
one of the hardest parts; perft and divide tests helped me track down mistakes.
I also learned that a search optimization recommended in the literature does not
necessarily improve my engine, so I kept earlier versions for comparison and
moved to SPRT testing with `fastchess`.

## What's inside

- Magic bitboards for sliding attacks, using magic numbers I searched myself.
- Iterative deepening, alpha-beta/PVS, aspiration windows and quiescence search.
- Zobrist hashing, lockless-style transposition tables and TT-refined static eval.
- Move ordering with SEE, killer moves, history, 1-ply continuation history,
  capture history (`capHist`) and countermoves.
- Selective search: null-move pruning, late-move reductions, futility pruning,
  singular extensions, `improving` static-eval heuristics and pawn correction
  history (16,384 entries per side).
- **NNUE v2 evaluator (`NNUE.c`)**: Bullet-trained SCReLU network
  `(768×4hm → 768)×2 → 8` with 4 horizontally-mirrored king input buckets,
  8 material-count output buckets, per-thread **Finny Tables** for fast king
  refreshes and 4× unrolled **AVX2** SIMD kernels (with automatic fallback to
  classical PeSTO HCE and bare-king mop-up endgames).
- Node-based dynamic time management, full **UCI** protocol support
  (`EvalFile`, `UseNNUE`, `Hash`, `Move Overhead`, `Threads`) and optional
  Polyglot opening books.
- Multi-threaded C self-play generator (`datagen.c`) that writes Bullet
  training datasets directly from ChessBot games.

More details on the engine's [architecture](docs/ARCHITECTURE.md) and each file's purpose can be found here.

The browser interface supports play, analysis, clocks, undo/redo and FEN loading.
The C engine runs locally in the browser via WebAssembly (using the classical
evaluator so no network download is required); there is no server-side engine.

## Try it yourself

### In the browser (WebAssembly)

Install Git and Python 3.10 or newer, then run these commands from the repository
root. Setup installs the Emscripten toolchain locally; it only needs to run once.

**Windows (PowerShell)**

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\setup-web.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File .\web.ps1
```

**macOS / Linux (Terminal)**

```bash
python3 web.py setup
python3 web.py
```

Open <http://127.0.0.1:8080/>. See the [browser guide](docs/WEB.md) for controls
and build options.

### Native UCI engine (with NNUE)

After building natively, run `build/Release/chessbot.exe` in any UCI GUI (Cute
Chess, Arena, BanksiaGUI, Nibbler) or `fastchess`. If `resources/nnue.bin` is
present (or configured via the UCI `EvalFile` option), ChessBot automatically
detects NNUE v1 or v2 networks and enables AVX2 inference when built with
`-Native`.

## Build and test

For the native programs, I use Windows x64 with MinGW-w64 GCC and PowerShell.
Put the compiler's `bin` directory on PATH, then run:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Configuration Release -Native
powershell -NoProfile -ExecutionPolicy Bypass -File .\test.ps1 -Configuration Release -Extended
python .\tests\uci_tests.py .\build\Release\chessbot.exe
```

`build.ps1` compiles `chessbot.exe` (UCI engine), `datagen.exe` (self-play
generator) and the test binaries. Portable Release builds use `-O3 -DNDEBUG`;
adding `-Native` enables `-march=native -flto=auto` (AVX2/BMI2) for NNUE SIMD
acceleration. The test suite covers move encoding, FEN, special moves, state
restoration, hashes, evaluation, NNUE scalar/SIMD parity, UCI compliance and
reference perft positions. [Build details](docs/BUILD.md) and
[test coverage](docs/TESTING.md) are documented separately.

## NNUE & training pipeline

My first NNUE attempt was an experimental PyTorch prototype that performed worse
than the classical v17 evaluator. In **v18**, I rebuilt the entire pipeline from
scratch around [Bullet](https://github.com/jw1912/bullet) (CUDA) and clean C
SIMD inference:

- **Dual-format auto-detection (`NNUE.c`)**: loads both **NNUE v1**
  `(768 → 512)×2 → 1` (~790 KB) and **NNUE v2** `(768×4hm → 768)×2 → 8`
  (~4.52 MB, with input factoriser `l0f` and output factoriser `l1s`) from the
  same binary.
- **Fast incremental updates**: per-thread Finny Tables (`[2][4][2]`) cache king
  bucket accumulators so king bucket transitions only apply feature diffs
  instead of full 32-piece recomputations, backed by 4× unrolled AVX2 kernels
  (verified with 0 mismatches against the scalar reference across 126k+ search
  nodes).
- **Self-play data pipeline**: `datagen.c` generates quiet self-play positions
  in Bullet binary format; `nnue/mix_and_split.py` verifies, mixes and splits
  Lichess Stockfish-scored data with ChessBot self-play data;
  `nnue/validate_nnue.py` verifies 0-cp parity between Python and C.

See [nnue/README.md](nnue/README.md) for the full training, datagen and
validation workflow (along with a corrected pedagogical PyTorch trainer in
`nnue/train_pytorch.py`).

## Results and development

### Classical HCE progression (v10–v17)

I benchmarked v10–v17 under a common protocol on October 2–3, 2026. Matches use
**3 seconds + 50 ms per move**, reversed colors and **no opening book**.
Against Stockfish 18 set to 2700, **v17 scored 48.7%**, giving an estimated
**2691 Elo** (95% interval: 2668–2715). It scored **63.3% against v16**, a
relative gain of **+95 Elo** (68–122).

| Version | SF score | Estimated Elo | ΔElo vs previous | Nodes/s (millions) | Mean depth |
| --- | ---: | ---: | ---: | ---: | ---: |
| v10 | 26.8% | 2525 | — | 3.41 | 12.88 |
| v11 | 33.9% | 2584 | +161 | 4.07 | 14.04 |
| v12 | 37.9% | 2614 | +8 | 4.41 | 14.62 |
| v13 | 33.4% | 2580 | +10 | 4.09 | 15.75 |
| v14 | 32.2% | 2571 | +61 | 3.29 | 16.08 |
| v15 | 39.2% | 2624 | +58 | 3.00 | 17.96 |
| v16 | 40.8% | 2635 | +50 | 2.94 | 20.29 |
| v17 | 48.7% | 2691 | +95 | 2.75 | 19.75 |

SF scores use the same 2700 setting. Performance uses 24 searches per version
at 1000 ms each. These Elo estimates describe the test protocol, not tournament
ratings; small gains such as v12 and v13 remain uncertain. The
[full results](results/2026-10-02/README.md) include W/D/L, confidence intervals,
adjusted-SF estimates, median depth, depth/s and the underlying data. The
[benchmark guide](docs/METRICS.md) explains the protocol, and the
[version history](docs/VERSIONS.md) keeps my earlier measurements separately.

### v18 & post-NNUE milestones

Switching to a Bullet-trained NNUE and modernizing the search broke cleanly
through the v17 classical plateau. All v18 matches below were run with
`fastchess` at **5 s + 0.05 s/move** using balanced opening books and reversed
colors:

| Milestone | Evaluation / Changes | Key result (`5+0.05s`) | Estimated CCRL Blitz |
| --- | --- | --- | ---: |
| **v18 (NNUE v1)** | `(768 → 512)×2 → 1` trained on 25M quiet Lichess evals + search upgrades (`improving`, TT eval refinement, pawn corrhist, 1-ply conthist, capture history, node TM) | `26.5%` (`8W / 37D / 55L`) vs Stockfish UCI Elo 3190; `41.0 / 300` in 300-game CCRL gauntlet | ~3210 |
| **v18 (NNUE v2)** | `(768×4hm → 768)×2 → 8` + Finny Tables + AVX2, trained on 40M mixed positions (25M Lichess + 15M ChessBot v18 self-play) | **+65.75 ± 35.11 Elo** vs NNUE v1 in SPRT `[0, 20]` (`113W / 64L / 85D`, `59.35%`, `LOS 99.99%`); calibrated 300-game gauntlet: **`64.5%`** vs Halogen 10 (3194), **`51.0%`** vs Stash 34.0 (3328), **`37.0%`** vs SF-3190 (0 forfeits) | **~3317 ± 46** *(3272–3363)* |

## Credits

I learned from Sebastian Lague's videos and the Chess Programming Wiki. PeSTO
tables are by Ronald Friederich; the piece artwork is by Cburnett; NNUE
training uses [Bullet](https://github.com/jw1912/bullet) by Jamie Whiting.
Sources and third-party notices are in [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md).

[Enzo Vandenbroucke](https://github.com/enzovandenbroucke)
