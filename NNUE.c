#include "NNUE.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__AVX2__)
#include <immintrin.h>
#endif

typedef struct __attribute__((aligned(64))) {
    int16_t ftW[NNUE_V2_INPUTS][NNUE_MAX_HIDDEN];          /* Up to 3072 x 768 (~4.5 MiB) */
    int16_t ftB[NNUE_MAX_HIDDEN];                          /* Up to 768 */
    int16_t outW[NNUE_V2_OUT_BUCKETS][2][NNUE_MAX_HIDDEN]; /* Up to 8 x 2 x 768 */
    int16_t outB[NNUE_V2_OUT_BUCKETS];                     /* Up to 8 */
    int version;                                           /* 0 = none, 1 = v1, 2 = v2 */
    int numInputs;                                         /* 768 (v1) or 3072 (v2) */
    int hidden;                                            /* 512 (v1) or 768 (v2) */
    int outBuckets;                                        /* 1 (v1) or 8 (v2) */
    bool loaded;
    bool enabled;
    bool fastAvx2Mul; /* True when max(|outW|) <= 128 so clamp(acc,0,255)*outW fits in int16. */
    char path[512];
} NNUENetwork;

static NNUENetwork g_net = { .enabled = true };
bool g_nnueActive = false;
bool g_nnueMirrored = false;

/*
 * Finny Tables: per-thread accumulator cache indexed by [perspective][kingBucket][mirrorFlip].
 * When a king crosses a bucket or horizontal-mirror boundary (e.g. castling O-O / O-O-O),
 * instead of summing all 32 pieces from scratch, we XOR current bitboards against the cached
 * bitboards for that (persp, bucket, flip) and only apply the ~2-6 changed pieces.
 */
typedef struct __attribute__((aligned(64))) {
    int16_t acc[NNUE_MAX_HIDDEN];
    uint64_t pieces[2][7];
    uint64_t gen;
} NNUEFinnyEntry;

static uint64_t g_finnyGen = 1;
static __thread NNUEFinnyEntry g_finny[2][NNUE_V2_INPUT_BUCKETS][2];

static void updateActiveFlag(void) {
    g_nnueActive = g_net.loaded && g_net.enabled;
    g_nnueMirrored = g_net.loaded && (g_net.version == 2);
}

static inline int16_t readLE16(const uint8_t* p) {
    uint16_t v = (uint16_t)p[0] | ((uint16_t)p[1] << 8);
    return (int16_t)v;
}

static inline size_t padded64(size_t raw) {
    return ((raw + 63) / 64) * 64;
}

bool nnueLoadBuffer(const uint8_t* data, size_t size) {
    if (!data) return false;

    int version = 0;
    int numInputs = 0, hidden = 0, outBuckets = 0;
    size_t expectedRaw = 0;

    if (size >= NNUE_V1_RAW_BYTES && size <= padded64(NNUE_V1_RAW_BYTES)) {
        version = 1;
        numInputs = NNUE_BASE_INPUTS;
        hidden = NNUE_V1_HIDDEN;
        outBuckets = 1;
        expectedRaw = NNUE_V1_RAW_BYTES;
    } else if (size >= NNUE_V2_RAW_BYTES && size <= padded64(NNUE_V2_RAW_BYTES)) {
        version = 2;
        numInputs = NNUE_V2_INPUTS;
        hidden = NNUE_V2_HIDDEN;
        outBuckets = NNUE_V2_OUT_BUCKETS;
        expectedRaw = NNUE_V2_RAW_BYTES;
    } else {
        return false;
    }

    size_t off = 0;
    for (int f = 0; f < numInputs; f++) {
        for (int h = 0; h < hidden; h++) {
            g_net.ftW[f][h] = readLE16(data + off);
            off += 2;
        }
    }
    for (int h = 0; h < hidden; h++) {
        g_net.ftB[h] = readLE16(data + off);
        off += 2;
    }

    int maxAbsOutW = 0;
    for (int b = 0; b < outBuckets; b++) {
        for (int p = 0; p < 2; p++) {
            for (int h = 0; h < hidden; h++) {
                int16_t w = readLE16(data + off);
                off += 2;
                g_net.outW[b][p][h] = w;
                int a = w < 0 ? -w : w;
                if (a > maxAbsOutW) maxAbsOutW = a;
            }
        }
    }
    for (int b = 0; b < outBuckets; b++) {
        g_net.outB[b] = readLE16(data + off);
        off += 2;
    }

    if (off != expectedRaw) return false;

    g_net.version = version;
    g_net.numInputs = numInputs;
    g_net.hidden = hidden;
    g_net.outBuckets = outBuckets;
    g_net.fastAvx2Mul = (maxAbsOutW <= 128);
    g_net.loaded = true;
    g_finnyGen++;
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
    bool validV1 = (size >= NNUE_V1_RAW_BYTES && size <= padded64(NNUE_V1_RAW_BYTES));
    bool validV2 = (size >= NNUE_V2_RAW_BYTES && size <= padded64(NNUE_V2_RAW_BYTES));
    if (!validV1 && !validV2) {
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
    g_net.version = 0;
    g_net.path[0] = '\0';
    g_finnyGen++;
    updateActiveFlag();
}

void nnueSetEnabled(bool enabled) {
    g_net.enabled = enabled;
    updateActiveFlag();
}

bool nnueIsLoaded(void) { return g_net.loaded; }
bool nnueIsEnabled(void) { return g_net.enabled; }
int nnueVersion(void) { return g_net.loaded ? g_net.version : 0; }
const char* nnueLoadedPath(void) { return g_net.path; }

void nnueResetStack(Position* pos) {
    pos->nnuePly = 0;
    pos->nnueStack[0].computed[WHITE_INDEX] = false;
    pos->nnueStack[0].computed[BLACK_INDEX] = false;
}

/* ==================== SIMD / Scalar Accumulator Kernels ==================== */

static void accAddInPlace(int16_t* dst, const int16_t* add0, int hidden) {
#if defined(__AVX2__)
    for (int i = 0; i < hidden; i += 64) {
        __m256i v0 = _mm256_loadu_si256((const __m256i*)(dst + i));
        __m256i v1 = _mm256_loadu_si256((const __m256i*)(dst + i + 16));
        __m256i v2 = _mm256_loadu_si256((const __m256i*)(dst + i + 32));
        __m256i v3 = _mm256_loadu_si256((const __m256i*)(dst + i + 48));
        v0 = _mm256_add_epi16(v0, _mm256_load_si256((const __m256i*)(add0 + i)));
        v1 = _mm256_add_epi16(v1, _mm256_load_si256((const __m256i*)(add0 + i + 16)));
        v2 = _mm256_add_epi16(v2, _mm256_load_si256((const __m256i*)(add0 + i + 32)));
        v3 = _mm256_add_epi16(v3, _mm256_load_si256((const __m256i*)(add0 + i + 48)));
        _mm256_storeu_si256((__m256i*)(dst + i), v0);
        _mm256_storeu_si256((__m256i*)(dst + i + 16), v1);
        _mm256_storeu_si256((__m256i*)(dst + i + 32), v2);
        _mm256_storeu_si256((__m256i*)(dst + i + 48), v3);
    }
#else
    for (int i = 0; i < hidden; i++) {
        dst[i] = (int16_t)(dst[i] + add0[i]);
    }
#endif
}

static void accSubInPlace(int16_t* dst, const int16_t* sub0, int hidden) {
#if defined(__AVX2__)
    for (int i = 0; i < hidden; i += 64) {
        __m256i v0 = _mm256_loadu_si256((const __m256i*)(dst + i));
        __m256i v1 = _mm256_loadu_si256((const __m256i*)(dst + i + 16));
        __m256i v2 = _mm256_loadu_si256((const __m256i*)(dst + i + 32));
        __m256i v3 = _mm256_loadu_si256((const __m256i*)(dst + i + 48));
        v0 = _mm256_sub_epi16(v0, _mm256_load_si256((const __m256i*)(sub0 + i)));
        v1 = _mm256_sub_epi16(v1, _mm256_load_si256((const __m256i*)(sub0 + i + 16)));
        v2 = _mm256_sub_epi16(v2, _mm256_load_si256((const __m256i*)(sub0 + i + 32)));
        v3 = _mm256_sub_epi16(v3, _mm256_load_si256((const __m256i*)(sub0 + i + 48)));
        _mm256_storeu_si256((__m256i*)(dst + i), v0);
        _mm256_storeu_si256((__m256i*)(dst + i + 16), v1);
        _mm256_storeu_si256((__m256i*)(dst + i + 32), v2);
        _mm256_storeu_si256((__m256i*)(dst + i + 48), v3);
    }
#else
    for (int i = 0; i < hidden; i++) {
        dst[i] = (int16_t)(dst[i] - sub0[i]);
    }
#endif
}

static void accSub1Add1(int16_t* dst, const int16_t* src,
                        const int16_t* sub0, const int16_t* add0, int hidden) {
#if defined(__AVX2__)
    for (int i = 0; i < hidden; i += 64) {
        __m256i v0 = _mm256_loadu_si256((const __m256i*)(src + i));
        __m256i v1 = _mm256_loadu_si256((const __m256i*)(src + i + 16));
        __m256i v2 = _mm256_loadu_si256((const __m256i*)(src + i + 32));
        __m256i v3 = _mm256_loadu_si256((const __m256i*)(src + i + 48));
        v0 = _mm256_add_epi16(_mm256_sub_epi16(v0, _mm256_load_si256((const __m256i*)(sub0 + i))),
                              _mm256_load_si256((const __m256i*)(add0 + i)));
        v1 = _mm256_add_epi16(_mm256_sub_epi16(v1, _mm256_load_si256((const __m256i*)(sub0 + i + 16))),
                              _mm256_load_si256((const __m256i*)(add0 + i + 16)));
        v2 = _mm256_add_epi16(_mm256_sub_epi16(v2, _mm256_load_si256((const __m256i*)(sub0 + i + 32))),
                              _mm256_load_si256((const __m256i*)(add0 + i + 32)));
        v3 = _mm256_add_epi16(_mm256_sub_epi16(v3, _mm256_load_si256((const __m256i*)(sub0 + i + 48))),
                              _mm256_load_si256((const __m256i*)(add0 + i + 48)));
        _mm256_storeu_si256((__m256i*)(dst + i), v0);
        _mm256_storeu_si256((__m256i*)(dst + i + 16), v1);
        _mm256_storeu_si256((__m256i*)(dst + i + 32), v2);
        _mm256_storeu_si256((__m256i*)(dst + i + 48), v3);
    }
#else
    for (int i = 0; i < hidden; i++) {
        dst[i] = (int16_t)(src[i] - sub0[i] + add0[i]);
    }
#endif
}

static void accSub2Add1(int16_t* dst, const int16_t* src,
                        const int16_t* sub0, const int16_t* sub1,
                        const int16_t* add0, int hidden) {
#if defined(__AVX2__)
    for (int i = 0; i < hidden; i += 64) {
        __m256i v0 = _mm256_loadu_si256((const __m256i*)(src + i));
        __m256i v1 = _mm256_loadu_si256((const __m256i*)(src + i + 16));
        __m256i v2 = _mm256_loadu_si256((const __m256i*)(src + i + 32));
        __m256i v3 = _mm256_loadu_si256((const __m256i*)(src + i + 48));
        v0 = _mm256_sub_epi16(v0, _mm256_load_si256((const __m256i*)(sub0 + i)));
        v1 = _mm256_sub_epi16(v1, _mm256_load_si256((const __m256i*)(sub0 + i + 16)));
        v2 = _mm256_sub_epi16(v2, _mm256_load_si256((const __m256i*)(sub0 + i + 32)));
        v3 = _mm256_sub_epi16(v3, _mm256_load_si256((const __m256i*)(sub0 + i + 48)));
        v0 = _mm256_sub_epi16(v0, _mm256_load_si256((const __m256i*)(sub1 + i)));
        v1 = _mm256_sub_epi16(v1, _mm256_load_si256((const __m256i*)(sub1 + i + 16)));
        v2 = _mm256_sub_epi16(v2, _mm256_load_si256((const __m256i*)(sub1 + i + 32)));
        v3 = _mm256_sub_epi16(v3, _mm256_load_si256((const __m256i*)(sub1 + i + 48)));
        v0 = _mm256_add_epi16(v0, _mm256_load_si256((const __m256i*)(add0 + i)));
        v1 = _mm256_add_epi16(v1, _mm256_load_si256((const __m256i*)(add0 + i + 16)));
        v2 = _mm256_add_epi16(v2, _mm256_load_si256((const __m256i*)(add0 + i + 32)));
        v3 = _mm256_add_epi16(v3, _mm256_load_si256((const __m256i*)(add0 + i + 48)));
        _mm256_storeu_si256((__m256i*)(dst + i), v0);
        _mm256_storeu_si256((__m256i*)(dst + i + 16), v1);
        _mm256_storeu_si256((__m256i*)(dst + i + 32), v2);
        _mm256_storeu_si256((__m256i*)(dst + i + 48), v3);
    }
#else
    for (int i = 0; i < hidden; i++) {
        dst[i] = (int16_t)(src[i] - sub0[i] - sub1[i] + add0[i]);
    }
#endif
}

static void accSub2Add2(int16_t* dst, const int16_t* src,
                        const int16_t* sub0, const int16_t* sub1,
                        const int16_t* add0, const int16_t* add1, int hidden) {
#if defined(__AVX2__)
    for (int i = 0; i < hidden; i += 64) {
        __m256i v0 = _mm256_loadu_si256((const __m256i*)(src + i));
        __m256i v1 = _mm256_loadu_si256((const __m256i*)(src + i + 16));
        __m256i v2 = _mm256_loadu_si256((const __m256i*)(src + i + 32));
        __m256i v3 = _mm256_loadu_si256((const __m256i*)(src + i + 48));
        v0 = _mm256_sub_epi16(v0, _mm256_load_si256((const __m256i*)(sub0 + i)));
        v1 = _mm256_sub_epi16(v1, _mm256_load_si256((const __m256i*)(sub0 + i + 16)));
        v2 = _mm256_sub_epi16(v2, _mm256_load_si256((const __m256i*)(sub0 + i + 32)));
        v3 = _mm256_sub_epi16(v3, _mm256_load_si256((const __m256i*)(sub0 + i + 48)));
        v0 = _mm256_sub_epi16(v0, _mm256_load_si256((const __m256i*)(sub1 + i)));
        v1 = _mm256_sub_epi16(v1, _mm256_load_si256((const __m256i*)(sub1 + i + 16)));
        v2 = _mm256_sub_epi16(v2, _mm256_load_si256((const __m256i*)(sub1 + i + 32)));
        v3 = _mm256_sub_epi16(v3, _mm256_load_si256((const __m256i*)(sub1 + i + 48)));
        v0 = _mm256_add_epi16(v0, _mm256_load_si256((const __m256i*)(add0 + i)));
        v1 = _mm256_add_epi16(v1, _mm256_load_si256((const __m256i*)(add0 + i + 16)));
        v2 = _mm256_add_epi16(v2, _mm256_load_si256((const __m256i*)(add0 + i + 32)));
        v3 = _mm256_add_epi16(v3, _mm256_load_si256((const __m256i*)(add0 + i + 48)));
        v0 = _mm256_add_epi16(v0, _mm256_load_si256((const __m256i*)(add1 + i)));
        v1 = _mm256_add_epi16(v1, _mm256_load_si256((const __m256i*)(add1 + i + 16)));
        v2 = _mm256_add_epi16(v2, _mm256_load_si256((const __m256i*)(add1 + i + 32)));
        v3 = _mm256_add_epi16(v3, _mm256_load_si256((const __m256i*)(add1 + i + 48)));
        _mm256_storeu_si256((__m256i*)(dst + i), v0);
        _mm256_storeu_si256((__m256i*)(dst + i + 16), v1);
        _mm256_storeu_si256((__m256i*)(dst + i + 32), v2);
        _mm256_storeu_si256((__m256i*)(dst + i + 48), v3);
    }
#else
    for (int i = 0; i < hidden; i++) {
        dst[i] = (int16_t)(src[i] - sub0[i] - sub1[i] + add0[i] + add1[i]);
    }
#endif
}

static void refreshPerspectiveAt(const Position* pos, NNUEAccumulator* dst, int persp) {
    const int hidden = g_net.hidden;
    const int kingSq = (persp == WHITE_INDEX) ? pos->KSquare : pos->kSquare;
    const int relKingSq = persp ? (kingSq ^ 56) : kingSq;
    const int kb = g_nnueMirrored ? (int)NNUE_V2_KING_BUCKET[relKingSq] : 0;
    const int flipIdx = (g_nnueMirrored && (relKingSq & 7) > 3) ? 1 : 0;

    NNUEFinnyEntry* fe = &g_finny[persp][kb][flipIdx];
    int16_t* cached = fe->acc;

    if (fe->gen != g_finnyGen) {
        memcpy(cached, g_net.ftB, (size_t)hidden * sizeof(int16_t));
        uint64_t occ = pos->occupied;
        while (occ) {
            int sq = __builtin_ctzll(occ);
            occ &= occ - 1;
            int feat = nnueFeatureIndex(pos->board[sq], sq, persp, kingSq);
            accAddInPlace(cached, g_net.ftW[feat], hidden);
        }
        memcpy(fe->pieces, pos->pieces, sizeof(fe->pieces));
        fe->gen = g_finnyGen;
    } else {
        int addFeats[32];
        int subFeats[32];
        int nAdd = 0;
        int nSub = 0;

        for (int c = 0; c < 2; c++) {
            int colorBit = (c == WHITE_INDEX) ? White : Black;
            for (int pt = Pawn; pt <= King; pt++) {
                uint64_t prevBB = fe->pieces[c][pt];
                uint64_t currBB = pos->pieces[c][pt];
                if (prevBB == currBB) continue;

                int piece = pt | colorBit;
                uint64_t removed = prevBB & ~currBB;
                while (removed) {
                    int sq = __builtin_ctzll(removed);
                    removed &= removed - 1;
                    subFeats[nSub++] = nnueFeatureIndex(piece, sq, persp, kingSq);
                }
                uint64_t added = currBB & ~prevBB;
                while (added) {
                    int sq = __builtin_ctzll(added);
                    added &= added - 1;
                    addFeats[nAdd++] = nnueFeatureIndex(piece, sq, persp, kingSq);
                }
                fe->pieces[c][pt] = currBB;
            }
        }

        int i = 0, j = 0;
        while (i + 1 < nSub && j + 1 < nAdd) {
            accSub2Add2(cached, cached,
                        g_net.ftW[subFeats[i]], g_net.ftW[subFeats[i + 1]],
                        g_net.ftW[addFeats[j]], g_net.ftW[addFeats[j + 1]], hidden);
            i += 2;
            j += 2;
        }
        while (i < nSub && j < nAdd) {
            accSub1Add1(cached, cached,
                        g_net.ftW[subFeats[i]], g_net.ftW[addFeats[j]], hidden);
            i++;
            j++;
        }
        while (i < nSub) {
            accSubInPlace(cached, g_net.ftW[subFeats[i]], hidden);
            i++;
        }
        while (j < nAdd) {
            accAddInPlace(cached, g_net.ftW[addFeats[j]], hidden);
            j++;
        }
    }

    memcpy(dst->acc[persp], cached, (size_t)hidden * sizeof(int16_t));
    dst->computed[persp] = true;
}

void nnueRefresh(Position* pos) {
    pos->nnuePly = 0;
    if (!g_net.loaded) {
        pos->nnueStack[0].computed[WHITE_INDEX] = false;
        pos->nnueStack[0].computed[BLACK_INDEX] = false;
        return;
    }
    refreshPerspectiveAt(pos, &pos->nnueStack[0], WHITE_INDEX);
    refreshPerspectiveAt(pos, &pos->nnueStack[0], BLACK_INDEX);
}

static void applyDeltaPerspective(NNUEAccumulator* dst, const NNUEAccumulator* src, int persp) {
    const int hidden = g_net.hidden;
    const NNUEDelta* d = &dst->delta;
    const int16_t* subIdx = (persp == WHITE_INDEX) ? d->subW : d->subB;
    const int16_t* addIdx = (persp == WHITE_INDEX) ? d->addW : d->addB;

    if (d->numSub == 1 && d->numAdd == 1) {
        accSub1Add1(dst->acc[persp], src->acc[persp],
                    g_net.ftW[subIdx[0]], g_net.ftW[addIdx[0]], hidden);
    } else if (d->numSub == 2 && d->numAdd == 1) {
        accSub2Add1(dst->acc[persp], src->acc[persp],
                    g_net.ftW[subIdx[0]], g_net.ftW[subIdx[1]],
                    g_net.ftW[addIdx[0]], hidden);
    } else {
        accSub2Add2(dst->acc[persp], src->acc[persp],
                    g_net.ftW[subIdx[0]], g_net.ftW[subIdx[1]],
                    g_net.ftW[addIdx[0]], g_net.ftW[addIdx[1]], hidden);
    }
    dst->computed[persp] = true;
}

static inline void ensurePerspectiveComputed(Position* pos, int persp) {
    int p = pos->nnuePly;
    if (pos->nnueStack[p].computed[persp]) return;

    int k = p;
    while (k >= 0 && !pos->nnueStack[k].computed[persp]) {
        if (pos->nnueStack[k].delta.needRefresh[persp]) {
            refreshPerspectiveAt(pos, &pos->nnueStack[p], persp);
            return;
        }
        k--;
    }

    if (k < 0 || (p - k) > 8) {
        refreshPerspectiveAt(pos, &pos->nnueStack[p], persp);
        return;
    }

    for (int j = k + 1; j <= p; j++) {
        applyDeltaPerspective(&pos->nnueStack[j], &pos->nnueStack[j - 1], persp);
    }
}

/* ==================== SCReLU Output Evaluation ==================== */

static inline int finalizeOutput(int64_t sum, int bucket) {
    int64_t scaled = (sum / NNUE_QA + (int64_t)g_net.outB[bucket]) * NNUE_SCALE;
    int64_t eval = scaled / ((int64_t)NNUE_QA * NNUE_QB);

    const int maxScore = MATE_THRESHOLD - 256;
    if (eval > maxScore) eval = maxScore;
    if (eval < -maxScore) eval = -maxScore;
    return (int)eval;
}

static int64_t screluDotScalar(const int16_t* us, const int16_t* them, int bucket, int hidden) {
    int64_t sum = 0;
    const int16_t* wu = g_net.outW[bucket][0];
    const int16_t* wt = g_net.outW[bucket][1];
    for (int i = 0; i < hidden; i++) {
        int32_t cu = us[i];
        if (cu < 0) cu = 0;
        else if (cu > NNUE_QA) cu = NNUE_QA;
        sum += (int64_t)(cu * cu) * (int64_t)wu[i];

        int32_t ct = them[i];
        if (ct < 0) ct = 0;
        else if (ct > NNUE_QA) ct = NNUE_QA;
        sum += (int64_t)(ct * ct) * (int64_t)wt[i];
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

static int64_t screluDotAvx2(const int16_t* us, const int16_t* them, int bucket, int hidden) {
    const __m256i zero = _mm256_setzero_si256();
    const __m256i qa = _mm256_set1_epi16(NNUE_QA);
    const int16_t* wUs = g_net.outW[bucket][0];
    const int16_t* wThem = g_net.outW[bucket][1];
    __m256i sumVec0 = _mm256_setzero_si256();
    __m256i sumVec1 = _mm256_setzero_si256();

    /*
     * Overflow check for HL = 768 (1536 total neurons across 8 int32 lanes = 192/lane):
     * 192 * (255 * 255 * 128) = 1,598,054,400 < 2,147,483,647 (INT32_MAX). Guaranteed safe!
     */
    for (int i = 0; i < hidden; i += 32) {
        __m256i vu0 = _mm256_loadu_si256((const __m256i*)(us + i));
        __m256i vu1 = _mm256_loadu_si256((const __m256i*)(us + i + 16));
        vu0 = _mm256_min_epi16(_mm256_max_epi16(vu0, zero), qa);
        vu1 = _mm256_min_epi16(_mm256_max_epi16(vu1, zero), qa);
        __m256i wu0 = _mm256_load_si256((const __m256i*)(wUs + i));
        __m256i wu1 = _mm256_load_si256((const __m256i*)(wUs + i + 16));
        sumVec0 = _mm256_add_epi32(sumVec0, _mm256_madd_epi16(_mm256_mullo_epi16(vu0, wu0), vu0));
        sumVec1 = _mm256_add_epi32(sumVec1, _mm256_madd_epi16(_mm256_mullo_epi16(vu1, wu1), vu1));

        __m256i vt0 = _mm256_loadu_si256((const __m256i*)(them + i));
        __m256i vt1 = _mm256_loadu_si256((const __m256i*)(them + i + 16));
        vt0 = _mm256_min_epi16(_mm256_max_epi16(vt0, zero), qa);
        vt1 = _mm256_min_epi16(_mm256_max_epi16(vt1, zero), qa);
        __m256i wt0 = _mm256_load_si256((const __m256i*)(wThem + i));
        __m256i wt1 = _mm256_load_si256((const __m256i*)(wThem + i + 16));
        sumVec0 = _mm256_add_epi32(sumVec0, _mm256_madd_epi16(_mm256_mullo_epi16(vt0, wt0), vt0));
        sumVec1 = _mm256_add_epi32(sumVec1, _mm256_madd_epi16(_mm256_mullo_epi16(vt1, wt1), vt1));
    }
    return hsum256_epi32(sumVec0) + hsum256_epi32(sumVec1);
}
#endif

int nnueEvaluate(Position* pos) {
    ensurePerspectiveComputed(pos, WHITE_INDEX);
    ensurePerspectiveComputed(pos, BLACK_INDEX);

    const NNUEAccumulator* entry = &pos->nnueStack[pos->nnuePly];
    const int16_t* us = entry->acc[pos->whiteToMove ? WHITE_INDEX : BLACK_INDEX];
    const int16_t* them = entry->acc[pos->whiteToMove ? BLACK_INDEX : WHITE_INDEX];
    int bucket = (g_net.outBuckets > 1) ? nnueOutputBucket(pos) : 0;

    int64_t sum;
#if defined(__AVX2__)
    if (g_net.fastAvx2Mul) {
        sum = screluDotAvx2(us, them, bucket, g_net.hidden);
    } else {
        sum = screluDotScalar(us, them, bucket, g_net.hidden);
    }
#else
    sum = screluDotScalar(us, them, bucket, g_net.hidden);
#endif
    return finalizeOutput(sum, bucket);
}

int nnueEvaluateScalar(const Position* pos) {
    const int hidden = g_net.hidden;
    int16_t accW[NNUE_MAX_HIDDEN];
    int16_t accB[NNUE_MAX_HIDDEN];
    memcpy(accW, g_net.ftB, (size_t)hidden * sizeof(int16_t));
    memcpy(accB, g_net.ftB, (size_t)hidden * sizeof(int16_t));

    for (int sq = 0; sq < 64; sq++) {
        int p = pos->board[sq];
        if (isVacant(p)) continue;
        int fw = nnueFeatureIndex(p, sq, WHITE_INDEX, pos->KSquare);
        int fb = nnueFeatureIndex(p, sq, BLACK_INDEX, pos->kSquare);
        for (int h = 0; h < hidden; h++) {
            accW[h] = (int16_t)(accW[h] + g_net.ftW[fw][h]);
            accB[h] = (int16_t)(accB[h] + g_net.ftW[fb][h]);
        }
    }

    const int16_t* us = pos->whiteToMove ? accW : accB;
    const int16_t* them = pos->whiteToMove ? accB : accW;
    int bucket = (g_net.outBuckets > 1) ? nnueOutputBucket(pos) : 0;
    return finalizeOutput(screluDotScalar(us, them, bucket, hidden), bucket);
}
