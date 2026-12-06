#include "../Bot.h"
#include <assert.h>

#ifndef CHESSBOT_SEARCH_SCORE
#define CHESSBOT_SEARCH_SCORE(score) ((void)0)
#endif

#ifndef CHESSBOT_UCI_INFO
#define CHESSBOT_UCI_INFO(pos, depth, score, pv, pvLen) ((void)0)
#endif

#define HISTORY_MAX17 16384
#define ASPIRATION_WINDOW17 50
#define DELTA_PRUNING_MARGIN17 200

/*
 * Packed move-ordering scores in bits 41..62 (22 bits, max 4,194,303):
 *   Good captures / promotions : bit 62 set + exact SEE/MVV-LVA score
 *   Killer 1                   : 80,000
 *   Killer 2                   : 70,000
 *   Countermove                : 60,000
 *   Quiet moves (signed hist)  : 32,768 + history in [-16384, +16384] => [16,384..49,152]
 *   Bad captures (SEE < 0)     : 16,000 + clamp(see, -16000, -1)      => [0..15,999]
 */
#define GOOD_CAPTURE_BIT17  (1ULL << 62)
#define KILLER1_SCORE17     (80000ULL << 41)
#define KILLER2_SCORE17     (70000ULL << 41)
#define COUNTERMOVE_SCORE17 (60000ULL << 41)
#define QUIET_BASE17        32768
#define BAD_CAPTURE_BASE17  16000

__thread int cpt17 = 0;
__thread uint64_t thread_pvTable17[MAX_DEPTH * (MAX_DEPTH + 1)];
__thread int thread_pvLength17[MAX_DEPTH + 1];
__thread uint16_t thread_killers17[MAX_DEPTH * 2];
__thread bool inBook17 = true;
__thread int historyTable17[2][64][64];          // [color][from][to]
__thread uint16_t thread_counterMoves17[2][64][64]; // [color][opponentFrom][opponentTo]
__thread uint8_t thread_ttGen17 = 0;
__thread uint64_t ttSize17 = TT_SIZE_THREADED;
extern __thread TTEntry* tt17;
extern __thread PawnEntry pawnTable[16384];
Bot v17t;

#ifdef CHESSBOT_WEB
/* Optional telemetry; native builds retain the existing search interface. */
__thread int webSearchScore17;
__thread int webSearchDepth17;
__thread uint64_t webSearchPV17[MAX_DEPTH];
__thread int webSearchPVLength17;
#endif

static inline void resetSearchTables17(void) {
    memset(thread_pvTable17, 0, sizeof(thread_pvTable17));
    memset(thread_pvLength17, 0, sizeof(thread_pvLength17));
    memset(thread_killers17, 0, sizeof(thread_killers17));
    memset(historyTable17, 0, sizeof(historyTable17));
    memset(thread_counterMoves17, 0, sizeof(thread_counterMoves17));
    memset(pawnTable, 0, 16384 * sizeof(PawnEntry));
    thread_ttGen17 = 0;
    if (tt17) clearTableSize(tt17, ttSize17);
}

static inline void updateHistoryKillersAndCounter17(Position* pos, uint64_t bestMove,
    int depth, uint64_t* quietsSearched, int numQuiets, uint64_t prevMove) {
    int bonus = depth * depth;
    if (bonus > 400) bonus = 400;

    // Reward the quiet cutoff move.
    int c = pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX;
    int cur = historyTable17[c][prev(bestMove)][next(bestMove)];
    historyTable17[c][prev(bestMove)][next(bestMove)] += bonus - (cur * bonus) / HISTORY_MAX17;

    // Penalize earlier quiet moves that failed to cause a cutoff.
    for (int i = 0; i < numQuiets; i++) {
        uint64_t qm = quietsSearched[i];
        int qcur = historyTable17[c][prev(qm)][next(qm)];
        historyTable17[c][prev(qm)][next(qm)] -= bonus + (qcur * bonus) / HISTORY_MAX17;
    }

    uint16_t mv = toSmallMove(bestMove);
    int ply = pos->currentDepth;
    if (thread_killers17[2 * ply] != mv) {
        thread_killers17[2 * ply + 1] = thread_killers17[2 * ply];
        thread_killers17[2 * ply] = mv;
    }

    // Associate the countermove with the preceding opponent move and current side.
    if (prevMove != 0) {
        thread_counterMoves17[c][prev(prevMove)][next(prevMove)] = mv;
    }
}

static inline int promotePreferredMoves17(Position* pos, int first, int end, uint64_t pvMove, uint16_t ttMove) {
    if (pvMove != 0 && promoteSmallMove(pos, toSmallMove(pvMove), first, end - 1)) {
        first++;
    }
    if (ttMove != 0 && ttMove != toSmallMove(pvMove) && promoteSmallMove(pos, ttMove, first, end - 1)) {
        first++;
    }
    return first;
}

typedef struct {
    uint16_t killer1, killer2, countermove;
    int side;
} QuietOrdering17;

static inline QuietOrdering17 quietOrdering17(Position* pos, uint64_t prevMove) {
    int ply = pos->currentDepth;
    int side = pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX;
    return (QuietOrdering17){
        thread_killers17[2 * ply],
        thread_killers17[2 * ply + 1],
        prevMove ? thread_counterMoves17[side][prev(prevMove)][next(prevMove)] : 0,
        side
    };
}

static inline bool isTacticalMove17(uint64_t m) {
    return !isVacant(captured(m)) || !isVacant(promotion(m));
}

static inline uint64_t scoreGoodCapture17(uint64_t m, int seeScore) {
    int cap = captured(m);
    int prom = promotion(m);
    int tie = (!isVacant(cap) ? uncolor(cap) * 8 : 0) + (!isVacant(prom) ? uncolor(prom) * 8 : 0);
    int s = seeScore < 0 ? 0 : (seeScore > 16000 ? 16000 : seeScore);
    uint64_t packed = (uint64_t)(s * 64 + tie);
    return m | GOOD_CAPTURE_BIT17 | (packed << 41);
}

static inline uint64_t scoreBadCapture17(uint64_t m, int seeScore) {
    int s = BAD_CAPTURE_BASE17 + seeScore;
    if (s < 0) s = 0;
    if (s >= BAD_CAPTURE_BASE17) s = BAD_CAPTURE_BASE17 - 1;
    return m | ((uint64_t)s << 41);
}

static inline uint64_t scoreQuietMove17(uint64_t m, QuietOrdering17 ordering) {
    uint16_t sm = toSmallMove(m);
    if (ordering.killer1 != 0 && sm == ordering.killer1) return m | KILLER1_SCORE17;
    if (ordering.killer2 != 0 && sm == ordering.killer2) return m | KILLER2_SCORE17;
    if (ordering.countermove != 0 && sm == ordering.countermove) return m | COUNTERMOVE_SCORE17;

    int history = historyTable17[ordering.side][prev(m)][next(m)];
    if (history < -HISTORY_MAX17) history = -HISTORY_MAX17;
    if (history > HISTORY_MAX17) history = HISTORY_MAX17;
    return m | ((uint64_t)(QUIET_BASE17 + history) << 41);
}

typedef struct {
    Position* pos;
    int next, end;
    enum { PICK_PREFERRED17, PICK_GOOD17, PICK_QUIET17, PICK_BAD17 } stage;
    int stageEnd, quietEnd;
    QuietOrdering17 quietOrdering;
} MovePicker17;

static inline MovePicker17 startMovePicker17(Position* pos, int startIndex, int moveCount,
                                             uint64_t pvMove, uint16_t ttMove, uint64_t prevMove) {
    MovePicker17 picker = {
        .pos = pos,
        .next = startIndex + 1,
        .end = startIndex + 1 + moveCount,
        .stage = PICK_PREFERRED17,
        .stageEnd = 0,
        .quietEnd = startIndex + 1 + moveCount,
        .quietOrdering = quietOrdering17(pos, prevMove)
    };
    picker.stageEnd = promotePreferredMoves17(pos, picker.next, picker.end, pvMove, ttMove);
    return picker;
}

static inline void prepareTacticalMoves17(MovePicker17* picker) {
    Position* pos = picker->pos;
    int goodEnd = picker->next;
    int quietEnd = picker->end;

    // Partition the remaining moves into good tactical moves, quiets, and losing tactical moves.
    int i = goodEnd;
    while (i < quietEnd) {
        uint64_t m = pos->moves[i] & WITHOUT_MVSCORE_CACHE;
        if (!isTacticalMove17(m)) {
            i++;
            continue;
        }

        int score = see(pos, m);
        if (score >= 0) {
            pos->moves[i] = pos->moves[goodEnd];
            pos->moves[goodEnd] = scoreGoodCapture17(m, score);
            i++;
            goodEnd++;
        } else {
            quietEnd--;
            pos->moves[i] = pos->moves[quietEnd];
            pos->moves[quietEnd] = scoreBadCapture17(m, score);
        }
    }

    picker->stageEnd = goodEnd;
    picker->quietEnd = quietEnd;
}

static inline uint64_t pickBestFromRange17(Position* pos, int next, int end) {
    int bestIdx = next;
    uint64_t bestVal = pos->moves[next];
    for (int i = next + 1; i < end; i++) {
        if (pos->moves[i] > bestVal) {
            bestVal = pos->moves[i];
            bestIdx = i;
        }
    }
    if (bestIdx != next) {
        pos->moves[bestIdx] = pos->moves[next];
        pos->moves[next] = bestVal;
    }
    return bestVal;
}

static inline uint64_t nextMove17(MovePicker17* picker) {
    while (picker->next == picker->stageEnd && picker->next < picker->end) {
        switch (picker->stage) {
        case PICK_PREFERRED17:
            prepareTacticalMoves17(picker);
            picker->stage = PICK_GOOD17;
            break;
        case PICK_GOOD17:
            for (int i = picker->next; i < picker->quietEnd; i++) {
                uint64_t m = picker->pos->moves[i] & WITHOUT_MVSCORE_CACHE;
                picker->pos->moves[i] = scoreQuietMove17(m, picker->quietOrdering);
            }
            picker->stageEnd = picker->quietEnd;
            picker->stage = PICK_QUIET17;
            break;
        case PICK_QUIET17:
            picker->stageEnd = picker->end;
            picker->stage = PICK_BAD17;
            break;
        case PICK_BAD17:
            return 0;
        }
    }
    if (picker->next >= picker->end) return 0;
    if (picker->stage == PICK_PREFERRED17) {
        return picker->pos->moves[picker->next++];
    }
    uint64_t best = pickBestFromRange17(picker->pos, picker->next, picker->stageEnd);
    picker->next++;
    return best;
}

static inline bool ttCuts17(TTEntry entry, int score, int alpha, int beta) {
    uint8_t flag = ttFlag(entry);
    return flag == FLAG_EXACT ||
           (flag == FLAG_BETA && score >= beta) ||
           (flag == FLAG_ALPHA && score <= alpha);
}

int quiescenceSearch17(Position* pos, int alpha, int beta) {
    int ply = pos->currentDepth;
    int startIndex = 256 * ply;
    thread_pvLength17[ply] = 0;

    if (checkTimeOnly(pos)) return 0;
    if (pos->historyPly > 0 && pos->halfMove >= 4) {
        if (pos->halfMove >= 100) {
            if (isInCheck(pos) && !hasLegalMove(pos)) return -INF + ply;
            return 0;
        }
        if (isRepetition(pos)) return 0;
    }
    if (ply >= MAX_DEPTH - 1) return evalNew(pos);

    bool isPV = (beta - alpha > 1);
    uint64_t key = pos->currentHash;
    TTEntry entry = getEntry(tt17, ttSize17, key);
    if (!isPV && entry.key == key) {
        int score = scoreFromTT(entry.eval, ply);
        if (ttCuts17(entry, score, alpha, beta)) return score;
    }

    int originalAlpha = alpha;
    int res = -INF;
    int standPat = -INF;
    bool inCheck = isInCheck(pos);
    if (inCheck) {
        generatePLMoves(pos);
    } else {
        standPat = evalNew(pos);
        if (standPat >= beta) {
            addEntryGen(tt17, ttSize17, key, scoreToTT(standPat, ply), 0, 0, FLAG_BETA, thread_ttGen17);
            return standPat;
        }
        if (alpha < standPat) alpha = standPat;
        res = standPat;
        generatePLCaptures(pos);
        int state = gameState(pos);
        if (pos->whiteToMove) genQuietQueenPromotionsWhite(pos, state);
        else genQuietQueenPromotionsBlack(pos, state);
    }

    int moveCount = (int)pos->moves[startIndex];
    bool anyLegal = false;
    uint64_t bestMove = 0;

    uint16_t ttMove = (entry.key == key) ? entry.bestResponse : 0;
    int first = startIndex + 1;
    int end = startIndex + 1 + moveCount;
    if (ttMove != 0 && promoteSmallMove(pos, ttMove, first, end - 1)) {
        first++;
    }

    for (int i = startIndex + 1; i < end; i++) {
        uint64_t m = (i < first) ? pos->moves[i] : pickBestFromRange17(pos, i, end);

        if (!inCheck) {
            if (isVacant(promotion(m)) && pos->phase > 2 &&
                standPat + pieceValue(captured(m)) + DELTA_PRUNING_MARGIN17 < alpha) {
                continue;
            }
            if (see(pos, m) < 0) continue;
        }

        move(pos, m);
        pos->currentDepth++;

        if (canCaptureKing(pos)) {
            unmove(pos, m);
            pos->currentDepth--;
            continue;
        }

        anyLegal = true;

        int score = -quiescenceSearch17(pos, -beta, -alpha);

        unmove(pos, m);
        pos->currentDepth--;
        if (pos->stopSearch) return 0;

        if (score > res) {
            res = score;
            bestMove = m;
            if (score > alpha) {
                alpha = score;
                updatePV(thread_pvTable17, thread_pvLength17, ply, m);
            }
        }
        if (score >= beta) {
            addEntryGen(tt17, ttSize17, key, scoreToTT(score, ply),
                        toSmallMove(m), 0, FLAG_BETA, thread_ttGen17);
            return res;
        }
    }

    if (!anyLegal && inCheck) {
        return -INF + ply;
    }

    uint8_t flag = (res <= originalAlpha) ? FLAG_ALPHA : FLAG_EXACT;
    uint16_t storedMove = (flag == FLAG_EXACT && bestMove) ? toSmallMove(bestMove) : 0;
    addEntryGen(tt17, ttSize17, key, scoreToTT(res, ply), storedMove, 0, flag, thread_ttGen17);
    return res;
}

int search17(Position* pos, int depth, int alpha, int beta, bool allowNull, uint64_t prevMove, uint16_t excludedMove) {
    if (depth <= 0 && excludedMove == 0) return quiescenceSearch17(pos, alpha, beta);

    int ply = pos->currentDepth;
    int startIndex = 256 * ply;
    thread_pvLength17[ply] = 0;

    if (checkTimeOnly(pos)) return 0;
    if (pos->historyPly > 0) {
        if (pos->halfMove >= 100) {
            if (isInCheck(pos) && !hasLegalMove(pos)) return -INF + ply;
            return 0;
        }
        if (pos->halfMove >= 4 && isRepetition(pos)) return 0;
        if (pos->phase <= 2 && hasInsufficientMaterial(pos)) return 0;
    }
    if (ply >= MAX_DEPTH - 1) return evalNew(pos);

    bool isPV = (beta - alpha > 1);
    uint64_t key = pos->currentHash;
    TTEntry e = getEntry(tt17, ttSize17, key);
    int originalAlpha = alpha;
    if (!isPV && excludedMove == 0 && e.key == key && e.depth >= depth) {
        int score = scoreFromTT(e.eval, ply);
        if (ttCuts17(e, score, alpha, beta)) {
            cpt17++;
            return score;
        }
    }

    bool inCheck = isInCheck(pos);

    // Internal iterative reduction when no TT move is available.
    if (depth >= 4 && !inCheck && excludedMove == 0 && (e.key != key || e.bestResponse == 0)) {
        depth--;
    }

    int extension = inCheck ? 1 : 0;

    // Lazy static evaluation: only compute on non-PV nodes where pruning can use it.
    bool futilityPrune = false;
    bool canPrune = !isPV && !inCheck && excludedMove == 0 && abs(beta) < MATE_THRESHOLD;
    if (canPrune) {
        bool needEval = (depth <= 3) || (allowNull && hasNonPawnMaterial(pos));
        int staticEval = needEval ? evalNew(pos) : -INF;

        // Razoring at depth 1.
        if (depth == 1 && staticEval + 300 <= alpha) {
            int score = quiescenceSearch17(pos, alpha, beta);
            if (pos->stopSearch || score <= alpha) return score;
            thread_pvLength17[ply] = 0;
        }

        // Reverse futility pruning and futility pruning flag.
        if (depth <= 3 && hasNonPawnMaterial(pos)) {
            int rfpMargin = 120 * depth;
            if (staticEval - rfpMargin >= beta) {
                return staticEval - rfpMargin;
            }
            int futilityMargin = 100 * depth;
            if (staticEval + futilityMargin <= alpha) {
                futilityPrune = true;
            }
        }

        // Adaptive null-move pruning when static eval already beats beta.
        if (allowNull && depth >= 3 && staticEval >= beta && hasNonPawnMaterial(pos)) {
            int R = 3 + depth / 6;
            int nmDepth = depth - 1 - R;
            if (nmDepth < 0) nmDepth = 0;
            NullMoveState nms;
            makeNullMove(pos, &nms);
            int nmScore = -search17(pos, nmDepth, -beta, -beta + 1, false, 0, 0);
            unmakeNullMove(pos, &nms);
            if (pos->stopSearch) return 0;
            if (nmScore >= beta) {
                return nmScore >= MATE_THRESHOLD ? beta : nmScore;
            }
        }
    }

    uint16_t ttMove = (e.key == key) ? e.bestResponse : 0;
    int singularExtension = 0;
    if (depth >= 7 && !inCheck && excludedMove == 0 && ttMove != 0 &&
        e.depth >= depth - 3 && ttFlag(e) != FLAG_ALPHA && abs(e.eval) < MATE_THRESHOLD) {
        int ttScore = scoreFromTT(e.eval, ply);
        int singularBeta = ttScore - 2 * depth;
        int singularDepth = (depth - 1) / 2;

        int sScore = search17(pos, singularDepth, singularBeta - 1, singularBeta, false, prevMove, ttMove);
        if (pos->stopSearch) return 0;
        thread_pvLength17[ply] = 0;

        if (sScore < singularBeta) {
            singularExtension = 1;
        }
    }

    int res = -INF;
    generatePLMoves(pos);
    int moveCount = (int)pos->moves[startIndex];
    if (moveCount == 0) {
        return inCheck ? -INF + ply : 0;
    }

    MovePicker17 picker = startMovePicker17(pos, startIndex, moveCount, 0, ttMove, prevMove);
    int side = pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX;

    uint64_t bestResponse = 0;
    int legalMoves = 0;

    int d = (depth > 64) ? 64 : depth;
    const int* lmrDepth = &lmrTable[d * 256];
    int lateMovesCap = 3 + 3 * depth * depth;
    int quietMovesCount = 0;

    uint64_t quietsSearched[MAX_MOVES];
    int numQuiets = 0;

    uint64_t m;
    while ((m = nextMove17(&picker)) != 0) {
        uint16_t sm = toSmallMove(m);
        if (excludedMove != 0 && sm == excludedMove) {
            continue;
        }

        bool isQuiet = isVacant(captured(m)) && isVacant(promotion(m));
        bool isKiller = (sm == thread_killers17[2 * ply]) || (sm == thread_killers17[2 * ply + 1]);

        move(pos, m);
        pos->currentDepth++;

        if (canCaptureKing(pos)) {
            unmove(pos, m);
            pos->currentDepth--;
            continue;
        }

        legalMoves++;
        int givesCheck = -1;

        if (isQuiet) {
            quietMovesCount++;
            if (!isPV && !inCheck && depth <= 4 && quietMovesCount > lateMovesCap && !isKiller) {
                givesCheck = isInCheck(pos) ? 1 : 0;
                if (!givesCheck) {
                    unmove(pos, m);
                    pos->currentDepth--;
                    continue;
                }
            }
        }

        if (futilityPrune && isQuiet && !isKiller && legalMoves > 1) {
            if (givesCheck < 0) givesCheck = isInCheck(pos) ? 1 : 0;
            if (!givesCheck) {
                unmove(pos, m);
                pos->currentDepth--;
                continue;
            }
        }

        int score;
        if (legalMoves == 1) {
            int ext = extension;
            if (sm == ttMove) ext += singularExtension;
            score = -search17(pos, depth - 1 + ext, -beta, -alpha, true, m, 0);
        } else {
            int reduction = 0;
            bool isBadCapture = !isVacant(captured(m)) && !(m & GOOD_CAPTURE_BIT17);

            if (!inCheck && depth >= 3 && legalMoves >= 3 &&
                (isQuiet || isBadCapture) && !isKiller) {
                if (givesCheck < 0) givesCheck = isInCheck(pos) ? 1 : 0;
                if (!givesCheck) {
                    int k = (legalMoves > 255) ? 255 : legalMoves;
                    reduction = lmrDepth[k];
                    if (isPV) reduction--;

                    if (isQuiet) {
                        int hist = historyTable17[side][prev(m)][next(m)];
                        reduction -= hist / 4096;
                    } else if (reduction > 2) {
                        reduction = 2;
                    }

                    if (reduction < 0) reduction = 0;
                    if (reduction > depth - 2) reduction = depth - 2;
                }
            }

            // 1. Reduced-depth null-window search
            score = -search17(pos, depth - 1 - reduction + extension, -alpha - 1, -alpha, true, m, 0);

            // 2. Full-depth null-window re-search if reduced search beat alpha
            if (score > alpha && reduction > 0) {
                score = -search17(pos, depth - 1 + extension, -alpha - 1, -alpha, true, m, 0);
            }

            // 3. Full-window PVS re-search if move improved alpha inside (alpha, beta)
            if (score > alpha && score < beta) {
                score = -search17(pos, depth - 1 + extension, -beta, -alpha, true, m, 0);
            }
        }

        unmove(pos, m);
        pos->currentDepth--;
        if (pos->stopSearch) return 0;

        if (score > res) {
            res = score;
            bestResponse = m;
            if (score > alpha) {
                alpha = score;
                if (excludedMove == 0) updatePV(thread_pvTable17, thread_pvLength17, ply, m);
            }
        }
        if (score >= beta) {
            if (isQuiet) {
                updateHistoryKillersAndCounter17(pos, m, depth, quietsSearched, numQuiets, prevMove);
            }
            if (excludedMove == 0) {
                addEntryGen(tt17, ttSize17, key, scoreToTT(score, ply),
                            sm, (uint8_t)depth, FLAG_BETA, thread_ttGen17);
            }
            return res;
        }
        if (isQuiet && numQuiets < MAX_MOVES) {
            quietsSearched[numQuiets++] = m;
        }
    }

    if (legalMoves == 0) {
        if (excludedMove) return -INF + ply;
        return inCheck ? -INF + ply : 0;
    }

    if (excludedMove == 0) {
        if (res <= originalAlpha) {
            uint16_t moveOrKeep = (e.key == key) ? e.bestResponse : 0;
            addEntryGen(tt17, ttSize17, key, scoreToTT(res, ply),
                        moveOrKeep, (uint8_t)depth, FLAG_ALPHA, thread_ttGen17);
        } else {
            addEntryGen(tt17, ttSize17, key, scoreToTT(res, ply),
                        toSmallMove(bestResponse), (uint8_t)depth, FLAG_EXACT, thread_ttGen17);
        }
    }
    return res;
}

uint64_t getBestMoveDynamic17(Position* pos, uint64_t timeLeft, uint64_t increment) {
#ifdef CHESSBOT_WEB
    webSearchScore17 = 0;
    webSearchDepth17 = 0;
    webSearchPVLength17 = 0;
#endif

    if (inBook17) {
        uint64_t bookMove = makeFromOpeningMove(pos);
        if (bookMove == 0) {
            inBook17 = false;
        } else {
            return bookMove;
        }
    }

    pos->currentDepth = 0;
    generateMoves(pos);
    int moveCount = (int)pos->moves[0];
    if (moveCount == 0) return 0;

    bool fixedBudget = pos->fixedTime;
#ifdef CHESSBOT_BENCHMARK
    if (benchmarkFixedMs) fixedBudget = true;
#endif
    bool managedClock = !fixedBudget && !pos->infiniteSearch && pos->nodeLimit == 0 && pos->maxSearchDepth == 0;

    if (moveCount == 1 && managedClock) {
        return pos->moves[1];
    }

    uint64_t targetTime = timeLeft;
    uint64_t maxTime = timeLeft;
    if (managedClock) {
        uint64_t overhead = pos->moveOverhead ? pos->moveOverhead : 20;
        uint64_t safeTime = (timeLeft > overhead + 5) ? (timeLeft - overhead)
                                                      : (timeLeft > 2 ? timeLeft / 2 : 1);
        uint64_t divisor = (pos->movesToGo > 0) ? (uint64_t)(pos->movesToGo + 2) : 25ULL;
        targetTime = safeTime / divisor + increment / 2;
        if (targetTime < 1) targetTime = 1;
        maxTime = targetTime * 3;
        uint64_t hardCap = (safeTime * 3) / 4;
        if (hardCap < 1) hardCap = 1;
        if (maxTime > hardCap) maxTime = hardCap;
        if (targetTime > maxTime) targetTime = maxTime;
    }
#ifdef CHESSBOT_BENCHMARK
    if (benchmarkFixedMs) targetTime = maxTime = benchmarkFixedMs;
#endif

    pos->timeLimit = maxTime;
    pos->startTime = get_real_time_ms();
    pos->stopSearch = false;
    pos->nodeCount = 0;
    pos->currentDepth = 0;
    thread_pvLength17[0] = 0;
    thread_ttGen17 = (uint8_t)((thread_ttGen17 + 1) & TT_GEN_MASK);
    if (g_nnueActive) {
        nnueRefresh(pos);
    }

    // Decay history across moves rather than wiping it; clear ply-indexed killers.
    for (int c = 0; c < 2; c++) {
        for (int from = 0; from < 64; from++) {
            for (int to = 0; to < 64; to++) {
                historyTable17[c][from][to] /= 4;
            }
        }
    }
    memset(thread_killers17, 0, sizeof(thread_killers17));

    int score = evalNew(pos);
    int prevScore = score;
    uint64_t bestMove = pos->moves[1];
    uint64_t prevBestMove = bestMove;

    int maxDepth = (pos->maxSearchDepth > 0 && pos->maxSearchDepth <= MAX_DEPTH)
                       ? pos->maxSearchDepth
                       : MAX_DEPTH;

    for (int depth = 1; depth <= maxDepth; depth++) {
        int delta = ASPIRATION_WINDOW17;
        int alpha = -INF;
        int beta = INF;

        if (depth >= 5 && abs(score) < MATE_THRESHOLD) {
            alpha = score - delta;
            beta = score + delta;
        }

        uint64_t candidate = 0;

        while (true) {
            int origAlpha = alpha;
            int origBeta = beta;

            uint64_t h0 = pos->currentHash;
            TTEntry e0 = getEntry(tt17, ttSize17, h0);
            uint64_t pvMove = (thread_pvLength17[0] > 0) ? thread_pvTable17[0] : 0;
            uint16_t ttMove = (e0.key == h0) ? e0.bestResponse : 0;
            MovePicker17 picker = startMovePicker17(pos, 0, moveCount, pvMove, ttMove, 0);

            int currentScore = -INF;
            bool isFirstMove = true;

            uint64_t m;
            while ((m = nextMove17(&picker)) != 0) {
                move(pos, m);
                pos->currentDepth++;

                int s;
                if (isFirstMove) {
                    s = -search17(pos, depth - 1, -beta, -alpha, true, m, 0);
                    isFirstMove = false;
                } else {
                    s = -search17(pos, depth - 1, -alpha - 1, -alpha, true, m, 0);
                    if (s > alpha && s < beta) {
                        s = -search17(pos, depth - 1, -beta, -alpha, true, m, 0);
                    }
                }

                unmove(pos, m);
                pos->currentDepth--;

                if (pos->stopSearch) break;

                if (s > currentScore) currentScore = s;

                if (s > alpha) {
                    alpha = s;
                    candidate = m;
                    updatePV(thread_pvTable17, thread_pvLength17, 0, m);
                }
                if (alpha >= beta) break;
            }

            if (pos->stopSearch) break;

            if (origAlpha <= -INF && origBeta >= INF) {
                score = currentScore;
                break;
            }
            if (currentScore <= origAlpha) {
                beta = (origAlpha + origBeta) / 2;
                delta *= 2;
                alpha = (delta > 1000) ? -INF : (origAlpha - delta);
                if (alpha < -INF) alpha = -INF;
            } else if (currentScore >= origBeta) {
                delta *= 2;
                beta = (delta > 1000) ? INF : (origBeta + delta);
                if (beta > INF) beta = INF;
            } else {
                score = currentScore;
                break;
            }
        }
        if (pos->stopSearch) break;
        if (candidate != 0) bestMove = candidate;

        addEntryGen(tt17, ttSize17, pos->currentHash, scoreToTT(score, 0),
                    toSmallMove(bestMove), (uint8_t)depth, FLAG_EXACT, thread_ttGen17);

        CHESSBOT_SEARCH_ITERATION(depth);
        CHESSBOT_SEARCH_SCORE(score);
        CHESSBOT_UCI_INFO(pos, depth, score, thread_pvTable17, thread_pvLength17[0]);

#ifdef CHESSBOT_WEB
        webSearchScore17 = score;
        webSearchDepth17 = depth;
        webSearchPVLength17 = thread_pvLength17[0];
        memcpy(webSearchPV17, thread_pvTable17, webSearchPVLength17 * sizeof(uint64_t));
#endif

        if (managedClock) {
            // Adjust the time budget for root instability and score drops.
            double timeMultiplier = 1.0;
            if (depth >= 5 && toSmallMove(bestMove) != toSmallMove(prevBestMove)) {
                timeMultiplier *= 1.5;
            }
            if (depth >= 5 && score < prevScore - 40) {
                timeMultiplier *= 1.6;
            }

            prevBestMove = bestMove;
            prevScore = score;

            uint64_t dynamicTarget = (uint64_t)(targetTime * timeMultiplier);
            if (dynamicTarget > maxTime) dynamicTarget = maxTime;

            uint64_t elapsed = get_real_time_ms() - pos->startTime;
            if (elapsed >= (dynamicTarget * 55) / 100) {
                break;
            }
        }
    }

    return bestMove;
}
