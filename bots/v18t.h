#include "../Bot.h"
#include <assert.h>

#ifndef CHESSBOT_SEARCH_SCORE
#define CHESSBOT_SEARCH_SCORE(score) ((void)0)
#endif

#ifndef CHESSBOT_UCI_INFO
#define CHESSBOT_UCI_INFO(pos, depth, score, pv, pvLen) ((void)0)
#endif

#define HISTORY_MAX18 16384
#define ASPIRATION_WINDOW18 50
#define DELTA_PRUNING_MARGIN18 200
#define CORR_HIST_SIZE18  16384
#define CORR_HIST_GRAIN18 256
#define CORR_HIST_MAX18   (64 * CORR_HIST_GRAIN18)

/*
 * Packed move-ordering scores in bits 41..62 (22 bits, max 4,194,303):
 *   Good captures / promotions : bit 62 set + SEE/MVV-LVA/CapHist score
 *   Killer 1                   : 100,000
 *   Killer 2                   : 90,000
 *   Countermove                : 80,000
 *   Quiet moves (main + 1-ply) : 49,152 + hist in [-32768, +32768] => [16,384..81,920]
 *   Bad captures (SEE < 0)     : 16,000 + clamp(see + capHist, -16000, -1) => [0..15,999]
 */
#define GOOD_CAPTURE_BIT18  (1ULL << 62)
#define KILLER1_SCORE18     (100000ULL << 41)
#define KILLER2_SCORE18     (90000ULL << 41)
#define COUNTERMOVE_SCORE18 (80000ULL << 41)
#define QUIET_BASE18        49152
#define BAD_CAPTURE_BASE18  16000

__thread int cpt18 = 0;
__thread uint64_t thread_pvTable18[MAX_DEPTH * (MAX_DEPTH + 1)];
__thread int thread_pvLength18[MAX_DEPTH + 1];
__thread uint16_t thread_killers18[MAX_DEPTH * 2];
__thread int thread_evalStack18[MAX_DEPTH + 2];
__thread int thread_movePiece18[MAX_DEPTH + 2]; /* 0 = none, 1..6 = pieceType (Pawn..King) */
__thread int thread_moveTo18[MAX_DEPTH + 2];
__thread bool inBook18 = true;
__thread int historyTable18[2][64][64];                     // [color][from][to]
__thread uint16_t thread_counterMoves18[2][64][64];         // [color][oppFrom][oppTo]
__thread int16_t thread_contHist18[2][6][64][6][64];        // [side][oppPieceType][oppTo][pieceType][to] (~589 KB)
__thread int16_t thread_capHist18[12][64][6];               // [movedPiece][to][capturedType]
__thread int16_t thread_pawnCorrHist18[2][CORR_HIST_SIZE18]; // [color][pawnKey]
__thread uint8_t thread_ttGen18 = 0;
__thread uint64_t ttSize18 = TT_SIZE_THREADED;
extern __thread TTEntry* tt18;
extern __thread PawnEntry pawnTable[16384];
Bot v18t;

#ifdef CHESSBOT_WEB
/* Optional telemetry; native builds retain the existing search interface. */
__thread int webSearchScore18;
__thread int webSearchDepth18;
__thread uint64_t webSearchPV18[MAX_DEPTH];
__thread int webSearchPVLength18;
#endif

static inline void resetSearchTables18(void) {
    memset(thread_pvTable18, 0, sizeof(thread_pvTable18));
    memset(thread_pvLength18, 0, sizeof(thread_pvLength18));
    memset(thread_killers18, 0, sizeof(thread_killers18));
    memset(thread_movePiece18, 0, sizeof(thread_movePiece18));
    memset(thread_moveTo18, 0, sizeof(thread_moveTo18));
    memset(historyTable18, 0, sizeof(historyTable18));
    memset(thread_counterMoves18, 0, sizeof(thread_counterMoves18));
    memset(thread_contHist18, 0, sizeof(thread_contHist18));
    memset(thread_capHist18, 0, sizeof(thread_capHist18));
    memset(thread_pawnCorrHist18, 0, sizeof(thread_pawnCorrHist18));
    memset(pawnTable, 0, 16384 * sizeof(PawnEntry));
    thread_ttGen18 = 0;
    if (tt18) clearTableSize(tt18, ttSize18);
}

static inline int pieceIdx18(int p) {
    return colorIndex(p) * 6 + (uncolor(p) - 1);
}

static inline void updateGravity16(int16_t* entry, int bonus, int maxVal) {
    int cur = *entry;
    int absB = bonus < 0 ? -bonus : bonus;
    int next = cur + bonus - (cur * absB) / maxVal;
    if (next > maxVal) next = maxVal;
    if (next < -maxVal) next = -maxVal;
    *entry = (int16_t)next;
}

static inline int16_t* capHistSlot18(const Position* pos, uint64_t m) {
    int pIdx = pieceIdx18(pos->board[prev(m)]);
    int cap = captured(m);
    int capType = isVacant(cap) ? 0 : (uncolor(cap) - 1);
    return &thread_capHist18[pIdx][next(m)][capType];
}

static inline int contHistScore18(int side, int ply, int pieceType, int to) {
    if (ply >= 1 && thread_movePiece18[ply - 1] > 0) {
        return thread_contHist18[side][thread_movePiece18[ply - 1] - 1][thread_moveTo18[ply - 1]][pieceType][to];
    }
    return 0;
}

static inline void updateContHist18(int side, int ply, int pieceType, int to, int bonus) {
    if (ply >= 1 && thread_movePiece18[ply - 1] > 0) {
        updateGravity16(
            &thread_contHist18[side][thread_movePiece18[ply - 1] - 1][thread_moveTo18[ply - 1]][pieceType][to],
            bonus, HISTORY_MAX18);
    }
}

static inline void updateCapHistory18(const Position* pos, uint64_t bestCapture, int depth,
                                      const uint64_t* capturesSearched, int numCaptures) {
    int bonus = depth * depth;
    if (bonus > 400) bonus = 400;
    if (bestCapture != 0) {
        updateGravity16(capHistSlot18(pos, bestCapture), bonus, HISTORY_MAX18);
    }
    for (int i = 0; i < numCaptures; i++) {
        updateGravity16(capHistSlot18(pos, capturesSearched[i]), -bonus, HISTORY_MAX18);
    }
}

static inline int adjustEvalWithCorr18(const Position* pos, int rawEval) {
    int side = pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX;
    int corr = thread_pawnCorrHist18[side][pos->pawnKey & (CORR_HIST_SIZE18 - 1)];
    int ev = rawEval + corr / CORR_HIST_GRAIN18;
    const int maxScore = MATE_THRESHOLD - 256;
    if (ev > maxScore) ev = maxScore;
    if (ev < -maxScore) ev = -maxScore;
    return ev;
}

static inline void updatePawnCorrHist18(const Position* pos, int depth, int diff) {
    int side = pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX;
    int idx = (int)(pos->pawnKey & (CORR_HIST_SIZE18 - 1));
    int scaledDiff = diff * CORR_HIST_GRAIN18;
    if (scaledDiff > CORR_HIST_MAX18) scaledDiff = CORR_HIST_MAX18;
    if (scaledDiff < -CORR_HIST_MAX18) scaledDiff = -CORR_HIST_MAX18;

    int weight = depth + 1;
    if (weight > 16) weight = 16;

    int cur = thread_pawnCorrHist18[side][idx];
    int updated = (cur * (256 - weight) + scaledDiff * weight) / 256;
    if (updated > CORR_HIST_MAX18) updated = CORR_HIST_MAX18;
    if (updated < -CORR_HIST_MAX18) updated = -CORR_HIST_MAX18;
    thread_pawnCorrHist18[side][idx] = (int16_t)updated;
}

static inline void updateHistoryKillersAndCounter18(Position* pos, uint64_t bestMove,
    int depth, uint64_t* quietsSearched, int numQuiets, uint64_t prevMove) {
    int bonus = depth * depth;
    if (bonus > 400) bonus = 400;

    int ply = pos->currentDepth;
    int c = pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX;

    // Reward the quiet cutoff move (main history + 1-ply continuation history).
    int bestFrom = prev(bestMove), bestTo = next(bestMove);
    int cur = historyTable18[c][bestFrom][bestTo];
    historyTable18[c][bestFrom][bestTo] += bonus - (cur * bonus) / HISTORY_MAX18;
    updateContHist18(c, ply, uncolor(pos->board[bestFrom]) - 1, bestTo, bonus);

    // Penalize earlier quiet moves that failed to cause a cutoff.
    for (int i = 0; i < numQuiets; i++) {
        uint64_t qm = quietsSearched[i];
        int qFrom = prev(qm), qTo = next(qm);
        int qcur = historyTable18[c][qFrom][qTo];
        historyTable18[c][qFrom][qTo] -= bonus + (qcur * bonus) / HISTORY_MAX18;
        updateContHist18(c, ply, uncolor(pos->board[qFrom]) - 1, qTo, -bonus);
    }

    uint16_t mv = toSmallMove(bestMove);
    if (thread_killers18[2 * ply] != mv) {
        thread_killers18[2 * ply + 1] = thread_killers18[2 * ply];
        thread_killers18[2 * ply] = mv;
    }

    // Associate the countermove with the preceding opponent move and current side.
    if (prevMove != 0) {
        thread_counterMoves18[c][prev(prevMove)][next(prevMove)] = mv;
    }
}

static inline int promotePreferredMoves18(Position* pos, int first, int end, uint64_t pvMove, uint16_t ttMove) {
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
    const int16_t* ch1; /* 768-byte contiguous slice [6][64] for 1-ply continuation history */
} QuietOrdering18;

static inline QuietOrdering18 quietOrdering18(Position* pos, uint64_t prevMove) {
    int ply = pos->currentDepth;
    int side = pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX;
    const int16_t* ch1 = (ply >= 1 && thread_movePiece18[ply - 1] > 0)
        ? &thread_contHist18[side][thread_movePiece18[ply - 1] - 1][thread_moveTo18[ply - 1]][0][0]
        : NULL;
    return (QuietOrdering18){
        thread_killers18[2 * ply],
        thread_killers18[2 * ply + 1],
        prevMove ? thread_counterMoves18[side][prev(prevMove)][next(prevMove)] : 0,
        side,
        ch1
    };
}

static inline bool isTacticalMove18(uint64_t m) {
    return !isVacant(captured(m)) || !isVacant(promotion(m));
}

static inline uint64_t scoreGoodCapture18(const Position* pos, uint64_t m, int seeScore) {
    int cap = captured(m);
    int prom = promotion(m);
    int tie = (!isVacant(cap) ? uncolor(cap) * 8 : 0) + (!isVacant(prom) ? uncolor(prom) * 8 : 0);
    int s = seeScore < 0 ? 0 : (seeScore > 8000 ? 8000 : seeScore);
    int ch = (*capHistSlot18(pos, m) + HISTORY_MAX18) >> 10; /* [0..32] secondary tiebreaker */
    uint64_t packed = (uint64_t)(s * 256 + tie * 4 + ch);
    return m | GOOD_CAPTURE_BIT18 | (packed << 41);
}

static inline uint64_t scoreBadCapture18(const Position* pos, uint64_t m, int seeScore) {
    int s = BAD_CAPTURE_BASE18 + seeScore + (*capHistSlot18(pos, m) >> 8);
    if (s < 0) s = 0;
    if (s >= BAD_CAPTURE_BASE18) s = BAD_CAPTURE_BASE18 - 1;
    return m | ((uint64_t)s << 41);
}

static inline uint64_t scoreQuietMove18(const Position* pos, uint64_t m, QuietOrdering18 ordering) {
    uint16_t sm = toSmallMove(m);
    if (ordering.killer1 != 0 && sm == ordering.killer1) return m | KILLER1_SCORE18;
    if (ordering.killer2 != 0 && sm == ordering.killer2) return m | KILLER2_SCORE18;
    if (ordering.countermove != 0 && sm == ordering.countermove) return m | COUNTERMOVE_SCORE18;

    int from = prev(m), to = next(m);
    int history = historyTable18[ordering.side][from][to];
    if (ordering.ch1) {
        int pt = uncolor(pos->board[from]) - 1;
        history += ordering.ch1[pt * 64 + to];
    }
    if (history < -2 * HISTORY_MAX18) history = -2 * HISTORY_MAX18;
    if (history >  2 * HISTORY_MAX18) history =  2 * HISTORY_MAX18;
    return m | ((uint64_t)(QUIET_BASE18 + history) << 41);
}

typedef struct {
    Position* pos;
    int next, end;
    enum { PICK_PREFERRED18, PICK_GOOD18, PICK_QUIET18, PICK_BAD18 } stage;
    int stageEnd, quietEnd;
    QuietOrdering18 quietOrdering;
} MovePicker18;

static inline MovePicker18 startMovePicker18(Position* pos, int startIndex, int moveCount,
                                             uint64_t pvMove, uint16_t ttMove, uint64_t prevMove) {
    MovePicker18 picker = {
        .pos = pos,
        .next = startIndex + 1,
        .end = startIndex + 1 + moveCount,
        .stage = PICK_PREFERRED18,
        .stageEnd = 0,
        .quietEnd = startIndex + 1 + moveCount,
        .quietOrdering = quietOrdering18(pos, prevMove)
    };
    picker.stageEnd = promotePreferredMoves18(pos, picker.next, picker.end, pvMove, ttMove);
    return picker;
}

static inline void prepareTacticalMoves18(MovePicker18* picker) {
    Position* pos = picker->pos;
    int goodEnd = picker->next;
    int quietEnd = picker->end;

    // Partition the remaining moves into good tactical moves, quiets, and losing tactical moves.
    int i = goodEnd;
    while (i < quietEnd) {
        uint64_t m = pos->moves[i] & WITHOUT_MVSCORE_CACHE;
        if (!isTacticalMove18(m)) {
            i++;
            continue;
        }

        int score = see(pos, m);
        if (score >= 0) {
            pos->moves[i] = pos->moves[goodEnd];
            pos->moves[goodEnd] = scoreGoodCapture18(pos, m, score);
            i++;
            goodEnd++;
        } else {
            quietEnd--;
            pos->moves[i] = pos->moves[quietEnd];
            pos->moves[quietEnd] = scoreBadCapture18(pos, m, score);
        }
    }

    picker->stageEnd = goodEnd;
    picker->quietEnd = quietEnd;
}

static inline uint64_t pickBestFromRange18(Position* pos, int next, int end) {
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

static inline uint64_t nextMove18(MovePicker18* picker) {
    while (picker->next == picker->stageEnd && picker->next < picker->end) {
        switch (picker->stage) {
        case PICK_PREFERRED18:
            prepareTacticalMoves18(picker);
            picker->stage = PICK_GOOD18;
            break;
        case PICK_GOOD18:
            for (int i = picker->next; i < picker->quietEnd; i++) {
                uint64_t m = picker->pos->moves[i] & WITHOUT_MVSCORE_CACHE;
                picker->pos->moves[i] = scoreQuietMove18(picker->pos, m, picker->quietOrdering);
            }
            picker->stageEnd = picker->quietEnd;
            picker->stage = PICK_QUIET18;
            break;
        case PICK_QUIET18:
            picker->stageEnd = picker->end;
            picker->stage = PICK_BAD18;
            break;
        case PICK_BAD18:
            return 0;
        }
    }
    if (picker->next >= picker->end) return 0;
    if (picker->stage == PICK_PREFERRED18) {
        return picker->pos->moves[picker->next++];
    }
    uint64_t best = pickBestFromRange18(picker->pos, picker->next, picker->stageEnd);
    picker->next++;
    return best;
}

static inline bool ttCuts18(TTEntry entry, int score, int alpha, int beta) {
    uint8_t flag = ttFlag(entry);
    return flag == FLAG_EXACT ||
           (flag == FLAG_BETA && score >= beta) ||
           (flag == FLAG_ALPHA && score <= alpha);
}

int quiescenceSearch18(Position* pos, int alpha, int beta) {
    int ply = pos->currentDepth;
    int startIndex = 256 * ply;
    thread_pvLength18[ply] = 0;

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
    TTEntry entry = getEntry(tt18, ttSize18, key);
    if (!isPV && entry.key == key) {
        int score = scoreFromTT(entry.eval, ply);
        if (ttCuts18(entry, score, alpha, beta)) return score;
    }

    int originalAlpha = alpha;
    int res = -INF;
    int standPat = -INF;
    bool inCheck = isInCheck(pos);
    if (inCheck) {
        generatePLMoves(pos);
    } else {
        standPat = adjustEvalWithCorr18(pos, evalNew(pos));
        if (entry.key == key && abs(entry.eval) < MATE_THRESHOLD) {
            int ttScore = scoreFromTT(entry.eval, ply);
            uint8_t tf = ttFlag(entry);
            if (tf == FLAG_EXACT ||
                (tf == FLAG_BETA && ttScore > standPat) ||
                (tf == FLAG_ALPHA && ttScore < standPat)) {
                standPat = ttScore;
            }
        }
        if (standPat >= beta) {
            addEntryGen(tt18, ttSize18, key, scoreToTT(standPat, ply), 0, 0, FLAG_BETA, thread_ttGen18);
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
        uint64_t m = (i < first) ? pos->moves[i] : pickBestFromRange18(pos, i, end);

        if (!inCheck) {
            if (isVacant(promotion(m)) && pos->phase > 2 &&
                standPat + pieceValue(captured(m)) + DELTA_PRUNING_MARGIN18 < alpha) {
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

        int score = -quiescenceSearch18(pos, -beta, -alpha);

        unmove(pos, m);
        pos->currentDepth--;
        if (pos->stopSearch) return 0;

        if (score > res) {
            res = score;
            bestMove = m;
            if (score > alpha) {
                alpha = score;
                updatePV(thread_pvTable18, thread_pvLength18, ply, m);
            }
        }
        if (score >= beta) {
            addEntryGen(tt18, ttSize18, key, scoreToTT(score, ply),
                        toSmallMove(m), 0, FLAG_BETA, thread_ttGen18);
            return res;
        }
    }

    if (!anyLegal && inCheck) {
        return -INF + ply;
    }

    uint8_t flag = (res <= originalAlpha) ? FLAG_ALPHA : FLAG_EXACT;
    uint16_t storedMove = (flag == FLAG_EXACT && bestMove) ? toSmallMove(bestMove) : 0;
    addEntryGen(tt18, ttSize18, key, scoreToTT(res, ply), storedMove, 0, flag, thread_ttGen18);
    return res;
}

int search18(Position* pos, int depth, int alpha, int beta, bool allowNull, uint64_t prevMove, uint16_t excludedMove) {
    if (depth <= 0 && excludedMove == 0) return quiescenceSearch18(pos, alpha, beta);

    int ply = pos->currentDepth;
    int startIndex = 256 * ply;
    thread_pvLength18[ply] = 0;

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
    TTEntry e = getEntry(tt18, ttSize18, key);
    bool ttHit = (e.key == key);
    int ttScore = ttHit ? scoreFromTT(e.eval, ply) : TT_UNKNOWN_SCORE;
    int originalAlpha = alpha;
    if (!isPV && excludedMove == 0 && ttHit && e.depth >= depth) {
        if (ttCuts18(e, ttScore, alpha, beta)) {
            cpt18++;
            return ttScore;
        }
    }

    bool inCheck = isInCheck(pos);

    // Internal iterative reduction when no TT move is available.
    if (depth >= 4 && !inCheck && excludedMove == 0 && (!ttHit || e.bestResponse == 0)) {
        depth--;
    }

    int extension = inCheck ? 1 : 0;

    // Static evaluation with pawn correction history, TT-score refinement, and improving heuristic.
    bool futilityPrune = false;
    bool improving = true;
    int staticEval = INF;
    thread_evalStack18[ply] = INF;
    bool canPrune = !isPV && !inCheck && excludedMove == 0 && abs(beta) < MATE_THRESHOLD;
    bool needEval = !inCheck && excludedMove == 0 &&
                    (isPV || (canPrune && (depth <= 5 || (allowNull && hasNonPawnMaterial(pos)))));
    if (needEval) {
        staticEval = adjustEvalWithCorr18(pos, evalNew(pos));
        thread_evalStack18[ply] = staticEval;
        if (ply >= 2 && thread_evalStack18[ply - 2] != INF) {
            improving = (staticEval > thread_evalStack18[ply - 2]);
        } else if (ply >= 4 && thread_evalStack18[ply - 4] != INF) {
            improving = (staticEval > thread_evalStack18[ply - 4]);
        }

        if (canPrune) {
            int eval = staticEval;
            if (ttHit && abs(ttScore) < MATE_THRESHOLD) {
                uint8_t tf = ttFlag(e);
                if (tf == FLAG_EXACT ||
                    (tf == FLAG_BETA && ttScore > eval) ||
                    (tf == FLAG_ALPHA && ttScore < eval)) {
                    eval = ttScore;
                }
            }

            // Razoring at depth 1.
            if (depth == 1 && eval + 300 <= alpha) {
                int score = quiescenceSearch18(pos, alpha, beta);
                if (pos->stopSearch || score <= alpha) return score;
                thread_pvLength18[ply] = 0;
            }

            // Reverse futility pruning (tighter when improving) and futility pruning flag.
            if (depth <= 5 && hasNonPawnMaterial(pos)) {
                int rfpMargin = (improving ? 85 : 115) * depth;
                if (eval - rfpMargin >= beta) {
                    return eval - rfpMargin;
                }
                if (depth <= 3) {
                    int futilityMargin = (improving ? 120 : 90) * depth;
                    if (eval + futilityMargin <= alpha) {
                        futilityPrune = true;
                    }
                }
            }

            // Adaptive null-move pruning when refined eval already beats beta.
            if (allowNull && depth >= 3 && eval >= beta && hasNonPawnMaterial(pos)) {
                int R = 3 + depth / 6;
                int nmDepth = depth - 1 - R;
                if (nmDepth < 0) nmDepth = 0;
                thread_movePiece18[ply] = 0;
                thread_moveTo18[ply] = 0;
                NullMoveState nms;
                makeNullMove(pos, &nms);
                int nmScore = -search18(pos, nmDepth, -beta, -beta + 1, false, 0, 0);
                unmakeNullMove(pos, &nms);
                if (pos->stopSearch) return 0;
                if (nmScore >= beta) {
                    return nmScore >= MATE_THRESHOLD ? beta : nmScore;
                }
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

        int sScore = search18(pos, singularDepth, singularBeta - 1, singularBeta, false, prevMove, ttMove);
        if (pos->stopSearch) return 0;
        thread_pvLength18[ply] = 0;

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

    MovePicker18 picker = startMovePicker18(pos, startIndex, moveCount, 0, ttMove, prevMove);
    int side = pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX;

    uint64_t bestResponse = 0;
    int legalMoves = 0;

    int d = (depth > 64) ? 64 : depth;
    const int* lmrDepth = &lmrTable[d * 256];
    int lateMovesCap = improving ? (3 + 3 * depth * depth) : (3 + depth * depth);
    int quietMovesCount = 0;

    uint64_t quietsSearched[MAX_MOVES];
    int numQuiets = 0;
    uint64_t capturesSearched[MAX_MOVES];
    int numCaptures = 0;

    uint64_t m;
    while ((m = nextMove18(&picker)) != 0) {
        uint16_t sm = toSmallMove(m);
        if (excludedMove != 0 && sm == excludedMove) {
            continue;
        }

        bool isQuiet = isVacant(captured(m)) && isVacant(promotion(m));
        bool isKiller = (sm == thread_killers18[2 * ply]) || (sm == thread_killers18[2 * ply + 1]);
        int movedPieceType = uncolor(pos->board[prev(m)]); /* 1..6 */
        thread_movePiece18[ply] = movedPieceType;
        thread_moveTo18[ply] = next(m);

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
            score = -search18(pos, depth - 1 + ext, -beta, -alpha, true, m, 0);
        } else {
            int reduction = 0;
            bool isBadCapture = !isVacant(captured(m)) && !(m & GOOD_CAPTURE_BIT18);

            if (!inCheck && depth >= 3 && legalMoves >= 3 &&
                (isQuiet || isBadCapture) && !isKiller) {
                if (givesCheck < 0) givesCheck = isInCheck(pos) ? 1 : 0;
                if (!givesCheck) {
                    int k = (legalMoves > 255) ? 255 : legalMoves;
                    reduction = lmrDepth[k];
                    if (isPV) reduction--;
                    if (!improving && !isPV) reduction++;

                    if (isQuiet) {
                        int mainH = historyTable18[side][prev(m)][next(m)];
                        int contH = contHistScore18(side, ply, movedPieceType - 1, next(m));
                        reduction -= (mainH + contH / 2) / 4096;
                    } else if (reduction > 2) {
                        reduction = 2;
                    }

                    if (reduction < 0) reduction = 0;
                    if (reduction > depth - 2) reduction = depth - 2;
                }
            }

            // 1. Reduced-depth null-window search
            score = -search18(pos, depth - 1 - reduction + extension, -alpha - 1, -alpha, true, m, 0);

            // 2. Full-depth null-window re-search if reduced search beat alpha
            if (score > alpha && reduction > 0) {
                score = -search18(pos, depth - 1 + extension, -alpha - 1, -alpha, true, m, 0);
            }

            // 3. Full-window PVS re-search if move improved alpha inside (alpha, beta)
            if (score > alpha && score < beta) {
                score = -search18(pos, depth - 1 + extension, -beta, -alpha, true, m, 0);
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
                if (excludedMove == 0) updatePV(thread_pvTable18, thread_pvLength18, ply, m);
            }
        }
        if (score >= beta) {
            if (isQuiet) {
                updateHistoryKillersAndCounter18(pos, m, depth, quietsSearched, numQuiets, prevMove);
                if (numCaptures > 0) {
                    updateCapHistory18(pos, 0, depth, capturesSearched, numCaptures);
                }
                if (!inCheck && excludedMove == 0 && staticEval != INF &&
                    abs(score) < MATE_THRESHOLD && score > staticEval) {
                    updatePawnCorrHist18(pos, depth, score - staticEval);
                }
            } else {
                updateCapHistory18(pos, m, depth, capturesSearched, numCaptures);
            }
            if (excludedMove == 0) {
                addEntryGen(tt18, ttSize18, key, scoreToTT(score, ply),
                            sm, (uint8_t)depth, FLAG_BETA, thread_ttGen18);
            }
            return res;
        }
        if (isQuiet && numQuiets < MAX_MOVES) {
            quietsSearched[numQuiets++] = m;
        } else if (!isQuiet && numCaptures < MAX_MOVES) {
            capturesSearched[numCaptures++] = m;
        }
    }

    if (legalMoves == 0) {
        if (excludedMove) return -INF + ply;
        return inCheck ? -INF + ply : 0;
    }

    if (excludedMove == 0) {
        if (res <= originalAlpha) {
            if (!inCheck && staticEval != INF && abs(res) < MATE_THRESHOLD && res < staticEval) {
                updatePawnCorrHist18(pos, depth, res - staticEval);
            }
            uint16_t moveOrKeep = ttHit ? e.bestResponse : 0;
            addEntryGen(tt18, ttSize18, key, scoreToTT(res, ply),
                        moveOrKeep, (uint8_t)depth, FLAG_ALPHA, thread_ttGen18);
        } else {
            if (!inCheck && staticEval != INF && abs(res) < MATE_THRESHOLD &&
                isVacant(captured(bestResponse)) && isVacant(promotion(bestResponse))) {
                updatePawnCorrHist18(pos, depth, res - staticEval);
            }
            addEntryGen(tt18, ttSize18, key, scoreToTT(res, ply),
                        toSmallMove(bestResponse), (uint8_t)depth, FLAG_EXACT, thread_ttGen18);
        }
    }
    return res;
}

uint64_t getBestMoveDynamic18(Position* pos, uint64_t timeLeft, uint64_t increment) {
#ifdef CHESSBOT_WEB
    webSearchScore18 = 0;
    webSearchDepth18 = 0;
    webSearchPVLength18 = 0;
#endif

    if (inBook18) {
        uint64_t bookMove = makeFromOpeningMove(pos);
        if (bookMove == 0) {
            inBook18 = false;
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
    thread_pvLength18[0] = 0;
    thread_ttGen18 = (uint8_t)((thread_ttGen18 + 1) & TT_GEN_MASK);
    if (g_nnueActive) {
        nnueRefresh(pos);
    }
    thread_evalStack18[0] = isInCheck(pos) ? INF : adjustEvalWithCorr18(pos, evalNew(pos));

    // Decay histories across moves rather than wiping; clear ply-indexed killers/move stack.
    for (int c = 0; c < 2; c++) {
        for (int from = 0; from < 64; from++) {
            for (int to = 0; to < 64; to++) {
                historyTable18[c][from][to] /= 4;
            }
        }
    }
    for (int p = 0; p < 12; p++) {
        for (int sq = 0; sq < 64; sq++) {
            for (int c = 0; c < 6; c++) {
                thread_capHist18[p][sq][c] /= 2;
            }
        }
    }
    memset(thread_killers18, 0, sizeof(thread_killers18));
    memset(thread_movePiece18, 0, sizeof(thread_movePiece18));
    memset(thread_moveTo18, 0, sizeof(thread_moveTo18));

    uint64_t rootNodes[64][64] = {{0}};
    int score = evalNew(pos);
    int prevScore = score;
    uint64_t bestMove = pos->moves[1];
    uint64_t prevBestMove = bestMove;

    int maxDepth = (pos->maxSearchDepth > 0 && pos->maxSearchDepth <= MAX_DEPTH)
                       ? pos->maxSearchDepth
                       : MAX_DEPTH;

    for (int depth = 1; depth <= maxDepth; depth++) {
        int delta = g_nnueActive ? 30 : ASPIRATION_WINDOW18;
        int alpha = -INF;
        int beta = INF;

        if (depth >= 5 && abs(score) < MATE_THRESHOLD) {
            alpha = score - delta;
            beta = score + delta;
        }

        uint64_t candidate = 0;
        memset(rootNodes, 0, sizeof(rootNodes));
        uint64_t iterNodesStart = pos->nodeCount;

        while (true) {
            int origAlpha = alpha;
            int origBeta = beta;

            uint64_t h0 = pos->currentHash;
            TTEntry e0 = getEntry(tt18, ttSize18, h0);
            uint64_t pvMove = (thread_pvLength18[0] > 0) ? thread_pvTable18[0] : 0;
            uint16_t ttMove = (e0.key == h0) ? e0.bestResponse : 0;
            MovePicker18 picker = startMovePicker18(pos, 0, moveCount, pvMove, ttMove, 0);

            int currentScore = -INF;
            bool isFirstMove = true;

            uint64_t m;
            while ((m = nextMove18(&picker)) != 0) {
                uint64_t nodesBefore = pos->nodeCount;
                thread_movePiece18[0] = uncolor(pos->board[prev(m)]);
                thread_moveTo18[0] = next(m);
                move(pos, m);
                pos->currentDepth++;

                int s;
                if (isFirstMove) {
                    s = -search18(pos, depth - 1, -beta, -alpha, true, m, 0);
                    isFirstMove = false;
                } else {
                    s = -search18(pos, depth - 1, -alpha - 1, -alpha, true, m, 0);
                    if (s > alpha && s < beta) {
                        s = -search18(pos, depth - 1, -beta, -alpha, true, m, 0);
                    }
                }

                unmove(pos, m);
                pos->currentDepth--;
                rootNodes[prev(m)][next(m)] += pos->nodeCount - nodesBefore;

                if (pos->stopSearch) break;

                if (s > currentScore) currentScore = s;

                if (s > alpha) {
                    alpha = s;
                    candidate = m;
                    updatePV(thread_pvTable18, thread_pvLength18, 0, m);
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

        addEntryGen(tt18, ttSize18, pos->currentHash, scoreToTT(score, 0),
                    toSmallMove(bestMove), (uint8_t)depth, FLAG_EXACT, thread_ttGen18);

        CHESSBOT_SEARCH_ITERATION(depth);
        CHESSBOT_SEARCH_SCORE(score);
        CHESSBOT_UCI_INFO(pos, depth, score, thread_pvTable18, thread_pvLength18[0]);

#ifdef CHESSBOT_WEB
        webSearchScore18 = score;
        webSearchDepth18 = depth;
        webSearchPVLength18 = thread_pvLength18[0];
        memcpy(webSearchPV18, thread_pvTable18, webSearchPVLength18 * sizeof(uint64_t));
#endif

        if (managedClock) {
            // Adjust time budget using per-iteration node distribution, stability, and score drops.
            double timeMultiplier = 1.0;
            uint64_t iterNodes = pos->nodeCount - iterNodesStart;
            if (depth >= 6 && iterNodes > 0) {
                double bestFrac = (double)rootNodes[prev(bestMove)][next(bestMove)] / (double)iterNodes;
                double nodeFactor = 1.5 - bestFrac; /* 0.60 when bestFrac=0.90, 1.00 at 0.50, 1.35 at 0.15 */
                if (nodeFactor < 0.60) nodeFactor = 0.60;
                if (nodeFactor > 1.40) nodeFactor = 1.40;
                timeMultiplier *= nodeFactor;
            }
            if (depth >= 5 && toSmallMove(bestMove) != toSmallMove(prevBestMove)) {
                timeMultiplier *= 1.4;
            }
            if (depth >= 5 && score < prevScore - 40) {
                timeMultiplier *= 1.5;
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
