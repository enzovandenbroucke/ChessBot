# Version history

I kept earlier search implementations to compare each change with the previous
version. This repository includes v10–v18; the earlier versions are documented
below. The current engine is **v18**, with a Bullet-trained **NNUE v2**
evaluator (and classical PeSTO HCE fallback for WebAssembly and `UseNNUE=false`).

## Development

| Version | Change | Purpose |
| --- | --- | --- |
| v0 | Negamax, alpha-beta, iterative deepening | Search progressively deeper within a time budget |
| v1 | Quiescence search | Extend evaluation through tactical exchanges |
| v2 | Capture ordering, incremental static evaluation | Improve move ordering and reduce repeated evaluation work |
| v3 | Zobrist hashing and transposition table | Reuse previously searched positions |
| v4 | Null-move pruning | Reduce search in positions with a strong static advantage |
| v5 | PeSTO piece-square tables and piece values | Introduce positional, phase-dependent evaluation |
| v6 | Polyglot opening book, originally Komodo | Use book moves and diversify openings |
| v7 | Principal-variation ordering, depth-preferred TT replacement | Reuse promising lines and deeper entries |
| v8 | Late legality checks | Integrate legality checking with search |
| v9 | Killer moves | Prioritize quiet moves that previously caused cutoffs |
| v10 | Bitboard migration | Accelerate board operations and sliding attacks |
| v11 | History, aspiration windows, check extensions, reverse futility and delta pruning | Improve ordering and selective search |
| v12 | Static Exchange Evaluation (SEE) | Estimate capture sequences for search decisions |
| v13 | Dynamic late-move reduction formula | Adjust reductions with depth and move order |
| v14 | Futility pruning, razoring, bishop-pair bonus | Further selective search and evaluation terms |
| v15 | Fixes, pawn structure and mobility experiments | Improve the classical evaluator |
| v16 | Late-move pruning, countermoves, internal iterative reduction, singular extensions | Further search selectivity |
| v17 | King safety, rook activity and dynamic time management | Improve evaluation and allocation of thinking time |
| v18 | Native UCI, modern search (`improving`, TT eval refinement, pawn corrhist, 1-ply conthist, `capHist`, node TM), NNUE v1 → **NNUE v2** (`(768×4hm → 768)×2 → 8` + Finny Tables + AVX2) and self-play `datagen.c` | Break past the classical HCE plateau into the ~3300+ CCRL Blitz tier |

## v18 & NNUE results (December 2026)

All v18 matches below were played with `fastchess` at **5 s + 0.05 s/move**,
64 MiB hash, single-threaded, reversed colors from `test_pos_dataset_opening.txt`
(`-draw movenumber=40 movecount=8 score=10 -resign movecount=3 score=600`).

### NNUE v2 vs NNUE v1 (SPRT)

Moving from **NNUE v1** `(768 → 512)×2 → 1` (trained on 25M quiet Lichess
Stockfish-scored positions) to **NNUE v2** `(768×4hm → 768)×2 → 8` with Finny
Tables, 4× unrolled AVX2 kernels, output factoriser `l1s`, and a 40M mixed
dataset (25M Lichess + 15M ChessBot v18 self-play positions) passed SPRT
`[0.00, 20.00]` (`alpha=0.05, beta=0.05`) in 262 games:

- **Score**: `113W / 85D / 64L` = `155.5 / 262` (**59.35%**)
- **Elo gain**: **+65.75 ± 35.11 Elo** (`nElo +80.98`, `LOS 99.99%`, `LLR +2.96`)

### Calibrated 300-game CCRL Blitz gauntlet (v18 + NNUE v2)

To anchor v18 + NNUE v2 with tight confidence intervals (avoiding extreme
one-sided scores against 3600–3750 engines), I ran a 300-game `5+0.05s`
gauntlet against two CCRL Blitz reference engines bracketing ChessBot plus
Stockfish 18 (`UCI_Elo=3190`). **0 forfeits and 0 crashes** across all 300 games:

| Opponent | Reference rating | W / D / L | Score | ΔElo (95% CI) | Implied Elo (95% CI) |
| --- | :---: | :---: | ---: | ---: | ---: |
| **Halogen 10** | 3194 CCRL Blitz | 58 / 13 / 29 | **64.5%** | +104 (+40 to +175) | **3298** (3234–3369) |
| **Stash 34.0** | 3328 CCRL Blitz | 41 / 20 / 39 | **51.0%** | +7 (−55 to +69) | **3335** (3273–3397) |
| **Stockfish 18 (`UCI_Elo=3190`)** | 3190 UCI\_Elo *(FIDE/Lichess scale)* | 24 / 26 / 50 | **37.0%** | −93 (−156 to −34) | — |

- **Pooled CCRL Blitz MLE (Halogen 10 + Stash 34.0, 200 games)**:
  **3317 ± 46 Elo** (95% CI: **3272–3363**).
- Note on `SF-3190`: Stockfish's `UCI_Elo` is calibrated to a FIDE/Lichess scale
  that plays noticeably stronger than nominal CCRL Blitz; across consecutive
  100-game runs vs `SF-3190`, v18 progressed from **26.5%** (NNUE v1) to
  **38.0%** and **37.0%** (NNUE v2), confirming ~+85–90 Elo vs Stockfish as well.

## Classical HCE comparisons (October 2026)

My [October 2026 results](../results/2026-10-02/README.md) compare all eight
included versions under one protocol: 3 seconds + 50 ms per move, no opening
book, paired colors, and Stockfish 18 at a fixed 2700 Elo or an adjusted setting.
The same run measures nodes/s and completed depth with 1000 ms search budgets.

v17 scored 48.7% against fixed SF, an estimated **2691 Elo** (95% interval:
2668–2715). Against v16 it scored 63.3%, or **+95 Elo** (68–122). The small
positive differences for v12 and v13 have intervals spanning zero, so this
sample does not establish an improvement for those transitions.

The [full tables and data](../results/2026-10-02/README.md) contain every version's
results. [METRICS.md](METRICS.md) describes the measurement and uncertainty
calculations. These comparisons use the shared board and evaluation modules,
not a reconstruction of every original release.

## Earlier measurements

I ran my historical tests against Stockfish 18 on an AMD Ryzen 7 3750H.
I didn't keep a full configuration and raw-game record for every run. The
figures below are my earlier estimates, with the original uncertainty values.

| Version | Estimate or comparison |
| --- | --- |
| v4 | +131 Elo vs v3 |
| v5 | +178 Elo vs v4 |
| v6 | +25 Elo vs v5 |
| v7 | +84 Elo vs v6 |
| v8 | 2507 ± 14 against SF; +79 Elo vs v7 |
| v9 | 2508 ± 15 against SF |
| v10 | 2545 ± 20 against SF; approximately 2× faster after the bitboard migration |
| v11 | 2642 ± 19 against SF; +117 Elo vs v10 |
| v12 | 2708 ± 18 against SF; +65 Elo vs v11 |
| v13 | No measurement recorded |
| v14 | 2720 ± 19 against SF |
| v15 | 2718 ± 17 against SF; +56 Elo vs v14 |
| v16 | 2714 ± 19 against SF |
| v17 | 2787 ± 16 at 3 s/game + 50 ms/move against SF; 2786 under the previous scenario |

I changed the timing protocol during development, so these figures aren't one
controlled comparison. They are estimates against limited-strength Stockfish,
not tournament ratings. The current sources also don't reproduce the original
board and evaluator for every historical version.

For the historical v17 result I used `CompareThread`, SF at 2770, four workers
and `test_pos_dataset_normal.txt`. The October 2026 benchmark uses different
starting positions, Stockfish setup and draw arbitration. Its estimates should
not be read as a direct gain or loss against the historical 2787 figure.
