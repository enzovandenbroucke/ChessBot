#ifndef NNUE_H
#define NNUE_H

#include "Types.h"
#include <stddef.h>

/*
 * Modern (768 -> 512)x2 -> 1 SCReLU NNUE evaluation module.
 *
 * Binary format matches Bullet's `quantised.bin` for `Chess768` + `dual_perspective()`
 * with `SavedFormat`:
 *   - ftW  : int16_t[768][512]   quantised by QA = 255
 *   - ftB  : int16_t[512]        quantised by QA = 255
 *   - outW : int16_t[2][512]     quantised by QB = 64  ([0]=STM/us, [1]=NTM/them)
 *   - outB : int16_t[1]          quantised by QA * QB = 16320
 * Exact raw payload size: 789,506 bytes (up to 64-byte trailing zero padding accepted).
 */

#define NNUE_RAW_BYTES \
    (((size_t)NNUE_INPUTS * NNUE_HIDDEN + NNUE_HIDDEN + 2 * NNUE_HIDDEN + 1) * sizeof(int16_t))

/* Fast-path flag checked in move()/unmove()/evalNew(); false when no net is active. */
extern bool g_nnueActive;

/* Lifecycle & configuration */
bool nnueLoadFile(const char* path);
bool nnueLoadBuffer(const uint8_t* data, size_t size);
void nnueUnload(void);
void nnueSetEnabled(bool enabled);
bool nnueIsLoaded(void);
bool nnueIsEnabled(void);
const char* nnueLoadedPath(void);

/* Accumulator management */
void nnueResetStack(Position* pos);
void nnueRefresh(Position* pos);

/* Evaluation (centipawns from side-to-move perspective) */
int nnueEvaluate(Position* pos);
int nnueEvaluateScalar(const Position* pos);

/*
 * Bullet Chess768 feature index in [0..767]:
 *   pieceColor : 0 = White, 1 = Black
 *   pieceType  : 0 = Pawn .. 5 = King
 *   White perspective: pieceColor * 384 + pieceType * 64 + sq
 *   Black perspective: (pieceColor ^ 1) * 384 + pieceType * 64 + (sq ^ 56)
 */
static inline int16_t nnueFeatureIndex(int piece, int sq, int perspective) {
    int pt = uncolor(piece) - 1;
    int pc = colorIndex(piece);
    int relColor = pc ^ perspective;
    int relSq = perspective ? (sq ^ 56) : sq;
    return (int16_t)(relColor * 384 + pt * 64 + relSq);
}

/*
 * Record a lazy accumulator delta BEFORE pos->board[] is modified by move().
 * Zero SIMD work happens here; the delta is only materialized if nnueEvaluate()
 * is actually called on this node or a descendant.
 */
static inline void nnuePushMove(Position* pos, uint64_t m, int movingPiece) {
    if (!g_nnueActive) return;

    if (pos->nnuePly + 1 >= NNUE_STACK_SIZE) {
        /* Only reachable outside search when replaying >70 game moves without unmove. */
        pos->nnuePly = 0;
        pos->nnueStack[0].computed = false;
        return;
    }

    int from = prev(m);
    int to = next(m);
    int nextPly = pos->nnuePly + 1;
    pos->nnuePly = nextPly;

    NNUEAccumulator* entry = &pos->nnueStack[nextPly];
    entry->computed = false;
    NNUEDelta* d = &entry->delta;

    int promo = promotion(m);
    int placedPiece = (isPawn(movingPiece) && (to / 8 == 0 || to / 8 == 7)) ? promo : movingPiece;

    /* 1. Moving piece leaves `from` and arrives at `to` (possibly promoted). */
    d->subW[0] = nnueFeatureIndex(movingPiece, from, WHITE_INDEX);
    d->subB[0] = nnueFeatureIndex(movingPiece, from, BLACK_INDEX);
    d->addW[0] = nnueFeatureIndex(placedPiece, to, WHITE_INDEX);
    d->addB[0] = nnueFeatureIndex(placedPiece, to, BLACK_INDEX);
    d->numSub = 1;
    d->numAdd = 1;

    /* 2. Capture, en passant, or castling rook move. */
    if (isEnPassant(m)) {
        int epSq = from + (to % 8 - from % 8);
        int epPawn = Pawn | oppositeColor(movingPiece);
        d->subW[1] = nnueFeatureIndex(epPawn, epSq, WHITE_INDEX);
        d->subB[1] = nnueFeatureIndex(epPawn, epSq, BLACK_INDEX);
        d->numSub = 2;
    } else if (!isVacant(pos->board[to])) {
        int cap = pos->board[to];
        d->subW[1] = nnueFeatureIndex(cap, to, WHITE_INDEX);
        d->subB[1] = nnueFeatureIndex(cap, to, BLACK_INDEX);
        d->numSub = 2;
    } else if (isKing(movingPiece)) {
        if (to == from + 2) {
            int rook = Rook | color(movingPiece);
            d->subW[1] = nnueFeatureIndex(rook, from + 3, WHITE_INDEX);
            d->subB[1] = nnueFeatureIndex(rook, from + 3, BLACK_INDEX);
            d->addW[1] = nnueFeatureIndex(rook, from + 1, WHITE_INDEX);
            d->addB[1] = nnueFeatureIndex(rook, from + 1, BLACK_INDEX);
            d->numSub = 2;
            d->numAdd = 2;
        } else if (to == from - 2) {
            int rook = Rook | color(movingPiece);
            d->subW[1] = nnueFeatureIndex(rook, from - 4, WHITE_INDEX);
            d->subB[1] = nnueFeatureIndex(rook, from - 4, BLACK_INDEX);
            d->addW[1] = nnueFeatureIndex(rook, from - 1, WHITE_INDEX);
            d->addB[1] = nnueFeatureIndex(rook, from - 1, BLACK_INDEX);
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
        pos->nnueStack[0].computed = false;
    }
}

#endif /* NNUE_H */
