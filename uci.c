/*
 * Standalone UCI (Universal Chess Interface) frontend for ChessBot.
 * Compatible with fastchess, cutechess-cli, Arena, BanksiaGUI, Nibbler, and lichess-bot.
 */
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <conio.h>
#include <windows.h>
#else
#include <sys/select.h>
#include <unistd.h>
#endif

#include "Types.h"
#include "Paths.h"

static void uciPrintInfo(const Position* pos, int depth, int score,
                         const uint64_t* pv, int pvLen);

#define CHESSBOT_UCI_INFO(pos, depth, score, pv, pvLen) \
    uciPrintInfo((pos), (depth), (score), (pv), (pvLen))

#include "bots/v18t.h"

#define UCI_ENGINE_NAME   "ChessBot v18"
#define UCI_ENGINE_AUTHOR "Enzo Vandenbroucke"
#define UCI_LINE_BUF      65536

__thread TTEntry* tt18 = NULL;

static int uciHashMb = 32;
static uint64_t uciMoveOverhead = 20;
static bool uciOwnBook = false;
static char uciBookFile[512] = "resources/komodo.bin";
static bool uciUseNNUE = true;
static char uciEvalFile[512] = "resources/nnue.bin";
static bool uciQuitRequested = false;
static bool uciHasPendingLine = false;
static char uciPendingLine[UCI_LINE_BUF];

static void formatUciMove(uint64_t m, char out[6]) {
    if (!m) {
        strcpy(out, "0000");
        return;
    }
    squareToString(out, prev(m));
    squareToString(out + 2, next(m));
    int prom = uncolor(promotion(m));
    if (prom) {
        out[4] = "  nbrqk"[prom];
        out[5] = '\0';
    } else {
        out[4] = '\0';
    }
}

static void uciPrintInfo(const Position* pos, int depth, int score,
                         const uint64_t* pv, int pvLen) {
    uint64_t elapsed = get_real_time_ms() - pos->startTime;
    uint64_t nps = elapsed > 0 ? (pos->nodeCount * 1000ULL) / elapsed : pos->nodeCount * 1000ULL;

    printf("info depth %d score ", depth);
    if (score > MATE_THRESHOLD) {
        int mateMoves = (INF - score + 1) / 2;
        if (mateMoves < 1) mateMoves = 1;
        printf("mate %d", mateMoves);
    } else if (score < -MATE_THRESHOLD) {
        int mateMoves = (INF + score) / 2;
        if (mateMoves < 1) mateMoves = 1;
        printf("mate -%d", mateMoves);
    } else {
        printf("cp %d", score);
    }

    printf(" nodes %" PRIu64 " nps %" PRIu64 " time %" PRIu64, pos->nodeCount, nps, elapsed);

    if (pvLen > 0) {
        fputs(" pv", stdout);
        for (int i = 0; i < pvLen && i < MAX_DEPTH; i++) {
            char mv[6];
            formatUciMove(pv[i], mv);
            printf(" %s", mv);
        }
    }
    putchar('\n');
    fflush(stdout);
}

static bool inputAvailable(void) {
#ifdef _WIN32
    static int initialized = 0;
    static int isPipe = 0;
    static HANDLE hStdin = NULL;
    if (!initialized) {
        hStdin = GetStdHandle(STD_INPUT_HANDLE);
        isPipe = (GetFileType(hStdin) == FILE_TYPE_PIPE);
        initialized = 1;
    }
    if (isPipe) {
        DWORD bytesAvailable = 0;
        if (!PeekNamedPipe(hStdin, NULL, 0, NULL, &bytesAvailable, NULL)) {
            return true; /* EOF / broken pipe */
        }
        return bytesAvailable > 0;
    }
    return _kbhit() != 0;
#else
    fd_set readfds;
    struct timeval tv = {0, 0};
    FD_ZERO(&readfds);
    FD_SET(STDIN_FILENO, &readfds);
    return select(STDIN_FILENO + 1, &readfds, NULL, NULL, &tv) > 0;
#endif
}

static bool uciPollStop(void) {
    if (uciQuitRequested) return true;
    while (inputAvailable()) {
        char buf[UCI_LINE_BUF];
        if (!fgets(buf, sizeof(buf), stdin)) {
            uciQuitRequested = true;
            return true;
        }
        buf[strcspn(buf, "\r\n")] = '\0';
        char* p = buf;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) continue;

        if (!strcmp(p, "stop")) {
            return true;
        }
        if (!strcmp(p, "quit")) {
            uciQuitRequested = true;
            return true;
        }
        if (!strcmp(p, "isready")) {
            puts("readyok");
            fflush(stdout);
            continue;
        }
        /* Preserve any pipelined command for the main UCI loop. */
        if (!uciHasPendingLine) {
            strncpy(uciPendingLine, p, sizeof(uciPendingLine) - 1);
            uciPendingLine[sizeof(uciPendingLine) - 1] = '\0';
            uciHasPendingLine = true;
        }
    }
    return false;
}

static bool resizeHash(int mb) {
    if (mb < 1) mb = 1;
    if (mb > 1024) mb = 1024;

    uint64_t bytes = (uint64_t)mb * 1024ULL * 1024ULL;
    uint64_t maxEntries = bytes / sizeof(TTEntry);
    uint64_t entries = 1;
    while ((entries << 1) <= maxEntries) {
        entries <<= 1;
    }

    TTEntry* next = calloc(entries, sizeof(TTEntry));
    if (!next) return false;
    free(tt18);
    tt18 = next;
    ttSize18 = entries;
    uciHashMb = mb;
    thread_ttGen18 = 0;
    return true;
}

static bool pushUciMove(Position* pos, const char* text) {
    pos->currentDepth = 0;
    generateMoves(pos);
    int count = (int)pos->moves[0];
    for (int i = 1; i <= count; i++) {
        char candidate[6];
        formatUciMove(pos->moves[i], candidate);
        if (!strcmp(candidate, text)) {
            move(pos, pos->moves[i]);
            return true;
        }
    }
    return false;
}

static void handlePosition(Position* pos, char* args) {
    while (*args == ' ' || *args == '\t') args++;
    char* movesToken = strstr(args, " moves ");
    if (movesToken) {
        *movesToken = '\0';
        movesToken += 7;
    }

    memset(pos, 0, sizeof(*pos));
    if (!strncmp(args, "startpos", 8)) {
        initBoard(pos, START_FEN);
    } else if (!strncmp(args, "fen", 3)) {
        char* fen = args + 3;
        while (*fen == ' ' || *fen == '\t') fen++;
        if (*fen) initBoard(pos, fen);
        else initBoard(pos, START_FEN);
    } else {
        initBoard(pos, START_FEN);
    }

    if (movesToken) {
        for (char* tok = strtok(movesToken, " \t"); tok; tok = strtok(NULL, " \t")) {
            if (pos->historyPly >= 2000) break;
            if (!pushUciMove(pos, tok)) break;
        }
    }
}

static uint64_t perftNodes(Position* pos, int depth) {
    if (depth <= 0) return 1;
    generatePLMoves(pos);
    int base = pos->currentDepth * 256;
    int count = (int)pos->moves[base];
    uint64_t nodes = 0;
    for (int i = 1; i <= count; i++) {
        uint64_t m = pos->moves[base + i];
        move(pos, m);
        pos->currentDepth++;
        if (!canCaptureKing(pos)) {
            nodes += perftNodes(pos, depth - 1);
        }
        unmove(pos, m);
        pos->currentDepth--;
    }
    return nodes;
}

static void runPerftDivide(Position* pos, int depth) {
    uint64_t t0 = get_real_time_ms();
    pos->currentDepth = 0;
    generateMoves(pos);
    int count = (int)pos->moves[0];
    uint64_t total = 0;
    for (int i = 1; i <= count; i++) {
        uint64_t m = pos->moves[i];
        move(pos, m);
        pos->currentDepth++;
        uint64_t sub = (depth <= 1) ? 1 : perftNodes(pos, depth - 1);
        unmove(pos, m);
        pos->currentDepth--;
        char mv[6];
        formatUciMove(m, mv);
        printf("%s: %" PRIu64 "\n", mv, sub);
        total += sub;
    }
    uint64_t elapsed = get_real_time_ms() - t0;
    uint64_t nps = elapsed > 0 ? (total * 1000ULL) / elapsed : total * 1000ULL;
    printf("\nNodes searched: %" PRIu64 " (%" PRIu64 " ms, %" PRIu64 " nps)\n", total, elapsed, nps);
    fflush(stdout);
}

static void handleGo(Position* pos, char* args) {
    uint64_t wtime = 0, btime = 0, winc = 0, binc = 0;
    uint64_t movetime = 0, nodes = 0;
    int depth = 0, movestogo = 0, perftDepth = 0;
    bool hasTime = false, infinite = false;

    for (char* tok = strtok(args, " \t"); tok; tok = strtok(NULL, " \t")) {
        if (!strcmp(tok, "wtime")) {
            char* v = strtok(NULL, " \t");
            if (v) { long long x = strtoll(v, NULL, 10); wtime = x > 0 ? (uint64_t)x : 1; hasTime = true; }
        } else if (!strcmp(tok, "btime")) {
            char* v = strtok(NULL, " \t");
            if (v) { long long x = strtoll(v, NULL, 10); btime = x > 0 ? (uint64_t)x : 1; hasTime = true; }
        } else if (!strcmp(tok, "winc")) {
            char* v = strtok(NULL, " \t");
            if (v) { long long x = strtoll(v, NULL, 10); winc = x > 0 ? (uint64_t)x : 0; }
        } else if (!strcmp(tok, "binc")) {
            char* v = strtok(NULL, " \t");
            if (v) { long long x = strtoll(v, NULL, 10); binc = x > 0 ? (uint64_t)x : 0; }
        } else if (!strcmp(tok, "movestogo")) {
            char* v = strtok(NULL, " \t");
            if (v) movestogo = atoi(v);
        } else if (!strcmp(tok, "movetime")) {
            char* v = strtok(NULL, " \t");
            if (v) { long long x = strtoll(v, NULL, 10); movetime = x > 0 ? (uint64_t)x : 1; }
        } else if (!strcmp(tok, "depth")) {
            char* v = strtok(NULL, " \t");
            if (v) depth = atoi(v);
        } else if (!strcmp(tok, "nodes")) {
            char* v = strtok(NULL, " \t");
            if (v) nodes = strtoull(v, NULL, 10);
        } else if (!strcmp(tok, "infinite")) {
            infinite = true;
        } else if (!strcmp(tok, "perft")) {
            char* v = strtok(NULL, " \t");
            if (v) perftDepth = atoi(v);
        }
    }

    if (perftDepth > 0) {
        runPerftDivide(pos, perftDepth);
        return;
    }

    pos->infiniteSearch = false;
    pos->fixedTime = false;
    pos->nodeLimit = 0;
    pos->maxSearchDepth = 0;
    pos->movesToGo = movestogo;
    pos->moveOverhead = uciMoveOverhead;
    pos->pollStop = uciPollStop;
    inBook18 = uciOwnBook && bookEntries != NULL && bookSize > 0;

    uint64_t timeLeft = 0;
    uint64_t increment = 0;

    if (infinite) {
        pos->infiniteSearch = true;
        inBook18 = false;
    } else if (nodes > 0) {
        pos->nodeLimit = nodes;
        pos->infiniteSearch = true;
        inBook18 = false;
    } else if (depth > 0 && !hasTime && movetime == 0) {
        pos->maxSearchDepth = depth > MAX_DEPTH ? MAX_DEPTH : depth;
        pos->infiniteSearch = true;
        inBook18 = false;
    } else if (movetime > 0) {
        pos->fixedTime = true;
        timeLeft = movetime > uciMoveOverhead ? movetime - uciMoveOverhead : 1;
        if (depth > 0) pos->maxSearchDepth = depth > MAX_DEPTH ? MAX_DEPTH : depth;
    } else if (hasTime) {
        timeLeft = pos->whiteToMove ? wtime : btime;
        increment = pos->whiteToMove ? winc : binc;
        if (timeLeft == 0) timeLeft = 1;
        if (depth > 0) pos->maxSearchDepth = depth > MAX_DEPTH ? MAX_DEPTH : depth;
    } else {
        /* Bare "go": default 1000 ms search. */
        pos->fixedTime = true;
        timeLeft = 1000;
    }

    uint64_t best = getBestMoveDynamic18(pos, timeLeft, increment);
    char mv[6];
    formatUciMove(best, mv);
    printf("bestmove %s\n", mv);
    fflush(stdout);
}

static void handleSetOption(Position* pos, char* args) {
    char* namePos = strstr(args, "name ");
    if (!namePos) return;
    namePos += 5;

    char* valuePos = strstr(namePos, " value ");
    char* value = NULL;
    if (valuePos) {
        *valuePos = '\0';
        value = valuePos + 7;
        while (*value == ' ' || *value == '\t') value++;
    }

    while (*namePos == ' ' || *namePos == '\t') namePos++;
    size_t len = strlen(namePos);
    while (len > 0 && (namePos[len - 1] == ' ' || namePos[len - 1] == '\t')) {
        namePos[--len] = '\0';
    }

    if (!strcasecmp(namePos, "Hash") && value) {
        resizeHash(atoi(value));
    } else if (!strcasecmp(namePos, "Move Overhead") && value) {
        int v = atoi(value);
        if (v < 0) v = 0;
        if (v > 2000) v = 2000;
        uciMoveOverhead = (uint64_t)v;
    } else if (!strcasecmp(namePos, "UseNNUE") && value) {
        uciUseNNUE = (!strcasecmp(value, "true") || !strcmp(value, "1"));
        nnueSetEnabled(uciUseNNUE);
        if (pos) nnueResetStack(pos);
    } else if (!strcasecmp(namePos, "EvalFile") && value) {
        strncpy(uciEvalFile, value, sizeof(uciEvalFile) - 1);
        uciEvalFile[sizeof(uciEvalFile) - 1] = '\0';
        if (!*uciEvalFile || !strcasecmp(uciEvalFile, "<empty>") || !strcasecmp(uciEvalFile, "none")) {
            nnueUnload();
            printf("info string NNUE unloaded (using HCE)\n");
        } else if (nnueLoadFile(uciEvalFile)) {
            nnueSetEnabled(uciUseNNUE);
            if (pos) nnueResetStack(pos);
            printf("info string Loaded NNUE v%d from %s\n", nnueVersion(), uciEvalFile);
        } else {
            printf("info string Failed to load NNUE from %s (keeping %s)\n",
                   uciEvalFile, g_nnueActive ? "previous NNUE" : "HCE");
        }
        fflush(stdout);
    } else if (!strcasecmp(namePos, "OwnBook") && value) {
        uciOwnBook = (!strcasecmp(value, "true") || !strcmp(value, "1"));
        if (uciOwnBook && !bookEntries) {
            initOpeningBook(uciBookFile);
        }
    } else if (!strcasecmp(namePos, "BookFile") && value) {
        strncpy(uciBookFile, value, sizeof(uciBookFile) - 1);
        uciBookFile[sizeof(uciBookFile) - 1] = '\0';
        free(bookEntries);
        bookEntries = NULL;
        bookSize = 0;
        if (uciOwnBook) {
            initOpeningBook(uciBookFile);
        }
    } else if (!strcasecmp(namePos, "Clear Hash")) {
        resetSearchTables18();
    }
}

static void handleDisplay(Position* pos) {
    printBoard(pos);
    char fen[128];
    boardToFen(pos, fen);
    printf("Fen: %s\n", fen);
    printf("Key: %016" PRIX64 "\n", pos->currentHash);
    printf("Eval (%s, stm): %d cp\n", g_nnueActive ? "NNUE" : "HCE", evalNew(pos));
    fflush(stdout);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stdin, NULL, _IONBF, 0);

    precomputed = true; /* Avoid auto-printing book notice before UCI handshake. */
    Position* pos = calloc(1, sizeof(Position));
    if (!pos || !resizeHash(uciHashMb)) {
        free(pos);
        return 1;
    }
    initBoard(pos, START_FEN);
    resetSearchTables18();
    /* Silently auto-load default NNUE network if present next to the engine. */
    if (nnueLoadFile(uciEvalFile)) {
        nnueSetEnabled(uciUseNNUE);
        nnueResetStack(pos);
    }

    char line[UCI_LINE_BUF];
    while (!uciQuitRequested) {
        if (uciHasPendingLine) {
            strncpy(line, uciPendingLine, sizeof(line) - 1);
            line[sizeof(line) - 1] = '\0';
            uciHasPendingLine = false;
        } else if (!fgets(line, sizeof(line), stdin)) {
            break;
        }

        line[strcspn(line, "\r\n")] = '\0';
        char* cmd = line;
        while (*cmd == ' ' || *cmd == '\t') cmd++;
        if (!*cmd) continue;

        if (!strcmp(cmd, "uci")) {
            printf("id name %s\n", UCI_ENGINE_NAME);
            printf("id author %s\n", UCI_ENGINE_AUTHOR);
            printf("option name Hash type spin default %d min 1 max 1024\n", uciHashMb);
            printf("option name Move Overhead type spin default %" PRIu64 " min 0 max 2000\n", uciMoveOverhead);
            printf("option name UseNNUE type check default true\n");
            printf("option name EvalFile type string default %s\n", uciEvalFile);
            printf("option name OwnBook type check default false\n");
            printf("option name BookFile type string default %s\n", uciBookFile);
            printf("option name Clear Hash type button\n");
            puts("uciok");
            fflush(stdout);
        } else if (!strcmp(cmd, "isready")) {
            puts("readyok");
            fflush(stdout);
        } else if (!strcmp(cmd, "ucinewgame")) {
            resetSearchTables18();
            initBoard(pos, START_FEN);
        } else if (!strncmp(cmd, "position", 8) && (cmd[8] == ' ' || cmd[8] == '\t' || cmd[8] == '\0')) {
            handlePosition(pos, cmd + 8);
        } else if (!strncmp(cmd, "go", 2) && (cmd[2] == ' ' || cmd[2] == '\t' || cmd[2] == '\0')) {
            handleGo(pos, cmd + 2);
        } else if (!strncmp(cmd, "setoption", 9) && (cmd[9] == ' ' || cmd[9] == '\t')) {
            handleSetOption(pos, cmd + 9);
        } else if (!strcmp(cmd, "stop")) {
            /* No search active; ignore cleanly. */
        } else if (!strcmp(cmd, "d")) {
            handleDisplay(pos);
        } else if (!strcmp(cmd, "eval")) {
            if (g_nnueActive) {
                printf("Eval (NNUE, stm): %d cp | Eval (white): %d cp | HCE (stm): %d cp\n",
                       evalNew(pos), evalNewWhite(pos), evalNewHCE(pos));
            } else {
                printf("Eval (HCE, stm): %d cp | Eval (white): %d cp\n",
                       evalNew(pos), evalNewWhite(pos));
            }
            fflush(stdout);
        } else if (!strcmp(cmd, "quit")) {
            break;
        }
    }

    free(tt18);
    tt18 = NULL;
    freePosition(pos);
    freeGlobalData();
    return 0;
}
