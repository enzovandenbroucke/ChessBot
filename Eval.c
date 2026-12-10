#include "Eval.h"
#include "NNUE.h"

/* Evaluation implemented by the author, informed by CPW's PeSTO example.
 * See ACKNOWLEDGMENTS.md for source attribution.
 */

#define PAWN_TT_SIZE 16384
#define SAFETY_TABLE_MAX ((int)(sizeof(safetyTable) / sizeof(safetyTable[0])) - 1)

static const int MOBILITY_MG[7] = { 0, 0, 2, 1, 1, 1, 0 };
static const int MOBILITY_EG[7] = { 0, 0, 2, 2, 1, 1, 0 };
static const int MOBILITY_BASE[7] = { 0, 0, 2, 3, 3, 4, 0 };
static const int ATTACK_WEIGHT[7] = { 0, 0, 2, 2, 3, 5, 0 };
// Nonlinear penalties for weighted attacks on the king zone.
static const int safetyTable[] = {
      0,   0,   1,   2,   3,   5,   7,   9,  12,  15,
     18,  22,  26,  31,  37,  43,  50,  58,  67,  77,
     88, 100, 115, 130, 150, 170, 195, 220, 250, 280,
    315, 350, 390, 430, 475, 520, 570, 620, 675, 730,
    790, 850, 920, 1000
};

__thread PawnEntry pawnTable[PAWN_TT_SIZE];

static inline int pstMirror(int sq){ return sq ^ 56; }

/*
 * Recompute material/PST scores from the piece bitboards, blend by phase,
 * and return the score from the side-to-move perspective.
 */
int tapered_eval(Position* pos){
    int mgW = 0, mgB = 0, egW = 0, egB = 0, phase = 0;

    for(int p = Pawn; p <= King; p++){
        uint64_t bb = pos->pieces[WHITE_INDEX][p];
        while(bb){
            int sq = __builtin_ctzll(bb);
            bb &= bb-1;
            int flipped = pstMirror(sq);
            mgW += mg_value[p] + mg_pst[p][flipped];
            egW += eg_value[p] + eg_pst[p][flipped];
            phase += phase_value[p];
        }
        bb = pos->pieces[BLACK_INDEX][p];
        while(bb){
            int sq = __builtin_ctzll(bb);
            bb &= bb-1;
            mgB += mg_value[p] + mg_pst[p][sq];
            egB += eg_value[p] + eg_pst[p][sq];
            phase += phase_value[p];
        }
    }

    if(phase > 24) phase = 24;

    int mgScore = mgW - mgB;
    int egScore = egW - egB;
    int score = (mgScore * phase + egScore * (24 - phase)) / 24;

    return pos->whiteToMove ? score : -score;
}

int ancientEvalCompute(Position *pos){
    int res = 0;
    for(int p = Pawn; p <= King; p++){
        int nbW = __builtin_popcountll(pos->pieces[WHITE_INDEX][p]);
        int nbB = __builtin_popcountll(pos->pieces[BLACK_INDEX][p]);
        res +=  (nbW - nbB) * pieceValue(p);
    }
    return res;
}

void recomputeEvaluation(Position* pos){
    int mgW = 0, mgB = 0, egW = 0, egB = 0, phase = 0;
    for(int p = Pawn; p <= King; p++){
        uint64_t bb = pos->pieces[WHITE_INDEX][p];
        while(bb){
            int sq = __builtin_ctzll(bb);
            bb &= bb - 1;
            int mirror = sq ^ 56;
            mgW += mg_value[p] + mg_pst[p][mirror];
            egW += eg_value[p] + eg_pst[p][mirror];
            phase += phase_value[p];
        }
        bb = pos->pieces[BLACK_INDEX][p];
        while(bb){
            int sq = __builtin_ctzll(bb);
            bb &= bb - 1;
            mgB += mg_value[p] + mg_pst[p][sq];
            egB += eg_value[p] + eg_pst[p][sq];
            phase += phase_value[p];
        }
    }
    pos->mgEval = mgW - mgB;
    pos->egEval = egW - egB;
    pos->phase = phase;
}

void applyMoveEvaluation(Position *pos,uint64_t m){
    int deltaPhase = 0;
    int mgDelta = 0;
    int egDelta = 0;

    int p = pos->board[prev(m)];
    int mirror = (pos->whiteToMove) ? 56 : 0;
    bool isCapture = !isVacant(captured(m));
    bool flagEnPassant = isEnPassant(m);
    bool isPromotion = !isVacant(promotion(m));

    mgDelta += mg_pst[p&PieceCache][next(m)^mirror] -  mg_pst[p&PieceCache][prev(m)^mirror];
    egDelta += eg_pst[p&PieceCache][next(m)^mirror] -  eg_pst[p&PieceCache][prev(m)^mirror];

    if(isPromotion){
        deltaPhase += phase_value[promotion(m) & PieceCache];
        mgDelta += mg_value[promotion(m) & PieceCache] - mg_value[Pawn];
        mgDelta += mg_pst[promotion(m) & PieceCache][next(m)^mirror] - mg_pst[Pawn][next(m)^mirror];
        egDelta += eg_value[promotion(m) & PieceCache] - eg_value[Pawn];
        egDelta += eg_pst[promotion(m) & PieceCache][next(m)^mirror] - eg_pst[Pawn][next(m)^mirror];
    }
    if(flagEnPassant){
        int delta = next(m) % 8 - prev(m) % 8;
        deltaPhase -= phase_value[Pawn];
        mgDelta += mg_value[Pawn];
        mgDelta += mg_pst[Pawn][(prev(m)+delta)^(56-mirror)];
        egDelta += eg_value[Pawn];
        egDelta += eg_pst[Pawn][(prev(m)+delta)^(56-mirror)];
    } else if(isCapture){
        deltaPhase -= phase_value[captured(m) & PieceCache];
        mgDelta += mg_value[captured(m) & PieceCache];
        mgDelta += mg_pst[captured(m) & PieceCache][next(m)^(56-mirror)];
        egDelta += eg_value[captured(m) & PieceCache];
        egDelta += eg_pst[captured(m) & PieceCache][next(m)^(56-mirror)];
    }

    else if (isKing(p)){
        if (next(m) == prev(m) + 2){
            mgDelta += mg_pst[Rook][(next(m)-1)^mirror] -  mg_pst[Rook][(next(m)+1)^mirror];
            egDelta += eg_pst[Rook][(next(m)-1)^mirror] -  eg_pst[Rook][(next(m)+1)^mirror];
        }
        else if (next(m) == prev(m) - 2){
            mgDelta += mg_pst[Rook][(next(m)+1)^mirror] -  mg_pst[Rook][(next(m)-2)^mirror];
            egDelta += eg_pst[Rook][(next(m)+1)^mirror] -  eg_pst[Rook][(next(m)-2)^mirror];
        }
    }

    pos->phase += deltaPhase;
    if(!pos->whiteToMove){ mgDelta = -mgDelta ; egDelta = -egDelta;}
    pos->mgEval += mgDelta;
    pos->egEval += egDelta;
}

void undoMoveEvaluation(Position *pos,uint64_t m){
    int deltaPhase = 0;
    int mgDelta = 0;
    int egDelta = 0;

    int p = pos->board[next(m)];
    int mirror = (pos->whiteToMove) ? 0 : 56;
    bool isCapture = !isVacant(captured(m));
    bool flagEnPassant = isEnPassant(m);
    bool isPromotion = !isVacant(promotion(m));

    int q = isPromotion ? Pawn : (p&PieceCache);

    mgDelta -= mg_pst[q][next(m)^mirror] -  mg_pst[q][prev(m)^mirror];
    egDelta -= eg_pst[q][next(m)^mirror] -  eg_pst[q][prev(m)^mirror];

    if(isPromotion){
        deltaPhase -= phase_value[promotion(m) & PieceCache];
        mgDelta -= mg_value[promotion(m) & PieceCache] - mg_value[Pawn];
        mgDelta -= mg_pst[promotion(m) & PieceCache][next(m)^mirror] - mg_pst[Pawn][next(m)^mirror];
        egDelta -= eg_value[promotion(m) & PieceCache] - eg_value[Pawn];
        egDelta -= eg_pst[promotion(m) & PieceCache][next(m)^mirror] - eg_pst[Pawn][next(m)^mirror];
    }
    if(flagEnPassant){
        int delta = next(m) % 8 - prev(m) % 8;
        deltaPhase += phase_value[Pawn];
        mgDelta -= mg_value[Pawn];
        mgDelta -= mg_pst[Pawn][(prev(m)+delta)^(56-mirror)];
        egDelta -= eg_value[Pawn];
        egDelta -= eg_pst[Pawn][(prev(m)+delta)^(56-mirror)];
    } else if(isCapture){
        deltaPhase += phase_value[captured(m) & PieceCache];
        mgDelta -= mg_value[captured(m) & PieceCache];
        mgDelta -= mg_pst[captured(m) & PieceCache][next(m)^(56-mirror)];
        egDelta -= eg_value[captured(m) & PieceCache];
        egDelta -= eg_pst[captured(m) & PieceCache][next(m)^(56-mirror)];
    } else if (isKing(p)){
        if (next(m) == prev(m) + 2){
            mgDelta -= mg_pst[Rook][(next(m)-1)^mirror] -  mg_pst[Rook][(next(m)+1)^mirror];
            egDelta -= eg_pst[Rook][(next(m)-1)^mirror] -  eg_pst[Rook][(next(m)+1)^mirror];
        }
        else if (next(m) == prev(m) - 2){
            mgDelta -= mg_pst[Rook][(next(m)+1)^mirror] -  mg_pst[Rook][(next(m)-2)^mirror];
            egDelta -= eg_pst[Rook][(next(m)+1)^mirror] -  eg_pst[Rook][(next(m)-2)^mirror];
        }
    }

    pos->phase += deltaPhase;
    if(pos->whiteToMove){ mgDelta = -mgDelta ; egDelta = -egDelta;}
    pos->mgEval += mgDelta;
    pos->egEval += egDelta;
}

int staticEval(Position * pos){
    int phase = pos->phase;
    if(phase > 24) phase = 24;
    int res = (phase * pos->mgEval + (24-phase) * pos->egEval)/24;
    if(!pos->whiteToMove) res = -res;
    return res;
}

static inline bool isIsolated(Position* pos, int sq, int color) {
    int file = sq % 8;
    return (pos->pieces[color][Pawn] & adjacentFilesMask[file]) == 0;
}

static inline bool isDoubled(Position* pos, int sq, int color) {
    int file = sq % 8;
    // More than one pawn on the file
    return __builtin_popcountll(pos->pieces[color][Pawn] & fileMask[file]) > 1;
}

#define EVAL_PARAMETERS(X) \
    X(MG_ISOLATED, 12) \
    X(EG_ISOLATED, 18) \
    X(MG_DOUBLED, 5) \
    X(EG_DOUBLED, 8) \
    X(MG_PASSED_4, 18) \
    X(MG_PASSED_5, 32) \
    X(MG_PASSED_6, 50) \
    X(EG_PASSED_4, 30) \
    X(EG_PASSED_5, 50) \
    X(EG_PASSED_6, 75) \
    X(MG_ROOK_OPEN, 20) \
    X(EG_ROOK_OPEN, 15) \
    X(MG_ROOK_SEMIOPEN, 10) \
    X(EG_ROOK_SEMIOPEN, 8) \
    X(MG_ROOK_SEVENTH_ACTIVE, 35) \
    X(EG_ROOK_SEVENTH_ACTIVE, 50) \
    X(MG_ROOK_SEVENTH, 20) \
    X(EG_ROOK_SEVENTH, 30) \
    X(MG_BISHOP_PAIR, 30) \
    X(EG_BISHOP_PAIR, 45) \
    X(MG_SHIELD_MISSING, 25) \
    X(MG_SHIELD_ONE_STEP, 10) \
    X(MG_SHIELD_ADVANCED, 20)

#define PARAM_ID(name, value) PARAM_##name,
enum EvalParameter { EVAL_PARAMETERS(PARAM_ID) PARAM_COUNT };
#undef PARAM_ID

#define PARAM_VALUE(name, value) [PARAM_##name] = value,
static const int evalWeights[PARAM_COUNT] = {
#ifdef CHESSBOT_EVAL_SELECTED_VALUES
    CHESSBOT_EVAL_SELECTED_VALUES
#else
    EVAL_PARAMETERS(PARAM_VALUE)
#endif
};
#undef PARAM_VALUE

#ifdef CHESSBOT_EVAL_TUNER
static __thread int* evalTrace;
#define PARAM_NAME(name, value) [PARAM_##name] = #name,
static const char* const evalParameterNames[PARAM_COUNT] = { EVAL_PARAMETERS(PARAM_NAME) };
#undef PARAM_NAME
#endif

static inline int evalWeight(enum EvalParameter parameter, int coefficient) {
#ifdef CHESSBOT_EVAL_TUNER
    if (evalTrace) evalTrace[parameter] += coefficient;
#else
    (void)coefficient;
#endif
    return evalWeights[parameter];
}

static inline void addPassedPawn(int rank, int sign, int* middle, int* endgame) {
    if (rank >= 4 && rank <= 6) {
        *middle += evalWeight(PARAM_MG_PASSED_4 + rank - 4, sign);
        *endgame += evalWeight(PARAM_EG_PASSED_4 + rank - 4, sign);
    } else {
        *middle += mg_passed_bonus[rank];
        *endgame += eg_passed_bonus[rank];
    }
}

static void evaluatePawnStructure(Position* pos, int* mgScore, int* egScore) {
    int mgW = 0, egW = 0;
    int mgB = 0, egB = 0;

    // White pawns.
    uint64_t wPawns = pos->pieces[WHITE_INDEX][Pawn];
    while (wPawns) {
        int sq = __builtin_ctzll(wPawns);
        wPawns &= wPawns - 1;
        int rank = sq / 8;

        // Passed pawn
        if (!(pos->pieces[BLACK_INDEX][Pawn] & passedPawnMask[WHITE_INDEX][sq])) {
            addPassedPawn(rank, 1, &mgW, &egW);
        }
        // Isolated pawn
        if (isIsolated(pos, sq, WHITE_INDEX)) {
            mgW -= evalWeight(PARAM_MG_ISOLATED, -1);
            egW -= evalWeight(PARAM_EG_ISOLATED, -1);
        }
        // Doubled pawn
        if (isDoubled(pos, sq, WHITE_INDEX)) {
            mgW -= evalWeight(PARAM_MG_DOUBLED, -1);
            egW -= evalWeight(PARAM_EG_DOUBLED, -1);
        }
    }

    // --- Black pawns ---
    uint64_t bPawns = pos->pieces[BLACK_INDEX][Pawn];
    while (bPawns) {
        int sq = __builtin_ctzll(bPawns);
        bPawns &= bPawns - 1;
        int rank = 7 - (sq / 8);

        // Passed pawn
        if (!(pos->pieces[WHITE_INDEX][Pawn] & passedPawnMask[BLACK_INDEX][sq])) {
            addPassedPawn(rank, -1, &mgB, &egB);
        }
        // Isolated pawn
        if (isIsolated(pos, sq, BLACK_INDEX)) {
            mgB -= evalWeight(PARAM_MG_ISOLATED, 1);
            egB -= evalWeight(PARAM_EG_ISOLATED, 1);
        }
        // Doubled pawn
        if (isDoubled(pos, sq, BLACK_INDEX)) {
            mgB -= evalWeight(PARAM_MG_DOUBLED, 1);
            egB -= evalWeight(PARAM_EG_DOUBLED, 1);
        }
    }

    *mgScore = mgW - mgB;
    *egScore = egW - egB;
}

int evalQS(Position *pos){
   int phase = pos->phase;
    if (phase > 24) phase = 24;
    int mg = pos->mgEval;
    int eg = pos->egEval;

    // --- PAWN HASH TABLE LOOKUP ---
    int idx = pos->pawnKey & (PAWN_TT_SIZE - 1);
    PawnEntry* entry = &pawnTable[idx];

    int pawnMg = 0;
    int pawnEg = 0;
    if (entry->key == pos->pawnKey) {
        // Reuse the cached pawn evaluation
        pawnMg = entry->mgScore;
        pawnEg = entry->egScore;
    }
    mg += pawnMg;
    eg += pawnEg;

    int res = (phase * mg + (24 - phase) * eg) / 24;
    return pos->whiteToMove ? res : -res;
}

int eval(Position* pos) {
    int phase = pos->phase;
    if (phase > 24) phase = 24;
    int mg = pos->mgEval;
    int eg = pos->egEval;

    // --- PAWN HASH TABLE LOOKUP ---
    int idx = pos->pawnKey & (PAWN_TT_SIZE - 1);
    PawnEntry* entry = &pawnTable[idx];

    int pawnMg, pawnEg;
    if (entry->key == pos->pawnKey) {
        // Reuse the cached pawn evaluation
        pawnMg = entry->mgScore;
        pawnEg = entry->egScore;
    } else {
        // Cache miss: recompute from bitboards
        evaluatePawnStructure(pos, &pawnMg, &pawnEg);
        entry->key = pos->pawnKey;
        entry->mgScore = (int16_t)pawnMg;
        entry->egScore = (int16_t)pawnEg;
    }

    mg += pawnMg;
    eg += pawnEg;

    if (__builtin_popcountll(pos->pieces[WHITE_INDEX][Bishop]) >= 2) {
        mg += 30; eg += 45;
    }
    if (__builtin_popcountll(pos->pieces[BLACK_INDEX][Bishop]) >= 2) {
        mg -= 30; eg -= 45;
    }

    // --- Tapered blend ---
    int res = (phase * mg + (24 - phase) * eg) / 24;
    return pos->whiteToMove ? res : -res;
}

static inline void evaluateMobilityThrough(Position* pos, int lastPiece, int* mgScore, int* egScore) {
    int mgW = 0, egW = 0;
    int mgB = 0, egB = 0;
    uint64_t occ = pos->occupied;

    // --- White ---
    for (int p = Knight; p <= lastPiece; p++) {
        uint64_t bb = pos->pieces[WHITE_INDEX][p];
        while (bb) {
            int sq = __builtin_ctzll(bb);
            bb &= bb - 1;

            uint64_t attacks = 0;
            if (p == Knight)      attacks = knightAttacks[sq];
            else if (p == Bishop) attacks = bishopAttacksFast(sq, occ);
            else if (p == Rook)   attacks = rookAttacksFast(sq, occ);
            else if (p == Queen)  attacks = bishopAttacksFast(sq, occ) | rookAttacksFast(sq, occ);

            int mob = __builtin_popcountll(attacks & ~pos->byColor[WHITE_INDEX]);
            int adj = mob - MOBILITY_BASE[p];
            if (adj < 0) adj = 0;
            mgW += MOBILITY_MG[p] * adj;
            egW += MOBILITY_EG[p] * adj;
        }
    }

    // --- Black ---
    for (int p = Knight; p <= lastPiece; p++) {
        uint64_t bb = pos->pieces[BLACK_INDEX][p];
        while (bb) {
            int sq = __builtin_ctzll(bb);
            bb &= bb - 1;

            uint64_t attacks = 0;
            if (p == Knight)      attacks = knightAttacks[sq];
            else if (p == Bishop) attacks = bishopAttacksFast(sq, occ);
            else if (p == Rook)   attacks = rookAttacksFast(sq, occ);
            else if (p == Queen)  attacks = bishopAttacksFast(sq, occ) | rookAttacksFast(sq, occ);

            int mob = __builtin_popcountll(attacks & ~pos->byColor[BLACK_INDEX]);
            int adj = mob - MOBILITY_BASE[p];
            if (adj < 0) adj = 0;
            mgB += MOBILITY_MG[p] * adj;
            egB += MOBILITY_EG[p] * adj;
        }
    }

    *mgScore = mgW - mgB;
    *egScore = egW - egB;
}

void evaluateMobility(Position* pos, int* mgScore, int* egScore) {
    evaluateMobilityThrough(pos, Queen, mgScore, egScore);
}

static int evaluateKingSafety(Position* pos, int side) {
    int enemy = side ^ 1;
    int kSq = (side == WHITE_INDEX) ? pos->KSquare : pos->kSquare;

    // 1. Count enemy attackers in the king zone when the opponent has a queen
    int danger = 0;
    if (pos->pieces[enemy][Queen] != 0) {
        uint64_t kingZone = kingAttacks[kSq] | (1ULL << kSq);

        // Extend one rank forward; 64-bit shifts discard off-board ranks
        if (side == WHITE_INDEX) kingZone |= (kingZone << 8);
        else                     kingZone |= (kingZone >> 8);

        int attackUnits = 0;
        int attackersCount = 0;
        uint64_t occ = pos->occupied;

        for (int p = Knight; p <= Queen; p++) {
            uint64_t bb = pos->pieces[enemy][p];
            while (bb) {
                int sq = __builtin_ctzll(bb);
                bb &= bb - 1;

                uint64_t attacks = 0;
                if (p == Knight)      attacks = knightAttacks[sq];
                else if (p == Bishop) attacks = bishopAttacksFast(sq, occ);
                else if (p == Rook)   attacks = rookAttacksFast(sq, occ);
                else if (p == Queen)  attacks = bishopAttacksFast(sq, occ) | rookAttacksFast(sq, occ);

                uint64_t hits = attacks & kingZone;
                if (hits) {
                    attackersCount++;
                    attackUnits += ATTACK_WEIGHT[p] * __builtin_popcountll(hits);
                }
            }
        }

        // Apply attacking pressure only with at least two distinct attackers
        if (attackersCount >= 2) {
            if (attackUnits > SAFETY_TABLE_MAX) attackUnits = SAFETY_TABLE_MAX;
            danger = safetyTable[attackUnits];
        }
    }

    // 2. Pawn shield for a king on a flank and its back ranks (tapered by MG phase)
    int shieldPenalty = 0;
    int shieldSign = side == WHITE_INDEX ? -1 : 1;
    int kRank = kSq >> 3;
    int kFile = kSq & 7;

    bool whiteShieldActive = (side == WHITE_INDEX && kRank <= 1 && (kFile <= 2 || kFile >= 5));
    bool blackShieldActive = (side == BLACK_INDEX && kRank >= 6 && (kFile <= 2 || kFile >= 5));

    if (whiteShieldActive || blackShieldActive) {
        int startFile = (kFile <= 2) ? 0 : 5;
        int endFile   = (kFile <= 2) ? 2 : 7;

        for (int f = startFile; f <= endFile; f++) {
            uint64_t filePawns = pos->pieces[side][Pawn] & fileMask[f];
            if (!filePawns) {
                shieldPenalty += evalWeight(PARAM_MG_SHIELD_MISSING, shieldSign); // Open file in front of the king
            } else {
                if (side == WHITE_INDEX) {
                    int pawnSq = __builtin_ctzll(filePawns);
                    int rank = pawnSq / 8;
                    if (rank == 2)      shieldPenalty += evalWeight(PARAM_MG_SHIELD_ONE_STEP, shieldSign); // White pawn on the third rank
                    else if (rank >= 3) shieldPenalty += evalWeight(PARAM_MG_SHIELD_ADVANCED, shieldSign); // White pawn on the fourth rank or beyond
                } else {
                    int pawnSq = 63 - __builtin_clzll(filePawns);
                    int rank = pawnSq / 8;
                    if (rank == 5)      shieldPenalty += evalWeight(PARAM_MG_SHIELD_ONE_STEP, shieldSign); // Black pawn on the sixth rank
                    else if (rank <= 4) shieldPenalty += evalWeight(PARAM_MG_SHIELD_ADVANCED, shieldSign); // Black pawn on the fifth rank or beyond
                }
            }
        }
    }

    return -(danger + shieldPenalty);
}

static void evaluateRooks(Position* pos, int* mgScore, int* egScore) {
    int mgW = 0, egW = 0;
    int mgB = 0, egB = 0;

    // --- White rooks ---
    uint64_t wRooks = pos->pieces[WHITE_INDEX][Rook];
    while (wRooks) {
        int sq = __builtin_ctzll(wRooks);
        wRooks &= wRooks - 1;

        int file = sq % 8;
        int rank = sq / 8;
        uint64_t fMask = fileMask[file];

        bool hasFriendlyPawn = (pos->pieces[WHITE_INDEX][Pawn] & fMask) != 0;
        bool hasEnemyPawn    = (pos->pieces[BLACK_INDEX][Pawn] & fMask) != 0;

        // Open / semi-open file
        if (!hasFriendlyPawn) {
            if (!hasEnemyPawn) {
                mgW += evalWeight(PARAM_MG_ROOK_OPEN, 1);
                egW += evalWeight(PARAM_EG_ROOK_OPEN, 1);
            } else {
                mgW += evalWeight(PARAM_MG_ROOK_SEMIOPEN, 1);
                egW += evalWeight(PARAM_EG_ROOK_SEMIOPEN, 1);
            }
        }

        // Seventh rank (index 6)
        if (rank == 6) {
            int oppKingRank = pos->kSquare / 8;
            bool targetsPawns = (pos->pieces[BLACK_INDEX][Pawn] & (0xFFULL << 48)) != 0;

            if (oppKingRank == 7 || targetsPawns) {
                mgW += evalWeight(PARAM_MG_ROOK_SEVENTH_ACTIVE, 1);
                egW += evalWeight(PARAM_EG_ROOK_SEVENTH_ACTIVE, 1);
            } else {
                mgW += evalWeight(PARAM_MG_ROOK_SEVENTH, 1);
                egW += evalWeight(PARAM_EG_ROOK_SEVENTH, 1);
            }
        }
    }

    // --- Black rooks ---
    uint64_t bRooks = pos->pieces[BLACK_INDEX][Rook];
    while (bRooks) {
        int sq = __builtin_ctzll(bRooks);
        bRooks &= bRooks - 1;

        int file = sq % 8;
        int rank = sq / 8;
        uint64_t fMask = fileMask[file];

        bool hasFriendlyPawn = (pos->pieces[BLACK_INDEX][Pawn] & fMask) != 0;
        bool hasEnemyPawn    = (pos->pieces[WHITE_INDEX][Pawn] & fMask) != 0;

        // Open / semi-open file
        if (!hasFriendlyPawn) {
            if (!hasEnemyPawn) {
                mgB += evalWeight(PARAM_MG_ROOK_OPEN, -1);
                egB += evalWeight(PARAM_EG_ROOK_OPEN, -1);
            } else {
                mgB += evalWeight(PARAM_MG_ROOK_SEMIOPEN, -1);
                egB += evalWeight(PARAM_EG_ROOK_SEMIOPEN, -1);
            }
        }

        // Black seventh rank (index 1)
        if (rank == 1) {
            int oppKingRank = pos->KSquare / 8;
            bool targetsPawns = (pos->pieces[WHITE_INDEX][Pawn] & (0xFFULL << 8)) != 0;

            if (oppKingRank == 0 || targetsPawns) {
                mgB += evalWeight(PARAM_MG_ROOK_SEVENTH_ACTIVE, -1);
                egB += evalWeight(PARAM_EG_ROOK_SEVENTH_ACTIVE, -1);
            } else {
                mgB += evalWeight(PARAM_MG_ROOK_SEVENTH, -1);
                egB += evalWeight(PARAM_EG_ROOK_SEVENTH, -1);
            }
        }
    }

    *mgScore = mgW - mgB;
    *egScore = egW - egB;
}

static inline int evalNewNumerator(Position* pos, int phase) {
    int mg = pos->mgEval;
    int eg = pos->egEval;

    // 1. Pawn structure with a pawn cache
    int idx = pos->pawnKey & (PAWN_TT_SIZE - 1);
    PawnEntry* entry = &pawnTable[idx];
    int pawnMg, pawnEg;
    if (
#ifdef CHESSBOT_EVAL_TUNER
        !evalTrace &&
#endif
        entry->key == pos->pawnKey) {
        pawnMg = entry->mgScore;
        pawnEg = entry->egScore;
    } else {
        evaluatePawnStructure(pos, &pawnMg, &pawnEg);
        entry->key = pos->pawnKey;
        entry->mgScore = (int16_t)pawnMg;
        entry->egScore = (int16_t)pawnEg;
    }
    mg += pawnMg;
    eg += pawnEg;

    // 2. Rook activity
    int rookMg, rookEg;
    evaluateRooks(pos, &rookMg, &rookEg);
    mg += rookMg;
    eg += rookEg;

    // 3. Bishop pair
    if (__builtin_popcountll(pos->pieces[WHITE_INDEX][Bishop]) >= 2) {
        mg += evalWeight(PARAM_MG_BISHOP_PAIR, 1);
        eg += evalWeight(PARAM_EG_BISHOP_PAIR, 1);
    }
    if (__builtin_popcountll(pos->pieces[BLACK_INDEX][Bishop]) >= 2) {
        mg -= evalWeight(PARAM_MG_BISHOP_PAIR, -1);
        eg -= evalWeight(PARAM_EG_BISHOP_PAIR, -1);
    }

    // 4. King safety (middlegame only)
    int whiteSafety = evaluateKingSafety(pos, WHITE_INDEX);
    int blackSafety = evaluateKingSafety(pos, BLACK_INDEX);
    mg += (whiteSafety - blackSafety);

#ifdef CHESSBOT_MINOR_MOBILITY
    int mobilityMg, mobilityEg;
    evaluateMobilityThrough(pos, Bishop, &mobilityMg, &mobilityEg);
    mg += mobilityMg;
    eg += mobilityEg;
#endif

    return phase * mg + (24 - phase) * eg;
}

/* Center Manhattan distance (0 at d4/d5/e4/e5, 6 at corners a1/h1/a8/h8). */
static const int CENTER_MANHATTAN[64] = {
    6, 5, 4, 3, 3, 4, 5, 6,
    5, 4, 3, 2, 2, 3, 4, 5,
    4, 3, 2, 1, 1, 2, 3, 4,
    3, 2, 1, 0, 0, 1, 2, 3,
    3, 2, 1, 0, 0, 1, 2, 3,
    4, 3, 2, 1, 1, 2, 3, 4,
    5, 4, 3, 2, 2, 3, 4, 5,
    6, 5, 4, 3, 3, 4, 5, 6
};

static inline int manhattanDist(int sq1, int sq2) {
    int df = (sq1 & 7) - (sq2 & 7);
    int dr = (sq1 >> 3) - (sq2 >> 3);
    return (df < 0 ? -df : df) + (dr < 0 ? -dr : dr);
}

static inline bool hasBareKing(const Position* pos) {
    uint64_t w = pos->byColor[WHITE_INDEX];
    uint64_t b = pos->byColor[BLACK_INDEX];
    return ((w & (w - 1)) == 0) || ((b & (b - 1)) == 0);
}

static int evalEndgameMopUp(Position* pos) {
    int score = evalNewHCE(pos); /* side-to-move perspective */
    int whiteScore = pos->whiteToMove ? score : -score;

    /* Apply mop-up driving bonus when one side has a clear winning advantage. */
    if (whiteScore >= 200 || whiteScore <= -200) {
        bool whiteWinning = (whiteScore > 0);
        int winK = whiteWinning ? pos->KSquare : pos->kSquare;
        int loseK = whiteWinning ? pos->kSquare : pos->KSquare;
        int mopUp = 10 * CENTER_MANHATTAN[loseK] + 4 * (14 - manhattanDist(winK, loseK));

        /* In KBN vs K, steer the losing king toward the corner matching the bishop's color. */
        int winIdx = whiteWinning ? WHITE_INDEX : BLACK_INDEX;
        int loseIdx = whiteWinning ? BLACK_INDEX : WHITE_INDEX;
        if ((pos->byColor[loseIdx] & (pos->byColor[loseIdx] - 1)) == 0 &&
            pos->pieces[winIdx][Pawn] == 0 && pos->pieces[winIdx][Rook] == 0 &&
            pos->pieces[winIdx][Queen] == 0 &&
            __builtin_popcountll(pos->pieces[winIdx][Bishop]) == 1 &&
            __builtin_popcountll(pos->pieces[winIdx][Knight]) == 1) {
            int bSq = __builtin_ctzll(pos->pieces[winIdx][Bishop]);
            bool lightBishop = (((bSq & 7) + (bSq >> 3)) & 1) != 0;
            int c1 = lightBishop ? 56 : 0;  /* a8 or a1 */
            int c2 = lightBishop ? 7  : 63; /* h1 or h8 */
            int d1 = manhattanDist(loseK, c1);
            int d2 = manhattanDist(loseK, c2);
            int cornerDist = d1 < d2 ? d1 : d2;
            mopUp += 12 * (7 - cornerDist);
        }

        whiteScore += whiteWinning ? mopUp : -mopUp;
    }

    return pos->whiteToMove ? whiteScore : -whiteScore;
}

int evalNewHCE(Position* pos) {
    int phase = pos->phase > 24 ? 24 : pos->phase;
    int score = evalNewNumerator(pos, phase) / 24;
    return pos->whiteToMove ? score : -score;
}

int evalNew(Position* pos) {
#ifndef CHESSBOT_EVAL_TUNER
    if (g_nnueActive) {
        /*
         * Lichess eval training data filters out <4-piece positions and mate-labeled
         * bare-king endgames; fall back to exact HCE + mop-up whenever either side
         * has a bare king (which also covers all 3-piece endgames like KQ/KR/KP vs K)
         * while keeping NNUE active on balanced 4-piece endgames (KP vs KP, KQ vs KR).
         */
        if (hasBareKing(pos)) {
            return evalEndgameMopUp(pos);
        }
        return nnueEvaluate(pos);
    }
#endif
    return evalNewHCE(pos);
}

#ifdef CHESSBOT_EVAL_TUNER
void printEvalTuningParameters(FILE* output) {
    fputs("{\"weights\":[", output);
    for (int i = 0; i < PARAM_COUNT; i++) {
        fprintf(output, "%s{\"name\":\"%s\",\"value\":%d}", i ? "," : "",
                evalParameterNames[i], evalWeights[i]);
    }
    fputs("]}\n", output);
}

void printEvalTuningFeatures(Position* pos, FILE* output) {
    int coefficients[PARAM_COUNT] = {0};
    int phase = pos->phase > 24 ? 24 : pos->phase;
    evalTrace = coefficients;
    int numerator = evalNewNumerator(pos, phase);
    evalTrace = NULL;

    int fixed = numerator;
    for (int i = 0; i < PARAM_COUNT; i++) {
        coefficients[i] *= evalParameterNames[i][0] == 'M' ? phase : 24 - phase;
        fixed -= coefficients[i] * evalWeights[i];
    }
    fprintf(output, "{\"quiet\":true,\"fixed\":%d,\"score_white\":%d,\"features\":[",
            fixed, numerator / 24);
    for (int i = 0; i < PARAM_COUNT; i++) {
        fprintf(output, "%s%d", i ? "," : "", coefficients[i]);
    }
    fputs("]}\n", output);
}
#endif

int evalNewWhite(Position* pos){
    if(pos->whiteToMove) return evalNew(pos);
    return -evalNew(pos);
}
