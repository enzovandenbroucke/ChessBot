#ifndef TYPES_H
#define TYPES_H

#include <assert.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <ctype.h>

#include "Piece.h"
#include "Move.h"
#include "Data.h"

#define MAX_DEPTH 64
#define BONUS_CASTLE 40
#define BONUS_CASTLING_RIGHT 15
#define WHITE_INDEX 0
#define BLACK_INDEX 1
#define FIRST_ROW 0xFFULL
#define FIRST_COLUMN 0x101010101010101ULL

#define MAX_MOVES 218
#define START_FEN "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1"

#define FLAG_EXACT 0 // Exact score (found between alpha and beta)
#define FLAG_ALPHA 1 // Upper limit (bad node, fail-low)
#define FLAG_BETA  2 // Lower limit (provoked a beta-cutoff, fail-high)
#define TT_SIZE 0x800000
#define TT_SIZE_THREADED 0x200000
#define TT_UNKNOWN_SCORE 200000

#define ROOK_MOVES_SIZE 102400
#define BISHOP_MOVES_SIZE 5248
#define TIME_TO_THINK 100 //100ms

#define INF 300000
#define MATE_THRESHOLD (INF - MAX_DEPTH)

/*
 * Modern SCReLU NNUE parameters (Bullet compatible).
 * Supports both:
 *   - v1: (768 -> 512)x2 -> 1           (Chess768)
 *   - v2: (768x4hm -> 768)x2 -> 8       (ChessBucketsMirrored + MaterialCount<8>)
 */
#define NNUE_BASE_INPUTS     768
#define NNUE_V1_HIDDEN       512
#define NNUE_V2_INPUT_BUCKETS 4
#define NNUE_V2_INPUTS       (NNUE_BASE_INPUTS * NNUE_V2_INPUT_BUCKETS) /* 3072 */
#define NNUE_V2_HIDDEN       768
#define NNUE_V2_OUT_BUCKETS  8
#define NNUE_MAX_HIDDEN      NNUE_V2_HIDDEN
#define NNUE_QA              255
#define NNUE_QB              64
#define NNUE_SCALE           400
#define NNUE_STACK_SIZE      (MAX_DEPTH + 8)

typedef struct {
    int16_t subW[2];
    int16_t addW[2];
    int16_t subB[2];
    int16_t addB[2];
    uint8_t numSub;
    uint8_t numAdd;
    bool needRefresh[2]; /* Per-perspective refresh trigger on king bucket/mirror crossing */
} NNUEDelta;

typedef struct __attribute__((aligned(32))) {
    int16_t acc[2][NNUE_MAX_HIDDEN]; /* [WHITE_INDEX / BLACK_INDEX][hidden] */
    NNUEDelta delta;
    bool computed[2];
} NNUEAccumulator;

// Cross-platform real-time measurement in milliseconds
#if defined(__EMSCRIPTEN__)
    #include <emscripten/emscripten.h>
    static inline uint64_t get_real_time_ms() {
        return (uint64_t)emscripten_get_now();
    }
#elif defined(_WIN32)
    #include <windows.h>
    static inline uint64_t get_real_time_ms() {
        static LARGE_INTEGER freq = {0};
        if (__builtin_expect(freq.QuadPart == 0, 0)) {
            QueryPerformanceFrequency(&freq);
        }
        LARGE_INTEGER counter;
        QueryPerformanceCounter(&counter);
        uint64_t f = (uint64_t)freq.QuadPart;
        uint64_t c = (uint64_t)counter.QuadPart;
        return (c / f) * 1000ULL + ((c % f) * 1000ULL) / f;
    }
#else
    #include <time.h>
    static inline uint64_t get_real_time_ms() {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (uint64_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
    }
#endif

#pragma pack(push, 1)
struct TTEntry {
    uint64_t key;
    int32_t eval;
    uint16_t bestResponse;
    uint8_t depth;
    uint8_t flag;
};
#pragma pack(pop)

#pragma pack(push, 1)
typedef struct {
    uint64_t key;
    uint16_t move;
    uint16_t weight;
    uint32_t learn;
} PolyglotEntry;
#pragma pack(pop)

typedef struct TTEntry TTEntry;

struct Position {
    // --- MOVE STORAGE ---
    uint64_t moves[256 * MAX_DEPTH];
    uint64_t hashHistory[2048];
    uint64_t pawnKeyHistory[2048];

    // --- BOARD STATE ---
    int board[64];                        // Mailbox (simplicity)
    uint64_t pieces[2][7];               // Bitboards [color][type]
    uint64_t byColor[2];                 // Aggregates per color
    uint64_t occupied;                    // All pieces

    // --- HASH / SEARCH ---
    uint64_t currentHash;
    int historyPly, currentDepth;
    int repetitionStart;
    uint64_t pawnKey;

    // --- EVAL ---
    int mgEval, egEval, phase;
    int nnuePly;
    NNUEAccumulator nnueStack[NNUE_STACK_SIZE];

    // --- GAME STATE ---
    int halfMove, fullMove, enPassant;
    int KSquare, kSquare;
    bool whiteToMove;
    bool KCastle, QCastle, kCastle, qCastle;

    // --- ENGINE STATE ---
    bool inBook, stopSearch, infiniteSearch, fixedTime;
    uint64_t nodeCount, nodeLimit;
    int maxSearchDepth, movesToGo;
    uint64_t moveOverhead;
    uint64_t timeLimit, startTime;
    uint64_t targetTime, maxTime;
    bool (*pollStop)(void);
};

typedef struct Position Position;

typedef struct {
    int prevEP;
    int prevRepetitionStart;
    uint64_t prevHash;
} NullMoveState;

typedef struct {
    uint64_t key;
    int16_t mgScore;
    int16_t egScore;
    uint8_t passedPawns; // Reserved file mask for passed pawns
} PawnEntry;

#endif
