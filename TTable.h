#ifndef TTABLE_H
#define TTABLE_H

#include "Piece.h"
#include "Move.h"
#include "Data.h"
#include "Types.h"

static inline int scoreToTT(int score, int ply) {
    if (score > MATE_THRESHOLD) return score + ply;
    if (score < -MATE_THRESHOLD) return score - ply;
    return score;
}

static inline int scoreFromTT(int score, int ply) {
    if (score > MATE_THRESHOLD) return score - ply;
    if (score < -MATE_THRESHOLD) return score + ply;
    return score;
}

#define TT_FLAG_MASK 0x03
#define TT_GEN_SHIFT 2
#define TT_GEN_MASK  0x3F

static inline uint8_t ttFlag(TTEntry entry) {
    return (uint8_t)(entry.flag & TT_FLAG_MASK);
}

static inline uint8_t ttGen(TTEntry entry) {
    return (uint8_t)(entry.flag >> TT_GEN_SHIFT);
}

static inline uint8_t packTTFlag(uint8_t flag, uint8_t gen) {
    return (uint8_t)((flag & TT_FLAG_MASK) | ((gen & TT_GEN_MASK) << TT_GEN_SHIFT));
}

static inline void clearTableSize(TTEntry* t, uint64_t size) {
    memset(t, 0, size * sizeof(TTEntry));
}

static inline void addEntryGen(TTEntry* t, uint64_t size, uint64_t key, int evaluation,
                               uint16_t bestResponse, uint8_t depth, uint8_t flag, uint8_t gen) {
    TTEntry* slot = &t[key & (size - 1)];
    if (slot->key == key) {
        if (bestResponse == 0) bestResponse = slot->bestResponse;
        if (flag != FLAG_EXACT && ttGen(*slot) == gen && (int)slot->depth > (int)depth + 3) {
            slot->bestResponse = bestResponse;
            return;
        }
    } else if (slot->key != 0 && ttGen(*slot) == gen && slot->depth > depth) {
        return;
    }
    slot->key = key;
    slot->eval = evaluation;
    slot->bestResponse = bestResponse;
    slot->depth = depth;
    slot->flag = packTTFlag(flag, gen);
}

static inline void addEntry(TTEntry* t, uint64_t size, uint64_t key, int evaluation, uint16_t bestResponse, uint8_t depth, uint8_t flag){
    TTEntry* slot = &t[key & (size-1)];
    if (slot->key == key) {
        if (slot->depth > depth) return;
    } else {
        if (slot->key != 0 && slot->depth > depth) return;
    }
    slot->key = key;
    slot->eval = evaluation;
    slot->bestResponse = bestResponse;
    slot->depth = depth;
    slot->flag = flag;
}

static inline TTEntry getEntry(TTEntry* t, uint64_t size, uint64_t key){
    return t[key & (size-1)];
}

#endif