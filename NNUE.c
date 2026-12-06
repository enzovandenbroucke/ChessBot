#include "NNUE.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

typedef struct __attribute__((aligned(64))) {
    int16_t ftW[NNUE_INPUTS][NNUE_HIDDEN];
    int16_t ftB[NNUE_HIDDEN];
    int16_t outW[2][NNUE_HIDDEN];
    int16_t outB;
    bool loaded;
    bool enabled;
    bool fastAvx2Mul; /* True when max(|outW|) <= 128 so clamp(acc,0,255)*outW fits in int16. */
    char path[512];
} NNUENetwork;

static NNUENetwork g_net = { .enabled = true };
bool g_nnueActive = false;

static void updateActiveFlag(void) {
    g_nnueActive = g_net.loaded && g_net.enabled;
}

static inline int16_t readLE16(const uint8_t* p) {
    uint16_t v = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
    return (int16_t)v;
}

bool nnueLoadBuffer(const uint8_t* data, size_t size) {
    if (!data) return false;

    /* Accept exact Bullet quantised.bin or 64-byte zero-padded variant. */
    size_t maxPadded = ((NNUE_RAW_BYTES + 63) / 64) * 64;
    if (size < NNUE_RAW_BYTES || size > maxPadded) {
        return false;
    }

    size_t off = 0;
    for (int f = 0; f < NNUE_INPUTS; f++) {
        for (int h = 0; h < NNUE_HIDDEN; h++) {
            g_net.ftW[f][h] = readLE16(data + off);
            off += 2;
        }
    }
    for (int h = 0; h < NNUE_HIDDEN; h++) {
        g_net.ftB[h] = readLE16(data + off);
        off += 2;
    }
    int maxAbsOutW = 0;
    for (int p = 0; p < 2; p++) {
        for (int h = 0; h < NNUE_HIDDEN; h++) {
            int16_t w = readLE16(data + off);
            off += 2;
            g_net.outW[p][h] = w;
            int a = w < 0 ? -w : w;
            if (a > maxAbsOutW) maxAbsOutW = a;
        }
    }
    g_net.outB = readLE16(data + off);
    off += 2;

    if (off != NNUE_RAW_BYTES) return false;

    g_net.fastAvx2Mul = (maxAbsOutW <= 128);
    g_net.loaded = true;
    updateActiveFlag();
    return true;
}

bool nnueLoadFile(const char* path) {
    if (!path || !*path) return false;
    FILE* f = fopen(path, "rb");
    if (!f) return false;

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long sz = ftell(f);
    if (sz <= 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return false;
    }

    size_t size = (size_t)sz;
    size_t maxPadded = ((NNUE_RAW_BYTES + 63) / 64) * 64;
    if (size < NNUE_RAW_BYTES || size > maxPadded) {
        fclose(f);
        return false;
    }

    uint8_t* buf = (uint8_t*)malloc(size);
    if (!buf) {
        fclose(f);
        return false;
    }
    size_t read = fread(buf, 1, size, f);
    fclose(f);

    bool ok = (read == size) && nnueLoadBuffer(buf, size);
    free(buf);

    if (ok) {
        strncpy(g_net.path, path, sizeof(g_net.path) - 1);
        g_net.path[sizeof(g_net.path) - 1] = '\0';
        updateActiveFlag();
    }
    return ok;
}

void nnueUnload(void) {
    g_net.loaded = false;
    g_net.path[0] = '\0';
    updateActiveFlag();
}

void nnueSetEnabled(bool enabled) {
    g_net.enabled = enabled;
    updateActiveFlag();
}

bool nnueIsLoaded(void) { return g_net.loaded; }
bool nnueIsEnabled(void) { return g_net.enabled; }
const char* nnueLoadedPath(void) { return g_net.path; }

void nnueResetStack(Position* pos) {
    pos->nnuePly = 0;
    pos->nnueStack[0].computed = false;
}

/* ==================== SIMD / Scalar Accumulator Kernels ==================== */

static void accCopyAndAdd(int16_t* dst, const int16_t* src, const int16_t* add0) {
#if defined(__AVX2__)
    for (int i = 0; i < NNUE_HIDDEN; i += 16) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(src + i));
        __m256i a = _mm256_load_si256((const __m256i*)(add0 + i));
        _mm256_storeu_si256((__m256i*)(dst + i), _mm256_add_epi16(v, a));
    }
#else
    for (int i = 0; i < NNUE_HIDDEN; i++) {
        dst[i] = (int16_t)(src[i] + add0[i]);
    }
#endif
}

static void accSub1Add1(int16_t* dst, const int16_t* src,
                        const int16_t* sub0, const int16_t* add0) {
#if defined(__AVX2__)
    for (int i = 0; i < NNUE_HIDDEN; i += 16) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(src + i));
        __m256i s0 = _mm256_load_si256((const __m256i*)(sub0 + i));
        __m256i a0 = _mm256_load_si256((const __m256i*)(add0 + i));
        v = _mm256_sub_epi16(v, s0);
        v = _mm256_add_epi16(v, a0);
        _mm256_storeu_si256((__m256i*)(dst + i), v);
    }
#else
    for (int i = 0; i < NNUE_HIDDEN; i++) {
        dst[i] = (int16_t)(src[i] - sub0[i] + add0[i]);
    }
#endif
}

static void accSub2Add1(int16_t* dst, const int16_t* src,
                        const int16_t* sub0, const int16_t* sub1,
                        const int16_t* add0) {
#if defined(__AVX2__)
    for (int i = 0; i < NNUE_HIDDEN; i += 16) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(src + i));
        __m256i s0 = _mm256_load_si256((const __m256i*)(sub0 + i));
        __m256i s1 = _mm256_load_si256((const __m256i*)(sub1 + i));
        __m256i a0 = _mm256_load_si256((const __m256i*)(add0 + i));
        v = _mm256_sub_epi16(v, s0);
        v = _mm256_sub_epi16(v, s1);
        v = _mm256_add_epi16(v, a0);
        _mm256_storeu_si256((__m256i*)(dst + i), v);
    }
#else
    for (int i = 0; i < NNUE_HIDDEN; i++) {
        dst[i] = (int16_t)(src[i] - sub0[i] - sub1[i] + add0[i]);
    }
#endif
}

static void accSub2Add2(int16_t* dst, const int16_t* src,
                        const int16_t* sub0, const int16_t* sub1,
                        const int16_t* add0, const int16_t* add1) {
#if defined(__AVX2__)
    for (int i = 0; i < NNUE_HIDDEN; i += 16) {
        __m256i v = _mm256_loadu_si256((const __m256i*)(src + i));
        __m256i s0 = _mm256_load_si256((const __m256i*)(sub0 + i));
        __m256i s1 = _mm256_load_si256((const __m256i*)(sub1 + i));
        __m256i a0 = _mm256_load_si256((const __m256i*)(add0 + i));
        __m256i a1 = _mm256_load_si256((const __m256i*)(add1 + i));
        v = _mm256_sub_epi16(v, s0);
        v = _mm256_sub_epi16(v, s1);
        v = _mm256_add_epi16(v, a0);
        v = _mm256_add_epi16(v, a1);
        _mm256_storeu_si256((__m256i*)(dst + i), v);
    }
#else
    for (int i = 0; i < NNUE_HIDDEN; i++) {
        dst[i] = (int16_t)(src[i] - sub0[i] - sub1[i] + add0[i] + add1[i]);
    }
#endif
}

static void refreshAccumulatorAt(const Position* pos, NNUEAccumulator* dst) {
    memcpy(dst->acc[WHITE_INDEX], g_net.ftB, sizeof(g_net.ftB));
    memcpy(dst->acc[BLACK_INDEX], g_net.ftB, sizeof(g_net.ftB));

    uint64_t occ = pos->occupied;
    while (occ) {
        int sq = __builtin_ctzll(occ);
        occ &= occ - 1;
        int p = pos->board[sq];
        int fw = nnueFeatureIndex(p, sq, WHITE_INDEX);
        int fb = nnueFeatureIndex(p, sq, BLACK_INDEX);
        accCopyAndAdd(dst->acc[WHITE_INDEX], dst->acc[WHITE_INDEX], g_net.ftW[fw]);
        accCopyAndAdd(dst->acc[BLACK_INDEX], dst->acc[BLACK_INDEX], g_net.ftW[fb]);
    }
    dst->computed = true;
}

void nnueRefresh(Position* pos) {
    pos->nnuePly = 0;
    if (!g_net.loaded) {
        pos->nnueStack[0].computed = false;
        return;
    }
    refreshAccumulatorAt(pos, &pos->nnueStack[0]);
}

static void applyDelta(NNUEAccumulator* dst, const NNUEAccumulator* src) {
    const NNUEDelta* d = &dst->delta;
    if (d->numSub == 1 && d->numAdd == 1) {
        accSub1Add1(dst->acc[WHITE_INDEX], src->acc[WHITE_INDEX],
                    g_net.ftW[d->subW[0]], g_net.ftW[d->addW[0]]);
        accSub1Add1(dst->acc[BLACK_INDEX], src->acc[BLACK_INDEX],
                    g_net.ftW[d->subB[0]], g_net.ftW[d->addB[0]]);
    } else if (d->numSub == 2 && d->numAdd == 1) {
        accSub2Add1(dst->acc[WHITE_INDEX], src->acc[WHITE_INDEX],
                    g_net.ftW[d->subW[0]], g_net.ftW[d->subW[1]], g_net.ftW[d->addW[0]]);
        accSub2Add1(dst->acc[BLACK_INDEX], src->acc[BLACK_INDEX],
                    g_net.ftW[d->subB[0]], g_net.ftW[d->subB[1]], g_net.ftW[d->addB[0]]);
    } else {
        accSub2Add2(dst->acc[WHITE_INDEX], src->acc[WHITE_INDEX],
                    g_net.ftW[d->subW[0]], g_net.ftW[d->subW[1]],
                    g_net.ftW[d->addW[0]], g_net.ftW[d->addW[1]]);
        accSub2Add2(dst->acc[BLACK_INDEX], src->acc[BLACK_INDEX],
                    g_net.ftW[d->subB[0]], g_net.ftW[d->subB[1]],
                    g_net.ftW[d->addB[0]], g_net.ftW[d->addB[1]]);
    }
    dst->computed = true;
}

static inline void ensureComputed(Position* pos) {
    int p = pos->nnuePly;
    if (pos->nnueStack[p].computed) return;

    int k = p - 1;
    while (k >= 0 && !pos->nnueStack[k].computed) {
        k--;
    }

    if (k < 0 || (p - k) > 8) {
        refreshAccumulatorAt(pos, &pos->nnueStack[p]);
        return;
    }

    for (int j = k + 1; j <= p; j++) {
        applyDelta(&pos->nnueStack[j], &pos->nnueStack[j - 1]);
    }
}

/* ==================== SCReLU Output Evaluation ==================== */

static inline int finalizeOutput(int64_t sum) {
    /*
     * sum has scale QA * QA * QB.
     * outB has scale QA * QB.
     * Convert to centipawns: ((sum / QA) + outB) * SCALE / (QA * QB).
     */
    int64_t scaled = (sum / NNUE_QA + (int64_t)g_net.outB) * NNUE_SCALE;
    int64_t eval = scaled / ((int64_t)NNUE_QA * NNUE_QB);

    const int maxScore = MATE_THRESHOLD - 256;
    if (eval > maxScore) eval = maxScore;
    if (eval < -maxScore) eval = -maxScore;
    return (int)eval;
}

static int64_t screluDotScalar(const int16_t* us, const int16_t* them) {
    int64_t sum = 0;
    for (int i = 0; i < NNUE_HIDDEN; i++) {
        int32_t cu = us[i];
        if (cu < 0) cu = 0;
        else if (cu > NNUE_QA) cu = NNUE_QA;
        sum += (int64_t)(cu * cu) * (int64_t)g_net.outW[0][i];

        int32_t ct = them[i];
        if (ct < 0) ct = 0;
        else if (ct > NNUE_QA) ct = NNUE_QA;
        sum += (int64_t)(ct * ct) * (int64_t)g_net.outW[1][i];
    }
    return sum;
}

#if defined(__AVX2__)
static inline int64_t hsum256_epi32(__m256i v) {
    __m128i lo = _mm256_castsi256_si128(v);
    __m128i hi = _mm256_extracti128_si256(v, 1);
    __m128i sum128 = _mm_add_epi32(lo, hi);
    int32_t lanes[4];
    _mm_storeu_si128((__m128i*)lanes, sum128);
    return (int64_t)lanes[0] + (int64_t)lanes[1] + (int64_t)lanes[2] + (int64_t)lanes[3];
}

static int64_t screluDotAvx2(const int16_t* us, const int16_t* them) {
    const __m256i zero = _mm256_setzero_si256();
    const __m256i qa = _mm256_set1_epi16(NNUE_QA);
    __m256i sumVec = _mm256_setzero_si256();

    for (int i = 0; i < NNUE_HIDDEN; i += 16) {
        __m256i vu = _mm256_loadu_si256((const __m256i*)(us + i));
        vu = _mm256_min_epi16(_mm256_max_epi16(vu, zero), qa);
        __m256i wu = _mm256_load_si256((const __m256i*)(g_net.outW[0] + i));
        __m256i pu = _mm256_madd_epi16(_mm256_mullo_epi16(vu, wu), vu);
        sumVec = _mm256_add_epi32(sumVec, pu);

        __m256i vt = _mm256_loadu_si256((const __m256i*)(them + i));
        vt = _mm256_min_epi16(_mm256_max_epi16(vt, zero), qa);
        __m256i wt = _mm256_load_si256((const __m256i*)(g_net.outW[1] + i));
        __m256i pt = _mm256_madd_epi16(_mm256_mullo_epi16(vt, wt), vt);
        sumVec = _mm256_add_epi32(sumVec, pt);
    }
    return hsum256_epi32(sumVec);
}
#endif

int nnueEvaluate(Position* pos) {
    ensureComputed(pos);
    const NNUEAccumulator* entry = &pos->nnueStack[pos->nnuePly];
    const int16_t* us = entry->acc[pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX];
    const int16_t* them = entry->acc[pos->whiteToMove ? BLACK_INDEX : WHITE_INDEX];

    int64_t sum;
#if defined(__AVX2__)
    if (g_net.fastAvx2Mul) {
        sum = screluDotAvx2(us, them);
    } else {
        sum = screluDotScalar(us, them);
    }
#else
    sum = screluDotScalar(us, them);
#endif
    return finalizeOutput(sum);
}

int nnueEvaluateScalar(const Position* pos) {
    int16_t accW[NNUE_HIDDEN];
    int16_t accB[NNUE_HIDDEN];
    memcpy(accW, g_net.ftB, sizeof(accW));
    memcpy(accB, g_net.ftB, sizeof(accB));

    for (int sq = 0; sq < 64; sq++) {
        int p = pos->board[sq];
        if (isVacant(p)) continue;
        int fw = nnueFeatureIndex(p, sq, WHITE_INDEX);
        int fb = nnueFeatureIndex(p, sq, BLACK_INDEX);
        for (int h = 0; h < NNUE_HIDDEN; h++) {
            accW[h] = (int16_t)(accW[h] + g_net.ftW[fw][h]);
            accB[h] = (int16_t)(accB[h] + g_net.ftW[fb][h]);
        }
    }

    const int16_t* us = pos->whiteToMove ? accW : accB;
    const int16_t* them = pos->whiteToMove ? accB : accW;
    return finalizeOutput(screluDotScalar(us, them));
}
