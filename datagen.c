/*
 * Multi-threaded self-play NNUE data generator for ChessBot.
 *
 * Plays fast self-play games using ChessBot v18 (with the currently loaded NNUE
 * network or HCE), filters quiet non-check positions, annotates every kept
 * position with BOTH the search score and the true game WDL outcome, and writes
 * directly to Bullet's 32-byte binary `ChessBoard` format (`.data`).
 *
 * Build:
 *   .\bitboards\build.ps1 -Target datagen -Native
 *
 * Example (8 threads, 25M positions, 5000 nodes/move):
 *   .\bitboards\build\Release\datagen.exe `
 *       --eval bitboards/resources/nnue.bin `
 *       --output bitboards/nnue/data/selfplay_v18.data `
 *       --positions 25000000 --threads 8 --nodes 5000
 *
 * Press Ctrl-C at any time for a clean shutdown that flushes all buffered games.
 */

#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "Board.h"
#include "NNUE.h"
#include "Paths.h"

/* Capture the last completed iteration score & depth cleanly from v18t.h */
static __thread int dg_lastScore = 0;
static __thread int dg_lastDepth = 0;

#define CHESSBOT_SEARCH_ITERATION(d) (dg_lastDepth = (d))
#define CHESSBOT_SEARCH_SCORE(s)     (dg_lastScore = (s))

#include "bots/v18t.h"

__thread TTEntry* tt18 = NULL;

/* Bullet 32-byte ChessBoard layout (must match extract_lichess.py & bulletformat 1.8). */
typedef struct __attribute__((packed)) {
    uint64_t occ;
    uint8_t  pcs[16];
    int16_t  score;
    uint8_t  result;   /* 0 = STM loss, 1 = draw, 2 = STM win */
    uint8_t  ksq;      /* STM king square (STM perspective) */
    uint8_t  opp_ksq;  /* NTM king square (NTM perspective) */
    uint8_t  extra[3];
} BulletRecord;

_Static_assert(sizeof(BulletRecord) == 32, "BulletRecord must be exactly 32 bytes");

typedef struct {
    BulletRecord rec;
    bool whiteToMove;
} StagedSample;

/* Fast per-thread PRNG (SplitMix64 + xoshiro256**) */
typedef struct {
    uint64_t s[4];
} RngState;

static inline uint64_t splitmix64(uint64_t* x) {
    uint64_t z = (*x += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline void rngSeed(RngState* rng, uint64_t seed) {
    for (int i = 0; i < 4; i++) rng->s[i] = splitmix64(&seed);
}

static inline uint64_t rotl64(uint64_t x, int k) {
    return (x << k) | (x >> (64 - k));
}

static inline uint64_t rngNext(RngState* rng) {
    const uint64_t result = rotl64(rng->s[1] * 5, 7) * 9;
    const uint64_t t = rng->s[1] << 17;
    rng->s[2] ^= rng->s[0];
    rng->s[3] ^= rng->s[1];
    rng->s[1] ^= rng->s[2];
    rng->s[0] ^= rng->s[3];
    rng->s[2] ^= t;
    rng->s[3] = rotl64(rng->s[3], 45);
    return result;
}

typedef struct {
    char evalFile[512];
    char outputFile[512];
    char openingsFile[512];
    uint64_t targetPositions;
    int threads;
    uint64_t nodesPerMove;
    int maxDepth;
    int randomPlies;
    int maxScoreCp;
    int winAdjCp;
    int winAdjPlies;
    int drawAdjCp;
    int drawAdjPlies;
    int drawAdjMinPly;
    int hashMbPerThread;
    uint64_t seed;
    bool append;
} DatagenConfig;

typedef struct {
    DatagenConfig cfg;
    char** openings;
    size_t numOpenings;
    FILE* outFp;
    pthread_mutex_t writeLock;

    atomic_uint_fast64_t totalPositions;
    atomic_uint_fast64_t totalGames;
    atomic_uint_fast64_t whiteWins;
    atomic_uint_fast64_t blackWins;
    atomic_uint_fast64_t draws;
    atomic_uint_fast64_t totalPlies;
    atomic_bool stopRequested;
} DatagenContext;

static DatagenContext* g_activeCtx = NULL;

static void handleSigInt(int sig) {
    (void)sig;
    if (g_activeCtx) {
        atomic_store(&g_activeCtx->stopRequested, true);
    }
}

static inline bool hasBareKingLocal(const Position* pos) {
    uint64_t wNonKing = pos->byColor[WHITE_INDEX] & ~pos->pieces[WHITE_INDEX][King];
    uint64_t bNonKing = pos->byColor[BLACK_INDEX] & ~pos->pieces[BLACK_INDEX][King];
    return (wNonKing == 0) || (bNonKing == 0);
}

static void packBulletRecord(const Position* pos, int scoreStm, BulletRecord* out) {
    memset(out, 0, sizeof(*out));
    const bool stmWhite = pos->whiteToMove;
    const int flip = stmWhite ? 0 : 56;

    uint64_t occ = 0;
    uint64_t origOcc = pos->occupied;
    while (origOcc) {
        int sq = __builtin_ctzll(origOcc);
        origOcc &= origOcc - 1;
        occ |= 1ULL << (sq ^ flip);
    }
    out->occ = occ;

    /* Bullet reads 4-bit nibbles in ascending bit order of `occ`. */
    uint64_t tmp = occ;
    int idx = 0;
    while (tmp) {
        int relSq = __builtin_ctzll(tmp);
        tmp &= tmp - 1;
        int origSq = relSq ^ flip;
        int piece = pos->board[origSq];
        int pt = uncolor(piece) - 1;
        int relColor = (isWhite(piece) == stmWhite) ? 0 : 1;
        uint8_t nib = (uint8_t)((relColor << 3) | pt);
        if (idx & 1) {
            out->pcs[idx >> 1] |= (uint8_t)(nib << 4);
        } else {
            out->pcs[idx >> 1] = nib;
        }
        idx++;
    }

    if (scoreStm > 32000) scoreStm = 32000;
    if (scoreStm < -32000) scoreStm = -32000;
    out->score = (int16_t)scoreStm;
    out->result = 1; /* Patched to true game WDL at end of game. */
    out->ksq = (uint8_t)((stmWhite ? pos->KSquare : pos->kSquare) ^ flip);
    out->opp_ksq = (uint8_t)((stmWhite ? pos->kSquare : pos->KSquare) ^ (stmWhite ? 56 : 0));
}

static bool loadOpeningsFile(const char* path, char*** outList, size_t* outCount) {
    FILE* f = fopen(path, "r");
    if (!f) return false;

    size_t cap = 1024;
    size_t count = 0;
    char** list = malloc(cap * sizeof(char*));
    if (!list) {
        fclose(f);
        return false;
    }

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char* p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;

        /* Normalize EPD (4 fields) to 6-field FEN if needed. */
        char fen[256];
        char f1[128], f2[16], f3[16], f4[16], f5[16], f6[16];
        int n = sscanf(p, "%127s %15s %15s %15s %15s %15s", f1, f2, f3, f4, f5, f6);
        if (n < 4) continue;
        if (n >= 6) {
            snprintf(fen, sizeof(fen), "%s %s %s %s %s %s", f1, f2, f3, f4, f5, f6);
        } else {
            snprintf(fen, sizeof(fen), "%s %s %s %s 0 1", f1, f2, f3, f4);
        }

        if (count == cap) {
            cap *= 2;
            char** grown = realloc(list, cap * sizeof(char*));
            if (!grown) break;
            list = grown;
        }
        list[count] = strdup(fen);
        if (!list[count]) break;
        count++;
    }
    fclose(f);

    if (count == 0) {
        free(list);
        return false;
    }
    *outList = list;
    *outCount = count;
    return true;
}

static bool allocThreadTT(int mb) {
    if (mb < 1) mb = 1;
    uint64_t bytes = (uint64_t)mb * 1024ULL * 1024ULL;
    uint64_t maxEntries = bytes / sizeof(TTEntry);
    uint64_t entries = 1;
    while ((entries << 1) <= maxEntries) entries <<= 1;
    tt18 = calloc(entries, sizeof(TTEntry));
    if (!tt18) return false;
    ttSize18 = entries;
    return true;
}

static bool initRandomOpening(Position* pos, const DatagenContext* ctx, RngState* rng) {
    for (int attempt = 0; attempt < 32; attempt++) {
        const char* startFen = START_FEN;
        if (ctx->numOpenings > 0) {
            startFen = ctx->openings[rngNext(rng) % ctx->numOpenings];
        }
        initBoard(pos, (char*)startFen);
        pos->inBook = false;

        /* Alternate N and N+1 random plies (50/50) so both sides get diverse setups. */
        int plies = ctx->cfg.randomPlies;
        if (plies > 0 && (rngNext(rng) & 1ULL)) plies++;

        bool ok = true;
        for (int p = 0; p < plies; p++) {
            pos->currentDepth = 0;
            generateMoves(pos);
            int count = (int)pos->moves[0];
            if (count == 0) {
                ok = false;
                break;
            }
            uint64_t m = pos->moves[1 + (rngNext(rng) % (uint64_t)count)];
            move(pos, m);
            if (adjudicatePosition(pos) != POSITION_ONGOING) {
                ok = false;
                break;
            }
        }
        if (!ok) continue;

        /* Quick exit-check: skip openings that are already completely lost/winning. */
        resetSearchTables18();
        pos->inBook = false;
        pos->fixedTime = false;
        pos->infiniteSearch = false;
        pos->nodeLimit = 2000;
        pos->maxSearchDepth = 6;
        dg_lastDepth = 0;
        dg_lastScore = 0;
        uint64_t checkMove = getBestMoveDynamic18(pos, 60000, 0);
        if (!checkMove || dg_lastDepth < 1 || abs(dg_lastScore) > 650) {
            continue;
        }
        return true;
    }
    return false;
}

typedef struct {
    DatagenContext* ctx;
    int threadId;
} WorkerArg;

#define FLUSH_BATCH_RECORDS 4096
#define MAX_GAME_SAMPLES    512

static void flushRecords(DatagenContext* ctx, const BulletRecord* buf, size_t count) {
    if (count == 0) return;
    pthread_mutex_lock(&ctx->writeLock);
    fwrite(buf, sizeof(BulletRecord), count, ctx->outFp);
    pthread_mutex_unlock(&ctx->writeLock);
}

static void* workerMain(void* rawArg) {
    WorkerArg* warg = (WorkerArg*)rawArg;
    DatagenContext* ctx = warg->ctx;
    const DatagenConfig* cfg = &ctx->cfg;

    if (!allocThreadTT(cfg->hashMbPerThread)) {
        fprintf(stderr, "[worker %d] Failed to allocate TT\n", warg->threadId);
        return NULL;
    }

    Position* pos = calloc(1, sizeof(Position));
    StagedSample* gameBuf = malloc(MAX_GAME_SAMPLES * sizeof(StagedSample));
    BulletRecord* writeBuf = malloc(FLUSH_BATCH_RECORDS * sizeof(BulletRecord));
    if (!pos || !gameBuf || !writeBuf) {
        free(pos);
        free(gameBuf);
        free(writeBuf);
        free(tt18);
        tt18 = NULL;
        return NULL;
    }

    inBook18 = false;
    RngState rng;
    rngSeed(&rng, cfg->seed ^ (0x9E3779B97F4A7C15ULL * (uint64_t)(warg->threadId + 1)));

    size_t writeCount = 0;

    while (!atomic_load(&ctx->stopRequested)) {
        if (atomic_load(&ctx->totalPositions) >= cfg->targetPositions) {
            break;
        }

        if (!initRandomOpening(pos, ctx, &rng)) {
            continue;
        }

        resetSearchTables18();
        int numSamples = 0;
        int winStreakW = 0;
        int winStreakB = 0;
        int drawStreak = 0;
        int gamePly = 0;
        int whiteResult = 1; /* 0 = Black win, 1 = draw, 2 = White win */

        while (gamePly < 400) {
            PositionOutcome outcome = adjudicatePosition(pos);
            if (outcome != POSITION_ONGOING) {
                if (outcome == POSITION_WHITE_WINS) whiteResult = 2;
                else if (outcome == POSITION_BLACK_WINS) whiteResult = 0;
                else whiteResult = 1;
                break;
            }

            pos->inBook = false;
            pos->fixedTime = false;
            pos->infiniteSearch = false;
            pos->nodeLimit = cfg->nodesPerMove;
            pos->maxSearchDepth = cfg->maxDepth;
            dg_lastDepth = 0;
            dg_lastScore = 0;

            uint64_t best = getBestMoveDynamic18(pos, 60000, 0);
            if (!best) {
                if (isInCheck(pos)) whiteResult = pos->whiteToMove ? 0 : 2;
                else whiteResult = 1;
                break;
            }

            int scoreStm = dg_lastScore;
            int scoreWhite = pos->whiteToMove ? scoreStm : -scoreStm;

            /* Record quiet, non-check, non-bare-king, non-mate positions with completed depth >= 1. */
            bool isCapOrPromo = !isVacant(captured(best)) || isEnPassant(best) || !isVacant(promotion(best));
            int pc = __builtin_popcountll(pos->occupied);
            if (dg_lastDepth >= 1 &&
                !isInCheck(pos) &&
                !isCapOrPromo &&
                pc >= 4 && pc <= 32 &&
                !hasBareKingLocal(pos) &&
                abs(scoreStm) <= cfg->maxScoreCp &&
                abs(scoreStm) < MATE_THRESHOLD - 100 &&
                numSamples < MAX_GAME_SAMPLES) {
                packBulletRecord(pos, scoreStm, &gameBuf[numSamples].rec);
                gameBuf[numSamples].whiteToMove = pos->whiteToMove;
                numSamples++;
            }

            /* Adjudication checks (using White-relative score). */
            if (scoreWhite >= cfg->winAdjCp) {
                winStreakW++;
                winStreakB = 0;
            } else if (scoreWhite <= -cfg->winAdjCp) {
                winStreakB++;
                winStreakW = 0;
            } else {
                winStreakW = 0;
                winStreakB = 0;
            }

            if (gamePly >= cfg->drawAdjMinPly && abs(scoreWhite) <= cfg->drawAdjCp && pos->halfMove >= 4) {
                drawStreak++;
            } else {
                drawStreak = 0;
            }

            if (winStreakW >= cfg->winAdjPlies) {
                whiteResult = 2;
                break;
            }
            if (winStreakB >= cfg->winAdjPlies) {
                whiteResult = 0;
                break;
            }
            if (drawStreak >= cfg->drawAdjPlies) {
                whiteResult = 1;
                break;
            }

            move(pos, best);
            gamePly++;
        }

        /* Patch true WDL outcome onto every sample from this game and queue for disk write. */
        for (int i = 0; i < numSamples; i++) {
            uint8_t resStm;
            if (whiteResult == 1) resStm = 1;
            else if (whiteResult == 2) resStm = gameBuf[i].whiteToMove ? 2 : 0;
            else resStm = gameBuf[i].whiteToMove ? 0 : 2;
            gameBuf[i].rec.result = resStm;

            writeBuf[writeCount++] = gameBuf[i].rec;
            if (writeCount == FLUSH_BATCH_RECORDS) {
                flushRecords(ctx, writeBuf, writeCount);
                writeCount = 0;
            }
        }

        atomic_fetch_add(&ctx->totalPositions, (uint64_t)numSamples);
        atomic_fetch_add(&ctx->totalGames, 1);
        atomic_fetch_add(&ctx->totalPlies, (uint64_t)gamePly);
        if (whiteResult == 2) atomic_fetch_add(&ctx->whiteWins, 1);
        else if (whiteResult == 0) atomic_fetch_add(&ctx->blackWins, 1);
        else atomic_fetch_add(&ctx->draws, 1);
    }

    if (writeCount > 0) {
        flushRecords(ctx, writeBuf, writeCount);
    }

    free(pos);
    free(gameBuf);
    free(writeBuf);
    free(tt18);
    tt18 = NULL;
    return NULL;
}

static int detectCpuCores(void) {
#ifdef _WIN32
    SYSTEM_INFO sysinfo;
    GetSystemInfo(&sysinfo);
    return sysinfo.dwNumberOfProcessors > 0 ? (int)sysinfo.dwNumberOfProcessors : 4;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 4;
#endif
}

static void sleepMs(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)ms * 1000u);
#endif
}

static void printUsage(const char* prog) {
    printf(
        "Usage: %s [options]\n"
        "  --eval <path>        NNUE weights file (default: bitboards/resources/nnue.bin; 'none' for HCE)\n"
        "  --output <path>      Output Bullet .data file (default: bitboards/nnue/data/selfplay_v18.data)\n"
        "  --openings <path>    Optional EPD/FEN opening suite (default: startpos + random plies)\n"
        "  --positions <N>      Target number of positions to generate (default: 10000000)\n"
        "  --threads <N>        Worker threads (default: auto)\n"
        "  --nodes <N>          Search node limit per move (default: 5000)\n"
        "  --depth <N>          Max search depth cap (default: 14)\n"
        "  --random-plies <N>   Random legal opening plies per game (default: 8, alternates N/N+1)\n"
        "  --max-cp <N>         Max |score| cp to record (default: 2500)\n"
        "  --win-adj-cp <N>     Win adjudication threshold in cp for 5 plies (default: 1400)\n"
        "  --hash <MB>          TT size per thread in MB (default: 4)\n"
        "  --seed <N>           PRNG seed (default: current timestamp)\n"
        "  --append             Append to existing output file instead of overwriting\n",
        prog);
}

int main(int argc, char** argv) {
    DatagenContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    DatagenConfig* cfg = &ctx.cfg;

    strncpy(cfg->evalFile, "bitboards/resources/nnue.bin", sizeof(cfg->evalFile) - 1);
    strncpy(cfg->outputFile, "bitboards/nnue/data/selfplay_v18.data", sizeof(cfg->outputFile) - 1);
    cfg->openingsFile[0] = '\0';
    cfg->targetPositions = 10000000ULL;
    cfg->threads = detectCpuCores();
    if (cfg->threads > 2) cfg->threads -= 1; /* Leave 1 logical core responsive for OS. */
    cfg->nodesPerMove = 5000ULL;
    cfg->maxDepth = 14;
    cfg->randomPlies = 8;
    cfg->maxScoreCp = 2500;
    cfg->winAdjCp = 1400;
    cfg->winAdjPlies = 5;
    cfg->drawAdjCp = 12;
    cfg->drawAdjPlies = 8;
    cfg->drawAdjMinPly = 40;
    cfg->hashMbPerThread = 4;
    cfg->seed = (uint64_t)get_real_time_ms() ^ 0xA5A55A5A12345678ULL;
    cfg->append = false;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            printUsage(argv[0]);
            return 0;
        } else if (!strcmp(argv[i], "--eval") && i + 1 < argc) {
            strncpy(cfg->evalFile, argv[++i], sizeof(cfg->evalFile) - 1);
        } else if (!strcmp(argv[i], "--output") && i + 1 < argc) {
            strncpy(cfg->outputFile, argv[++i], sizeof(cfg->outputFile) - 1);
        } else if (!strcmp(argv[i], "--openings") && i + 1 < argc) {
            strncpy(cfg->openingsFile, argv[++i], sizeof(cfg->openingsFile) - 1);
        } else if (!strcmp(argv[i], "--positions") && i + 1 < argc) {
            cfg->targetPositions = strtoull(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--threads") && i + 1 < argc) {
            cfg->threads = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--nodes") && i + 1 < argc) {
            cfg->nodesPerMove = strtoull(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--depth") && i + 1 < argc) {
            cfg->maxDepth = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--random-plies") && i + 1 < argc) {
            cfg->randomPlies = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--max-cp") && i + 1 < argc) {
            cfg->maxScoreCp = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--win-adj-cp") && i + 1 < argc) {
            cfg->winAdjCp = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--hash") && i + 1 < argc) {
            cfg->hashMbPerThread = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--seed") && i + 1 < argc) {
            cfg->seed = strtoull(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--append")) {
            cfg->append = true;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            printUsage(argv[0]);
            return 1;
        }
    }

    if (cfg->threads < 1) cfg->threads = 1;
    if (cfg->threads > 64) cfg->threads = 64;
    if (cfg->nodesPerMove < 500) cfg->nodesPerMove = 500;
    if (cfg->maxDepth < 1 || cfg->maxDepth > MAX_DEPTH) cfg->maxDepth = 14;

    precomputed = true;

    if (strcmp(cfg->evalFile, "none") != 0 && strcmp(cfg->evalFile, "<empty>") != 0) {
        if (!nnueLoadFile(cfg->evalFile)) {
            fprintf(stderr, "ERROR: Failed to load NNUE file: %s\n", cfg->evalFile);
            return 1;
        }
        nnueSetEnabled(true);
        printf("Loaded NNUE v%d from %s\n", nnueVersion(), cfg->evalFile);
    } else {
        nnueUnload();
        printf("Using HCE evaluation (NNUE disabled)\n");
    }

    if (cfg->openingsFile[0] != '\0') {
        if (!loadOpeningsFile(cfg->openingsFile, &ctx.openings, &ctx.numOpenings)) {
            fprintf(stderr, "ERROR: Failed to load openings file: %s\n", cfg->openingsFile);
            return 1;
        }
        printf("Loaded %zu openings from %s (+ %d random plies)\n",
               ctx.numOpenings, cfg->openingsFile, cfg->randomPlies);
    } else {
        printf("Openings: startpos + %d/%d random legal plies\n",
               cfg->randomPlies, cfg->randomPlies + 1);
    }

    ctx.outFp = fopen(cfg->outputFile, cfg->append ? "ab" : "wb");
    if (!ctx.outFp) {
        fprintf(stderr, "ERROR: Cannot open output file for writing: %s\n", cfg->outputFile);
        return 1;
    }

    pthread_mutex_init(&ctx.writeLock, NULL);
    atomic_init(&ctx.totalPositions, 0);
    atomic_init(&ctx.totalGames, 0);
    atomic_init(&ctx.whiteWins, 0);
    atomic_init(&ctx.blackWins, 0);
    atomic_init(&ctx.draws, 0);
    atomic_init(&ctx.totalPlies, 0);
    atomic_init(&ctx.stopRequested, false);

    g_activeCtx = &ctx;
    signal(SIGINT, handleSigInt);

    printf("Datagen started: target=%" PRIu64 " pos | threads=%d | nodes=%" PRIu64 "/move | maxDepth=%d | maxCp=%d\n",
           cfg->targetPositions, cfg->threads, cfg->nodesPerMove, cfg->maxDepth, cfg->maxScoreCp);
    printf("Output: %s (%s)\n", cfg->outputFile, cfg->append ? "append" : "overwrite");
    fflush(stdout);

    pthread_t* threads = calloc((size_t)cfg->threads, sizeof(pthread_t));
    WorkerArg* args = calloc((size_t)cfg->threads, sizeof(WorkerArg));
    uint64_t t0 = get_real_time_ms();

    for (int t = 0; t < cfg->threads; t++) {
        args[t].ctx = &ctx;
        args[t].threadId = t;
        pthread_create(&threads[t], NULL, workerMain, &args[t]);
    }

    /* Live progress monitor until target reached or Ctrl-C. */
    while (!atomic_load(&ctx.stopRequested)) {
        sleepMs(2000);
        uint64_t posCnt = atomic_load(&ctx.totalPositions);
        uint64_t games = atomic_load(&ctx.totalGames);
        uint64_t ww = atomic_load(&ctx.whiteWins);
        uint64_t bw = atomic_load(&ctx.blackWins);
        uint64_t dr = atomic_load(&ctx.draws);
        uint64_t plies = atomic_load(&ctx.totalPlies);
        uint64_t elapsedMs = get_real_time_ms() - t0;
        double secs = elapsedMs > 0 ? (double)elapsedMs / 1000.0 : 0.001;
        double rate = (double)posCnt / secs;
        double etaMin = (posCnt < cfg->targetPositions && rate > 1.0)
                            ? ((double)(cfg->targetPositions - posCnt) / rate) / 60.0
                            : 0.0;
        double avgPlies = games > 0 ? (double)plies / (double)games : 0.0;
        double wPct = games > 0 ? 100.0 * (double)ww / (double)games : 0.0;
        double dPct = games > 0 ? 100.0 * (double)dr / (double)games : 0.0;
        double bPct = games > 0 ? 100.0 * (double)bw / (double)games : 0.0;
        double mib = ((double)posCnt * 32.0) / (1024.0 * 1024.0);

        printf("  [%.0fs] pos=%" PRIu64 "/%" PRIu64 " (%.1f%%) | %.0f pos/s | games=%" PRIu64
               " (W:%.1f%% D:%.1f%% B:%.1f%%, avg %.1f plies) | %.1f MiB | ETA %.1fm\n",
               secs, posCnt, cfg->targetPositions,
               100.0 * (double)posCnt / (double)(cfg->targetPositions ? cfg->targetPositions : 1),
               rate, games, wPct, dPct, bPct, avgPlies, mib, etaMin);
        fflush(stdout);

        if (posCnt >= cfg->targetPositions) break;
    }

    atomic_store(&ctx.stopRequested, true);
    for (int t = 0; t < cfg->threads; t++) {
        pthread_join(threads[t], NULL);
    }

    fflush(ctx.outFp);
    fclose(ctx.outFp);
    pthread_mutex_destroy(&ctx.writeLock);

    uint64_t finalPos = atomic_load(&ctx.totalPositions);
    uint64_t finalGames = atomic_load(&ctx.totalGames);
    double totalSecs = (double)(get_real_time_ms() - t0) / 1000.0;
    if (totalSecs < 0.001) totalSecs = 0.001;
    printf("Done: %" PRIu64 " positions from %" PRIu64 " games in %.1fs (%.0f pos/s) -> %s (%.1f MiB)\n",
           finalPos, finalGames, totalSecs, (double)finalPos / totalSecs,
           cfg->outputFile, ((double)finalPos * 32.0) / (1024.0 * 1024.0));

    free(threads);
    free(args);
    for (size_t i = 0; i < ctx.numOpenings; i++) free(ctx.openings[i]);
    free(ctx.openings);
    return 0;
}
