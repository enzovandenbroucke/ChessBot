#ifndef CHESSBOT_STAGED_PICKER
#define CHESSBOT_STAGED_PICKER
#endif
#include "bots/v17t.h"

__thread TTEntry* tt17;

static const char* context;
static int failures;

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "FAIL [%s] line %d: %s\n", context, __LINE__, #expr); \
        failures++; \
    } \
} while (0)

static int moveStage(Position* pos, uint64_t m) {
    if (!isTacticalMove17(m)) return PICK_QUIET17;
    return see(pos, m) >= 0 ? PICK_GOOD17 : PICK_BAD17;
}

static void checkPicker(Position* pos, bool legal, bool allStages) {
    if (legal) generateMoves(pos);
    else generatePLMoves(pos);

    int count = (int)pos->moves[0];
    uint64_t original[255];
    memcpy(original, pos->moves + 1, count * sizeof(uint64_t));
    if (allStages) {
        bool found[4] = {false};
        for (int i = 0; i < count; i++) found[moveStage(pos, original[i])] = true;
        CHECK(found[PICK_GOOD17] && found[PICK_QUIET17] && found[PICK_BAD17]);
    }

    // No preferred move, distinct PV and TT moves, repeated preferred move, unmatched TT move.
    for (int scenario = 0; scenario < 4; scenario++) {
        if (scenario && count < 2) continue;
        memcpy(pos->moves + 1, original, count * sizeof(uint64_t));
        uint64_t pv = scenario ? original[count - 1] : 0;
        uint16_t tt = scenario == 1 ? toSmallMove(original[count - 2]) :
                      scenario == 2 ? toSmallMove(pv) : scenario == 3 ? UINT16_MAX : 0;
        MovePicker17 picker = startMovePicker17(pos, 0, count, pv, tt, 0);
        bool seen[255] = {false};
        int lastStage = PICK_PREFERRED17;
        uint64_t lastScored = 0;
        int sent = 0;
        uint64_t m;
        while ((m = nextMove17(&picker)) != 0) {
            int index = 0;
            while (index < count && (original[index] & WITHOUT_MVSCORE_CACHE) !=
                   (m & WITHOUT_MVSCORE_CACHE)) index++;
            CHECK(index < count);
            if (index == count) break;
            CHECK(!seen[index]);
            if (seen[index]) break;
            seen[index] = true;

            if ((scenario && sent == 0) || (scenario == 1 && sent == 1)) {
                CHECK(toSmallMove(m) == (sent == 0 ? toSmallMove(pv) : tt));
                CHECK(picker.stage == PICK_PREFERRED17);
            } else {
                int stage = moveStage(pos, m);
                CHECK((int)picker.stage == stage);
                CHECK(stage >= lastStage);
                if (stage == lastStage) CHECK(m <= lastScored);
                lastStage = stage;
                lastScored = m;
            }
            sent++;

            // Recursion uses the next ply's scratch buffer while the parent picker is paused.
            uint64_t hash = pos->currentHash;
            move(pos, m);
            pos->currentDepth++;
            if (!canCaptureKing(pos)) {
                generatePLMoves(pos);
                MovePicker17 child = startMovePicker17(pos, 256, (int)pos->moves[256], 0, 0, m);
                (void)nextMove17(&child);
            }
            unmove(pos, m);
            pos->currentDepth--;
            CHECK(pos->currentHash == hash);
        }
        CHECK(sent == count);
        CHECK(nextMove17(&picker) == 0);
    }
}

int main(void) {
    static const struct {
        const char *name, *fen;
        bool allStages;
    } fixtures[] = {
        {"initial position", START_FEN, false},
        {"profitable and losing captures", "4k3/8/1p6/p2p4/4P3/8/8/Q3K3 w - - 0 1", true},
        {"castling", "r3k2r/8/8/8/8/8/8/R3K2R w KQkq - 0 1", false},
        {"en passant", "4k3/8/8/3pP3/8/8/8/4K3 w - d6 0 2", false},
        {"pinned en passant", "k3r3/8/8/3pP3/8/8/8/4K3 w - d6 0 2", false},
        {"quiet and capture promotions", "1r2k3/P7/8/8/8/8/8/4K3 w - - 0 1", false},
        {"evasions", "k3r3/8/8/8/8/8/1B6/4K3 w - - 0 1", false},
        {"mate", "7k/6Q1/5K2/8/8/8/8/8 b - - 0 1", false},
        {"stalemate", "7k/5Q2/5K2/8/8/8/8/8 b - - 0 1", false}
    };

    Position* pos = calloc(1, sizeof(Position));
    if (!pos) return 2;
    for (size_t i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); i++) {
        context = fixtures[i].name;
        initBoard(pos, (char*)fixtures[i].fen);
        checkPicker(pos, true, fixtures[i].allStages);
        checkPicker(pos, false, fixtures[i].allStages);
    }
    free(pos);
    printf("Staged move picker: %d failures\n", failures);
    return failures ? 1 : 0;
}
