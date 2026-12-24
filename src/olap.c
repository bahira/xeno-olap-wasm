// xeno-olap-wasm -- exact, envelope-pruned scans over compressed FP32 tiles.
//
// Scalar portable reimplementation of the XENO-OLAP-16G idea from
// bahira/xeno-dna (MIT): a logical table of NTILES * 256 rows * 64 FP32
// columns (64 KiB per tile) is stored losslessly as
//   first row raw | rotation predictor | order-preserving float deltas |
//   2-bit codes (0, -1, +1, escape) | zigzag varint exceptions,
// plus one max-exponent byte per tile. A WHERE predicate can then skip a
// whole tile without decompressing it when pow2(emax) <= threshold.
//
// This file is freestanding: it compiles natively (gcc) and to wasm32 with
// zero imports (zig cc -target wasm32-freestanding -nostdlib).

#include <stdint.h>
#include <stddef.h>

#define OLAP_T 256
#define OLAP_D 64
#define TILE_FLOATS (OLAP_T * OLAP_D)
#define TILE_BYTES (TILE_FLOATS * 4)
#define QBYTES ((OLAP_T - 1) * OLAP_D / 4)
#define TILE_SCRATCH 16384

#ifdef __wasm__
#define IS_WASM 1
#else
#define IS_WASM 0
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#endif

// 64-dim rotation field: pair k rotates by 10000^(-2k/64) rad per row.
static const float ROT_C[OLAP_D / 2] = {
    0.540302306f, 0.731760976f, 0.84600911f, 0.91239586f, 0.95041528f, 0.972014449f, 0.984230234f, 0.991121771f,
    0.995004165f, 0.997189611f, 0.998419278f, 0.999110992f, 0.999500042f, 0.999718843f, 0.99984189f, 0.999911087f,
    0.99995f, 0.999971883f, 0.999984189f, 0.999991109f, 0.999995f, 0.999997188f, 0.999998419f, 0.999999111f,
    0.9999995f, 0.999999719f, 0.999999842f, 0.999999911f, 0.99999995f, 0.999999972f, 0.999999984f, 0.999999991f};
static const float ROT_S[OLAP_D / 2] = {
    0.841470985f, 0.68156135f, 0.53316844f, 0.409308924f, 0.310983593f, 0.234921076f, 0.176892186f, 0.132957266f,
    0.0998334166f, 0.0749191579f, 0.0562044992f, 0.0421571532f, 0.0316175064f, 0.0237115146f, 0.0177818569f, 0.0133348191f,
    0.00999983333f, 0.00749887181f, 0.00562338361f, 0.00421695254f, 0.00316227239f, 0.00237137148f, 0.00177827847f, 0.00133352104f,
    0.000999999833f, 0.000749894139f, 0.000562341296f, 0.000421696491f, 0.000316227761f, 0.000237137368f, 0.00017782794f, 0.000133352143f};
static const float PH_C[OLAP_D / 2] = {
    1.0f, 0.955336489f, 0.825335615f, 0.621609968f, 0.362357754f, 0.0707372017f, -0.227202095f, -0.504846105f,
    -0.737393716f, -0.904072142f, -0.989992497f, -0.98747977f, -0.896758416f, -0.725932304f, -0.490260821f, -0.210795799f,
    0.0874989834f, 0.377977743f, 0.634692876f, 0.834712785f, 0.960170287f, 0.999858636f, 0.950232592f, 0.8157251f,
    0.608351315f, 0.346635318f, 0.0539554206f, -0.243544154f, -0.519288654f, -0.748646646f, -0.911130262f, -0.992225325f};
static const float PH_S[OLAP_D / 2] = {
    0.0f, 0.295520207f, 0.564642473f, 0.78332691f, 0.932039086f, 0.997494987f, 0.973847631f, 0.863209367f,
    0.675463181f, 0.42737988f, 0.141120008f, -0.157745694f, -0.442520443f, -0.687766159f, -0.871575772f, -0.977530118f,
    -0.996164609f, -0.925814682f, -0.772764488f, -0.550685543f, -0.279415498f, 0.0168139005f, 0.311541364f, 0.578439764f,
    0.793667864f, 0.937999977f, 0.998543345f, 0.969889811f, 0.854598908f, 0.66296923f, 0.412118485f, 0.124454424f};

// ---------------------------------------------------------------- libc-lite
#if IS_WASM
__attribute__((used)) void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    while (n--) *d++ = *s++;
    return dst;
}
__attribute__((used)) void *memset(void *dst, int c, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    while (n--) *d++ = (unsigned char)c;
    return dst;
}
__attribute__((used)) int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *x = (const unsigned char *)a, *y = (const unsigned char *)b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}
#endif

// ---------------------------------------------------------------- bump pool
static unsigned char *g_pool;
static size_t g_pool_used, g_pool_cap;

#if IS_WASM
extern unsigned char __heap_base;
static void pool_init(size_t cap_hint) {
    (void)cap_hint;
    g_pool = &__heap_base;
    g_pool_used = 0;
    g_pool_cap = 0;
}
static int pool_reserve(size_t need) {
    size_t pages = (need + 65535) / 65536;
    if ((int32_t)__builtin_wasm_memory_grow(0, pages) < 0) return 0;
    g_pool_cap += pages * 65536;
    return 1;
}
#else
static void pool_init(size_t cap_hint) {
    g_pool = (unsigned char *)malloc(cap_hint);
    g_pool_used = 0;
    g_pool_cap = g_pool ? cap_hint : 0;
}
static int pool_reserve(size_t need) { (void)need; return 0; }
#endif

static void *pool_alloc(size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (g_pool_used + n > g_pool_cap && !pool_reserve(g_pool_used + n - g_pool_cap)) return 0;
    void *p = g_pool + g_pool_used;
    g_pool_used += n;
    return p;
}

// ---------------------------------------------------------------- utilities
static inline uint64_t splitmix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static inline uint32_t f2u(float f) { union { float f; uint32_t u; } v; v.f = f; return v.u; }
static inline float u2f(uint32_t u) { union { float f; uint32_t u; } v; v.u = u; return v.f; }
static inline uint32_t phi32(uint32_t u) { return (u & 0x80000000u) ? ~u : (u | 0x80000000u); }
static inline uint32_t phi32_inv(uint32_t p) { return (p & 0x80000000u) ? (p & 0x7FFFFFFFu) : ~p; }

static int is_fault_tile(uint64_t tid, int *out_t, int *out_d, float *out_val) {
    uint64_t h = splitmix64(tid ^ 0xFEEDFACECAFE1234ULL);
    if ((h % 1747ULL) == 321ULL) {
        if (out_t) *out_t = (int)((h >> 16) % (OLAP_T - 2)) + 2;
        if (out_d) *out_d = (int)((h >> 24) % OLAP_D);
        if (out_val) *out_val = 20.0f + (float)(h & 0xFF) * 0.1f;
        return 1;
    }
    return 0;
}

static inline void rot_pair(float x, float y, int k, float *nx, float *ny) {
    float c = ROT_C[k], s = ROT_S[k];
    *nx = x * c - y * s;
    *ny = x * s + y * c;
}

static void gen_tile(uint64_t tid, float *out) {
    uint64_t h = splitmix64(tid + 7);
    float amp = 0.5f + 0.5f * (float)((h & 0xFF) / 255.0);
    float c0 = amp * ((float)((h >> 8) & 0xFF) / 255.0f - 0.5f);
    float s0 = amp * ((float)((h >> 16) & 0xFF) / 255.0f - 0.5f);
    for (int k = 0; k < OLAP_D / 2; k++) {
        out[2 * k] = c0 * PH_C[k] - s0 * PH_S[k];
        out[2 * k + 1] = s0 * PH_C[k] + c0 * PH_S[k];
    }
    for (int t = 1; t < OLAP_T; t++) {
        const float *prev = out + (t - 1) * OLAP_D;
        float *cur = out + t * OLAP_D;
        for (int k = 0; k < OLAP_D / 2; k++) rot_pair(prev[2 * k], prev[2 * k + 1], k, &cur[2 * k], &cur[2 * k + 1]);
    }
    int ft, fd; float fv;
    if (is_fault_tile(tid, &ft, &fd, &fv)) out[ft * OLAP_D + fd] = fv;
}

static void predict_row(const float *prev, float *prd) {
    for (int k = 0; k < OLAP_D / 2; k++) rot_pair(prev[2 * k], prev[2 * k + 1], k, &prd[2 * k], &prd[2 * k + 1]);
}

static inline size_t enc_sv(int32_t v, uint8_t *dst) {
    uint32_t z = ((uint32_t)v << 1) ^ (uint32_t)(v >> 31);
    size_t n = 0;
    while (z >= 0x80U) { dst[n++] = (uint8_t)((z & 0x7FU) | 0x80U); z >>= 7; }
    dst[n++] = (uint8_t)z;
    return n;
}
static inline int32_t dec_sv(const uint8_t **p) {
    const uint8_t *s = *p; uint32_t z = 0; int sh = 0;
    while (1) { uint8_t b = *s++; z |= (uint32_t)(b & 0x7FU) << sh; if (!(b & 0x80U)) break; sh += 7; }
    *p = s;
    return (int32_t)((z >> 1) ^ (0U - (z & 1U)));
}

// Returns 0 if the tile does not fit in TILE_SCRATCH.
static size_t compress_tile(const float *tile, uint8_t *out, uint8_t *out_emax) {
    uint8_t emax = 0;
    for (int i = 0; i < TILE_FLOATS; i++) {
        uint8_t ex = (uint8_t)((f2u(tile[i]) >> 23) & 0xFFU);
        if (ex > emax) emax = ex;
    }
    *out_emax = emax;
    memcpy(out, tile, OLAP_D * sizeof(float));
    uint8_t *qbytes = out + 260;
    uint8_t *exc = qbytes + QBYTES;
    size_t exc_b = 0;
    uint32_t s_idx = 0;
    uint8_t cb = 0; int sh = 0;
    float prd[OLAP_D];
    for (int t = 1; t < OLAP_T; t++) {
        const float *cur = tile + t * OLAP_D;
        predict_row(tile + (t - 1) * OLAP_D, prd);
        for (int d = 0; d < OLAP_D; d++) {
            int32_t diff = (int32_t)((uint32_t)phi32(f2u(cur[d])) - (uint32_t)phi32(f2u(prd[d])));
            uint8_t code = (diff == 0) ? 0 : (diff == -1 ? 1 : (diff == 1 ? 2 : 3));
            if (code == 3) {
                if (260 + QBYTES + exc_b + 5 > TILE_SCRATCH) return 0;
                exc_b += enc_sv(diff, exc + exc_b);
            }
            cb |= (uint8_t)(code << sh); sh += 2;
            if (sh == 8) { qbytes[s_idx >> 2] = cb; cb = 0; sh = 0; }
            s_idx++;
        }
    }
    uint32_t eb32 = (uint32_t)exc_b;
    memcpy(out + 256, &eb32, 4);
    return 260 + QBYTES + exc_b;
}

static void decompress_tile(const uint8_t *in, float *tile) {
    memcpy(tile, in, OLAP_D * sizeof(float));
    const uint8_t *qbytes = in + 260;
    const uint8_t *ep = qbytes + QBYTES;
    float prd[OLAP_D];
    uint32_t s_idx = 0;
    for (int t = 1; t < OLAP_T; t++) {
        float *cur = tile + t * OLAP_D;
        predict_row(tile + (t - 1) * OLAP_D, prd);
        for (int d = 0; d < OLAP_D; d++) {
            uint8_t code = (qbytes[s_idx >> 2] >> ((s_idx & 3U) * 2U)) & 3U;
            int32_t diff = (code == 0) ? 0 : ((code == 1) ? -1 : ((code == 2) ? 1 : dec_sv(&ep)));
            uint32_t u = phi32_inv((int32_t)((uint32_t)phi32(f2u(prd[d])) + (uint32_t)diff));
            cur[d] = u2f(u);
            s_idx++;
        }
    }
}

static void init_pow2(float *p) {
    for (int e = 0; e < 256; e++)
        p[e] = (e == 0) ? 0.0f : (e >= 254 ? 3.4028235e38f : u2f((uint32_t)(e + 1) << 23));
}

static uint64_t milli(float v) { return v <= 0.0f ? 0 : (uint64_t)(v * 1000.0f + 0.5f); }

// res: 0 tiles, 1 logical bytes, 2 arena bytes, 3 pruned tiles, 4 count,
//      5 max_milli, 6 roundtrip errors, 7 gt count, 8 gt max_milli.
static int run_all(uint32_t tiles, float thr, int scan_gt, uint64_t *res) {
    if (tiles == 0) return 5;
    size_t cap_hint = (size_t)tiles * 4600 + (size_t)tiles * 8 + tiles
                    + (size_t)4 * TILE_BYTES + (size_t)16 * 1024 * 1024;
    pool_init(cap_hint);
    uint64_t *offs = (uint64_t *)pool_alloc((size_t)tiles * sizeof(uint64_t));
    uint8_t *emax = (uint8_t *)pool_alloc(tiles);
    float *raw = (float *)pool_alloc(TILE_BYTES);
    uint8_t *scratch = (uint8_t *)pool_alloc(TILE_SCRATCH);
    if (!offs || !emax || !raw || !scratch) return 1;

    uint8_t *arena = 0;
    size_t arena_used = 0;
    for (uint32_t tid = 0; tid < tiles; tid++) {
        gen_tile(tid, raw);
        size_t len = compress_tile(raw, scratch, &emax[tid]);
        if (!len) return 4;
        uint8_t *dst = (uint8_t *)pool_alloc(len);
        if (!dst) return 1;
        if (!arena) arena = dst;
        memcpy(dst, scratch, len);
        offs[tid] = (uint64_t)(dst - arena);
        arena_used += len;
    }

    float *dec = (float *)pool_alloc(TILE_BYTES);
    if (!dec) return 1;

    uint64_t errs = 0;
    uint32_t checks = tiles < 200 ? tiles : 200;
    for (uint32_t i = 0; i < checks; i++) {
        uint64_t tid = splitmix64((uint64_t)i + 42) % tiles;
        gen_tile(tid, raw);
        decompress_tile(arena + offs[tid], dec);
        if (memcmp(raw, dec, TILE_BYTES) != 0) errs++;
    }

    float pow2e[256];
    init_pow2(pow2e);
    uint64_t count = 0, pruned = 0;
    float maxv = -1.0f;
    for (uint32_t tid = 0; tid < tiles; tid++) {
        if (pow2e[emax[tid]] <= thr) { pruned++; continue; }
        decompress_tile(arena + offs[tid], dec);
        for (int k = 0; k < TILE_FLOATS; k++)
            if (dec[k] > thr) { count++; if (dec[k] > maxv) maxv = dec[k]; }
    }

    uint64_t gt_count = 0;
    float gt_max = -1.0f;
    for (uint32_t tid = 0; tid < tiles; tid++) {
        float fv;
        if (is_fault_tile(tid, 0, 0, &fv) && fv > thr) { gt_count++; if (fv > gt_max) gt_max = fv; }
    }

    int status = 0;
    if (errs) status = 2;
    if (count != gt_count || (count && maxv != gt_max)) status = 3;

    if (scan_gt && status == 0) {
        uint64_t sc = 0;
        float sm = -1.0f;
        for (uint32_t tid = 0; tid < tiles; tid++) {
            gen_tile(tid, raw);
            for (int k = 0; k < TILE_FLOATS; k++)
                if (raw[k] > thr) { sc++; if (raw[k] > sm) sm = raw[k]; }
        }
        if (sc != count || (sc && sm != maxv)) status = 3;
    }

    res[0] = tiles;
    res[1] = (uint64_t)tiles * TILE_BYTES;
    res[2] = arena_used;
    res[3] = pruned;
    res[4] = count;
    res[5] = milli(maxv);
    res[6] = errs;
    res[7] = gt_count;
    res[8] = milli(gt_max);
    return status;
}

// ---------------------------------------------------------------- wasm ABI
#if IS_WASM
static uint64_t g_results[10];

__attribute__((export_name("results_ptr"))) uint64_t *results_ptr(void) { return g_results; }

__attribute__((export_name("run"))) uint32_t run(uint32_t tiles, uint32_t thr_milli) {
    float thr = (float)thr_milli / 1000.0f;
    uint64_t res[9];
    int status = run_all(tiles, thr, 0, res);
    for (int i = 0; i < 9; i++) g_results[i] = res[i];
    g_results[9] = (uint64_t)status;
    return (uint32_t)status;
}
#endif

// ---------------------------------------------------------------- native CLI
#if !IS_WASM
static double now_s(void) { return (double)clock() / (double)CLOCKS_PER_SEC; }

int main(int argc, char **argv) {
    uint32_t tiles = 4096;
    float thr = 15.0f;
    int scan_gt = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--tiles") && i + 1 < argc) tiles = (uint32_t)strtoul(argv[++i], 0, 10);
        else if (!strcmp(argv[i], "--thr") && i + 1 < argc) thr = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--scan-gt")) scan_gt = 1;
        else { fprintf(stderr, "usage: %s [--tiles N] [--thr X] [--scan-gt]\n", argv[0]); return 2; }
    }
    uint64_t res[9];
    double t0 = now_s();
    int status = run_all(tiles, thr, scan_gt, res);
    double dt = now_s() - t0;
    printf("PARAMS tiles=%llu thr_milli=%llu logical_bytes=%llu arena_bytes=%llu pruned=%llu "
           "count=%llu max_milli=%llu errs=%llu gt_count=%llu gt_max_milli=%llu status=%d\n",
           (unsigned long long)res[0], (unsigned long long)milli(thr), (unsigned long long)res[1],
           (unsigned long long)res[2], (unsigned long long)res[3], (unsigned long long)res[4],
           (unsigned long long)res[5], (unsigned long long)res[6], (unsigned long long)res[7],
           (unsigned long long)res[8], status);
    printf("STATUS %d | %.2f s | %.2f GiB logical -> %.2f MiB (x%.1f) | pruned %.4f%% | query COUNT=%llu MAX=%.2f\n",
           status, dt, (double)res[1] / 1073741824.0, (double)res[2] / 1048576.0,
           (double)res[1] / (double)(res[2] ? res[2] : 1),
           100.0 * (double)res[3] / (double)(res[0] ? res[0] : 1),
           (unsigned long long)res[4], (double)res[5] / 1000.0);
    return status;
}
#endif
