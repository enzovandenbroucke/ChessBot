#include "Board.h"
#include "bots/v18t.h"
#include <inttypes.h>

__thread TTEntry* tt18;

static int failures, checks;
static const char *context;
#define CHECK(expr) do { checks++; if (!(expr)) { failures++; \
    if (failures <= 30) fprintf(stderr, "FAIL [%s] line %d: %s\n", context, __LINE__, #expr); \
} } while (0)

typedef struct { const char *name, *fen; uint64_t nodes[5]; } Fixture;
/* Reference: https://chessprogramming.org/Perft_Results */
static const Fixture fixtures[] = {
    {"start", START_FEN, {1,20,400,8902,197281}},
    {"kiwipete", "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1", {1,48,2039,97862,4085603}},
    {"rook endgame", "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1", {1,14,191,2812,43238}},
    {"promotions", "r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq - 0 1", {1,6,264,9467,422333}},
    {"tactical", "rnbq1k1r/pp1Pbppp/2p5/8/2B5/8/PPP1NnPP/RNBQK2R w KQ - 1 8", {1,44,1486,62379,2103487}},
    {"middlegame", "r4rk1/1pp1qppp/p1np1n2/2b1p1B1/2B1P1b1/P1NP1N2/1PP1QPPP/R4RK1 w - - 0 10", {1,46,2079,89890,3894594}}
};

static void load(Position *p, const char *fen) { initBoard(p, (char*)fen); }

static void consistent(Position *p) {
    uint64_t pieces[2][7] = {{0}}, colors[2] = {0};
    for (int sq=0; sq<64; sq++) if (!isVacant(p->board[sq])) {
        int c=colorIndex(p->board[sq]), t=uncolor(p->board[sq]);
        pieces[c][t] |= 1ULL << sq;
        colors[c] |= 1ULL << sq;
    }
    CHECK(memcmp(pieces,p->pieces,sizeof pieces)==0);
    CHECK(memcmp(colors,p->byColor,sizeof colors)==0);
    CHECK(p->occupied==(colors[0]|colors[1]));
    CHECK(p->currentHash==computeHash(p));
    CHECK(p->pawnKey==computePawnHash(p));
    int mg=p->mgEval, eg=p->egEval, phase=p->phase;
    recomputeEvaluation(p);
    CHECK(mg==p->mgEval && eg==p->egEval && phase==p->phase);
    p->mgEval=mg; p->egEval=eg; p->phase=phase;
}

static void restored(Position *p, Position *before) {
    char a[128], b[128]; boardToFen(p,a); boardToFen(before,b);
    CHECK(strcmp(a,b)==0);
    CHECK(memcmp(p->board,before->board,sizeof p->board)==0);
    CHECK(memcmp(p->pieces,before->pieces,sizeof p->pieces)==0);
    CHECK(memcmp(p->byColor,before->byColor,sizeof p->byColor)==0);
    CHECK(p->occupied==before->occupied);
    CHECK(p->KSquare==before->KSquare && p->kSquare==before->kSquare);
    CHECK(p->currentHash==before->currentHash && p->pawnKey==before->pawnKey);
    CHECK(p->historyPly==before->historyPly && p->currentDepth==before->currentDepth);
    CHECK(p->mgEval==before->mgEval && p->egEval==before->egEval && p->phase==before->phase);
    /* Scratch move buffers and history beyond historyPly are intentionally excluded. */
}

static uint64_t perft(Position *p, int depth, bool late) {
    if (!depth) return 1;
    if (late) generatePLMoves(p); else generateMoves(p);
    int start=p->currentDepth*256, count=(int)p->moves[start];
    uint64_t total=0;
    for (int i=1;i<=count;i++) {
        uint64_t m=p->moves[start+i];
        move(p,m); p->currentDepth++;
        if (!late || !canCaptureKing(p)) total+=perft(p,depth-1,late);
        unmove(p,m); p->currentDepth--;
    }
    return total;
}

static void encodings(void) {
    context="move encoding";
    for (int from=0;from<64;from++) for (int to=0;to<64;to++)
        for (int prom=Knight;prom<=Queen;prom++) {
            int state=15 | (43<<4) | (99<<11);
            uint64_t m=make(from,to,prom|White,Rook|Black,state,1,100ULL<<41);
            CHECK(prev(m)==from && next(m)==to);
            CHECK(promotion(m)==(prom|White) && captured(m)==(Rook|Black));
            CHECK(castlingRights(m)==15 && enPassantValue(m)==43 && hCount(m)==99);
            CHECK(isEnPassant(m));
            CHECK(toSmallMove(m)==(uint16_t)(from | (to<<6) | (prom<<12)));
        }
    context="TT mate score";
    CHECK(scoreFromTT(scoreToTT(INF-10,4),7)==INF-13);
    CHECK(scoreFromTT(scoreToTT(-INF+10,4),7)==-INF+13);
    CHECK(scoreFromTT(scoreToTT(125,4),7)==125);
}

static void special(Position *p, Position *saved, const char *name, const char *fen,
                    int from, int to, int promotionType, bool expected) {
    context=name; load(p,fen); *saved=*p;
    generateMoves(p);
    uint64_t found=0;
    for (int i=1;i<=(int)p->moves[0];i++) {
        uint64_t m=p->moves[i];
        if (prev(m)==from && next(m)==to && uncolor(promotion(m))==promotionType) found=m;
    }
    CHECK((found!=0)==expected);
    if (found) {
        move(p,found); consistent(p);
        CHECK(p->board[to]==(promotionType ? (promotionType | (saved->whiteToMove?White:Black)) : saved->board[from]));
        if (isEnPassant(found)) CHECK(isVacant(p->board[to+(saved->whiteToMove?-8:8)]));
        unmove(p,found); restored(p,saved);
    }
}

static bool playTestMove(Position* pos, int from, int to) {
    generateMoves(pos);
    for (int i = 1; i <= (int)pos->moves[0]; i++) {
        uint64_t m = pos->moves[i];
        if (prev(m) != from || next(m) != to) continue;
        move(pos, m);
        return true;
    }
    return false;
}

static void drawRegressions(Position* pos) {
    context = "twofold and claimable third occurrence";
    load(pos, "4k3/8/8/8/8/8/8/R3K3 w - - 0 1");
    const int cycle[][2] = {{4,5}, {60,61}, {5,4}, {61,60}};
    for (int i = 0; i < 7; ++i) {
        CHECK(playTestMove(pos, cycle[i % 4][0], cycle[i % 4][1]));
        if (i == 3) {
            CHECK(isRepetition(pos) && !isThreefoldRepetition(pos));
            CHECK(adjudicatePosition(pos) == POSITION_ONGOING);
        }
    }
    CHECK(!isThreefoldRepetition(pos));
    CHECK(adjudicatePosition(pos) == POSITION_DRAW);
    CHECK(pos->historyPly == 7);
    CHECK(playTestMove(pos, 61, 60));
    CHECK(isThreefoldRepetition(pos) && adjudicatePosition(pos) == POSITION_DRAW);

    context = "terminal positions and the draw clock";
    load(pos, "7k/6Q1/5K2/8/8/8/8/8 b - - 100 50");
    CHECK(adjudicatePosition(pos) == POSITION_WHITE_WINS);
    load(pos, "7k/8/8/8/8/8/8/K7 w - - 0 1");
    CHECK(adjudicatePosition(pos) == POSITION_DRAW);
    load(pos, "4k3/8/8/8/8/8/8/R3K3 w - - 98 50");
    CHECK(adjudicatePosition(pos) == POSITION_ONGOING);
    load(pos, "4k3/8/8/8/8/8/8/R3K3 w - - 99 50");
    CHECK(adjudicatePosition(pos) == POSITION_DRAW);
}

static void searchRegressions(Position* pos) {
    tt18 = calloc(TT_SIZE_THREADED, sizeof(TTEntry));
    context = "search table allocation";
    CHECK(tt18 != NULL);
    if (!tt18) return;
    resetSearchTables18();

    context = "mate at the fifty-move limit";
    load(pos, "7k/6Q1/5K2/8/8/8/8/8 b - - 100 50");
    pos->historyPly = 1;
    pos->startTime = get_real_time_ms();
    CHECK(search18(pos, 1, -INF, INF, true, 0, 0) == -INF);
    CHECK(quiescenceSearch18(pos, -INF, INF) == -INF);

    context = "twofold repetition draw inside search";
    load(pos, "4k3/8/8/8/8/8/8/R3K3 w - - 0 1");
    const int cycle[][2] = {{4,5}, {60,61}, {5,4}, {61,60}};
    for (int i = 0; i < 4; ++i) CHECK(playTestMove(pos, cycle[i][0], cycle[i][1]));
    pos->startTime = get_real_time_ms();
    CHECK(isRepetition(pos));
    CHECK(search18(pos, 1, -INF, INF, false, 0, 0) == 0);
    CHECK(quiescenceSearch18(pos, -INF, INF) == 0);

    context = "interrupted quiescence";
    load(pos, "4k3/8/8/3p4/4P3/8/8/4K3 w - - 0 1");
    pos->timeLimit = 0;
    pos->startTime = get_real_time_ms() - 100;
    pos->nodeCount = 2047;
    CHECK(quiescenceSearch18(pos, -INF, INF) == 0 && pos->stopSearch);
    CHECK(getEntry(tt18, ttSize18, pos->currentHash).key != pos->currentHash);
    CHECK(pos->historyPly == 0 && pos->currentDepth == 0);
    consistent(pos);

    context = "futility preserves the first legal move";
    load(pos, "k3r3/8/8/8/8/8/4N3/4K3 w - - 0 1");
    pos->startTime = get_real_time_ms();
    CHECK(search18(pos, 2, 1000, 1001, true, 0, 0) < 0);

    context = "SEE exact magnitude on multi-step exchanges";
    // RxQ (d1xd4) where black queen on d4 is defended by black pawn on e5: +900 - 500 = +400
    load(pos, "4k3/8/8/4p3/3q4/8/8/3RK3 w - - 0 1");
    generateMoves(pos);
    bool foundRxQ = false;
    for (int i = 1; i <= (int)pos->moves[0]; ++i) {
        uint64_t m = pos->moves[i];
        if (prev(m) == 3 && next(m) == 27) {
            CHECK(see(pos, m) == QUEEN_VALUE - ROOK_VALUE);
            foundRxQ = true;
        }
    }
    CHECK(foundRxQ);

    // QxN (d1xd4) defended by black rook on d8, recaptured by white bishop on b2: +300 - 900 + 500 = -100
    load(pos, "3rk3/8/8/8/3n4/8/1B6/3QK3 w - - 0 1");
    generateMoves(pos);
    bool foundQxN = false;
    for (int i = 1; i <= (int)pos->moves[0]; ++i) {
        uint64_t m = pos->moves[i];
        if (prev(m) == 3 && next(m) == 27) {
            CHECK(see(pos, m) == KNIGHT_VALUE - QUEEN_VALUE + ROOK_VALUE);
            foundQxN = true;
        }
    }
    CHECK(foundQxN);

    context = "SEE ignores an illegal pinned recapture (seeLegal)";
    load(pos, "4k3/4p3/3p4/8/8/8/3Q4/4R1K1 w - - 0 1");
    generateMoves(pos);
    bool found = false;
    for (int i = 1; i <= (int)pos->moves[0]; ++i) {
        uint64_t m = pos->moves[i];
        if (prev(m) != 11 || next(m) != 43) continue;
        CHECK(seeLegal(pos, m) == PAWN_VALUE);
        found = true;
    }
    CHECK(found);

    context = "TT aging replaces stale deep entries";
    clearTableSize(tt18, ttSize18);
    uint64_t k1 = 0x123456789ABCDEF0ULL;
    uint64_t k2 = k1 ^ (ttSize18 * 3ULL); // collides in same bucket
    addEntryGen(tt18, ttSize18, k1, 50, 123, 18, FLAG_EXACT, 1);
    CHECK(getEntry(tt18, ttSize18, k1).key == k1);
    // Same generation shallower entry should NOT evict deeper entry of another key
    addEntryGen(tt18, ttSize18, k2, 20, 456, 6, FLAG_EXACT, 1);
    CHECK(getEntry(tt18, ttSize18, k1).key == k1);
    // Newer generation shallower entry SHOULD evict stale entry
    addEntryGen(tt18, ttSize18, k2, 20, 456, 6, FLAG_EXACT, 2);
    CHECK(getEntry(tt18, ttSize18, k2).key == k2 && ttGen(getEntry(tt18, ttSize18, k2)) == 2);

    context = "signed history ordering resolution";
    load(pos, START_FEN);
    resetSearchTables18();
    QuietOrdering18 qo = {0, 0, 0, WHITE_INDEX, NULL};
    uint64_t mPos = makeOrdinaryMove(1, 18, Vacant, 0, 0);
    uint64_t mZero = makeOrdinaryMove(6, 21, Vacant, 0, 0);
    uint64_t mNeg = makeOrdinaryMove(12, 28, Vacant, 0, 0);
    historyTable18[WHITE_INDEX][1][18] = 16;    // small positive bonus
    historyTable18[WHITE_INDEX][6][21] = 0;     // untried
    historyTable18[WHITE_INDEX][12][28] = -200; // negative malus
    CHECK(scoreQuietMove18(pos, mPos, qo) > scoreQuietMove18(pos, mZero, qo));
    CHECK(scoreQuietMove18(pos, mZero, qo) > scoreQuietMove18(pos, mNeg, qo));

    free(tt18);
    tt18 = NULL;
}

static void hashAndBookRegressions(Position* pos) {
    context = "pinned en passant and repetition identity";
    load(pos, "k3r3/8/8/3pP3/8/8/8/4K3 w - d6 0 2");
    uint64_t positionKey = pos->currentHash;
    uint64_t bookKey = polyglotHash(pos);
    load(pos, "k3r3/8/8/3pP3/8/8/8/4K3 w - - 0 2");
    CHECK(pos->currentHash == positionKey);
    CHECK(polyglotHash(pos) != bookKey);

    context = "legal en passant and the null-move key";
    load(pos, "4k3/8/8/3pP3/8/8/8/4K3 w - d6 0 2");
    positionKey = pos->currentHash;
    CHECK(enPassantHash(pos) != 0);
    NullMoveState state;
    makeNullMove(pos, &state);
    CHECK(pos->currentHash == computeHash(pos) && pos->repetitionStart == 1);
    unmakeNullMove(pos, &state);
    CHECK(pos->currentHash == positionKey && pos->repetitionStart == 0);

    context = "Polyglot castling";
    load(pos, "r3k2r/8/8/8/8/8/8/R3K2R w KQkq - 0 1");
    PolyglotEntry entry = {polyglotHash(pos), (4 << 6) | 7, 1, 0};
    bookEntries = &entry;
    bookSize = 1;
    uint64_t m = makeFromOpeningMove(pos);
    CHECK(m && prev(m) == 4 && next(m) == 6);
    entry.move = 4 << 6;
    m = makeFromOpeningMove(pos);
    CHECK(m && prev(m) == 4 && next(m) == 2);
    load(pos, "r3k2r/8/8/8/8/8/8/R3K2R b KQkq - 0 1");
    entry.key = polyglotHash(pos);
    entry.move = (60 << 6) | 63;
    m = makeFromOpeningMove(pos);
    CHECK(m && prev(m) == 60 && next(m) == 62);
    entry.move = (60 << 6) | 56;
    m = makeFromOpeningMove(pos);
    CHECK(m && prev(m) == 60 && next(m) == 58);
    bookEntries = NULL;
    bookSize = 0;
}

static void checkNnueTree(Position* pos, int depth) {
    int inc = nnueEvaluate(pos);
    int ref = nnueEvaluateScalar(pos);
    CHECK(inc == ref);
    if ((pos->byColor[WHITE_INDEX] & (pos->byColor[WHITE_INDEX] - 1)) != 0 &&
        (pos->byColor[BLACK_INDEX] & (pos->byColor[BLACK_INDEX] - 1)) != 0) {
        CHECK(evalNew(pos) == ref);
    }
    if (depth <= 0) return;

    generateMoves(pos);
    int base = pos->currentDepth * 256;
    int count = (int)pos->moves[base];
    int step = (depth >= 2 && count > 12) ? (count / 8) : 1;
    if (step < 1) step = 1;
    for (int i = 1; i <= count; i += step) {
        uint64_t m = pos->moves[base + i];
        move(pos, m);
        pos->currentDepth++;
        checkNnueTree(pos, depth - 1);
        unmove(pos, m);
        pos->currentDepth--;
        CHECK(nnueEvaluate(pos) == ref);
    }
}

static uint8_t* makeSyntheticNnueBlob(size_t totalBytes, int numInputs, int hidden, int outBuckets, uint32_t seed) {
    uint8_t* blob = calloc(1, totalBytes);
    if (!blob) return NULL;
    uint32_t rng = seed;
    size_t off = 0;
    for (int i = 0; i < numInputs * hidden; i++) {
        rng = 1664525u * rng + 1013904223u;
        int16_t v = (int16_t)((int)(rng >> 24) - 128);
        blob[off++] = (uint8_t)(v & 0xFF);
        blob[off++] = (uint8_t)((v >> 8) & 0xFF);
    }
    for (int i = 0; i < hidden; i++) {
        rng = 1664525u * rng + 1013904223u;
        int16_t v = (int16_t)((int)((rng >> 25) & 0x7F) - 32);
        blob[off++] = (uint8_t)(v & 0xFF);
        blob[off++] = (uint8_t)((v >> 8) & 0xFF);
    }
    for (int i = 0; i < outBuckets * 2 * hidden; i++) {
        rng = 1664525u * rng + 1013904223u;
        int16_t v = (int16_t)((int)((rng >> 24) % 253) - 126);
        blob[off++] = (uint8_t)(v & 0xFF);
        blob[off++] = (uint8_t)((v >> 8) & 0xFF);
    }
    for (int b = 0; b < outBuckets; b++) {
        int16_t outB = (int16_t)(420 - b * 95);
        blob[off++] = (uint8_t)(outB & 0xFF);
        blob[off++] = (uint8_t)((outB >> 8) & 0xFF);
    }
    CHECK(off == totalBytes);
    return blob;
}

static void nnueRegressions(Position* pos) {
    /* --- NNUE v1: (768 -> 512)x2 -> 1 --- */
    context = "NNUE v1 lazy accumulator & SCReLU AVX2";
    uint8_t* blobV1 = makeSyntheticNnueBlob(NNUE_V1_RAW_BYTES, NNUE_BASE_INPUTS, NNUE_V1_HIDDEN, 1, 0xC0FFEE17u);
    CHECK(blobV1 != NULL);
    if (!blobV1) return;

    CHECK(nnueLoadBuffer(blobV1, NNUE_V1_RAW_BYTES));
    CHECK(nnueIsLoaded() && g_nnueActive && nnueVersion() == 1);

    /* Symmetry check: mirrored color-swapped positions must yield identical STM eval. */
    load(pos, "4k3/8/8/8/8/8/4P3/4K3 w - - 0 1");
    int symW = nnueEvaluate(pos);
    CHECK(symW == nnueEvaluateScalar(pos));
    load(pos, "4k3/4p3/8/8/8/8/8/4K3 b - - 0 1");
    int symB = nnueEvaluate(pos);
    CHECK(symB == nnueEvaluateScalar(pos));
    CHECK(symW == symB);

    const char* fens[] = {
        START_FEN,
        "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
        "4k3/8/8/3pP3/8/8/8/4K3 w - d6 0 2",
        "4k3/P7/8/8/8/8/p7/1R2K3 w - - 0 1"
    };
    for (size_t f = 0; f < sizeof(fens) / sizeof(fens[0]); f++) {
        load(pos, fens[f]);
        nnueRefresh(pos);
        checkNnueTree(pos, 2);

        NullMoveState nms;
        makeNullMove(pos, &nms);
        CHECK(nnueEvaluate(pos) == nnueEvaluateScalar(pos));
        unmakeNullMove(pos, &nms);
        CHECK(nnueEvaluate(pos) == nnueEvaluateScalar(pos));
    }

    /* Stack wrap-around (> NNUE_STACK_SIZE consecutive game moves without unmove). */
    load(pos, START_FEN);
    nnueRefresh(pos);
    uint32_t seed = 98765u;
    for (int ply = 0; ply < NNUE_STACK_SIZE + 10; ply++) {
        pos->currentDepth = 0;
        generateMoves(pos);
        int n = (int)pos->moves[0];
        if (!n) break;
        seed = 1664525u * seed + 1013904223u;
        move(pos, pos->moves[1 + (seed % (uint32_t)n)]);
        if (ply % 9 == 0 || ply >= NNUE_STACK_SIZE - 2) {
            CHECK(nnueEvaluate(pos) == nnueEvaluateScalar(pos));
        }
    }

    /* Endgame mop-up fallback for bare-king positions under NNUE. */
    load(pos, "4k3/8/8/8/8/8/8/4K2Q w - - 0 1");
    int kqCenter = evalNew(pos);
    load(pos, "k7/8/2K5/8/8/8/8/7Q w - - 0 1");
    int kqCorner = evalNew(pos);
    CHECK(kqCenter > 700 && kqCorner > kqCenter);
    load(pos, "4k2r/8/8/8/8/8/8/4K3 w - - 0 1");
    CHECK(evalNew(pos) < -400);
    load(pos, "4k3/8/8/8/8/8/4P3/4K2R w - - 0 1");
    CHECK(evalNew(pos) > 500);
    free(blobV1);

    /* --- NNUE v2: (768x4hm -> 768)x2 -> 8 --- */
    context = "NNUE v2 king buckets, horizontal mirroring & 8 output buckets";
    uint8_t* blobV2 = makeSyntheticNnueBlob(NNUE_V2_RAW_BYTES, NNUE_V2_INPUTS, NNUE_V2_HIDDEN, NNUE_V2_OUT_BUCKETS, 0xBEEF2026u);
    CHECK(blobV2 != NULL);
    if (!blobV2) return;

    CHECK(nnueLoadBuffer(blobV2, NNUE_V2_RAW_BYTES));
    CHECK(nnueIsLoaded() && g_nnueActive && g_nnueMirrored && nnueVersion() == 2);

    /* Horizontal mirror symmetry: mirroring a..h <-> h..a must yield identical v2 eval! */
    load(pos, "r3k2r/pppq1ppp/2np1n2/4p3/2B1P3/2NP1N2/PPP2PPP/R2Q1RK1 w kq - 0 1");
    int leftEval = nnueEvaluate(pos);
    CHECK(leftEval == nnueEvaluateScalar(pos));
    load(pos, "r2k3r/ppp1qppp/2n1pn2/3p4/3P1B2/2N1PN2/PPP2PPP/1KR1Q2R w kq - 0 1");
    int rightEval = nnueEvaluate(pos);
    CHECK(rightEval == nnueEvaluateScalar(pos));
    CHECK(leftEval == rightEval);

    /* Vertical + color-swap symmetry on v2. */
    load(pos, "r3k2r/8/8/8/8/8/4P3/R3K2R w KQkq - 0 1");
    int v2W = nnueEvaluate(pos);
    load(pos, "r3k2r/4p3/8/8/8/8/8/R3K2R b KQkq - 0 1");
    int v2B = nnueEvaluate(pos);
    CHECK(v2W == v2B);

    /* Incremental vs fresh across castling (bucket crossing!), king walks across d/e & rank 2/3, ep, promos. */
    const char* v2Fens[] = {
        "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1",
        "4k3/3p4/8/8/3PK3/8/3P4/8 w - - 0 1",
        "r3k2r/8/8/3pP3/8/8/8/R3K2R w KQkq d6 0 2"
    };
    for (size_t f = 0; f < sizeof(v2Fens) / sizeof(v2Fens[0]); f++) {
        load(pos, v2Fens[f]);
        nnueRefresh(pos);
        checkNnueTree(pos, 2);
    }

    /* Disabling and unloading cleanly restore HCE. */
    load(pos, START_FEN);
    nnueSetEnabled(false);
    CHECK(!g_nnueActive && evalNew(pos) == evalNewHCE(pos));
    nnueSetEnabled(true);
    CHECK(g_nnueActive && evalNew(pos) == nnueEvaluateScalar(pos));
    nnueUnload();
    CHECK(!nnueIsLoaded() && !g_nnueActive && nnueVersion() == 0 && evalNew(pos) == evalNewHCE(pos));

    free(blobV2);
}

int main(int argc, char **argv) {
    bool extended=argc==2 && strcmp(argv[1],"--extended")==0;
    if (argc>1 && !extended) { fprintf(stderr,"Usage: engine-tests [--extended]\n"); return 2; }
    Position *p=calloc(1,sizeof *p), *saved=calloc(1,sizeof *saved);
    if (!p || !saved) { free(p); free(saved); return 2; }
    encodings();
    for (size_t f=0;f<sizeof fixtures/sizeof fixtures[0];f++) {
        context=fixtures[f].name; load(p,fixtures[f].fen); *saved=*p;
        char fen[128]; boardToFen(p,fen); CHECK(strcmp(fen,fixtures[f].fen)==0);
        consistent(p); generateMoves(p); restored(p,saved);
        int count=(int)p->moves[0];
        for (int i=1;i<=count;i++) {
            uint64_t m=p->moves[i]; move(p,m); consistent(p);
            unmove(p,m); restored(p,saved);
        }
        for (int depth=0;depth<=(extended?4:3);depth++) for (int late=0;late<2;late++) {
            load(p,fixtures[f].fen); uint64_t n=perft(p,depth,late!=0);
            if(n!=fixtures[f].nodes[depth]) fprintf(stderr,"%s depth %d late=%d expected=%" PRIu64 " actual=%" PRIu64 "\n",context,depth,late,fixtures[f].nodes[depth],n);
            CHECK(n==fixtures[f].nodes[depth]); restored(p,saved);
        }
        printf("Checked %s\n",context);
    }
    special(p,saved,"white castle","r3k2r/8/8/8/8/8/8/R3K2R w KQkq - 0 1",4,6,0,true);
    special(p,saved,"black castle","r3k2r/8/8/8/8/8/8/R3K2R b KQkq - 0 1",60,58,0,true);
    special(p,saved,"castle through check","k4r2/8/8/8/8/8/8/4K2R w K - 0 1",4,6,0,false);
    special(p,saved,"white en passant","4k3/8/8/3pP3/8/8/8/4K3 w - d6 0 2",36,43,0,true);
    special(p,saved,"black en passant","4k3/8/8/8/3Pp3/8/8/4K3 b - d3 0 2",28,19,0,true);
    special(p,saved,"pinned en passant","k3r3/8/8/3pP3/8/8/8/4K3 w - d6 0 2",36,43,0,false);
    for (int t=Knight;t<=Queen;t++) {
        special(p,saved,"white promotion","4k3/P7/8/8/8/8/8/4K3 w - - 0 1",48,56,t,true);
        special(p,saved,"black capture promotion","4k3/8/8/8/8/8/p7/1R2K3 b - - 0 1",8,1,t,true);
    }
    context="checkmate";
    load(p,"7k/6Q1/5K2/8/8/8/8/8 b - - 0 1");
    generateMoves(p); CHECK(p->moves[0]==0 && isInCheck(p));
    context="stalemate";
    load(p,"7k/5Q2/5K2/8/8/8/8/8 b - - 0 1");
    generateMoves(p); CHECK(p->moves[0]==0 && !isInCheck(p));
    context="deterministic game rollback";
    load(p,START_FEN); *saved=*p;
    uint64_t played[96]; int length=0;
    uint32_t seed=12345;
    for (;length<96;length++) {
        generateMoves(p); int n=(int)p->moves[0];
        if (!n) break;
        seed=1664525u*seed+1013904223u;
        played[length]=p->moves[1+seed%(uint32_t)n];
        move(p,played[length]); consistent(p);
    }
    while (length) { unmove(p,played[--length]); consistent(p); }
    restored(p,saved);
    hashAndBookRegressions(p);
    drawRegressions(p);
    searchRegressions(p);
    nnueRegressions(p);
    free(p); free(saved);
    printf("%d checks, %d failures (%s)\n",checks,failures,extended?"extended":"quick");
    return failures ? 1 : 0;
}
