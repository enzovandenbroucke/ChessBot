#include "Board.h"

static void incrAggregateBitboards(Position* pos, uint64_t m, int p,
                                 int pieceColor, bool boolIsEnPassant);

static inline void addMove(Position* pos, uint64_t m) {
    int startIndex = 256 * pos->currentDepth;
    int count = (int)pos->moves[startIndex] + 1;
    pos->moves[startIndex] = count;
    pos->moves[startIndex + count] = m;
}

#define FILE_A_MASK 0x0101010101010101ULL
#define FILE_H_MASK 0x8080808080808080ULL

static inline void addPawnPromotions(Position* pos, int from, int to, int colorBit, int cap, int state) {
    uint64_t base = mvScore[8 * cap | Pawn];
    addMove(pos, make(from, to, Queen  | colorBit, cap, state, 0, base + ((uint64_t)PROMOTION_BONUS << 41)));
    addMove(pos, make(from, to, Rook   | colorBit, cap, state, 0, base + ((uint64_t)UNDERPROMOTION_BONUS << 41)));
    addMove(pos, make(from, to, Knight | colorBit, cap, state, 0, base + ((uint64_t)UNDERPROMOTION_BONUS << 41)));
    addMove(pos, make(from, to, Bishop | colorBit, cap, state, 0, base + ((uint64_t)UNDERPROMOTION_BONUS << 41)));
}

static void genPawnCapturesWhite(Position* pos, int state) {
    uint64_t bbPawns = pos->pieces[WHITE_INDEX][Pawn];
    uint64_t enemies = pos->byColor[BLACK_INDEX];
    uint64_t leftCaps = ((bbPawns & ~FILE_A_MASK) << 7) & enemies;
    while (leftCaps) {
        int to = __builtin_ctzll(leftCaps);
        leftCaps &= leftCaps - 1;
        int cap = pos->board[to];
        if (to > 55) addPawnPromotions(pos, to - 7, to, White, cap, state);
        else addMove(pos, makeOrdinaryMove(to - 7, to, cap, state, mvScore[8 * cap | Pawn]));
    }
    uint64_t rightCaps = ((bbPawns & ~FILE_H_MASK) << 9) & enemies;
    while (rightCaps) {
        int to = __builtin_ctzll(rightCaps);
        rightCaps &= rightCaps - 1;
        int cap = pos->board[to];
        if (to > 55) addPawnPromotions(pos, to - 9, to, White, cap, state);
        else addMove(pos, makeOrdinaryMove(to - 9, to, cap, state, mvScore[8 * cap | Pawn]));
    }
    if (pos->enPassant >= 0) {
        uint64_t epAttackers = pawnAttacks[BLACK_INDEX][pos->enPassant] & bbPawns;
        while (epAttackers) {
            int from = __builtin_ctzll(epAttackers);
            epAttackers &= epAttackers - 1;
            addMove(pos, makeMoveWithoutPromotion(from, pos->enPassant, Pawn | Black, state, 1, mvScore[8 * Pawn | Pawn]));
        }
    }
}

static void genPawnCapturesBlack(Position* pos, int state) {
    uint64_t bbPawns = pos->pieces[BLACK_INDEX][Pawn];
    uint64_t enemies = pos->byColor[WHITE_INDEX];
    uint64_t leftCaps = ((bbPawns & ~FILE_A_MASK) >> 9) & enemies;
    while (leftCaps) {
        int to = __builtin_ctzll(leftCaps);
        leftCaps &= leftCaps - 1;
        int cap = pos->board[to];
        if (to < 8) addPawnPromotions(pos, to + 9, to, Black, cap, state);
        else addMove(pos, makeOrdinaryMove(to + 9, to, cap, state, mvScore[8 * cap | Pawn]));
    }
    uint64_t rightCaps = ((bbPawns & ~FILE_H_MASK) >> 7) & enemies;
    while (rightCaps) {
        int to = __builtin_ctzll(rightCaps);
        rightCaps &= rightCaps - 1;
        int cap = pos->board[to];
        if (to < 8) addPawnPromotions(pos, to + 7, to, Black, cap, state);
        else addMove(pos, makeOrdinaryMove(to + 7, to, cap, state, mvScore[8 * cap | Pawn]));
    }
    if (pos->enPassant >= 0) {
        uint64_t epAttackers = pawnAttacks[WHITE_INDEX][pos->enPassant] & bbPawns;
        while (epAttackers) {
            int from = __builtin_ctzll(epAttackers);
            epAttackers &= epAttackers - 1;
            addMove(pos, makeMoveWithoutPromotion(from, pos->enPassant, Pawn | White, state, 1, mvScore[8 * Pawn | Pawn]));
        }
    }
}

static void genPawnMovesWhite(Position* pos, int state){
    uint64_t bbPawns = pos->pieces[WHITE_INDEX][Pawn];
    uint64_t singlePushs = (bbPawns << 8) & (~pos->occupied);
    uint64_t doublePushs = (singlePushs << 8) & (~pos->occupied) & (0xFFULL << 24);
    while(singlePushs){
        int sq = __builtin_ctzll(singlePushs);
        singlePushs &= singlePushs-1;
        if(sq > 55){
            addPawnPromotions(pos, sq - 8, sq, White, Vacant, state);
        } else {
            addMove(pos,makeOrdinaryMove(sq-8,sq,Vacant,state,mvScore[8*Vacant|Pawn]));
        }
    }
    while(doublePushs){
        int sq = __builtin_ctzll(doublePushs);
        doublePushs &= doublePushs-1;
        addMove(pos,makeOrdinaryMove(sq-16,sq,Vacant,state,mvScore[8*Vacant|Pawn]));
    }
    genPawnCapturesWhite(pos, state);
}

static void genPawnMovesBlack(Position* pos, int state){
    uint64_t bbPawns = pos->pieces[BLACK_INDEX][Pawn];
    uint64_t singlePushs = (bbPawns >> 8) & (~pos->occupied);
    uint64_t doublePushs = (singlePushs >> 8) & (~pos->occupied) & (0xFFULL << 32);
    while(singlePushs){
        int sq = __builtin_ctzll(singlePushs);
        singlePushs &= singlePushs-1;
        if(sq < 8){
            addPawnPromotions(pos, sq + 8, sq, Black, Vacant, state);
        } else {
            addMove(pos,makeOrdinaryMove(sq+8,sq,Vacant,state,mvScore[8*Vacant|Pawn]));
        }
    }
    while(doublePushs){
        int sq = __builtin_ctzll(doublePushs);
        doublePushs &= doublePushs-1;
        addMove(pos,makeOrdinaryMove(sq+16,sq,Vacant,state,mvScore[8*Vacant|Pawn]));
    }
    genPawnCapturesBlack(pos, state);
}

static void genKnightMoves(Position* pos,int sq, int colorIndex, int state){
    uint64_t bb = knightAttacks[sq] & (~pos->byColor[colorIndex]);
    while(bb){
        int destination = __builtin_ctzll(bb);
        bb &= bb-1;
        addMove(pos,makeOrdinaryMove(sq,destination,pos->board[destination],state,mvScore[8*pos->board[destination]|Knight]));
    }
}

uint64_t rookAttacks(int square, uint64_t occupied){
    uint64_t attackMask = 0;
    for(int i = 0; i < 4; i++){
        int d = DIRECTION_OFFSETS[i]; //need DIRECTION_OFFSETS rather than dirs by design of numSquaresToEdge
        int limit = numSquaresToEdge[square*8 + i];
        int currentSquare = square;
        for(int step = 1 ; step <= limit; step++){
            currentSquare += d;
            uint64_t bb = 1ULL << currentSquare;
            attackMask |= bb;
            if((bb & occupied) != 0) break;
        }
    }

    return attackMask;
}

uint64_t bishopAttacks(int square, uint64_t occupied){
    uint64_t attackMask = 0;
    for(int i = 4; i < 8; i++){
        int d = DIRECTION_OFFSETS[i]; //need DIRECTION_OFFSETS rather than dirs by design of numSquaresToEdge
        int limit = numSquaresToEdge[square*8 + i];
        int currentSquare = square;
        for(int step = 1 ; step <= limit; step++){
            currentSquare += d;
            uint64_t bb = 1ULL << currentSquare;
            attackMask |= bb;
            if((bb & occupied) != 0) break;
        }
    }

    return attackMask;
}

static void genBishopMoves(Position *pos,int i, int colorIndex, int state){
    uint64_t bb = bishopAttacksFast(i,pos->occupied) & (~pos->byColor[colorIndex]);
    while(bb){
        int destination = __builtin_ctzll(bb);
        bb &= bb-1;
        addMove(pos,makeOrdinaryMove(i,destination,pos->board[destination],state,mvScore[8*pos->board[destination]|Bishop]));
    }
}

static void genRookMoves(Position *pos,int i, int colorIndex, int state){
    uint64_t bb = rookAttacksFast(i,pos->occupied) & (~pos->byColor[colorIndex]);
    while(bb){
        int destination = __builtin_ctzll(bb);
        bb &= bb-1;
        addMove(pos,makeOrdinaryMove(i,destination,pos->board[destination],state,mvScore[8*pos->board[destination]|Rook]));
    }
}

static void genQueenMoves(Position *pos, int sq, int colorIndex, int state) {
    uint64_t bb = (rookAttacksFast(sq, pos->occupied) | bishopAttacksFast(sq, pos->occupied)) & ~pos->byColor[colorIndex];

    while (bb) {
        int destination = __builtin_ctzll(bb);
        bb &= bb - 1;

        addMove(pos, makeOrdinaryMove(sq, destination, pos->board[destination], state,
                           mvScore[8 * pos->board[destination] | Queen]));
    }
}

static void genKingMoves(Position* pos,int i, int colorIndex, int state){

    uint64_t bb = kingAttacks[i] & (~pos->byColor[colorIndex]);
    while(bb){
        int destination = __builtin_ctzll(bb);
        bb &= bb-1;
        addMove(pos,makeOrdinaryMove(i,destination,pos->board[destination],state,mvScore[8*pos->board[destination]|King]));
    }

    if (i == 4 && pos->KCastle && isVacant(pos->board[5]) && isVacant(pos->board[6]) &&
        !isAttacked(pos,4, true) && !isAttacked(pos,5, true) && !isAttacked(pos,6, true)){
        addMove(pos,makeOrdinaryMove(4, 6, pos->board[6], state,mvScore[8*pos->board[6]|King]));
    }
    if (i == 4 && pos->QCastle && isVacant(pos->board[3]) && isVacant(pos->board[2]) && isVacant(pos->board[1]) &&
        !isAttacked(pos,4, true) && !isAttacked(pos,3, true) && !isAttacked(pos,2, true)){
        addMove(pos,makeOrdinaryMove(4, 2, pos->board[2], state,mvScore[8*pos->board[2]|King]));
    }
    if (i == 60 && pos->kCastle && isVacant(pos->board[61]) && isVacant(pos->board[62]) &&
        !isAttacked(pos,60, false) && !isAttacked(pos,61, false) && !isAttacked(pos,62, false)){
        addMove(pos,makeOrdinaryMove(60, 62, pos->board[62], state,mvScore[8*pos->board[62]|King]));
    }
    if (i == 60 && pos->qCastle && isVacant(pos->board[59]) && isVacant(pos->board[58]) && isVacant(pos->board[57]) &&
        !isAttacked(pos,60, false) && !isAttacked(pos,59, false) && !isAttacked(pos,58, false)){
        addMove(pos,makeOrdinaryMove(60, 58, pos->board[58], state,mvScore[8*pos->board[58]|King]));
    }
}

void generatePLMoves(Position* pos){
    pos->moves[256*pos->currentDepth] = 0;
    // Stores all pseudo-legal moves in any given position in moves array
    int state = gameState(pos);
    int colorIndex = pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX;
    if(pos->whiteToMove) genPawnMovesWhite(pos,state);
    else genPawnMovesBlack(pos,state);

    uint64_t bb = pos->pieces[colorIndex][Knight];
    while(bb){
        int sq = __builtin_ctzll(bb);
        bb &= bb-1;
        genKnightMoves(pos,sq,colorIndex,state);
    }
    bb = pos->pieces[colorIndex][Bishop];

    while(bb){
        int sq = __builtin_ctzll(bb);
        bb &= bb-1;
        genBishopMoves(pos,sq,colorIndex,state);
    }
    bb = pos->pieces[colorIndex][Rook];

    while(bb){
        int sq = __builtin_ctzll(bb);
        bb &= bb-1;
        genRookMoves(pos,sq,colorIndex,state);
    }

    bb = pos->pieces[colorIndex][Queen];
    while(bb){
        int sq = __builtin_ctzll(bb);
        bb &= bb-1;
        genQueenMoves(pos,sq,colorIndex,state);
    }
    bb = pos->pieces[colorIndex][King];
    while(bb){
        int sq = __builtin_ctzll(bb);
        bb &= bb-1;
        genKingMoves(pos,sq,colorIndex,state);
    }
}

static void genKnightCaptures(Position* pos,int sq, int colorIndex, int state){
    uint64_t bb = knightAttacks[sq] & pos->byColor[colorIndex^1];
    while(bb){
        int destination = __builtin_ctzll(bb);
        bb &= bb-1;
        addMove(pos,makeOrdinaryMove(sq,destination,pos->board[destination],state,mvScore[8*pos->board[destination]|Knight]));
    }
}

static void genBishopCaptures(Position *pos,int i, int colorIndex, int state){
    uint64_t bb = bishopAttacksFast(i,pos->occupied) & pos->byColor[colorIndex ^ 1];
    while(bb){
        int destination = __builtin_ctzll(bb);
        bb &= bb-1;
        addMove(pos,makeOrdinaryMove(i,destination,pos->board[destination],state,mvScore[8*pos->board[destination]|Bishop]));
    }
}

static void genRookCaptures(Position *pos,int i, int colorIndex, int state){
    uint64_t bb = rookAttacksFast(i,pos->occupied) & pos->byColor[colorIndex ^ 1];
    while(bb){
        int destination = __builtin_ctzll(bb);
        bb &= bb-1;
        addMove(pos,makeOrdinaryMove(i,destination,pos->board[destination],state,mvScore[8*pos->board[destination]|Rook]));
    }
}

static void genQueenCaptures(Position *pos, int i,int colorIndex, int state){
    uint64_t bb = (rookAttacksFast(i, pos->occupied) | bishopAttacksFast(i, pos->occupied)) & pos->byColor[colorIndex ^ 1];

    while (bb) {
        int destination = __builtin_ctzll(bb);
        bb &= bb - 1;

        addMove(pos, makeOrdinaryMove(i, destination, pos->board[destination], state,
                           mvScore[8 * pos->board[destination] | Queen]));
    }
}

void genQuietQueenPromotionsWhite(Position* pos, int state) {
    uint64_t bb = (pos->pieces[WHITE_INDEX][Pawn] << 8) & ~pos->occupied;

    while (bb) {
        int sq = __builtin_ctzll(bb);
        bb &= bb - 1;

        if (sq > 55) {
            addMove(pos, make(sq - 8, sq, Queen | White, Vacant, state, 0,
                              mvScore[8 * Vacant | Pawn] +
                              ((uint64_t)PROMOTION_BONUS << 41)));
        }
    }
}

void genQuietQueenPromotionsBlack(Position* pos, int state) {
    uint64_t bb = (pos->pieces[BLACK_INDEX][Pawn] >> 8) & ~pos->occupied;

    while (bb) {
        int sq = __builtin_ctzll(bb);
        bb &= bb - 1;

        if (sq < 8) {
            addMove(pos, make(sq + 8, sq, Queen | Black, Vacant, state, 0,
                              mvScore[8 * Vacant | Pawn] +
                              ((uint64_t)PROMOTION_BONUS << 41)));
        }
    }
}

static void genKingCaptures(Position* pos,int i, int colorIndex, int state){
    uint64_t bb = kingAttacks[i] & pos->byColor[colorIndex^1];
    while(bb){
        int destination = __builtin_ctzll(bb);
        bb &= bb-1;
        addMove(pos,makeOrdinaryMove(i,destination,pos->board[destination],state,mvScore[8*pos->board[destination]|King]));
    }
}

void generatePLCaptures(Position* pos){
    pos->moves[256*pos->currentDepth] = 0;
    // Stores all pseudo-legal moves in any given position in moves array
    int state = gameState(pos);
    int colorIndex = pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX;

    if(pos->whiteToMove) genPawnCapturesWhite(pos,state);
    else genPawnCapturesBlack(pos,state);

    uint64_t bb = pos->pieces[colorIndex][Knight];
    while(bb){
        int sq = __builtin_ctzll(bb);
        bb &= bb-1;
        genKnightCaptures(pos,sq,colorIndex,state);
    }
    bb = pos->pieces[colorIndex][Bishop];
    while(bb){
        int sq = __builtin_ctzll(bb);
        bb &= bb-1;
        genBishopCaptures(pos,sq,colorIndex,state);
    }
    bb = pos->pieces[colorIndex][Rook];
    while(bb){
        int sq = __builtin_ctzll(bb);
        bb &= bb-1;
        genRookCaptures(pos,sq,colorIndex,state);
    }
    bb = pos->pieces[colorIndex][Queen];
    while(bb){
        int sq = __builtin_ctzll(bb);
        bb &= bb-1;
        genQueenCaptures(pos,sq,colorIndex,state);
    }
    bb = pos->pieces[colorIndex][King];
    while(bb){
        int sq = __builtin_ctzll(bb);
        bb &= bb-1;
        genKingCaptures(pos,sq,colorIndex,state);
    }
}

static void smallMove(Position* pos,uint64_t m)
{
    // ASSUMPTION : m is a pseudo-legal or legal move
    // 1. Save
    int p = pos->board[prev(m)];
    bool boolIsEnPassant = isEnPassant(m);

    // 2. Counters also works with pos->enPassant

    // 3. Main move
    pos->board[next(m)] = p;
    pos->board[prev(m)] = (Vacant);
    int pieceIndex = uncolor(p);
    int colorPiece = colorIndex(p);
    pos->pieces[colorPiece][pieceIndex] ^= (1ULL << next(m));
    pos->pieces[colorPiece][pieceIndex] ^= (1ULL << prev(m));

    // 4. Special moves

    // B. En passant
    if (boolIsEnPassant)
    {
        int delta = next(m) % 8 - prev(m) % 8;
        pos->board[prev(m) + delta] = (Vacant);
        pos->pieces[oppositeColorIndex(p)][Pawn] ^= (1ULL << (prev(m) + delta));
    } else if (!isVacant(captured(m))){
        pos->pieces[oppositeColorIndex(p)][uncolor(captured(m))] ^= (1ULL << next(m));
    }

    // C. Promotion
    if (isPawn(p) && (next(m) / 8 == 0 || next(m) / 8 == 7)){
        pos->board[next(m)] = promotion(m);
        pos->pieces[colorPiece][Pawn] ^= (1ULL << next(m));
        pos->pieces[colorPiece][uncolor(promotion(m))] ^= (1ULL << next(m));
    }

    // D. Castle

    else if (isKing(p)){
        if (next(m) == prev(m) + 2){
            // Kingside
            pos->board[prev(m) + 1] = pos->board[prev(m) + 3];
            pos->board[prev(m) + 3] = (Vacant);
            pos->pieces[colorPiece][Rook] ^= (1ULL << (prev(m) + 1));
            pos->pieces[colorPiece][Rook] ^= (1ULL << (prev(m) + 3));
        } else if (next(m) == prev(m) - 2){
            // Queenside
            pos->board[prev(m) - 1] = pos->board[prev(m) - 4];
            pos->board[prev(m) - 4] = (Vacant);
            pos->pieces[colorPiece][Rook] ^= (1ULL << (prev(m) - 1));
            pos->pieces[colorPiece][Rook] ^= (1ULL << (prev(m) - 4));
        }
    }

    // 5. Update castling rights and King Locations
    if (isKing(p)){
        if (isWhite(p)) pos->KSquare = next(m);
        else pos->kSquare = next(m);
    }

    incrAggregateBitboards(pos,m,p,colorIndex(p),boolIsEnPassant);
    // 6. End of turn
}

static void smallUnmove(Position* pos,uint64_t m)
{
    // ASSUMPTION : m is a pseudo-legal or legal move
    // 1. Save
    int p = pos->board[next(m)];
    bool boolIsEnPassant = isEnPassant(m);

    // 3. Main move
    pos->board[prev(m)] = p;
    pos->board[next(m)] = captured(m);
    int pieceIndex = uncolor(p);
    int colorPiece = colorIndex(p);
    pos->pieces[colorPiece][pieceIndex] ^= (1ULL << prev(m));
    pos->pieces[colorPiece][pieceIndex] ^= (1ULL << next(m));

    if (boolIsEnPassant){
        int delta = next(m) % 8 - prev(m) % 8;
        pos->board[next(m)] = Vacant;
        pos->pieces[oppositeColorIndex(p)][Pawn] ^= (1ULL << (prev(m) + delta));
        if (isWhite(p)){
            pos->board[prev(m) + delta] = Pawn | Black;
        } else {
            pos->board[prev(m) + delta] = Pawn | White;
        }
    } else if (!isVacant(captured(m))){
        pos->pieces[oppositeColorIndex(p)][uncolor(captured(m))] ^= (1ULL << next(m));
    }

    // 4. Special moves

    // C. Promotion
    if (!isVacant(promotion(m)))
    {
        pos->pieces[colorPiece][Pawn] ^= (1ULL << prev(m));
        pos->pieces[colorPiece][uncolor(promotion(m))] ^= (1ULL << prev(m));
        if (isWhite(p)){
            pos->board[prev(m)] = Pawn | White;
        } else {
            pos->board[prev(m)] = Pawn | Black;
        }
    }

    // D. Castle
    else if (isKing(p))
    {
        if (next(m) == prev(m) + 2)
        {
            // Kingside
            pos->board[prev(m) + 3] = pos->board[prev(m) + 1];
            pos->board[prev(m) + 1] = Vacant;
            pos->pieces[colorPiece][Rook] ^= (1ULL << (prev(m) + 3));
            pos->pieces[colorPiece][Rook] ^= (1ULL << (prev(m) + 1));
        }
        else if (next(m) == prev(m) - 2)
        {
            // Queenside
            pos->board[prev(m) - 4] = pos->board[prev(m) - 1];
            pos->board[prev(m) - 1] = Vacant;
            pos->pieces[colorPiece][Rook] ^= (1ULL << (prev(m) - 4));
            pos->pieces[colorPiece][Rook] ^= (1ULL << (prev(m) - 1));
        }
    }

    // 5. Update castling rights and King Locations
    if (isKing(p))
    {
        if (isWhite(p))
            pos->KSquare = prev(m);
        else
            pos->kSquare = prev(m);
    }

    incrAggregateBitboards(pos,m,p,colorIndex(p),boolIsEnPassant);
    // 6. End of turn
}

static bool pseudoLegalToLegal(Position* pos,uint64_t m){
    bool res;
    if (pos->whiteToMove){
        smallMove(pos,m);
        res = isAttacked(pos,pos->KSquare, true);
        smallUnmove(pos,m);
    } else {
        smallMove(pos,m);
        res = isAttacked(pos,pos->kSquare, false);
        smallUnmove(pos,m);
    }
    return !res;
}

bool hasLegalMove(Position* pos) {
    int base = 256 * pos->currentDepth;
    pos->moves[base] = 0;
    if (pos->whiteToMove) genPawnMovesWhite(pos, gameState(pos));
    else genPawnMovesBlack(pos, gameState(pos));
    int pawnMoves = (int)pos->moves[base];
    for (int i = 1; i <= pawnMoves; i++) {
        if (pseudoLegalToLegal(pos, pos->moves[base + i])) return true;
    }

    generatePLMoves(pos);
    int total = (int)pos->moves[base];
    for (int i = pawnMoves + 1; i <= total; i++) {
        if (pseudoLegalToLegal(pos, pos->moves[base + i])) return true;
    }
    return false;
}

void generateMoves(Position* pos){
    generatePLMoves(pos);
    int legalMoveCount = 0;
    int totalPLMoves = pos->moves[256 * pos->currentDepth];
    for (int i = 1; i <= totalPLMoves; i++){
        uint64_t m = pos->moves[i + pos->currentDepth * 256];
        if (pseudoLegalToLegal(pos,m)){
            legalMoveCount++;
            pos->moves[legalMoveCount + pos->currentDepth * 256] = m;
        }
    }
    pos->moves[256 * pos->currentDepth] = legalMoveCount;
}

static bool repetitionClaimPossible(const Position* pos, int first) {
    uint64_t seenLow = 0, seenHigh = 0;
    for (int i = pos->historyPly - 3; i >= first; i -= 2) {
        uint64_t hash = pos->hashHistory[i];
        uint64_t low = 1ULL << (hash & 63);
        uint64_t high = 1ULL << (hash >> 58);
        if ((seenLow & low) && (seenHigh & high)) return true;
        seenLow |= low;
        seenHigh |= high;
    }
    return false;
}

static bool hasDrawClaimByMove(Position* pos, bool legalMovesReady) {
    int first = pos->historyPly - pos->halfMove;
    if (first < pos->repetitionStart) first = pos->repetitionStart;
    bool checkFifty = pos->halfMove == 99;
    bool checkRepetition = pos->historyPly - first >= 7 && repetitionClaimPossible(pos, first);
    if (!checkFifty && !checkRepetition) return false;

    if (!legalMovesReady) generatePLMoves(pos);
    int base = 256 * pos->currentDepth;
    int count = (int)pos->moves[base];
    for (int i = 1; i <= count; i++) {
        uint64_t m = pos->moves[base + i];
        int piece = pos->board[prev(m)];
        if (isPawn(piece) || !isVacant(captured(m))) continue;
        if (checkRepetition) {
            uint64_t key = newHash(pos, m, piece);
            int matches = 0;
            for (int j = pos->historyPly - 3; j >= first; j -= 2) {
                if (pos->hashHistory[j] == key && ++matches == 2) {
                    if (legalMovesReady || pseudoLegalToLegal(pos, m)) return true;
                    break;
                }
            }
        }
        if (checkFifty && (legalMovesReady || pseudoLegalToLegal(pos, m))) {
            move(pos, m);
            pos->currentDepth++;
            bool eligible = hasLegalMove(pos);
            pos->currentDepth--;
            unmove(pos, m);
            if (eligible) return true;
        }
    }
    return false;
}

bool canClaimDrawByMove(Position* pos) {
    return hasDrawClaimByMove(pos, false);
}

PositionOutcome adjudicatePosition(Position* pos) {
    generateMoves(pos);
    if (!pos->moves[256 * pos->currentDepth]) {
        if (!isInCheck(pos)) return POSITION_DRAW;
        return pos->whiteToMove ? POSITION_BLACK_WINS : POSITION_WHITE_WINS;
    }
    if (hasInsufficientMaterial(pos) || pos->halfMove >= 100 || isThreefoldRepetition(pos) ||
        hasDrawClaimByMove(pos, true)) return POSITION_DRAW;
    return POSITION_ONGOING;
}

void generateCaptures(Position* pos){
    generatePLCaptures(pos);
    int legalCaptureCount = 0;
    int totalPLCaptures = pos->moves[256 * pos->currentDepth];
    for (int i = 1; i <= totalPLCaptures; i++){
        uint64_t m = pos->moves[i + pos->currentDepth * 256];
        if (pseudoLegalToLegal(pos,m)){
            legalCaptureCount++;
            pos->moves[legalCaptureCount + pos->currentDepth * 256] = m;
        }
    }
    pos->moves[256 * pos->currentDepth] = legalCaptureCount;
}

static void incrAggregateBitboards(Position* pos, uint64_t m,int p,int pieceColor,bool boolIsEnPassant){
    uint64_t fromTo = (1ULL << prev(m)) | (1ULL << next(m));

    /* Moving piece: remove it from one square, add it to the other. */
        pos->byColor[pieceColor] ^= fromTo;

    /* Remove/restore the captured piece. */
    if (boolIsEnPassant) {
        int delta = next(m) % 8 - prev(m) % 8;
        pos->byColor[oppositeColorIndex(p)] ^= 1ULL << (prev(m) + delta);
    }
    else if (!isVacant(captured(m))) {
        pos->byColor[oppositeColorIndex(p)] ^= 1ULL << next(m);
    }

    /* The rook also changes squares during castling. */
    if (isKing(p) && next(m) == prev(m) + 2) {
        pos->byColor[pieceColor] ^=
            (1ULL << (prev(m) + 1)) |
            (1ULL << (prev(m) + 3));
    }
    else if (isKing(p) && next(m) == prev(m) - 2) {
        pos->byColor[pieceColor] ^=
            (1ULL << (prev(m) - 1)) |
            (1ULL << (prev(m) - 4));
    }

    pos->occupied = pos->byColor[WHITE_INDEX] | pos->byColor[BLACK_INDEX];
}

void move(Position* pos,uint64_t m){
    // ASSUMPTION : m is a pseudo-legal or legal move
    // 1. Save
    int p = pos->board[prev(m)];
    bool isCapture = !isVacant(pos->board[next(m)]);
    bool boolIsEnPassant = isEnPassant(m);
    int pieceIndex = uncolor(p);
    int pieceColor = colorIndex(p);

    nnuePushMove(pos, m, p);
    applyMoveEvaluation(pos,m);

    pos->hashHistory[pos->historyPly] = pos->currentHash;
    pos->pawnKeyHistory[pos->historyPly] = pos->pawnKey;
    pos->historyPly++;
    pos->currentHash = newHash(pos,m,p);

    // Pawn-key update
    if (isPawn(p)) {
        int pawnIdx = (zobristIndex[p] - 1) * 64;
        pos->pawnKey ^= zobristRandom[prev(m) + pawnIdx];
        if (isVacant(promotion(m))) {
            pos->pawnKey ^= zobristRandom[next(m) + pawnIdx];
        }
    }

    if (boolIsEnPassant) {
        int delta = next(m) % 8 - prev(m) % 8;
        int epPawnIdx = (zobristIndex[Pawn | oppositeColor(p)] - 1) * 64;
        pos->pawnKey ^= zobristRandom[(prev(m) + delta) + epPawnIdx];
    } else if (!isVacant(captured(m)) && isPawn(captured(m))) {
        int capIdx = (zobristIndex[captured(m)] - 1) * 64;
        pos->pawnKey ^= zobristRandom[next(m) + capIdx];
    }

    // 2. Counters also works with pos->enPassant
    if (isPawn(p) || isCapture) pos->halfMove = 0;
    else pos->halfMove++;

    if (!pos->whiteToMove) pos->fullMove++;

    pos->enPassant = -1;

    // 3. Main move
    pos->board[next(m)] = p;
    pos->board[prev(m)] = (Vacant);
    pos->pieces[pieceColor][pieceIndex] ^= (1ULL << next(m));
    pos->pieces[pieceColor][pieceIndex] ^= (1ULL << prev(m));
    if(isCapture && !boolIsEnPassant){
        pos->pieces[oppositeColorIndex(p)][uncolor(captured(m))] ^= (1ULL << next(m));
    } else if (boolIsEnPassant){
        int delta = next(m) % 8 - prev(m) % 8;
        pos->board[prev(m) + delta] = (Vacant);
        pos->pieces[oppositeColorIndex(p)][Pawn] ^= (1ULL << (prev(m) + delta));
    }

    // 4. Special moves

    // A. Pawn double push
    if (isPawn(p) && (next(m) == prev(m) + 16 || next(m) == prev(m) - 16)){
        pos->enPassant = (next(m) + prev(m)) / 2;
    }

    // B. En passant : above

    // C. Promotion
    if (isPawn(p) && (next(m) / 8 == 0 || next(m) / 8 == 7)){
        pos->board[next(m)] = promotion(m);
        pos->pieces[pieceColor][Pawn] ^= (1ULL << next(m));
        pos->pieces[pieceColor][uncolor(promotion(m))] ^= (1ULL << next(m));
    }

    // D. Castle
    else if (isKing(p)){
        if (next(m) == prev(m) + 2){
            // Kingside
            pos->board[prev(m) + 1] = pos->board[prev(m) + 3];
            pos->board[prev(m) + 3] = (Vacant);
            pos->pieces[pieceColor][Rook] ^= (1ULL << (prev(m) + 1));
            pos->pieces[pieceColor][Rook] ^= (1ULL << (prev(m) + 3));
        }
        else if (next(m) == prev(m) - 2)
        {
            // Queenside
            pos->board[prev(m) - 1] = pos->board[prev(m) - 4];
            pos->board[prev(m) - 4] = (Vacant);
            pos->pieces[pieceColor][Rook] ^= (1ULL << (prev(m) - 1));
            pos->pieces[pieceColor][Rook] ^= (1ULL << (prev(m) - 4));
        }
    }

    // 5. Update castling rights and King Locations
    if (isKing(p) && isWhite(p)){
            pos->KSquare = next(m);
            if(pos->KCastle){
                pos->KCastle = false;
            }
            if(pos->QCastle){
                pos->QCastle = false;
            }
    } else if (isKing(p) && !isWhite(p)){
        pos->kSquare = next(m);
        if(pos->kCastle){
            pos->kCastle = false;
        }
        if(pos->qCastle){
            pos->qCastle = false;
        }
    }

    if ((prev(m) == 56 || next(m) == 56) && pos->qCastle){
        pos->qCastle = false;
    }
    if ((prev(m) == 63 || next(m) == 63) && pos->kCastle){
        pos->kCastle = false;
    }
    if ((prev(m) == 0 || next(m) == 0) && pos->QCastle){
        pos->QCastle = false;
    }
    if ((prev(m) == 7 || next(m) == 7) && pos->KCastle){
        pos->KCastle = false;
    }

    // 6. End of turn
    pos->whiteToMove = !pos->whiteToMove;

    incrAggregateBitboards(pos,m,p,pieceColor,boolIsEnPassant);
    if (pos->enPassant >= 0) pos->currentHash ^= enPassantHash(pos);
}

void unmove(Position* pos,uint64_t m){
    // ASSUMPTION : m is a pseudo-legal or legal move
    // 1. Save
    int p = pos->board[next(m)];
    bool boolIsEnPassant = isEnPassant(m);

    nnuePopMove(pos);
    undoMoveEvaluation(pos,m);

    pos->historyPly--;
    pos->currentHash = pos->hashHistory[pos->historyPly];
    pos->pawnKey = pos->pawnKeyHistory[pos->historyPly];

    // 2.
    pos->halfMove = hCount(m);
    if (pos->whiteToMove)
        pos->fullMove--;

    pos->enPassant = enPassantValue(m);

    // 3. Main move
    pos->board[prev(m)] = p;
    pos->board[next(m)] = captured(m);
    int pieceIndex = uncolor(p);
    int pieceColor = colorIndex(p);
    pos->pieces[pieceColor][pieceIndex] ^= (1ULL << next(m));
    pos->pieces[pieceColor][pieceIndex] ^= (1ULL << prev(m));
    if (boolIsEnPassant){
        int delta = next(m) % 8 - prev(m) % 8;
        pos->board[next(m)] = Vacant;
        pos->board[prev(m) + delta] = Pawn | oppositeColor(p);
        pos->pieces[oppositeColorIndex(p)][Pawn] ^= (1ULL << (prev(m) + delta));
    } else if (captured(m) != Vacant) {
        pos->pieces[oppositeColorIndex(p)][uncolor(captured(m))] ^= (1ULL << next(m));
    }

    // 4. Special moves

    // C. Promotion
    if (!isVacant(promotion(m))){
            pos->board[prev(m)] = Pawn | color(p);
            pos->pieces[colorIndex(p)][Pawn] ^= (1ULL << prev(m));
            pos->pieces[colorIndex(p)][pieceIndex] ^= (1ULL << prev(m));
    }

    // D. Castle
    else if (isKing(p))
    {
        if (next(m) == prev(m) + 2)
        {
            // Kingside
            pos->board[prev(m) + 3] = pos->board[prev(m) + 1];
            pos->board[prev(m) + 1] = Vacant;
            pos->pieces[pieceColor][Rook] ^= (1ULL << (prev(m) + 1));
            pos->pieces[pieceColor][Rook] ^= (1ULL << (prev(m) + 3));
        }
        else if (next(m) == prev(m) - 2)
        {
            // Queenside
            pos->board[prev(m) - 4] = pos->board[prev(m) - 1];
            pos->board[prev(m) - 1] = Vacant;
            pos->pieces[pieceColor][Rook] ^= (1ULL << (prev(m) - 1));
            pos->pieces[pieceColor][Rook] ^= (1ULL << (prev(m) - 4));
        }
    }

    // 5. Update castling rights and King Locations
    if (isKing(p) && isWhite(p)){
        pos->KSquare = prev(m);
    } else if (isKing(p) && !isWhite(p)){
        pos->kSquare = prev(m);
    }
    if(!pos->KCastle && KCas(m)){
        pos->KCastle = KCas(m);
    }
        if(!pos->QCastle && QCas(m)){
        pos->QCastle = QCas(m);
    }
        if(!pos->kCastle && kCas(m)){
        pos->kCastle = kCas(m);
    }
        if(!pos->qCastle && qCas(m)){
        pos->qCastle = qCas(m);
    }
    // 6. End of turn
    pos->whiteToMove = !pos->whiteToMove;
    incrAggregateBitboards(pos,m,p,pieceColor,boolIsEnPassant);
}

