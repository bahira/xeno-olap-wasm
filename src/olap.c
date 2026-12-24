// xeno-olap-wasm -- exact, envelope-pruned scans over compressed FP32 tiles.
//
// Scalar portable reimplementation of the XENO-OLAP-16G idea from
// bahira/xeno-dna (MIT). A logical table of NTILES * 256 rows * 64 FP32
// columns (64 KiB per tile) is stored losslessly as
//   first row raw | rotation predictor | order-preserving float deltas |
//   2-bit codes (0, -1, +1, escape) | zigzag varint exceptions,
// plus per-tile max-exponent and per-column min/max zone maps. A WHERE
// predicate can then skip a whole tile without decompressing it.
//
// Persistent format (.xolap): 64-byte header, index (offsets, emax, zmin,
// zmax), then the compressed arena; CRC32C covers index+arena.
//
// Freestanding: compiles natively (gcc) and to wasm32 with zero imports
// (zig cc -target wasm32-freestanding -nostdlib).

#include <stdint.h>
#include <stddef.h>

#define OLAP_T 256
#define OLAP_D 64
#define TILE_FLOATS (OLAP_T * OLAP_D)
#define TILE_BYTES (TILE_FLOATS * 4)
#define QBYTES ((OLAP_T - 1) * OLAP_D / 4)
#define TILE_SCRATCH (96 * 1024)

#define XOLAP_MAGIC "XOLAP01"
#define XOLAP_VERSION 1
#define XOLAP_HEADER 64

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
    if (!g_pool) g_pool = &__heap_base;
    g_pool_used = 0;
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

#if IS_WASM
static void pool_reset(void) { g_pool_used = 0; }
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

static inline uint32_t rd_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t rd_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline void wr_u32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static inline void wr_u64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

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
    for (int k = 0; k < OLAP_D / 2; k++) {
        rot_pair(prev[2 * k], prev[2 * k + 1], k, &prd[2 * k], &prd[2 * k + 1]);
        // NaN payloads are not reproducible across codegen contexts; a fixed
        // canonical NaN keeps the predictor identical in compress and decompress
        // (the source value itself is still carried exactly by the delta).
        if (prd[2 * k] != prd[2 * k]) prd[2 * k] = u2f(0x7FC00000u);
        if (prd[2 * k + 1] != prd[2 * k + 1]) prd[2 * k + 1] = u2f(0x7FC00000u);
    }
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

// Optional per-column zone maps are updated in the same pass as emax.
static size_t compress_tile(const float *tile, uint8_t *out, uint8_t *out_emax, float *zmin, float *zmax) {
    uint8_t emax = 0;
    if (zmin) for (int d = 0; d < OLAP_D; d++) { zmin[d] = 3.4028235e38f; zmax[d] = -3.4028235e38f; }
    for (int i = 0; i < TILE_FLOATS; i++) {
        float v = tile[i];
        uint8_t ex = (uint8_t)((f2u(v) >> 23) & 0xFFU);
        if (ex > emax) emax = ex;
        if (zmin) {
            int d = i & (OLAP_D - 1);
            if (v < zmin[d]) zmin[d] = v;
            if (v > zmax[d]) zmax[d] = v;
        }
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

static uint64_t milli(float v) { return v <= 0.0f ? 0 : (uint64_t)(v * 1000.0f + 0.5f); }
// Signed variant for aggregates (min can be negative); encoded as two's complement.
static uint64_t smilli(float v) {
    return (uint64_t)(int64_t)(v >= 0 ? v * 1000.0f + 0.5f : v * 1000.0f - 0.5f);
}

// ---------------------------------------------------------------- CRC32C
static uint32_t g_crc_table[256];
static int g_crc_ready;

static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0x82F63B78u & (0u - (c & 1u)));
        g_crc_table[i] = c;
    }
    g_crc_ready = 1;
}
static uint32_t crc_update(uint32_t c, const void *p, size_t n) {
    const uint8_t *s = (const uint8_t *)p;
    while (n--) c = g_crc_table[(c ^ *s++) & 0xFFu] ^ (c >> 8);
    return c;
}
static uint32_t crc32c2(const void *a, size_t na, const void *b, size_t nb) {
    if (!g_crc_ready) crc_init();
    uint32_t c = 0xFFFFFFFFu;
    if (na) c = crc_update(c, a, na);
    if (nb) c = crc_update(c, b, nb);
    return ~c;
}

// ---------------------------------------------------------------- store
// index layout: u64 offsets[n] | u8 emax[n] | pad8 | f32 zmin[n*64] | f32 zmax[n*64]
typedef struct {
    uint32_t ntiles;
    uint8_t *index;
    uint8_t *arena;
    uint64_t arena_bytes;
} Store;

static size_t idx_zmin_off(uint32_t n) { size_t o = (size_t)n * 8 + n; return (o + 7) & ~(size_t)7; }
static size_t idx_zmax_off(uint32_t n) { return idx_zmin_off(n) + (size_t)n * OLAP_D * 4; }
static size_t index_bytes_for(uint32_t n) { return (idx_zmax_off(n) + (size_t)n * OLAP_D * 4 + 15) & ~(size_t)15; }

static uint64_t *st_offs(const Store *s) { return (uint64_t *)s->index; }
static uint8_t *st_emax(const Store *s) { return s->index + (size_t)s->ntiles * 8; }
static float *st_zmin(const Store *s) { return (float *)(s->index + idx_zmin_off(s->ntiles)); }
static float *st_zmax(const Store *s) { return (float *)(s->index + idx_zmax_off(s->ntiles)); }

static float g_dec[TILE_FLOATS];  // decompression scratch (64 KiB, static: no big stack)

// columns: 0..63; col < 0 means "any column". check: also scan without pruning.
static void store_query(const Store *st, float thr, int col, int check,
                        uint64_t *count, float *maxv, uint64_t *pruned,
                        uint64_t *gt_count, float *gt_max) {
    float *zmax = st_zmax(st);
    *count = 0; *maxv = -1.0f; *pruned = 0;
    for (uint32_t tid = 0; tid < st->ntiles; tid++) {
        int skip;
        if (col >= 0) skip = zmax[(size_t)tid * OLAP_D + col] <= thr;
        else {
            skip = 1;
            for (int d = 0; d < OLAP_D; d++) if (zmax[(size_t)tid * OLAP_D + d] > thr) { skip = 0; break; }
        }
        if (skip) { (*pruned)++; continue; }
        decompress_tile(st->arena + st_offs(st)[tid], g_dec);
        if (col >= 0) {
            for (int t = 0; t < OLAP_T; t++) {
                float v = g_dec[t * OLAP_D + col];
                if (v > thr) { (*count)++; if (v > *maxv) *maxv = v; }
            }
        } else {
            for (int k = 0; k < TILE_FLOATS; k++) {
                float v = g_dec[k];
                if (v > thr) { (*count)++; if (v > *maxv) *maxv = v; }
            }
        }
    }
    *gt_count = 0; *gt_max = -1.0f;
    if (check) {
        for (uint32_t tid = 0; tid < st->ntiles; tid++) {
            decompress_tile(st->arena + st_offs(st)[tid], g_dec);
            if (col >= 0) {
                for (int t = 0; t < OLAP_T; t++) {
                    float v = g_dec[t * OLAP_D + col];
                    if (v > thr) { (*gt_count)++; if (v > *gt_max) *gt_max = v; }
                }
            } else {
                for (int k = 0; k < TILE_FLOATS; k++) {
                    float v = g_dec[k];
                    if (v > thr) { (*gt_count)++; if (v > *gt_max) *gt_max = v; }
                }
            }
        }
    }
}

static int same_query(uint64_t count, float maxv, uint64_t gt_count, float gt_max) {
    return count == gt_count && (count == 0 || maxv == gt_max);
}

static int build_generated(uint32_t tiles, Store *st, int with_zones) {
    st->ntiles = tiles;
    size_t ib = index_bytes_for(tiles);
    st->index = (uint8_t *)pool_alloc(ib);
    if (!st->index) return 0;
    memset(st->index, 0, ib);
    float *raw = (float *)pool_alloc(TILE_BYTES);
    uint8_t *scratch = (uint8_t *)pool_alloc(TILE_SCRATCH);
    if (!raw || !scratch) return 0;
    uint8_t *arena = 0;
    uint64_t used = 0;
    for (uint32_t tid = 0; tid < tiles; tid++) {
        gen_tile(tid, raw);
        float *zm = with_zones ? st_zmin(st) + (size_t)tid * OLAP_D : 0;
        float *zx = with_zones ? st_zmax(st) + (size_t)tid * OLAP_D : 0;
        size_t len = compress_tile(raw, scratch, &st_emax(st)[tid], zm, zx);
        if (!len) return 0;
        uint8_t *dst = (uint8_t *)pool_alloc(len);
        if (!dst) return 0;
        if (!arena) arena = dst;
        memcpy(dst, scratch, len);
        st_offs(st)[tid] = (uint64_t)(dst - arena);
        used += len;
    }
    st->arena = arena;
    st->arena_bytes = used;
    return 1;
}

#if !IS_WASM
static int store_save(const Store *st, const char *path) {
    size_t ib = index_bytes_for(st->ntiles);
    uint32_t crc = crc32c2(st->index, ib, st->arena, (size_t)st->arena_bytes);
    uint8_t hdr[XOLAP_HEADER];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, XOLAP_MAGIC, 8);
    wr_u32(hdr + 8, XOLAP_VERSION);
    wr_u32(hdr + 12, XOLAP_HEADER);
    wr_u64(hdr + 16, st->ntiles);
    wr_u64(hdr + 24, OLAP_T);
    wr_u64(hdr + 32, OLAP_D);
    wr_u64(hdr + 40, st->arena_bytes);
    wr_u64(hdr + 48, ib);
    wr_u32(hdr + 56, crc);
    wr_u32(hdr + 60, 0);
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr)
          && fwrite(st->index, 1, ib, f) == ib
          && fwrite(st->arena, 1, (size_t)st->arena_bytes, f) == (size_t)st->arena_bytes;
    fclose(f);
    return ok;
}
#endif

// Validates a serialized store in place (the blob must outlive the Store).
static int store_load(const uint8_t *blob, size_t len, Store *st) {
    if (len < XOLAP_HEADER || memcmp(blob, XOLAP_MAGIC, 8) != 0) return 1;
    if (rd_u32(blob + 8) != XOLAP_VERSION || rd_u32(blob + 12) != XOLAP_HEADER) return 1;
    uint64_t n = rd_u64(blob + 16);
    if (rd_u64(blob + 24) != OLAP_T || rd_u64(blob + 32) != OLAP_D) return 1;
    if (n == 0 || n > 0xFFFFFFFFULL) return 2;
    uint64_t ab = rd_u64(blob + 40), ib = rd_u64(blob + 48);
    if (ib != index_bytes_for((uint32_t)n)) return 2;
    if ((uint64_t)XOLAP_HEADER + ib + ab != len) return 2;
    uint32_t want = rd_u32(blob + 56);
    uint32_t got = crc32c2(blob + XOLAP_HEADER, (size_t)ib, blob + XOLAP_HEADER + ib, (size_t)ab);
    if (want != got) return 3;
    st->ntiles = (uint32_t)n;
    st->index = (uint8_t *)(blob + XOLAP_HEADER);
    st->arena = (uint8_t *)(blob + XOLAP_HEADER + ib);
    st->arena_bytes = ab;
    return 0;
}

// ---------------------------------------------------------------- SQL subset
// Grammar: SELECT agg[, agg]* FROM name [WHERE cond (AND cond)*]
// agg: count(*) | min(cN) | max(cN) | sum(cN); cond: cN op number
// op: > >= < <= = != <>. AND only, so every conjunct can prune with zone maps.

typedef struct { uint8_t kind; uint8_t col; } SqlAgg;   // 0 count*, 1 min, 2 max, 3 sum
typedef struct { uint8_t col; uint8_t op; float v; } SqlCond;  // 0 >, 1 >=, 2 <, 3 <=, 4 =, 5 !=
typedef struct { SqlAgg aggs[4]; int n_aggs; SqlCond conds[8]; int n_conds; } SqlQuery;
typedef struct { const char *s; size_t n, i; } SqlParser;

static int sql_lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int sql_ident(int c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; }
static void sql_ws(SqlParser *p) {
    while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' || p->s[p->i] == '\r')) p->i++;
}
static int sql_word(SqlParser *p, const char *w) {
    sql_ws(p);
    size_t L = 0;
    while (w[L]) L++;
    if (p->i + L > p->n) return 0;
    for (size_t k = 0; k < L; k++) if (sql_lower(p->s[p->i + k]) != w[k]) return 0;
    if (L && sql_ident(sql_lower(w[L - 1])) && p->i + L < p->n && sql_ident(sql_lower(p->s[p->i + L]))) return 0;
    p->i += L;
    return 1;
}
static int sql_col(SqlParser *p, int *col) {
    sql_ws(p);
    if (p->i >= p->n || sql_lower(p->s[p->i]) != 'c') return 0;
    size_t j = p->i + 1, v = 0, d = 0;
    while (j < p->n && p->s[j] >= '0' && p->s[j] <= '9') { v = v * 10 + (size_t)(p->s[j] - '0'); j++; d++; }
    if (!d || v >= OLAP_D) return 0;
    p->i = j;
    *col = (int)v;
    return 1;
}
static int sql_num(SqlParser *p, float *out) {
    sql_ws(p);
    size_t j = p->i;
    int neg = 0;
    if (j < p->n && (p->s[j] == '-' || p->s[j] == '+')) { neg = p->s[j] == '-'; j++; }
    double v = 0;
    int d = 0;
    while (j < p->n && p->s[j] >= '0' && p->s[j] <= '9') { v = v * 10 + (p->s[j] - '0'); j++; d++; }
    if (j < p->n && p->s[j] == '.') {
        j++;
        double f = 0.1;
        while (j < p->n && p->s[j] >= '0' && p->s[j] <= '9') { v += (p->s[j] - '0') * f; f *= 0.1; j++; d++; }
    }
    if (!d) return 0;
    if (j < p->n && (p->s[j] == 'e' || p->s[j] == 'E')) {
        size_t k = j + 1;
        int eneg = 0, e = 0, ed = 0;
        if (k < p->n && (p->s[k] == '-' || p->s[k] == '+')) { eneg = p->s[k] == '-'; k++; }
        while (k < p->n && p->s[k] >= '0' && p->s[k] <= '9') { e = e * 10 + (p->s[k] - '0'); k++; ed++; }
        if (ed) {
            while (e--) v = eneg ? v / 10.0 : v * 10.0;
            j = k;
        }
    }
    p->i = j;
    *out = (float)(neg ? -v : v);
    return 1;
}

static int sql_parse(const char *s, size_t n, SqlQuery *q) {
    SqlParser p = { s, n, 0 };
    q->n_aggs = 0;
    q->n_conds = 0;
    if (!sql_word(&p, "select")) return 1;
    while (1) {
        if (q->n_aggs >= 4) return 1;
        SqlAgg *a = &q->aggs[q->n_aggs];
        int col = 0;
        if (sql_word(&p, "count")) {
            if (!sql_word(&p, "(") || !sql_word(&p, "*") || !sql_word(&p, ")")) return 1;
            a->kind = 0;
            a->col = 0;
        } else if (sql_word(&p, "min")) {
            a->kind = 1;
            if (!sql_word(&p, "(") || !sql_col(&p, &col) || !sql_word(&p, ")")) return 1;
            a->col = (uint8_t)col;
        } else if (sql_word(&p, "max")) {
            a->kind = 2;
            if (!sql_word(&p, "(") || !sql_col(&p, &col) || !sql_word(&p, ")")) return 1;
            a->col = (uint8_t)col;
        } else if (sql_word(&p, "sum")) {
            a->kind = 3;
            if (!sql_word(&p, "(") || !sql_col(&p, &col) || !sql_word(&p, ")")) return 1;
            a->col = (uint8_t)col;
        } else return 1;
        q->n_aggs++;
        if (sql_word(&p, ",")) continue;
        break;
    }
    if (!sql_word(&p, "from")) return 1;
    sql_ws(&p);
    while (p.i < p.n && sql_ident(sql_lower(p.s[p.i]))) p.i++;
    if (sql_word(&p, "where")) {
        while (1) {
            if (q->n_conds >= 8) return 1;
            SqlCond *c = &q->conds[q->n_conds];
            int col = 0;
            if (!sql_col(&p, &col)) return 1;
            sql_ws(&p);
            if (p.i >= p.n) return 1;
            char o = p.s[p.i];
            uint8_t op;
            if (o == '>') { p.i++; if (p.i < p.n && p.s[p.i] == '=') { op = 1; p.i++; } else op = 0; }
            else if (o == '<') {
                p.i++;
                if (p.i < p.n && p.s[p.i] == '=') { op = 3; p.i++; }
                else if (p.i < p.n && p.s[p.i] == '>') { op = 5; p.i++; }
                else op = 2;
            } else if (o == '=') { p.i++; op = 4; }
            else if (o == '!') { p.i++; if (p.i >= p.n || p.s[p.i] != '=') return 1; p.i++; op = 5; }
            else return 1;
            if (!sql_num(&p, &c->v)) return 1;
            c->col = (uint8_t)col;
            c->op = op;
            q->n_conds++;
            if (sql_word(&p, "and")) continue;
            break;
        }
    }
    sql_ws(&p);
    return p.i == p.n ? 0 : 1;
}

static int sql_cond_possible(const SqlCond *c, float zmin, float zmax) {
    switch (c->op) {
        case 0: return zmax > c->v;
        case 1: return zmax >= c->v;
        case 2: return zmin < c->v;
        case 3: return zmin <= c->v;
        case 4: return !(c->v < zmin || c->v > zmax);
        default: return !(zmin == zmax && zmin == c->v);
    }
}
static int sql_cond_match(const SqlCond *c, float v) {
    switch (c->op) {
        case 0: return v > c->v;
        case 1: return v >= c->v;
        case 2: return v < c->v;
        case 3: return v <= c->v;
        case 4: return v == c->v;
        default: return v != c->v;
    }
}

typedef struct { uint64_t count; double sum; float mn, mx; } AggState;

static void sql_scan(const Store *st, const SqlQuery *q, int use_pruning,
                     uint64_t *out, uint64_t *pruned) {
    AggState as[4];
    for (int k = 0; k < q->n_aggs; k++) { as[k].count = 0; as[k].sum = 0.0; as[k].mn = 3.4028235e38f; as[k].mx = -3.4028235e38f; }
    const float *zmin = st_zmin(st), *zmax = st_zmax(st);
    for (uint32_t tid = 0; tid < st->ntiles; tid++) {
        if (use_pruning) {
            int skip = 0;
            for (int c = 0; c < q->n_conds && !skip; c++) {
                int col = q->conds[c].col;
                if (!sql_cond_possible(&q->conds[c], zmin[(size_t)tid * OLAP_D + col], zmax[(size_t)tid * OLAP_D + col])) skip = 1;
            }
            if (skip) { (*pruned)++; continue; }
        }
        decompress_tile(st->arena + st_offs(st)[tid], g_dec);
        for (int t = 0; t < OLAP_T; t++) {
            const float *row = g_dec + t * OLAP_D;
            int ok = 1;
            for (int c = 0; c < q->n_conds; c++)
                if (!sql_cond_match(&q->conds[c], row[q->conds[c].col])) { ok = 0; break; }
            if (!ok) continue;
            for (int k = 0; k < q->n_aggs; k++) {
                float v = row[q->aggs[k].col];
                as[k].count++;
                as[k].sum += (double)v;
                if (v < as[k].mn) as[k].mn = v;
                if (v > as[k].mx) as[k].mx = v;
            }
        }
    }
    for (int k = 0; k < q->n_aggs; k++) {
        if (q->aggs[k].kind == 0) out[k] = as[k].count;
        else if (q->aggs[k].kind == 1) out[k] = as[k].count ? smilli(as[k].mn) : 0;
        else if (q->aggs[k].kind == 2) out[k] = as[k].count ? smilli(as[k].mx) : 0;
        else out[k] = smilli((float)as[k].sum);
    }
}

static int sql_exec(const Store *st, const SqlQuery *q, uint64_t *out, uint64_t *pruned,
                    int check, uint64_t *gt, uint64_t *gt_pruned) {
    *pruned = 0;
    *gt_pruned = 0;
    sql_scan(st, q, 1, out, pruned);
    if (!check) return 0;
    sql_scan(st, q, 0, gt, gt_pruned);
    for (int k = 0; k < q->n_aggs; k++) if (out[k] != gt[k]) return 3;
    return 0;
}


// res: 0 tiles, 1 logical bytes, 2 arena bytes, 3 pruned tiles, 4 count,
//      5 max_milli, 6 roundtrip errors, 7 gt count, 8 gt max_milli.
static int store_finalize(const Store *st, float thr, int scan_gt, uint64_t *res) {
    uint32_t tiles = st->ntiles;
    uint64_t errs = 0;
    float *raw = (float *)pool_alloc(TILE_BYTES);
    if (!raw) return 1;
    uint32_t checks = tiles < 200 ? tiles : 200;
    for (uint32_t i = 0; i < checks; i++) {
        uint64_t tid = splitmix64((uint64_t)i + 42) % tiles;
        gen_tile(tid, raw);
        decompress_tile(st->arena + st_offs(st)[tid], g_dec);
        if (memcmp(raw, g_dec, TILE_BYTES) != 0) errs++;
    }

    uint64_t count = 0, pruned = 0, gt_count = 0;
    float maxv = -1.0f, gt_max = -1.0f;
    for (uint32_t tid = 0; tid < tiles; tid++) {
        uint8_t em = st_emax(st)[tid];
        float bound = (em == 0) ? 0.0f : (em >= 254 ? 3.4028235e38f : u2f((uint32_t)(em + 1) << 23));
        if (bound <= thr) { pruned++; continue; }
        decompress_tile(st->arena + st_offs(st)[tid], g_dec);
        for (int k = 0; k < TILE_FLOATS; k++)
            if (g_dec[k] > thr) { count++; if (g_dec[k] > maxv) maxv = g_dec[k]; }
    }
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
    res[2] = st->arena_bytes;
    res[3] = pruned;
    res[4] = count;
    res[5] = milli(maxv);
    res[6] = errs;
    res[7] = gt_count;
    res[8] = milli(gt_max);
    return status;
}

static int run_all(uint32_t tiles, float thr, int scan_gt, uint64_t *res) {
    if (tiles == 0) return 5;
    size_t cap_hint = (size_t)tiles * 4600 + index_bytes_for(tiles)
                    + (size_t)4 * TILE_BYTES + (size_t)16 * 1024 * 1024;
    pool_init(cap_hint);
    Store st;
    if (!build_generated(tiles, &st, 0)) return 1;
    return store_finalize(&st, thr, scan_gt, res);
}

static uint32_t fuzz_core(uint32_t iters) {
    pool_init(64ULL * 1024 * 1024);
    float *raw = (float *)pool_alloc(TILE_BYTES);
    uint8_t *scratch = (uint8_t *)pool_alloc(TILE_SCRATCH);
    if (!raw || !scratch) return 0xFFFFFFFFu;
    uint32_t bad = 0;
    for (uint32_t it = 0; it < iters; it++) {
        uint64_t h = splitmix64(it + 99);
        for (int i = 0; i < TILE_FLOATS; i++) {
            h = splitmix64(h);
            raw[i] = u2f((uint32_t)h);  // arbitrary bit patterns, including NaN/Inf/denormals
        }
        uint8_t em;
        size_t len = compress_tile(raw, scratch, &em, 0, 0);
        if (!len) { bad++; continue; }
        decompress_tile(scratch, g_dec);
        if (memcmp(raw, g_dec, TILE_BYTES) != 0) bad++;
    }
    return bad;
}

// ---------------------------------------------------------------- CSV / fuzz (native)
#if !IS_WASM
static int parse_row(char *line, float *vals, int maxc) {
    int n = 0;
    char *p = line;
    while (n < maxc) {
        char *end;
        float v = strtof(p, &end);
        if (end == p) break;
        vals[n++] = v;
        p = end;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == ',' || *p == ';') p++;
        else break;
    }
    return n;
}

static int count_csv(const char *path, uint64_t *rows) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[65536];
    uint64_t n = 0;
    int first = 1;
    while (fgets(line, sizeof(line), f)) {
        float tmp[OLAP_D];
        int k = parse_row(line, tmp, OLAP_D);
        if (k == 0) { if (first) { first = 0; continue; } else continue; }
        first = 0;
        n++;
    }
    fclose(f);
    *rows = n;
    return 1;
}

static int build_from_csv(const char *path, Store *st) {
    uint64_t rows = 0;
    if (!count_csv(path, &rows)) return 0;
    if (rows == 0) return 0;
    uint32_t tiles = (uint32_t)((rows + OLAP_T - 1) / OLAP_T);
    st->ntiles = tiles;
    size_t ib = index_bytes_for(tiles);
    st->index = (uint8_t *)pool_alloc(ib);
    if (!st->index) return 0;
    memset(st->index, 0, ib);
    float *tile = (float *)pool_alloc(TILE_BYTES);
    uint8_t *scratch = (uint8_t *)pool_alloc(TILE_SCRATCH);
    if (!tile || !scratch) return 0;

    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[65536];
    uint8_t *arena = 0;
    uint64_t used = 0;
    uint32_t tid = 0, fill = 0;
    int first = 1, eof = 0;
    memset(tile, 0, TILE_BYTES);
    while (tid < tiles) {
        if (!eof && fgets(line, sizeof(line), f)) {
            float vals[OLAP_D];
            int k = parse_row(line, vals, OLAP_D);
            if (k == 0 && first) { first = 0; continue; }
            first = 0;
            if (k > 0) {
                for (int d = 0; d < OLAP_D; d++) tile[fill * OLAP_D + d] = (d < k) ? vals[d] : 0.0f;
                fill++;
            }
        } else eof = 1;
        if (fill == OLAP_T || (eof && fill > 0)) {
            for (int t = fill; t < OLAP_T; t++)
                for (int d = 0; d < OLAP_D; d++) tile[t * OLAP_D + d] = 0.0f;
            size_t len = compress_tile(tile, scratch, &st_emax(st)[tid],
                                      st_zmin(st) + (size_t)tid * OLAP_D, st_zmax(st) + (size_t)tid * OLAP_D);
            if (!len) { fclose(f); return 0; }
            uint8_t *dst = (uint8_t *)pool_alloc(len);
            if (!dst) { fclose(f); return 0; }
            if (!arena) arena = dst;
            memcpy(dst, scratch, len);
            st_offs(st)[tid] = (uint64_t)(dst - arena);
            used += len;
            tid++;
            fill = 0;
            memset(tile, 0, TILE_BYTES);
            if (eof) break;
        }
    }
    fclose(f);
    st->arena = arena;
    st->arena_bytes = used;
    return tid == tiles;
}

static int run_csv_pack(const char *in, const char *out) {
    pool_init(64ULL * 1024 * 1024);
    Store st;
    if (!build_from_csv(in, &st)) { fprintf(stderr, "pack: could not read/compress %s\n", in); return 1; }
    if (!store_save(&st, out)) { fprintf(stderr, "pack: could not write %s\n", out); return 1; }
    printf("PACKED %s -> %s | ntiles=%u logical=%llu arena=%llu index=%llu\n",
           in, out, st.ntiles, (unsigned long long)st.ntiles * TILE_BYTES,
           (unsigned long long)st.arena_bytes, (unsigned long long)index_bytes_for(st.ntiles));
    return 0;
}

static uint8_t *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long n = ftell(f);
    if (n <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 0; }
    uint8_t *p = (uint8_t *)pool_alloc((size_t)n);
    if (!p) { fclose(f); return 0; }
    size_t got = fread(p, 1, (size_t)n, f);
    fclose(f);
    if (got != (size_t)n) return 0;
    *out_len = (size_t)n;
    return p;
}

static int run_file_query(const char *path, float thr, int col, int check) {
    pool_init(64ULL * 1024 * 1024);
    size_t len = 0;
    uint8_t *blob = read_file(path, &len);
    if (!blob) { fprintf(stderr, "query: cannot read %s\n", path); return 1; }
    Store st;
    int ls = store_load(blob, len, &st);
    if (ls) { printf("QUERY ntiles=0 col=%d thr_milli=%llu pruned=0 count=0 max_milli=0 gt_count=0 gt_max_milli=0 status=%d\n",
                    col, (unsigned long long)milli(thr), 4 + ls); return 1; }
    uint64_t count, pruned, gt_count;
    float maxv, gt_max;
    store_query(&st, thr, col, check, &count, &maxv, &pruned, &gt_count, &gt_max);
    int status = check ? (same_query(count, maxv, gt_count, gt_max) ? 0 : 3) : 0;
    printf("QUERY ntiles=%u col=%d thr_milli=%llu pruned=%llu count=%llu max_milli=%llu gt_count=%llu gt_max_milli=%llu status=%d\n",
           st.ntiles, col, (unsigned long long)milli(thr),
           (unsigned long long)pruned, (unsigned long long)count, (unsigned long long)milli(maxv),
           (unsigned long long)gt_count, (unsigned long long)milli(gt_max), status);
    return status;
}

static int run_file_info(const char *path) {
    pool_init(64ULL * 1024 * 1024);
    size_t len = 0;
    uint8_t *blob = read_file(path, &len);
    if (!blob) return 1;
    Store st;
    int ls = store_load(blob, len, &st);
    if (ls) { printf("INFO invalid (status=%d)\n", ls); return 1; }
    printf("INFO ntiles=%u rows=%d cols=%d logical=%llu arena=%llu index=%llu file=%llu crc=OK\n",
           st.ntiles, OLAP_T, OLAP_D, (unsigned long long)st.ntiles * TILE_BYTES,
           (unsigned long long)st.arena_bytes, (unsigned long long)index_bytes_for(st.ntiles),
           (unsigned long long)len);
    return 0;
}

static int run_fuzz(uint32_t iters) {
    uint32_t bad = fuzz_core(iters);
    printf("FUZZ %u tiles of random bit patterns: %s (%u failures)\n", iters, bad ? "FAIL" : "PASS", bad);
    return bad ? 1 : 0;
}static int run_sql_file(const char *path, const char *sql, int check) {
    pool_init(64ULL * 1024 * 1024);
    size_t len = 0;
    uint8_t *blob = read_file(path, &len);
    if (!blob) { fprintf(stderr, "sql: cannot read %s\n", path); return 1; }
    Store st;
    int ls = store_load(blob, len, &st);
    if (ls) { printf("SQL ntiles=0 n_aggs=0 pruned=0 agg0=0 agg1=0 agg2=0 agg3=0 status=%d\n", 4 + ls); return 1; }
    SqlQuery q;
    if (sql_parse(sql, strlen(sql), &q)) {
        printf("SQL ntiles=%u n_aggs=0 pruned=0 agg0=0 agg1=0 agg2=0 agg3=0 status=6\n", st.ntiles);
        return 1;
    }
    uint64_t out[4] = {0, 0, 0, 0}, pruned = 0, gt[4] = {0, 0, 0, 0}, gtp = 0;
    int status = sql_exec(&st, &q, out, &pruned, check, gt, &gtp);
    printf("SQL ntiles=%u n_aggs=%d pruned=%llu agg0=%lld agg1=%lld agg2=%lld agg3=%lld status=%d\n",
           st.ntiles, q.n_aggs, (unsigned long long)pruned,
           (long long)out[0], (long long)out[1], (long long)out[2], (long long)out[3], status);
    if (check)
        printf("GT pruned=%llu agg0=%lld agg1=%lld agg2=%lld agg3=%lld\n",
               (unsigned long long)gtp, (long long)gt[0], (long long)gt[1],
               (long long)gt[2], (long long)gt[3]);
    return status;
}

#endif

// ---------------------------------------------------------------- wasm ABI
#if IS_WASM
static uint64_t g_results[10];
static Store g_file_store;

__attribute__((export_name("results_ptr"))) uint64_t *results_ptr(void) { return g_results; }
__attribute__((export_name("reset"))) void wasm_reset(void) { pool_reset(); }
__attribute__((export_name("alloc"))) uint32_t wasm_alloc(uint32_t n) {
    if (!g_pool) pool_init(0);
    void *p = pool_alloc(n);
    return p ? (uint32_t)(size_t)p : 0;
}

__attribute__((export_name("run"))) uint32_t wasm_run(uint32_t tiles, uint32_t thr_milli) {
    pool_init(0);
    float thr = (float)thr_milli / 1000.0f;
    uint64_t res[9];
    int status = run_all(tiles, thr, 0, res);
    for (int i = 0; i < 9; i++) g_results[i] = res[i];
    g_results[9] = (uint64_t)status;
    return (uint32_t)status;
}

// Loads a .xolap blob already copied into wasm memory at ptr.
__attribute__((export_name("load"))) uint32_t wasm_load(uint32_t ptr, uint32_t len) {
    return (uint32_t)store_load((const uint8_t *)(size_t)ptr, len, &g_file_store);
}

__attribute__((export_name("query"))) uint32_t wasm_query(uint32_t thr_milli, int32_t col, uint32_t check) {
    if (col >= OLAP_D) return 1;
    uint64_t count, pruned, gt_count;
    float maxv, gt_max;
    store_query(&g_file_store, (float)thr_milli / 1000.0f, col, (int)check,
                &count, &maxv, &pruned, &gt_count, &gt_max);
    int status = (check && !same_query(count, maxv, gt_count, gt_max)) ? 3 : 0;
    g_results[0] = g_file_store.ntiles;
    g_results[1] = (uint64_t)g_file_store.ntiles * TILE_BYTES;
    g_results[2] = g_file_store.arena_bytes;
    g_results[3] = pruned;
    g_results[4] = count;
    g_results[5] = milli(maxv);
    g_results[6] = gt_count;
    g_results[7] = milli(gt_max);
    g_results[8] = (uint64_t)(uint32_t)col;
    g_results[9] = (uint64_t)status;
    return (uint32_t)status;
}

// ---- parallel build: workers build ranges, the main instance appends them ----
static Store g_build_store;
static uint32_t g_build_next;
static uint8_t *g_chunk;
static uint32_t g_chunk_len;

__attribute__((export_name("begin"))) uint32_t wasm_begin(uint32_t tiles) {
    if (tiles == 0) return 5;
    pool_init(0);
    g_build_store.ntiles = tiles;
    g_build_store.arena = 0;
    g_build_store.arena_bytes = 0;
    size_t ib = index_bytes_for(tiles);
    g_build_store.index = (uint8_t *)pool_alloc(ib);
    if (!g_build_store.index) return 1;
    memset(g_build_store.index, 0, ib);
    g_build_next = 0;
    return 0;
}

// Chunk layout per tile: u32 len | u32 emax | f32 zmax[64] | payload[len].
__attribute__((export_name("append"))) uint32_t wasm_append(uint32_t ptr, uint32_t len) {
    const uint8_t *p = (const uint8_t *)(size_t)ptr;
    const uint8_t *end = p + len;
    while (p < end) {
        if ((size_t)(end - p) < 8 + OLAP_D * 4) return 2;
        uint32_t tl = rd_u32(p); p += 4;
        uint32_t em = rd_u32(p); p += 4;
        const uint8_t *zm = p; p += OLAP_D * 4;
        if ((size_t)(end - p) < tl) return 2;
        if (g_build_next >= g_build_store.ntiles) return 3;
        uint8_t *dst = (uint8_t *)pool_alloc(tl);
        if (!dst) return 1;
        if (!g_build_store.arena) g_build_store.arena = dst;
        memcpy(dst, p, tl);
        p += tl;
        st_offs(&g_build_store)[g_build_next] = (uint64_t)(dst - g_build_store.arena);
        st_emax(&g_build_store)[g_build_next] = (uint8_t)em;
        for (int d = 0; d < OLAP_D; d++) {
            float v;
            memcpy(&v, zm + d * 4, 4);
            st_zmax(&g_build_store)[(size_t)g_build_next * OLAP_D + d] = v;
        }
        g_build_store.arena_bytes += tl;
        g_build_next++;
    }
    return 0;
}

__attribute__((export_name("finish"))) uint32_t wasm_finish(uint32_t thr_milli) {
    if (g_build_next != g_build_store.ntiles) return 4;
    uint64_t res[9];
    int status = store_finalize(&g_build_store, (float)thr_milli / 1000.0f, 0, res);
    for (int i = 0; i < 9; i++) g_results[i] = res[i];
    g_results[9] = (uint64_t)status;
    return (uint32_t)status;
}

// Worker side: build tiles [start, start+count) and serialize them as a chunk.
__attribute__((export_name("build_range"))) uint32_t wasm_build_range(uint32_t start, uint32_t count) {
    if (count == 0) return 5;
    pool_init(0);
    Store st;
    st.ntiles = count;
    size_t ib = index_bytes_for(count);
    st.index = (uint8_t *)pool_alloc(ib);
    if (!st.index) return 1;
    memset(st.index, 0, ib);
    float *raw = (float *)pool_alloc(TILE_BYTES);
    uint8_t *scratch = (uint8_t *)pool_alloc(TILE_SCRATCH);
    uint32_t *lens = (uint32_t *)pool_alloc((size_t)count * 4);
    if (!raw || !scratch || !lens) return 1;
    uint8_t *arena = 0;
    uint64_t used = 0;
    for (uint32_t i = 0; i < count; i++) {
        gen_tile(start + i, raw);
        float *zm = st_zmin(&st) + (size_t)i * OLAP_D;
        float *zx = st_zmax(&st) + (size_t)i * OLAP_D;
        size_t len = compress_tile(raw, scratch, &st_emax(&st)[i], zm, zx);
        if (!len) return 4;
        uint8_t *dst = (uint8_t *)pool_alloc(len);
        if (!dst) return 1;
        if (!arena) arena = dst;
        memcpy(dst, scratch, len);
        st_offs(&st)[i] = (uint64_t)(dst - arena);
        lens[i] = (uint32_t)len;
        used += len;
    }
    st.arena = arena;
    st.arena_bytes = used;
    uint32_t total = 0;
    for (uint32_t i = 0; i < count; i++) total += 8 + OLAP_D * 4 + lens[i];
    uint8_t *chunk = (uint8_t *)pool_alloc(total);
    if (!chunk) return 1;
    uint8_t *w = chunk;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t tl = lens[i];
        wr_u32(w, tl); w += 4;
        wr_u32(w, st_emax(&st)[i]); w += 4;
        memcpy(w, st_zmax(&st) + (size_t)i * OLAP_D, OLAP_D * 4); w += OLAP_D * 4;
        memcpy(w, arena + st_offs(&st)[i], tl); w += tl;
    }
    g_chunk = chunk;
    g_chunk_len = total;
    return 0;
}

__attribute__((export_name("chunk_ptr"))) uint32_t chunk_ptr(void) { return (uint32_t)(size_t)g_chunk; }
__attribute__((export_name("chunk_len"))) uint32_t chunk_len(void) { return g_chunk_len; }

__attribute__((export_name("sql"))) uint32_t wasm_sql(uint32_t ptr, uint32_t len, uint32_t check) {
    SqlQuery q;
    if (sql_parse((const char *)(size_t)ptr, len, &q)) { g_results[9] = 6; return 6; }
    uint64_t out[4] = {0, 0, 0, 0}, pruned = 0, gt[4] = {0, 0, 0, 0}, gtp = 0;
    int status = sql_exec(&g_file_store, &q, out, &pruned, (int)check, gt, &gtp);
    g_results[0] = g_file_store.ntiles;
    g_results[1] = (uint64_t)g_file_store.ntiles * TILE_BYTES;
    g_results[2] = g_file_store.arena_bytes;
    g_results[3] = pruned;
    g_results[4] = out[0];
    g_results[5] = out[1];
    g_results[6] = out[2];
    g_results[7] = out[3];
    g_results[8] = (uint64_t)q.n_aggs;
    g_results[9] = (uint64_t)status;
    return (uint32_t)status;
}

__attribute__((export_name("fuzz"))) uint32_t wasm_fuzz(uint32_t iters) { return fuzz_core(iters); }
#endif

// ---------------------------------------------------------------- native CLI
#if !IS_WASM
static double now_s(void) { return (double)clock() / (double)CLOCKS_PER_SEC; }

static void usage(const char *argv0) {
    fprintf(stderr,
            "usage:\n"
            "  %s [--tiles N] [--thr X] [--scan-gt]      synthetic run\n"
            "  %s pack INPUT.csv OUTPUT.xolap\n"
            "  %s query FILE.xolap [--thr X] [--col K] [--no-check]\n"
            "  %s sql FILE.xolap \"SELECT count(*), max(c3) FROM t WHERE c3 > 15\"\n"
            "  %s info FILE.xolap\n"
            "  %s fuzz [ITERS]\n", argv0, argv0, argv0, argv0, argv0, argv0);
}

int main(int argc, char **argv) {
    if (argc > 1 && (!strcmp(argv[1], "pack") || !strcmp(argv[1], "query")
                     || !strcmp(argv[1], "info") || !strcmp(argv[1], "fuzz")
                     || !strcmp(argv[1], "sql"))) {
        if (!strcmp(argv[1], "pack")) {
            if (argc < 4) { usage(argv[0]); return 2; }
            return run_csv_pack(argv[2], argv[3]);
        }
        if (!strcmp(argv[1], "info")) {
            if (argc < 3) { usage(argv[0]); return 2; }
            return run_file_info(argv[2]);
        }
        if (!strcmp(argv[1], "sql")) {
            if (argc < 4) { usage(argv[0]); return 2; }
            return run_sql_file(argv[2], argv[3], 1);
        }
        if (!strcmp(argv[1], "fuzz")) return run_fuzz(argc > 2 ? (uint32_t)strtoul(argv[2], 0, 10) : 50);
        const char *path = 0;
        float thr = 15.0f;
        int col = -1, check = 1;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--thr") && i + 1 < argc) thr = (float)atof(argv[++i]);
            else if (!strcmp(argv[i], "--col") && i + 1 < argc) col = (int)strtol(argv[++i], 0, 10);
            else if (!strcmp(argv[i], "--no-check")) check = 0;
            else if (argv[i][0] != '-' && !path) path = argv[i];
            else { usage(argv[0]); return 2; }
        }
        if (!path) { usage(argv[0]); return 2; }
        return run_file_query(path, thr, col, check);
    }

    uint32_t tiles = 4096;
    float thr = 15.0f;
    int scan_gt = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--tiles") && i + 1 < argc) tiles = (uint32_t)strtoul(argv[++i], 0, 10);
        else if (!strcmp(argv[i], "--thr") && i + 1 < argc) thr = (float)atof(argv[++i]);
        else if (!strcmp(argv[i], "--scan-gt")) scan_gt = 1;
        else { usage(argv[0]); return 2; }
    }
    uint64_t res[9] = {0};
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
