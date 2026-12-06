#ifndef BOARD_H
#define BOARD_H

#include "Piece.h"
#include "Move.h"
#include "Data.h"
#include "Types.h"
#include "Zobrist.h"
#include "Eval.h"
#include "NNUE.h"
#include "PolyglotZobrist.h"
#include "TTable.h"
#include "Position.h"

static inline bool isAttackedWithOccupancy(const Position* pos, int square, bool whiteFlag,
                                           uint64_t occupied, uint64_t attackers){
    int friendlyColorIndex = (int)!whiteFlag;
    int oppositeColorIndex = (int)whiteFlag; //no branching optimization
    bool res = false;
    res = res || ((pawnAttacks[friendlyColorIndex][square] & pos->pieces[oppositeColorIndex][Pawn] & attackers) != 0);
    res = res || ((knightAttacks[square] & pos->pieces[oppositeColorIndex][Knight] & attackers) != 0);
    res = res || ((kingAttacks[square] & pos->pieces[oppositeColorIndex][King] & attackers) != 0);
    res = res || ((bishopAttacksFast(square, occupied) & (pos->pieces[oppositeColorIndex][Bishop] | pos->pieces[oppositeColorIndex][Queen]) & attackers) != 0);
    res = res || ((rookAttacksFast(square, occupied) & (pos->pieces[oppositeColorIndex][Rook] | pos->pieces[oppositeColorIndex][Queen]) & attackers) != 0);
    return res;
}

static inline bool isAttacked(Position* pos, int square, bool whiteFlag) {
    return isAttackedWithOccupancy(pos, square, whiteFlag, pos->occupied, UINT64_MAX);
}

static inline bool isInCheck(Position* pos){
    return (pos->whiteToMove ? isAttacked(pos, pos->KSquare, true) : isAttacked(pos, pos->kSquare, false));
}
static inline bool canCaptureKing(Position* pos){
    return (!pos->whiteToMove ? isAttacked(pos, pos->KSquare, true) : isAttacked(pos, pos->kSquare, false));
}
static inline bool canStepOn(Position* pos,int destination, bool whiteFlag)
{
    return ( (!isWhite(pos->board[destination]) && whiteFlag) || (!isBlack(pos->board[destination]) && !whiteFlag));
}

static inline bool canCapture(int p,bool whiteFlag){
    return ((isWhite(p) && !whiteFlag) || (isBlack(p) && whiteFlag));
}

static inline void makeNullMove(Position* pos, NullMoveState* s) {
    s->prevEP = pos->enPassant;
    s->prevHash = pos->currentHash;
    s->prevRepetitionStart = pos->repetitionStart;
    pos->repetitionStart = pos->historyPly + 1;
    if (pos->enPassant >= 0) pos->currentHash ^= enPassantHash(pos);
    pos->whiteToMove = !pos->whiteToMove;
    pos->currentDepth++;
    pos->enPassant = -1;
    pos->currentHash ^= zobristRandom[12 * 64];
}

static inline void unmakeNullMove(Position* pos, const NullMoveState* s) {
    pos->currentDepth--;
    pos->whiteToMove = !pos->whiteToMove;
    pos->enPassant = s->prevEP;
    pos->currentHash = s->prevHash;
    pos->repetitionStart = s->prevRepetitionStart;
}

uint64_t rookAttacks(int square, uint64_t occupied);
uint64_t bishopAttacks(int square, uint64_t occupied);

void generatePLMoves(Position *pos);
void generateMoves(Position *pos);
bool hasLegalMove(Position *pos);

typedef enum {
    POSITION_BLACK_WINS = -1,
    POSITION_DRAW = 0,
    POSITION_WHITE_WINS = 1,
    POSITION_ONGOING = 2
} PositionOutcome;

/* Tournament policy: take every available draw claim, as in python-chess. */
PositionOutcome adjudicatePosition(Position* pos);
bool canClaimDrawByMove(Position* pos);

void generatePLCaptures(Position *pos);
void generateCaptures(Position *pos);

void genQuietQueenPromotionsWhite(Position* pos, int state);
void genQuietQueenPromotionsBlack(Position* pos, int state);

void move(Position *pos,uint64_t m);
void unmove(Position *pos,uint64_t m);

// Legacy perft driver, implemented in the excluded test.c entry point.
uint64_t countMoves(Position *pos,int depth);

#endif
