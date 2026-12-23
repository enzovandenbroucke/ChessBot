#ifndef NNUE_H
#define NNUE_H

#include "Types.h"
#include <stddef.h>

/*
 * Dual-architecture SCReLU NNUE evaluation module (100% Bullet `quantised.bin` compatible).
 *
 * Automatically detects network format by payload size:
 *   - NNUE v1 (789,506 bytes): (768 -> 512)x2 -> 1
 *       ftW  : int16_t[768][512]     (QA = 255)
 *       ftB  : int16_t[512]          (QA = 255)
 *       outW : int16_t[1][2][512]    (QB = 64)
 *       outB : int16_t[1]            (QA * QB = 16320)
 *
 *   - NNUE v2 (4,744,720 bytes): (768x4hm -> 768)x2 -> 8
 *       Inputs : ChessBucketsMirrored (4 king buckets, mirrored when king file >= 4)
 *       Outputs: MaterialCount<8>     (bucket = (popcount(occupied) - 2) / 4)
 *       ftW  : int16_t[3072][768]    (QA = 255, factoriser folded into l0w)
 *       ftB  : int16_t[768]          (QA = 255)
 *       outW : int16_t[8][2][768]    (QB = 64, SavedFormat .transpose())
 *       outB : int16_t[8]            (QA * QB = 16320)
 */

#define NNUE_V1_RAW_BYTES \
    (((size_t)NNUE_BASE_INPUTS * NNUE_V1_HIDDEN + NNUE_V1_HIDDEN + 2 * NNUE_V1_HIDDEN + 1) * sizeof(int16_t))

#define NNUE_V2_RAW_BYTES \
    (((size_t)NNUE_V2_INPUTS * NNUE_V2_HIDDEN + NNUE_V2_HIDDEN + \
      (size_t)NNUE_V2_OUT_BUCKETS * 2 * NNUE_V2_HIDDEN + NNUE_V2_OUT_BUCKETS) * sizeof(int16_t))

/* Fast-path flags checked in move()/unmove()/evalNew(). */
extern bool g_nnueActive;
extern bool g_nnueMirrored; /* True when v2 (ChessBucketsMirrored) is loaded. */

/*
 * 4 horizontally-mirrored king buckets (matches Bullet ChessBucketsMirrored):
 *   0: castled / corner back ranks (a1,b1,g1,h1,a2,b2,g2,h2)
 *   1: central / uncastled back ranks (c1..f1, c2..f2)
 *   2: active king (ranks 3-4)
 *   3: advanced king (ranks 5-8)
 */
static const uint8_t NNUE_V2_KING_BUCKET[64] = {
    0, 0, 1, 1, 1, 1, 0, 0,
    0, 0, 1, 1, 1, 1, 0, 0,
    2, 2, 2, 2, 2, 2, 2, 2,
    2, 2, 2, 2, 2, 2, 2, 2,
    3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3,
    3, 3, 3, 3, 3, 3, 3, 3
};

/* Lifecycle & configuration */
bool nnueLoadFile(const char* path);
bool nnueLoadBuffer(const uint8_t* data, size_t size);
void nnueUnload(void);
void nnueSetEnabled(bool enabled);
bool nnueIsLoaded(void);
bool nnueIsEnabled(void);
int nnueVersion(void); /* 0 = none, 1 = v1 (512), 2 = v2 (768, 4x8 buckets) */
const char* nnueLoadedPath(void);

/* Accumulator management */
void nnueResetStack(Position* pos);
void nnueRefresh(Position* pos);

/* Evaluation (centipawns from side-to-move perspective) */
int nnueEvaluate(Position* pos);
int nnueEvaluateScalar(const Position* pos);

static inline int nnueKingFlip(int relKingSq) {
    return (g_nnueMirrored && (relKingSq & 7) > 3) ? 7 : 0;
}

static inline int nnueKingBucketOffset(int relKingSq) {
    return g_nnueMirrored ? ((int)NNUE_V2_KING_BUCKET[relKingSq] * NNUE_BASE_INPUTS) : 0;
}

static inline int nnueOutputBucket(const Position* pos) {
    int pc = __builtin_popcountll(pos->occupied);
    int b = (pc >= 2) ? ((pc - 2) / 4) : 0;
    if (b < 0) b = 0;
    if (b >= NNUE_V2_OUT_BUCKETS) b = NNUE_V2_OUT_BUCKETS - 1;
    return b;
}

/*
 * Feature index for both v1 (Chess768) and v2 (ChessBucketsMirrored):
 *   White perspective: bucketOffset + ((pieceColor * 384 + pt * 64 + sq) ^ flip)
 *   Black perspective: bucketOffset + (((pieceColor ^ 1) * 384 + pt * 64 + (sq ^ 56)) ^ flip)
 */
static inline int16_t nnueFeatureIndex(int piece, int sq, int perspective, int kingSq) {
    int pt = uncolor(piece) - 1;
    int pc = colorIndex(piece);
    int relColor = pc ^ perspective;
    int relSq = perspective ? (sq ^ 56) : sq;
    int relKingSq = perspective ? (kingSq ^ 56) : kingSq;
    int flip = nnueKingFlip(relKingSq);
    int bucketOff = nnueKingBucketOffset(relKingSq);
    return (int16_t)(bucketOff + ((relColor * 384 + pt * 64 + relSq) ^ flip));
}

/*
 * Record a lazy per-perspective accumulator delta BEFORE pos->board[] is modified by move().
 * When a king crosses a bucket or horizontal-mirror boundary in v2, only that king's
 * perspective is flagged for lazy refresh; the opponent's perspective keeps O(1) deltas.
 */
static inline void nnuePushMove(Position* pos, uint64_t m, int movingPiece) {
    if (!g_nnueActive) return;

    if (pos->nnuePly + 1 >= NNUE_STACK_SIZE) {
        pos->nnuePly = 0;
        pos->nnueStack[0].computed[WHITE_INDEX] = false;
        pos->nnueStack[0].computed[BLACK_INDEX] = false;
        return;
    }

    int from = prev(m);
    int to = next(m);
    int nextPly = pos->nnuePly + 1;
    pos->nnuePly = nextPly;

    NNUEAccumulator* entry = &pos->nnueStack[nextPly];
    entry->computed[WHITE_INDEX] = false;
    entry->computed[BLACK_INDEX] = false;
    NNUEDelta* d = &entry->delta;
    d->needRefresh[WHITE_INDEX] = false;
    d->needRefresh[BLACK_INDEX] = false;

    int wKing = pos->KSquare;
    int bKing = pos->kSquare;

    if (g_nnueMirrored && isKing(movingPiece)) {
        if (isWhite(movingPiece)) {
            if (nnueKingFlip(from) != nnueKingFlip(to) ||
                NNUE_V2_KING_BUCKET[from] != NNUE_V2_KING_BUCKET[to]) {
                d->needRefresh[WHITE_INDEX] = true;
            }
        } else {
            int fromB = from ^ 56;
            int toB = to ^ 56;
            if (nnueKingFlip(fromB) != nnueKingFlip(toB) ||
                NNUE_V2_KING_BUCKET[fromB] != NNUE_V2_KING_BUCKET[toB]) {
                d->needRefresh[BLACK_INDEX] = true;
            }
        }
    }

    int promo = promotion(m);
    int placedPiece = (isPawn(movingPiece) && (to / 8 == 0 || to / 8 == 7)) ? promo : movingPiece;

    if (!d->needRefresh[WHITE_INDEX]) {
        d->subW[0] = nnueFeatureIndex(movingPiece, from, WHITE_INDEX, wKing);
        d->addW[0] = nnueFeatureIndex(placedPiece, to, WHITE_INDEX, wKing);
    }
    if (!d->needRefresh[BLACK_INDEX]) {
        d->subB[0] = nnueFeatureIndex(movingPiece, from, BLACK_INDEX, bKing);
        d->addB[0] = nnueFeatureIndex(placedPiece, to, BLACK_INDEX, bKing);
    }
    d->numSub = 1;
    d->numAdd = 1;

    if (isEnPassant(m)) {
        int epSq = from + (to % 8 - from % 8);
        int epPawn = Pawn | oppositeColor(movingPiece);
        if (!d->needRefresh[WHITE_INDEX]) d->subW[1] = nnueFeatureIndex(epPawn, epSq, WHITE_INDEX, wKing);
        if (!d->needRefresh[BLACK_INDEX]) d->subB[1] = nnueFeatureIndex(epPawn, epSq, BLACK_INDEX, bKing);
        d->numSub = 2;
    } else if (!isVacant(pos->board[to])) {
        int cap = pos->board[to];
        if (!d->needRefresh[WHITE_INDEX]) d->subW[1] = nnueFeatureIndex(cap, to, WHITE_INDEX, wKing);
        if (!d->needRefresh[BLACK_INDEX]) d->subB[1] = nnueFeatureIndex(cap, to, BLACK_INDEX, bKing);
        d->numSub = 2;
    } else if (isKing(movingPiece)) {
        if (to == from + 2) {
            int rook = Rook | color(movingPiece);
            if (!d->needRefresh[WHITE_INDEX]) {
                d->subW[1] = nnueFeatureIndex(rook, from + 3, WHITE_INDEX, wKing);
                d->addW[1] = nnueFeatureIndex(rook, from + 1, WHITE_INDEX, wKing);
            }
            if (!d->needRefresh[BLACK_INDEX]) {
                d->subB[1] = nnueFeatureIndex(rook, from + 3, BLACK_INDEX, bKing);
                d->addB[1] = nnueFeatureIndex(rook, from + 1, BLACK_INDEX, bKing);
            }
            d->numSub = 2;
            d->numAdd = 2;
        } else if (to == from - 2) {
            int rook = Rook | color(movingPiece);
            if (!d->needRefresh[WHITE_INDEX]) {
                d->subW[1] = nnueFeatureIndex(rook, from - 4, WHITE_INDEX, wKing);
                d->addW[1] = nnueFeatureIndex(rook, from - 1, WHITE_INDEX, wKing);
            }
            if (!d->needRefresh[BLACK_INDEX]) {
                d->subB[1] = nnueFeatureIndex(rook, from - 4, BLACK_INDEX, bKing);
                d->addB[1] = nnueFeatureIndex(rook, from - 1, BLACK_INDEX, bKing);
            }
            d->numSub = 2;
            d->numAdd = 2;
        }
    }
}

static inline void nnuePopMove(Position* pos) {
    if (!g_nnueActive) return;
    if (pos->nnuePly > 0) {
        pos->nnuePly--;
    } else {
        pos->nnueStack[0].computed[WHITE_INDEX] = false;
        pos->nnueStack[0].computed[BLACK_INDEX] = false;
    }
}

#endif /* NNUE_H */
