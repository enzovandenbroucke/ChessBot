# Architecture

I use both a 64-square mailbox and bitboards. The mailbox gives direct access
to a piece on a square; bitboards make attack queries and occupancy operations
cheap. Sliding attacks use magic multiplication and precomputed lookup tables.

## Modules

| Files | Role |
| --- | --- |
| `Types.h` | Position state, search limits and table entries |
| `Piece.h`, `Move.h` | Piece codes and packed move accessors |
| `Position.c/.h` | Initialization, FEN, allocation, repetition history and opening books |
| `Board.c/.h` | Attacks, move generation, move application and reversal |
| `Data.c/.h` | Attack tables, magic numbers, masks and evaluation constants |
| `Zobrist.c/.h`, `PolyglotZobrist.h` | Internal hashes and opening-book keys |
| `Eval.c/.h` | Classical PeSTO evaluation, bare-king mop-up fallback and incremental material/PST updates |
| `NNUE.c/.h` | Dual-format Bullet SCReLU NNUE evaluator (v1 & v2), Finny Tables and AVX2 SIMD kernels |
| `TTable.h` | Transposition-table lookup, replacement and mate-score conversion |
| `Bot.h`, `bots/v*.h` | Shared search helpers and versioned search implementations (current: `bots/v18t.h`) |
| `uci.c` | Native UCI protocol loop, option handling and time management bridge |
| `datagen.c` | Multi-threaded self-play Bullet `.data` dataset generator |
| `nnue/` | Bullet CUDA Rust trainer, dataset mixer/splitter, PyTorch reference and parity validator |
| `web/`, `ui/Game.c/.h` | Browser interface, WebAssembly bridge (v18 HCE) and game state |
| `benchmarks/` | Version adapters, paired matches and measurement summaries |
| `CompareThread.c`, `bots/stockfish.h` | Older native calibration runner |
| `tests/`, `helpers/` | Automated checks and development tools |

Search functions live in versioned headers included by each program. The build
scripts list compilation units explicitly, so historical entry points aren't
compiled accidentally.

## Representation and search

Squares run from a1 = 0 to h8 = 63. White and Black have bitboard indices 0 and 1.
I use accessors for piece and move fields rather than exposing their encoding
throughout the engine.

A full 64-bit move stores its origin, destination, promotion, captured piece,
ordering score and the state needed to undo it. The transposition table uses a
compact move. Move buffers, history and search data use fixed arrays to avoid
repeated allocations during recursion.

v18's entry points are `getBestMoveDynamic18` (time-controlled play, including
WebAssembly) and `searchPosition18` (used by `uci.c` and `datagen.c`, supporting
depth, node, movetime and clock limits). It uses iterative deepening, aspiration
windows, node-based dynamic time management, `improving` static-eval heuristics,
TT-refined static evaluation, pawn correction history (16,384 entries per side),
1-ply continuation history and capture history (`capHist`). The recursive search
makes pseudo-legal moves and checks legality afterward; the interface uses legal
move generation directly.

### Classical and NNUE evaluation

In native builds (`chessbot.exe`, `datagen.exe`), evaluation defaults to the
Bullet-trained **NNUE** in `NNUE.c` whenever a network is loaded, falling back
automatically to classical PeSTO HCE (`evalNew`) when no network is present or
when `UseNNUE` is disabled, and to classical bare-king + mop-up evaluation when
either side has only a king.

`NNUE.c` auto-detects both network formats at load time:

- **NNUE v1**: `(768 → 512)×2 → 1` SCReLU (~790 KB).
- **NNUE v2**: `(768×4hm → 768)×2 → 8` SCReLU (~4.52 MB), with 4 horizontally-mirrored
  king input buckets (with input factoriser `l0f` folded at quantization) and 8
  `MaterialCount<8>` output buckets (with output factoriser `l1s` folded at
  quantization).

Accumulators are updated incrementally on `makeMove` and restored on `unmakeMove`.
For v2 king bucket transitions or horizontal mirror flips, per-thread **Finny
Tables** (`[2][4][2]`, invalidated by a generation counter on network reload)
cache the last board state per perspective/bucket/mirror so refreshes only apply
the diff of changed pieces instead of recomputing all pieces from scratch. When
compiled with `-Native` (AVX2), accumulator updates and SCReLU dot products use
4× unrolled AVX2 SIMD kernels.

`evalNew` blends middlegame and endgame material/PST scores with pawn structure,
bishop pair, rook activity and king safety. Pawn terms have their own hash cache.
The score is relative to the side to move; `evalNewWhite` converts it for display.
I kept mobility and earlier evaluation routines for experiments, but mobility
isn't enabled in the current evaluator.

## Isolation

The browser keeps game state and engine search in separate workers. Search uses
a position snapshot, so it doesn't modify the board being displayed. Cancelling
a search terminates its worker.

Benchmark matches and `fastchess` tournaments run separate engine processes.
`datagen.c` and the older native calibration runner parallelize independent games
across worker threads rather than splitting one search tree. Search histories
(killers, history, continuation history, capture history, pawn correction history),
PV arrays, the pawn cache and NNUE Finny Tables are thread-local, while compiled
attack tables, opening-book data and quantized NNUE weights are shared read-only.
