#include "orb_frame_fx.h"
#include "orb_frame_jpeg.h"
#include "orb_theme.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#else
#include <time.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define FW          466
#define FH          466
#define SRC_S       512
#define SRC_MARGIN  ((SRC_S - FW) / 2) /* 23 px parallax/wind margin per side */

#define GRID_STEP   16
#define GRID_N      32                 /* ceil(466/16) + 2 */
#define SIN_N       1024
#define SIN_MASK    (SIN_N - 1)

#define FOG_W       (FW * 2)           /* 932 px virtual tileable strip */
#define FOG_H       220
#define FOG_SCALE   4                  /* 1/4-res L1-cache-resident fog (233x55 = 12.5 KB/strip) */
#define FOG_TEX_W   (FOG_W / FOG_SCALE)
#define FOG_TEX_H   (FOG_H / FOG_SCALE)
#define MAX_PARTS   64
#define DOT_SZ      24

/* Compact per-pixel ribbon influence entry (12 bytes) */
typedef struct {
    uint16_t x;
    uint16_t y;
    uint16_t arc_q4;       /**< Arc distance from root in Q12.4 px */
    uint16_t gain_q12;     /**< pow(s, 1.3) in Q4.12 (0..4096) */
    int16_t  wx_q10;       /**< Blurred weighted normal X in Q5.10 (1.0 = 1024) */
    int16_t  wy_q10;       /**< Blurred weighted normal Y in Q5.10 (1.0 = 1024) */
} ribbon_pix_t;

#define V5_MAX_SMOOTH_PTS  512
#define V5_MAX_CHAIKIN_PTS 600

typedef struct {
    float ax, ay;
    float vx, vy;
    float inv_l2;
    float seg_len;
    float c0;
    int16_t xmin, xmax;
    int16_t ymin, ymax;
} v5_seg_t;

typedef struct {
    uint16_t        pt_count;
    uint16_t        seg_count;
    float           tot_len;
    orb_media_pt_t *pts;
    orb_media_pt_t *tg;
    v5_seg_t       *segs;
    int16_t         sx0, sy0, sx1, sy1;
} v5_stroke_t;

typedef struct {
    bool        active;
    uint8_t     stage;        /**< 0=rasterize strokes, 1=blur+finalize */
    uint8_t     stroke_count;
    uint8_t     cur_stroke;
    int16_t     cur_y;
    float       R;
    float       F;
    float       Re;
    float       Re2;
    int         br;
    int16_t     ux0, uy0, ux1, uy1;
    int         bw, bh;
    v5_stroke_t strokes[ORB_MEDIA_MAX_STROKES];
    int16_t    *wx;           /**< bw * bh Q12 */
    int16_t    *wy;           /**< bw * bh Q12 */
    uint16_t   *ll;           /**< bw * bh Q4 */
    uint16_t   *ss;           /**< bw * bh (0=unwritten, 1..32767 -> S in [0,1]) */
    uint16_t   *ww;           /**< bw * bh Q12 */
    uint16_t    act_segs[V5_MAX_SMOOTH_PTS]; /**< Scanline active-segment scratch (off stack) */
    uint32_t    accum_us;
    uint32_t    chunks;
} v5_rebuild_job_t;

typedef struct {
    float x, y;
    float v;
    float s;
    float ph;
    float d;
} particle_t;

#if defined(__GNUC__) || defined(__clang__)
#define FX_NOINLINE __attribute__((noinline))
#else
#define FX_NOINLINE
#endif

/* Hot per-scanline & LUT working set kept in 1-cycle Internal SRAM on ESP32-S3 (~5.4 KB,
 * freed immediately on Frame exit) to eliminate Octal PSRAM thrashing across warp/fog/sheen. */
typedef struct {
    uint16_t line_buf[FW];                /*  932 B */
    uint8_t  fog_alpha[FW + 8];           /*  474 B: upsampled combined fog alpha [0..255] */
    uint32_t fog_lut32[256];              /* 1024 B: packed r_q8(9b)<<20 | g_q8(9b)<<10 | b_q8(9b) */
    uint8_t  fog_scale[256];              /*  256 B: min(255, f * dens_q8 >> 8) */
    uint8_t  fog_row_a[FOG_TEX_W + 128];  /*  361 B: wrap-extended for branchless row scan */
    uint8_t  fog_row_b[FOG_TEX_W + 128];  /*  361 B */
    uint32_t sheen_lut[2][256];           /* 2048 B: packed dr_q5(10b)<<21 | dg_q5(11b)<<10 | db_q5(10b) */
    uint8_t  bayer8[8][8];                /*   64 B */
} fx_sram_t;

struct orb_frame_fx {
    /* Shared LUTs */
    int16_t  sin_lut[SIN_N];       /**< Q14 sine table (-16384..16384) */
    int16_t  circle_x0[FH];
    int16_t  circle_x1[FH];

    /* Wind coarse grid (Q8.8 px) & row-mode 1D cache */
    int16_t  fdx[GRID_N * GRID_N];
    int16_t  fdy[GRID_N * GRID_N];
    int16_t  row_dx[FH];

    /* Ribbon influence zone (PSRAM) */
    ribbon_pix_t    *r_list;
    uint32_t         r_count;
    uint32_t         r_cap;
    int16_t         *rdx_map;      /**< 466*466 Q8.8 px (allocated lazily when ribbons exist) */
    int16_t         *rdy_map;      /**< 466*466 Q8.8 px (allocated lazily when ribbons exist) */
    int16_t          r_row_x0[FH];
    int16_t          r_row_x1[FH];
    bool             has_ribbons;
    v5_rebuild_job_t rb;           /**< In-flight chunked v5 rebuild state */

    /* Pre-rendered tileable fog alpha maps (1/4-res 233x55 = 12.5 KB each, L1-cache resident) */
    uint8_t      *fog_a;
    uint8_t      *fog_b;

    /* Internal-SRAM hot scratch for fused single-pass warp+fog+sheen */
    fx_sram_t    *sram;
    bool          sram_is_internal;

    /* Particle sprites (alpha 0..255, 24x24 each) */
    uint8_t       dot_sprites[5][DOT_SZ * DOT_SZ];
    particle_t    parts[MAX_PARTS];

    /* Simulation state */
    float         t_sec;
    float         tilt_x;
    float         tilt_y;
    float         burnin_x;
    float         burnin_y;

    /* Performance stats & auto-degrade governor */
    orb_frame_fx_stats_t stats;
    uint32_t             ema_us;
    uint16_t             over_budget_cnt;
    uint16_t             under_budget_cnt;
};

/* ============================================================================
 * Microsecond Timer & Fixed-Point Math Helpers
 * ============================================================================ */

static inline uint32_t now_us(void)
{
#ifdef ESP_PLATFORM
    return (uint32_t)esp_timer_get_time();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL);
#endif
}

static inline int32_t sin_q14(const orb_frame_fx_t *fx, int32_t phase_rad_to_u10)
{
    return fx->sin_lut[phase_rad_to_u10 & SIN_MASK];
}

static inline int32_t rad_to_u10(float rad)
{
    /* Convert radians -> [0..1024) LUT index */
    return (int32_t)(rad * (float)(SIN_N / (2.0 * M_PI)));
}

/* 8x8 Bayer ordered dithering threshold matrix (0..63) */
static const uint8_t s_bayer8[8][8] = {
    {  0, 32,  8, 40,  2, 34, 10, 42 },
    { 48, 16, 56, 24, 50, 18, 58, 26 },
    { 12, 44,  4, 36, 14, 46,  6, 38 },
    { 60, 28, 52, 20, 62, 30, 54, 22 },
    {  3, 35, 11, 43,  1, 33,  9, 41 },
    { 51, 19, 59, 27, 49, 17, 57, 25 },
    { 15, 47,  7, 39, 13, 45,  5, 37 },
    { 63, 31, 55, 23, 61, 29, 53, 21 },
};

static inline uint32_t div255_u32(uint32_t x)
{
    return ((x + 1u) + ((x + 1u) >> 8)) >> 8;
}

static inline uint16_t rgb565_add_dither_q8(uint16_t dst,
                                            uint32_t ar_q8, uint32_t ag_q8, uint32_t ab_q8,
                                            uint32_t d_q8)
{
    uint32_t r5 = ((dst >> 11) & 0x1Fu) + ((ar_q8 + d_q8) >> 8);
    uint32_t g6 = ((dst >> 5)  & 0x3Fu) + ((ag_q8 + d_q8) >> 8);
    uint32_t b5 = ( dst        & 0x1Fu) + ((ab_q8 + d_q8) >> 8);
    if (r5 > 31u) r5 = 31u;
    if (g6 > 63u) g6 = 63u;
    if (b5 > 31u) b5 = 31u;
    return (uint16_t)((r5 << 11) | (g6 << 5) | b5);
}

static inline uint16_t rgb565_add(uint16_t dst, uint8_t ar, uint8_t ag, uint8_t ab)
{
    uint32_t r = ((dst >> 11) & 0x1Fu) + (ar >> 3);
    uint32_t g = ((dst >> 5)  & 0x3Fu) + (ag >> 2);
    uint32_t b = ( dst        & 0x1Fu) + (ab >> 3);
    if (r > 31u) r = 31u;
    if (g > 63u) g = 63u;
    if (b > 31u) b = 31u;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static inline uint16_t sample_rgb565_bilerp(const uint16_t *src_512,
                                            int32_t sx_q8, int32_t sy_q8,
                                            int x, int y)
{
    const int32_t max_q8 = (SRC_S - 1) << 8;
    if (sx_q8 < 0) sx_q8 = 0;
    else if (sx_q8 > max_q8) sx_q8 = max_q8;
    if (sy_q8 < 0) sy_q8 = 0;
    else if (sy_q8 > max_q8) sy_q8 = max_q8;

    int ix = sx_q8 >> 8;
    int iy = sy_q8 >> 8;
    uint32_t fx = (uint32_t)(sx_q8 & 0xFF);
    uint32_t fy = (uint32_t)(sy_q8 & 0xFF);
    int ix1 = (ix + 1 < SRC_S) ? (ix + 1) : ix;
    int iy1 = (iy + 1 < SRC_S) ? (iy + 1) : iy;

    const uint16_t *r0 = src_512 + (size_t)iy * SRC_S;
    const uint16_t *r1 = src_512 + (size_t)iy1 * SRC_S;
    uint16_t c00 = r0[ix],  c10 = r0[ix1];
    uint16_t c01 = r1[ix],  c11 = r1[ix1];

    uint32_t ifx = 256u - fx;
    uint32_t ify = 256u - fy;
    uint32_t w00 = ifx * ify;
    uint32_t w10 = fx  * ify;
    uint32_t w01 = ifx * fy;
    uint32_t w11 = fx  * fy;

    /* Exact Q16 sum + 8x8 Bayer dither [0..64512]: preserves solid colors bit-exactly */
    uint32_t d = (uint32_t)s_bayer8[y & 7][x & 7] << 10;
    uint32_t r = (((c00 >> 11) * w00 + (c10 >> 11) * w10 +
                   (c01 >> 11) * w01 + (c11 >> 11) * w11) + d) >> 16;
    uint32_t g = ((((c00 >> 5) & 0x3Fu) * w00 + ((c10 >> 5) & 0x3Fu) * w10 +
                   ((c01 >> 5) & 0x3Fu) * w01 + ((c11 >> 5) & 0x3Fu) * w11) + d) >> 16;
    uint32_t b = (((c00 & 0x1Fu) * w00 + (c10 & 0x1Fu) * w10 +
                   (c01 & 0x1Fu) * w01 + (c11 & 0x1Fu) * w11) + d) >> 16;
    if (r > 31u) r = 31u;
    if (g > 63u) g = 63u;
    if (b > 31u) b = 31u;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static inline uint16_t rgb565_blend_over(uint16_t dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t alpha)
{
    uint32_t inv = 255u - alpha;
    uint32_t dr = ((dst >> 11) & 0x1Fu) << 3;
    uint32_t dg = ((dst >> 5)  & 0x3Fu) << 2;
    uint32_t db = ( dst        & 0x1Fu) << 3;
    uint32_t r = (sr * alpha + dr * inv) >> 8;
    uint32_t g = (sg * alpha + dg * inv) >> 8;
    uint32_t b = (sb * alpha + db * inv) >> 8;
    return (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

/* ============================================================================
 * Procedural Fog & Particle Sprite Pre-rendering (once at init)
 * ============================================================================ */

static float lcg_next(uint32_t *state)
{
    *state = (uint32_t)(((uint64_t)(*state) * 16807ULL) % 2147483647ULL);
    return (float)(*state) / 2147483647.0f;
}

static void add_fog_blob_q4(uint8_t *buf,
                            const uint8_t falloff[256],
                            float cx, float cy, float rad,
                            uint32_t base_a_q8)
{
    int x0 = (int)floorf(cx - rad);
    int x1 = (int)ceilf(cx + rad);
    int y0 = (int)floorf(cy - rad);
    int y1 = (int)ceilf(cy + rad);
    if (x1 < 0 || x0 >= FOG_TEX_W || y1 < 0 || y0 >= FOG_TEX_H) return;
    if (y0 < 0) y0 = 0;
    if (y1 >= FOG_TEX_H) y1 = FOG_TEX_H - 1;
    if (x0 < 0) x0 = 0;
    if (x1 >= FOG_TEX_W) x1 = FOG_TEX_W - 1;

    float r2 = rad * rad;
    float inv_r2_256 = 256.0f / r2;
    for (int y = y0; y <= y1; y++) {
        float dy = (float)y - cy;
        float dy2 = dy * dy;
        uint8_t *row = buf + (size_t)y * FOG_TEX_W;
        for (int x = x0; x <= x1; x++) {
            float dx = (float)x - cx;
            float d2 = dx * dx + dy2;
            if (d2 >= r2) continue;
            int k = (int)(d2 * inv_r2_256);
            if (k > 255) continue;
            uint32_t a = (base_a_q8 * (uint32_t)falloff[k]) >> 8;
            if (a == 0u) continue;
            uint32_t dst_a = row[x];
            uint32_t out_a = dst_a + ((a * (255u - dst_a) + 127u) >> 8);
            row[x] = (uint8_t)(out_a > 255u ? 255u : out_a);
        }
    }
}

static void build_fog_strip(uint8_t *buf, uint32_t seed, float alpha)
{
    static uint8_t s_falloff[256];
    static bool s_falloff_ready = false;
    if (!s_falloff_ready) {
        for (int k = 0; k < 256; k++) {
            float d = sqrtf(((float)k + 0.5f) * (1.0f / 256.0f));
            float w = (d < 1.0f) ? (1.0f - d) : 0.0f;
            s_falloff[k] = (uint8_t)lroundf(w * 255.0f);
        }
        s_falloff_ready = true;
    }

    memset(buf, 0, (size_t)FOG_TEX_W * FOG_TEX_H);
    const float inv_s = 1.0f / (float)FOG_SCALE;
    const uint32_t base_a_q8 = (uint32_t)lroundf(alpha * 255.0f);
    uint32_t r = seed;
    for (int i = 0; i < 90; i++) {
        float px  = lcg_next(&r) * (float)FOG_W;
        float py  = 60.0f + lcg_next(&r) * 140.0f;
        float rad = 40.0f + lcg_next(&r) * 90.0f;
        float px_s  = px * inv_s;
        float py_s  = py * inv_s;
        float rad_s = rad * inv_s;
        add_fog_blob_q4(buf, s_falloff, px_s, py_s, rad_s, base_a_q8);
        float wrap_x = (px < (float)FW) ? (px_s + (float)FOG_TEX_W) : (px_s - (float)FOG_TEX_W);
        add_fog_blob_q4(buf, s_falloff, wrap_x, py_s, rad_s, base_a_q8);
    }

    /* Smoothly feather top edge (0..56 full-res -> 0..14 quarter-res) so no seam appears */
    const int feather_rows = 56 / FOG_SCALE;
    const float inv_fh = 1.0f / (float)feather_rows;
    for (int y = 0; y < feather_rows && y < FOG_TEX_H; y++) {
        float t = ((float)y + 0.5f) * inv_fh;
        float fade = t * t * (3.0f - 2.0f * t);
        uint8_t *row = buf + (size_t)y * FOG_TEX_W;
        for (int x = 0; x < FOG_TEX_W; x++) {
            row[x] = (uint8_t)lroundf((float)row[x] * fade);
        }
    }
}

static void build_particle_sprites(orb_frame_fx_t *fx)
{
    const float half = (float)DOT_SZ * 0.5f;
    for (int y = 0; y < DOT_SZ; y++) {
        for (int x = 0; x < DOT_SZ; x++) {
            float dx = ((float)x + 0.5f) - half;
            float dy = ((float)y + 0.5f) - half;
            float r = sqrtf(dx * dx + dy * dy) / half;
            int idx = y * DOT_SZ + x;

            /* 0: DUST (soft glowing orb matching v4 radial gradient) */
            float a_dust = 0.0f;
            if (r < 1.0f) {
                float fade = 1.0f - r;
                a_dust = expf(-r * r * 4.8f) * fade * 0.85f;
            }
            fx->dot_sprites[0][idx] = (uint8_t)(a_dust * 255.0f + 0.5f);

            /* 1: PETAL (tilted soft ellipse) */
            float rx = (dx * 0.82f + dy * 0.57f) / (half * 0.88f);
            float ry = (-dx * 0.57f + dy * 0.82f) / (half * 0.44f);
            float rp = sqrtf(rx * rx + ry * ry);
            float a_petal = rp < 1.0f ? (1.0f - rp * rp) * 0.92f : 0.0f;
            fx->dot_sprites[1][idx] = (uint8_t)(a_petal * 255.0f + 0.5f);

            /* 2: SNOW (soft crystalline flake) */
            float a_snow = r < 0.75f ? (1.0f - (r / 0.75f) * (r / 0.75f)) : 0.0f;
            fx->dot_sprites[2][idx] = (uint8_t)(a_snow * 255.0f + 0.5f);

            /* 3: EMBER (hot tight core + warm halo) */
            float a_ember = r < 1.0f ? expf(-r * r * 5.2f) : 0.0f;
            fx->dot_sprites[3][idx] = (uint8_t)(a_ember * 255.0f + 0.5f);

            /* 4: STAR (4-point glint + bright core) */
            float ax = fabsf(dx) / half;
            float ay = fabsf(dy) / half;
            float spike = expf(-(ax * 6.5f + ay * 1.4f)) + expf(-(ay * 6.5f + ax * 1.4f));
            float core = expf(-r * r * 9.0f);
            float a_star = core + spike * 0.65f;
            if (a_star > 1.0f) a_star = 1.0f;
            if (r >= 1.0f) a_star = 0.0f;
            fx->dot_sprites[4][idx] = (uint8_t)(a_star * 255.0f + 0.5f);
        }
    }
}

static void init_particles(orb_frame_fx_t *fx)
{
    uint32_t seed = 20261203u;
    for (int i = 0; i < MAX_PARTS; i++) {
        fx->parts[i].x  = lcg_next(&seed) * (float)FW;
        fx->parts[i].y  = lcg_next(&seed) * (float)FH;
        fx->parts[i].v  = 0.15f + lcg_next(&seed) * 0.45f;
        fx->parts[i].s  = 0.35f + lcg_next(&seed) * 0.80f;
        fx->parts[i].ph = lcg_next(&seed) * 6.2831853f;
        fx->parts[i].d  = 0.30f + lcg_next(&seed) * 0.70f;
    }
}

/* ============================================================================
 * Lifecycle
 * ============================================================================ */

orb_frame_fx_t *orb_frame_fx_create(void)
{
    orb_frame_fx_t *fx = (orb_frame_fx_t *)orb_frame_psram_calloc(1, sizeof(orb_frame_fx_t));
    if (!fx) return NULL;

    for (int i = 0; i < SIN_N; i++) {
        fx->sin_lut[i] = (int16_t)lround(sin((double)i * (2.0 * M_PI / (double)SIN_N)) * 16384.0);
    }

    /* Circular visible bounds (R=234 gives 1px margin for AA bezel) */
    const float R = 234.5f;
    const float cy = 233.0f;
    for (int y = 0; y < FH; y++) {
        float dy = ((float)y + 0.5f) - cy;
        float rem = R * R - dy * dy;
        if (rem <= 0.0f) {
            fx->circle_x0[y] = FW;
            fx->circle_x1[y] = -1;
        } else {
            float half_w = sqrtf(rem);
            int x0 = (int)floorf(233.0f - half_w);
            int x1 = (int)ceilf(233.0f + half_w);
            if (x0 < 0) x0 = 0;
            if (x1 >= FW) x1 = FW - 1;
            fx->circle_x0[y] = (int16_t)x0;
            fx->circle_x1[y] = (int16_t)x1;
        }
        fx->r_row_x0[y] = FW;
        fx->r_row_x1[y] = -1;
    }

    fx->fog_a = (uint8_t *)orb_frame_psram_malloc((size_t)FOG_TEX_W * FOG_TEX_H);
    fx->fog_b = (uint8_t *)orb_frame_psram_malloc((size_t)FOG_TEX_W * FOG_TEX_H);
    if (fx->fog_a) build_fog_strip(fx->fog_a, 7u, 0.10f);
    if (fx->fog_b) build_fog_strip(fx->fog_b, 91u, 0.08f);

#ifdef ESP_PLATFORM
    fx->sram = (fx_sram_t *)heap_caps_malloc(sizeof(fx_sram_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (fx->sram) {
        fx->sram_is_internal = true;
    } else {
        fx->sram = (fx_sram_t *)orb_frame_psram_malloc(sizeof(fx_sram_t));
        fx->sram_is_internal = false;
    }
#else
    fx->sram = (fx_sram_t *)orb_frame_psram_malloc(sizeof(fx_sram_t));
    fx->sram_is_internal = false;
#endif
    if (fx->sram) {
        memset(fx->sram, 0, sizeof(fx_sram_t));
        memcpy(fx->sram->bayer8, s_bayer8, sizeof(s_bayer8));
    } else {
        orb_frame_fx_destroy(fx);
        return NULL;
    }

    build_particle_sprites(fx);
    init_particles(fx);
    return fx;
}

static void v5_rebuild_cancel(orb_frame_fx_t *fx);

void orb_frame_fx_destroy(orb_frame_fx_t *fx)
{
    if (!fx) return;
    v5_rebuild_cancel(fx);
    if (fx->sram) {
#ifdef ESP_PLATFORM
        if (fx->sram_is_internal) {
            heap_caps_free(fx->sram);
        } else {
            orb_frame_psram_free(fx->sram);
        }
#else
        orb_frame_psram_free(fx->sram);
#endif
        fx->sram = NULL;
    }
    orb_frame_psram_free(fx->r_list);
    orb_frame_psram_free(fx->rdx_map);
    orb_frame_psram_free(fx->rdy_map);
    orb_frame_psram_free(fx->fog_a);
    orb_frame_psram_free(fx->fog_b);
    orb_frame_psram_free(fx);
}

void orb_frame_fx_reset(orb_frame_fx_t *fx)
{
    if (!fx) return;
    fx->t_sec = 0.0f;
    fx->tilt_x = 0.0f;
    fx->tilt_y = 0.0f;
    fx->ema_us = 0;
    fx->over_budget_cnt = 0;
    fx->under_budget_cnt = 0;
    fx->stats.degrade_level = 0;
    fx->stats.frames_rendered = 0;
    init_particles(fx);
}

/* ============================================================================
 * Hand-Drawn Ribbon Influence Zone Builder v5 (Chaikin + Smootherstep + BoxBlur)
 * ============================================================================ */

static void v5_free_stroke(v5_stroke_t *st)
{
    free(st->pts);
    free(st->tg);
    free(st->segs);
    memset(st, 0, sizeof(*st));
}

static void v5_rebuild_cancel(orb_frame_fx_t *fx)
{
    if (!fx) return;
    v5_rebuild_job_t *jb = &fx->rb;
    for (uint32_t i = 0; i < ORB_MEDIA_MAX_STROKES; i++) {
        v5_free_stroke(&jb->strokes[i]);
    }
    orb_frame_psram_free(jb->wx);
    orb_frame_psram_free(jb->wy);
    orb_frame_psram_free(jb->ll);
    orb_frame_psram_free(jb->ss);
    orb_frame_psram_free(jb->ww);
    memset(jb, 0, sizeof(*jb));
}

/* 3x Chaikin smoothing + ~3px resampling + +-3pt smoothed tangents (matches v5 JS smoothStroke) */
static bool smooth_stroke_v5(const orb_media_stroke_t *raw, float Re, v5_stroke_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!raw || raw->count < 2) return false;

    orb_media_pt_t *buf_a = (orb_media_pt_t *)malloc(V5_MAX_CHAIKIN_PTS * sizeof(orb_media_pt_t));
    orb_media_pt_t *buf_b = (orb_media_pt_t *)malloc(V5_MAX_CHAIKIN_PTS * sizeof(orb_media_pt_t));
    if (!buf_a || !buf_b) {
        free(buf_a);
        free(buf_b);
        return false;
    }

    int n = (int)raw->count;
    if (n > (int)ORB_MEDIA_MAX_STROKE_PTS) n = (int)ORB_MEDIA_MAX_STROKE_PTS;
    memcpy(buf_a, raw->pts, (size_t)n * sizeof(orb_media_pt_t));

    /* 3 iterations of Chaikin corner cutting */
    for (int it = 0; it < 3; it++) {
        if (n < 3) break;
        int m = 0;
        buf_b[m++] = buf_a[0];
        for (int i = 0; i < n - 1 && m + 2 < V5_MAX_CHAIKIN_PTS; i++) {
            float ax = buf_a[i].x, ay = buf_a[i].y;
            float bx = buf_a[i + 1].x, by = buf_a[i + 1].y;
            buf_b[m].x = ax * 0.75f + bx * 0.25f;
            buf_b[m].y = ay * 0.75f + by * 0.25f;
            m++;
            buf_b[m].x = ax * 0.25f + bx * 0.75f;
            buf_b[m].y = ay * 0.25f + by * 0.75f;
            m++;
        }
        buf_b[m++] = buf_a[n - 1];
        orb_media_pt_t *sw = buf_a;
        buf_a = buf_b;
        buf_b = sw;
        n = m;
    }

    /* Resample at >= 3px spacing */
    int rn = 0;
    buf_b[rn++] = buf_a[0];
    for (int i = 1; i < n && rn < V5_MAX_SMOOTH_PTS; i++) {
        float dx = buf_a[i].x - buf_b[rn - 1].x;
        float dy = buf_a[i].y - buf_b[rn - 1].y;
        if (dx * dx + dy * dy >= 9.0f) {
            buf_b[rn++] = buf_a[i];
        }
    }
    if (rn < 2) {
        buf_b[rn++] = buf_a[n - 1];
    } else if (rn < V5_MAX_SMOOTH_PTS) {
        float dx = buf_a[n - 1].x - buf_b[rn - 1].x;
        float dy = buf_a[n - 1].y - buf_b[rn - 1].y;
        if (dx * dx + dy * dy > 2.25f) {
            buf_b[rn++] = buf_a[n - 1];
        }
    }

    out->pts = (orb_media_pt_t *)malloc((size_t)rn * sizeof(orb_media_pt_t));
    out->tg  = (orb_media_pt_t *)malloc((size_t)rn * sizeof(orb_media_pt_t));
    out->segs = (v5_seg_t *)malloc((size_t)(rn - 1) * sizeof(v5_seg_t));
    if (!out->pts || !out->tg || !out->segs) {
        free(buf_a);
        free(buf_b);
        v5_free_stroke(out);
        return false;
    }

    memcpy(out->pts, buf_b, (size_t)rn * sizeof(orb_media_pt_t));
    free(buf_a);
    free(buf_b);

    out->pt_count = (uint16_t)rn;
    out->seg_count = (uint16_t)(rn - 1);

    /* Smoothed tangents using +-3 point finite difference */
    for (int i = 0; i < rn; i++) {
        int ia = i - 3; if (ia < 0) ia = 0;
        int ib = i + 3; if (ib >= rn) ib = rn - 1;
        float tx = out->pts[ib].x - out->pts[ia].x;
        float ty = out->pts[ib].y - out->pts[ia].y;
        float tl = sqrtf(tx * tx + ty * ty);
        if (tl < 1e-6f) tl = 1.0f;
        out->tg[i].x = tx / tl;
        out->tg[i].y = ty / tl;
    }

    /* Precompute segment geometry, cumulative arc lengths, and AABBs */
    float cum = 0.0f;
    float x0 = out->pts[0].x, y0 = out->pts[0].y;
    float x1 = x0, y1 = y0;
    for (int i = 0; i < rn - 1; i++) {
        float ax = out->pts[i].x, ay = out->pts[i].y;
        float bx = out->pts[i + 1].x, by = out->pts[i + 1].y;
        float vx = bx - ax, vy = by - ay;
        float l2 = vx * vx + vy * vy;
        float ln = sqrtf(l2);
        if (l2 < 1e-4f) l2 = 1e-4f;

        v5_seg_t *sg = &out->segs[i];
        sg->ax = ax;
        sg->ay = ay;
        sg->vx = vx;
        sg->vy = vy;
        sg->inv_l2 = 1.0f / l2;
        sg->seg_len = ln;
        sg->c0 = cum;
        float mn_x = (ax < bx ? ax : bx) - Re;
        float mx_x = (ax > bx ? ax : bx) + Re;
        float mn_y = (ay < by ? ay : by) - Re;
        float mx_y = (ay > by ? ay : by) + Re;
        sg->xmin = (int16_t)floorf(mn_x);
        sg->xmax = (int16_t)ceilf(mx_x);
        sg->ymin = (int16_t)floorf(mn_y);
        sg->ymax = (int16_t)ceilf(mx_y);

        cum += ln;
        if (bx < x0) x0 = bx;
        if (by < y0) y0 = by;
        if (bx > x1) x1 = bx;
        if (by > y1) y1 = by;
    }
    out->tot_len = (cum < 1.0f) ? 1.0f : cum;

    int ix0 = (int)floorf(x0 - Re); if (ix0 < 0) ix0 = 0;
    int iy0 = (int)floorf(y0 - Re); if (iy0 < 0) iy0 = 0;
    int ix1 = (int)ceilf(x1 + Re);  if (ix1 >= FW) ix1 = FW - 1;
    int iy1 = (int)ceilf(y1 + Re);  if (iy1 >= FH) iy1 = FH - 1;
    out->sx0 = (int16_t)ix0;
    out->sy0 = (int16_t)iy0;
    out->sx1 = (int16_t)ix1;
    out->sy1 = (int16_t)iy1;
    return true;
}

/* 2-pass separable integer box blur on a bw*bh Q12 field (exact O(1)/px sliding window) */
static void box_blur_q12_2pass(int16_t *f, int16_t *tmp, int bw, int bh, int rad)
{
    if (rad < 1 || bw <= 0 || bh <= 0) return;
    const int win = 2 * rad + 1;
    const int half = win / 2;

    for (int pass = 0; pass < 2; pass++) {
        /* Horizontal pass: f -> tmp */
        for (int y = 0; y < bh; y++) {
            const int16_t *src = f + (size_t)y * (size_t)bw;
            int16_t *dst = tmp + (size_t)y * (size_t)bw;
            int32_t acc = 0;
            for (int x = -rad; x <= rad; x++) {
                int cx = x < 0 ? 0 : (x >= bw ? bw - 1 : x);
                acc += src[cx];
            }
            for (int x = 0; x < bw; x++) {
                int32_t avg = (acc >= 0) ? ((acc + half) / win) : ((acc - half) / win);
                dst[x] = (int16_t)avg;
                int xr = x + rad + 1; if (xr >= bw) xr = bw - 1;
                int xl = x - rad;     if (xl < 0)   xl = 0;
                acc += src[xr] - src[xl];
            }
        }
        /* Vertical pass: tmp -> f */
        for (int x = 0; x < bw; x++) {
            int32_t acc = 0;
            for (int y = -rad; y <= rad; y++) {
                int cy = y < 0 ? 0 : (y >= bh ? bh - 1 : y);
                acc += tmp[(size_t)cy * (size_t)bw + (size_t)x];
            }
            for (int y = 0; y < bh; y++) {
                int32_t avg = (acc >= 0) ? ((acc + half) / win) : ((acc - half) / win);
                f[(size_t)y * (size_t)bw + (size_t)x] = (int16_t)avg;
                int yr = y + rad + 1; if (yr >= bh) yr = bh - 1;
                int yl = y - rad;     if (yl < 0)   yl = 0;
                acc += tmp[(size_t)yr * (size_t)bw + (size_t)x]
                     - tmp[(size_t)yl * (size_t)bw + (size_t)x];
            }
        }
    }
}

static void v5_clear_active_ribbons(orb_frame_fx_t *fx)
{
    fx->r_count = 0;
    fx->has_ribbons = false;
    for (int y = 0; y < FH; y++) {
        fx->r_row_x0[y] = FW;
        fx->r_row_x1[y] = -1;
    }
    fx->stats.ribbon_pixels = 0;
}

void orb_frame_fx_rebuild_ribbons_async(orb_frame_fx_t *fx, const orb_media_fx_t *cfg)
{
    if (!fx) return;
    v5_rebuild_cancel(fx);

    uint32_t t0 = now_us();
    if (!cfg || cfg->ribbons.stroke_count == 0) {
        v5_clear_active_ribbons(fx);
        fx->stats.ribbon_rebuild_us = now_us() - t0;
        fx->stats.ribbon_rebuild_chunks = 1;
        return;
    }

    float R = cfg->ribbons.radius;
    if (R < 4.0f) R = 4.0f;
    if (R > 80.0f) R = 80.0f;
    float F = cfg->ribbons.feather;
    if (F < 0.0f) F = 0.0f;
    if (F > 3.0f) F = 3.0f;

    float Re = R * (1.0f + F);
    int br = (int)lroundf(1.0f + R * 0.25f * F);
    if (br < 0) br = 0;

    v5_rebuild_job_t *jb = &fx->rb;
    jb->R = R;
    jb->F = F;
    jb->Re = Re;
    jb->Re2 = Re * Re;
    jb->br = br;

    int ux0 = FW, uy0 = FH, ux1 = -1, uy1 = -1;
    for (uint8_t s = 0; s < cfg->ribbons.stroke_count && s < ORB_MEDIA_MAX_STROKES; s++) {
        const orb_media_stroke_t *raw = &cfg->ribbons.strokes[s];
        if (raw->count < 2) continue;
        v5_stroke_t *dst = &jb->strokes[jb->stroke_count];
        if (!smooth_stroke_v5(raw, Re, dst)) continue;
        if (dst->sx0 < ux0) ux0 = dst->sx0;
        if (dst->sy0 < uy0) uy0 = dst->sy0;
        if (dst->sx1 > ux1) ux1 = dst->sx1;
        if (dst->sy1 > uy1) uy1 = dst->sy1;
        jb->stroke_count++;
    }

    if (jb->stroke_count == 0 || ux0 > ux1 || uy0 > uy1) {
        v5_rebuild_cancel(fx);
        v5_clear_active_ribbons(fx);
        fx->stats.ribbon_rebuild_us = now_us() - t0;
        fx->stats.ribbon_rebuild_chunks = 1;
        return;
    }

    /* Expand union bbox by 2*br + 2 so 2-pass box blur matches full-screen blur exactly */
    int pad = 2 * br + 2;
    ux0 -= pad; if (ux0 < 0) ux0 = 0;
    uy0 -= pad; if (uy0 < 0) uy0 = 0;
    ux1 += pad; if (ux1 >= FW) ux1 = FW - 1;
    uy1 += pad; if (uy1 >= FH) uy1 = FH - 1;

    jb->ux0 = (int16_t)ux0;
    jb->uy0 = (int16_t)uy0;
    jb->ux1 = (int16_t)ux1;
    jb->uy1 = (int16_t)uy1;
    jb->bw = ux1 - ux0 + 1;
    jb->bh = uy1 - uy0 + 1;

    size_t n_px = (size_t)jb->bw * (size_t)jb->bh;
    jb->wx = (int16_t *)orb_frame_psram_calloc(n_px, sizeof(int16_t));
    jb->wy = (int16_t *)orb_frame_psram_calloc(n_px, sizeof(int16_t));
    jb->ll = (uint16_t *)orb_frame_psram_calloc(n_px, sizeof(uint16_t));
    jb->ss = (uint16_t *)orb_frame_psram_calloc(n_px, sizeof(uint16_t));
    jb->ww = (uint16_t *)orb_frame_psram_calloc(n_px, sizeof(uint16_t));
    if (!jb->wx || !jb->wy || !jb->ll || !jb->ss || !jb->ww) {
        v5_rebuild_cancel(fx);
        return;
    }

    jb->active = true;
    jb->stage = 0;
    jb->cur_stroke = 0;
    jb->cur_y = jb->strokes[0].sy0;
    jb->accum_us = now_us() - t0;
    jb->chunks = 0;
}

static void v5_rasterize_row(orb_frame_fx_t *fx, const v5_stroke_t *st, int y)
{
    v5_rebuild_job_t *jb = &fx->rb;
    int cx0 = fx->circle_x0[y];
    int cx1 = fx->circle_x1[y];
    int sx0 = st->sx0 > cx0 ? st->sx0 : cx0;
    int sx1 = st->sx1 < cx1 ? st->sx1 : cx1;
    if (sx0 > sx1) return;

    /* Collect only segments whose vertical AABB intersects scanline y (scratch in PSRAM) */
    uint16_t *act = jb->act_segs;
    int act_n = 0;
    for (uint16_t i = 0; i < st->seg_count && act_n < V5_MAX_SMOOTH_PTS; i++) {
        if (y >= st->segs[i].ymin && y <= st->segs[i].ymax) {
            act[act_n++] = i;
        }
    }
    if (act_n == 0) return;

    const float Re = jb->Re;
    const float Re2 = jb->Re2;
    const float inv_Re = 1.0f / Re;
    const float inv_tot = 1.0f / st->tot_len;
    const size_t row_off = (size_t)(y - jb->uy0) * (size_t)jb->bw;

    for (int x = sx0; x <= sx1; x++) {
        float fx_p = (float)x;
        float fy_p = (float)y;
        float best = Re2;
        int bi = -1;
        float bu = 0.0f;

        for (int k = 0; k < act_n; k++) {
            const v5_seg_t *sg = &st->segs[act[k]];
            if (x < sg->xmin || x > sg->xmax) continue;
            float u = ((fx_p - sg->ax) * sg->vx + (fy_p - sg->ay) * sg->vy) * sg->inv_l2;
            if (u < 0.0f) u = 0.0f;
            else if (u > 1.0f) u = 1.0f;
            float qx = sg->ax + u * sg->vx - fx_p;
            float qy = sg->ay + u * sg->vy - fy_p;
            float d2 = qx * qx + qy * qy;
            if (d2 < best) {
                best = d2;
                bi = (int)act[k];
                bu = u;
            }
        }
        if (bi < 0) continue;

        float d = sqrtf(best);
        float t = 1.0f - d * inv_Re;
        if (t <= 0.0f) continue;
        /* Smootherstep: 6t^5 - 15t^4 + 10t^3 */
        float w = t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f);
        int32_t w_q12 = (int32_t)lroundf(w * 4096.0f);
        if (w_q12 <= 0) continue;

        /* Interpolate smoothed tangents at endpoints of closest segment */
        const orb_media_pt_t *ta = &st->tg[bi];
        const orb_media_pt_t *tb = &st->tg[bi + 1];
        float tx = ta->x * (1.0f - bu) + tb->x * bu;
        float ty = ta->y * (1.0f - bu) + tb->y * bu;
        float tl = sqrtf(tx * tx + ty * ty);
        if (tl < 1e-6f) tl = 1.0f;
        float nx = -ty / tl;
        float ny =  tx / tl;

        float L = st->segs[bi].c0 + bu * st->segs[bi].seg_len;
        float S = L * inv_tot;
        if (S < 0.0f) S = 0.0f;
        else if (S > 1.0f) S = 1.0f;

        size_t id = row_off + (size_t)(x - jb->ux0);
        int32_t nwx = (int32_t)jb->wx[id] + (int32_t)lroundf(w * nx * 4096.0f);
        int32_t nwy = (int32_t)jb->wy[id] + (int32_t)lroundf(w * ny * 4096.0f);
        if (nwx > 32767) nwx = 32767; else if (nwx < -32768) nwx = -32768;
        if (nwy > 32767) nwy = 32767; else if (nwy < -32768) nwy = -32768;
        jb->wx[id] = (int16_t)nwx;
        jb->wy[id] = (int16_t)nwy;

        float L_q4_f = L * 16.0f;
        if (L_q4_f > 65535.0f) L_q4_f = 65535.0f;
        uint32_t L_q4 = (uint32_t)lroundf(L_q4_f);
        uint32_t S_enc = 1u + (uint32_t)lroundf(S * 32766.0f);

        uint32_t old_w = jb->ww[id];
        if (old_w == 0u) {
            jb->ll[id] = (uint16_t)L_q4;
            jb->ss[id] = (uint16_t)S_enc;
            jb->ww[id] = (uint16_t)(w_q12 > 65535 ? 65535 : w_q12);
        } else {
            uint32_t new_w = old_w + (uint32_t)w_q12;
            uint32_t old_s = (uint32_t)(jb->ss[id] - 1u);
            uint32_t new_l = ((uint32_t)jb->ll[id] * old_w + L_q4 * (uint32_t)w_q12) / new_w;
            uint32_t new_s = (old_s * old_w + (S_enc - 1u) * (uint32_t)w_q12) / new_w;
            jb->ll[id] = (uint16_t)(new_l > 65535u ? 65535u : new_l);
            jb->ss[id] = (uint16_t)(1u + (new_s > 32766u ? 32766u : new_s));
            jb->ww[id] = (uint16_t)(new_w > 65535u ? 65535u : new_w);
        }
    }
}

static void v5_finalize_and_swap(orb_frame_fx_t *fx)
{
    v5_rebuild_job_t *jb = &fx->rb;
    const int bw = jb->bw;
    const int bh = jb->bh;
    const size_t n_px = (size_t)bw * (size_t)bh;

    /* Free ww first and reuse that memory budget for boxBlur scratch tmp */
    orb_frame_psram_free(jb->ww);
    jb->ww = NULL;

    if (jb->br >= 1) {
        int16_t *tmp = (int16_t *)orb_frame_psram_malloc(n_px * sizeof(int16_t));
        if (tmp) {
            box_blur_q12_2pass(jb->wx, tmp, bw, bh, jb->br);
            box_blur_q12_2pass(jb->wy, tmp, bw, bh, jb->br);
            orb_frame_psram_free(tmp);
        }
    }

    /* Propagate L/S into blur-halo pixels (where ss==0) from nearest written neighbor
     * along rows (forward + backward) then columns (forward + backward) */
    for (int y = 0; y < bh; y++) {
        size_t r = (size_t)y * (size_t)bw;
        for (int x = 1; x < bw; x++) {
            if (jb->ss[r + (size_t)x] == 0u && jb->ss[r + (size_t)(x - 1)] != 0u) {
                jb->ll[r + (size_t)x] = jb->ll[r + (size_t)(x - 1)];
                jb->ss[r + (size_t)x] = jb->ss[r + (size_t)(x - 1)];
            }
        }
        for (int x = bw - 2; x >= 0; x--) {
            if (jb->ss[r + (size_t)x] == 0u && jb->ss[r + (size_t)(x + 1)] != 0u) {
                jb->ll[r + (size_t)x] = jb->ll[r + (size_t)(x + 1)];
                jb->ss[r + (size_t)x] = jb->ss[r + (size_t)(x + 1)];
            }
        }
    }
    for (int x = 0; x < bw; x++) {
        for (int y = 1; y < bh; y++) {
            size_t cur = (size_t)y * (size_t)bw + (size_t)x;
            size_t prv = cur - (size_t)bw;
            if (jb->ss[cur] == 0u && jb->ss[prv] != 0u) {
                jb->ll[cur] = jb->ll[prv];
                jb->ss[cur] = jb->ss[prv];
            }
        }
        for (int y = bh - 2; y >= 0; y--) {
            size_t cur = (size_t)y * (size_t)bw + (size_t)x;
            size_t nxt = cur + (size_t)bw;
            if (jb->ss[cur] == 0u && jb->ss[nxt] != 0u) {
                jb->ll[cur] = jb->ll[nxt];
                jb->ss[cur] = jb->ss[nxt];
            }
        }
    }

    /* Count active pixels (|WX| + |WY| > 0.004 -> > 16 in Q12) inside circular screen */
    const int32_t thresh_q12 = 16;
    uint32_t active_cnt = 0;
    for (int ly = 0; ly < bh; ly++) {
        int gy = jb->uy0 + ly;
        int cx0 = fx->circle_x0[gy];
        int cx1 = fx->circle_x1[gy];
        size_t r = (size_t)ly * (size_t)bw;
        for (int lx = 0; lx < bw; lx++) {
            int gx = jb->ux0 + lx;
            if (gx < cx0 || gx > cx1) continue;
            int32_t mag = abs((int)jb->wx[r + (size_t)lx]) + abs((int)jb->wy[r + (size_t)lx]);
            if (mag > thresh_q12) active_cnt++;
        }
    }

    if (active_cnt == 0u) {
        v5_clear_active_ribbons(fx);
        return;
    }

    if (active_cnt > fx->r_cap) {
        ribbon_pix_t *nl = (ribbon_pix_t *)orb_frame_psram_malloc((size_t)active_cnt * sizeof(ribbon_pix_t));
        if (!nl) return;
        orb_frame_psram_free(fx->r_list);
        fx->r_list = nl;
        fx->r_cap = active_cnt;
    }
    if (!fx->rdx_map) fx->rdx_map = (int16_t *)orb_frame_psram_calloc((size_t)FW * FH, sizeof(int16_t));
    if (!fx->rdy_map) fx->rdy_map = (int16_t *)orb_frame_psram_calloc((size_t)FW * FH, sizeof(int16_t));
    if (!fx->rdx_map || !fx->rdy_map) return;

    /* Clear old rdx/rdy spans before switching to new row bounds */
    for (int y = 0; y < FH; y++) {
        if (fx->r_row_x0[y] <= fx->r_row_x1[y]) {
            size_t cnt = (size_t)(fx->r_row_x1[y] - fx->r_row_x0[y] + 1);
            memset(&fx->rdx_map[(size_t)y * FW + (size_t)fx->r_row_x0[y]], 0, cnt * sizeof(int16_t));
            memset(&fx->rdy_map[(size_t)y * FW + (size_t)fx->r_row_x0[y]], 0, cnt * sizeof(int16_t));
        }
        fx->r_row_x0[y] = FW;
        fx->r_row_x1[y] = -1;
    }

    uint32_t out_n = 0;
    for (int ly = 0; ly < bh; ly++) {
        int gy = jb->uy0 + ly;
        int cx0 = fx->circle_x0[gy];
        int cx1 = fx->circle_x1[gy];
        size_t r = (size_t)ly * (size_t)bw;
        for (int lx = 0; lx < bw; lx++) {
            int gx = jb->ux0 + lx;
            if (gx < cx0 || gx > cx1) continue;
            size_t id = r + (size_t)lx;
            int32_t wx = jb->wx[id];
            int32_t wy = jb->wy[id];
            if (abs((int)wx) + abs((int)wy) <= thresh_q12) continue;

            float s_norm = (jb->ss[id] > 0u) ? ((float)(jb->ss[id] - 1u) / 32766.0f) : 0.0f;
            float gain = powf(s_norm, 1.3f);
            int gq = (int)lroundf(gain * 4096.0f);
            if (gq > 4096) gq = 4096;

            ribbon_pix_t *rp = &fx->r_list[out_n++];
            rp->x = (uint16_t)gx;
            rp->y = (uint16_t)gy;
            rp->arc_q4 = jb->ll[id];
            rp->gain_q12 = (uint16_t)gq;
            rp->wx_q10 = (int16_t)((wx + (wx >= 0 ? 2 : -2)) >> 2); /* Q12 -> Q10 */
            rp->wy_q10 = (int16_t)((wy + (wy >= 0 ? 2 : -2)) >> 2);

            if (gx < fx->r_row_x0[gy]) fx->r_row_x0[gy] = (int16_t)gx;
            if (gx > fx->r_row_x1[gy]) fx->r_row_x1[gy] = (int16_t)gx;
        }
    }

    fx->r_count = out_n;
    fx->has_ribbons = (out_n > 0u);
    fx->stats.ribbon_pixels = out_n;
}

bool orb_frame_fx_rebuild_step(orb_frame_fx_t *fx, uint32_t budget_us)
{
    if (!fx || !fx->rb.active) return false;
    v5_rebuild_job_t *jb = &fx->rb;
    uint32_t t_start = now_us();
    jb->chunks++;

    if (jb->stage == 0) {
        int rows_done = 0;
        while (jb->cur_stroke < jb->stroke_count) {
            const v5_stroke_t *st = &jb->strokes[jb->cur_stroke];
            while (jb->cur_y <= st->sy1) {
                v5_rasterize_row(fx, st, jb->cur_y);
                jb->cur_y++;
                rows_done++;
                if ((rows_done & 7) == 0 && (now_us() - t_start) >= budget_us) {
                    jb->accum_us += (now_us() - t_start);
                    return false;
                }
            }
            jb->cur_stroke++;
            if (jb->cur_stroke < jb->stroke_count) {
                jb->cur_y = jb->strokes[jb->cur_stroke].sy0;
            }
        }
        jb->stage = 1;
        /* If budget already mostly spent on rasterization, defer blur+compact to next tick */
        if (budget_us < 1000000u && (now_us() - t_start) >= budget_us) {
            jb->accum_us += (now_us() - t_start);
            return false;
        }
    }

    if (jb->stage == 1) {
        v5_finalize_and_swap(fx);
        jb->accum_us += (now_us() - t_start);
        fx->stats.ribbon_rebuild_us = jb->accum_us;
        fx->stats.ribbon_rebuild_chunks = jb->chunks;
        v5_rebuild_cancel(fx);
        return true;
    }

    return false;
}

bool orb_frame_fx_is_rebuilding(const orb_frame_fx_t *fx)
{
    return fx ? fx->rb.active : false;
}

void orb_frame_fx_rebuild_ribbons(orb_frame_fx_t *fx, const orb_media_fx_t *cfg)
{
    if (!fx) return;
    orb_frame_fx_rebuild_ribbons_async(fx, cfg);
    while (fx->rb.active) {
        (void)orb_frame_fx_rebuild_step(fx, UINT32_MAX);
    }
}

/* ============================================================================
 * Stage 1A: Wind Field (fixed-point LUT)
 * ============================================================================ */

static void compute_wind(orb_frame_fx_t *fx, const orb_media_fx_t *cfg, bool force_row)
{
    const float t   = fx->t_sec;
    const float amp = cfg->wind.amp;
    const float wl  = cfg->wind.wavelength > 10.0f ? cfg->wind.wavelength : 150.0f;
    const float spd = cfg->wind.speed;
    const float anc = cfg->wind.anchor;
    const float k   = (float)(2.0 * M_PI) / wl;
    const bool use_row = force_row || (cfg->wind.mode == ORB_FX_WIND_ROW);

    if (use_row) {
        const float p1_t = t * spd * 2.2f;
        const float p2_t = -t * spd * 3.7f;
        const float k1   = k;
        const float k2   = k * 2.3f;
        for (int y = 0; y < FH; y++) {
            float wy = 1.0f - anc * ((float)y / (float)FH);
            if (wy < 0.0f) wy = 0.0f;
            int32_t s1 = sin_q14(fx, rad_to_u10((float)y * k1 + p1_t));
            int32_t s2 = sin_q14(fx, rad_to_u10((float)y * k2 + p2_t));
            /* (s1 + 0.35*s2) in Q14 -> multiply by amp*wy*256 / 16384 */
            int32_t sum_q14 = s1 + ((s2 * 90) >> 8);
            int32_t amp_wy_q8 = (int32_t)lroundf(amp * wy * 256.0f);
            fx->row_dx[y] = (int16_t)((amp_wy_q8 * sum_q14) >> 14);
        }
        return;
    }

    /* 2D Coarse Field on 32x32 grid (1024 points) matching v4 lines 75-76 */
    const float t1 = t * spd * 2.0f;
    const float t2 = t * spd * 2.9f + 1.3f;
    const float t3 = -t * spd * 1.6f + 2.1f;
    const float t4 = t * spd * 1.3f;

    for (int j = 0; j < GRID_N; j++) {
        float y = (float)(j * GRID_STEP);
        float wy = 1.0f - anc * (y / (float)FH);
        if (wy < 0.0f) wy = 0.0f;
        int32_t aw_x_q8 = (int32_t)lroundf(amp * wy * 256.0f);
        int32_t aw_y_q8 = (int32_t)lroundf(amp * 0.45f * wy * 256.0f);

        for (int i = 0; i < GRID_N; i++) {
            float X = (float)(i * GRID_STEP);
            int32_t a1 = sin_q14(fx, rad_to_u10(X * k * 0.8f + y * k * 0.35f + t1));
            int32_t a2 = sin_q14(fx, rad_to_u10(-X * k * 0.45f + y * k * 1.1f + t2));
            int32_t a3 = sin_q14(fx, rad_to_u10(X * k * 1.7f - y * k * 0.6f + t3));
            int32_t a4 = sin_q14(fx, rad_to_u10(X * k * 0.5f + t4));

            /* fdx = amp*wy*(0.6*a1 + 0.3*a2 + 0.25*a3) */
            int32_t cx = (a1 * 154 + a2 * 77 + a3 * 64) >> 8;
            /* fdy = amp*0.45*wy*(0.5*a2 - 0.4*a3 + 0.3*a4) */
            int32_t cy = (a2 * 128 - a3 * 102 + a4 * 77) >> 8;

            int id = j * GRID_N + i;
            fx->fdx[id] = (int16_t)((aw_x_q8 * cx) >> 14);
            fx->fdy[id] = (int16_t)((aw_y_q8 * cy) >> 14);
        }
    }
}

/* ============================================================================
 * Stage 1B: Hand-Drawn Ribbon Displacements (only active pixels)
 * ============================================================================ */

static void compute_ribbons(orb_frame_fx_t *fx, const orb_media_fx_t *cfg)
{
    if (!fx->has_ribbons || !fx->rdx_map || !fx->rdy_map) return;

    /* Clear only previously touched rows/spans */
    for (int y = 0; y < FH; y++) {
        int x0 = fx->r_row_x0[y];
        int x1 = fx->r_row_x1[y];
        if (x0 <= x1) {
            size_t cnt = (size_t)(x1 - x0 + 1);
            memset(&fx->rdx_map[y * FW + x0], 0, cnt * sizeof(int16_t));
            memset(&fx->rdy_map[y * FW + x0], 0, cnt * sizeof(int16_t));
        }
    }

    const float t = fx->t_sec;
    const float A = cfg->ribbons.amp;
    const float wl = cfg->ribbons.wavelength > 10.0f ? cfg->ribbons.wavelength : 200.0f;
    const float w = cfg->ribbons.speed * 3.0f;

    /* Fixed-point phase multipliers: arc_q4 is arc*16, we want phase in u10 (1024 / 2pi) */
    const int32_t k1_q12 = (int32_t)lroundf(((float)SIN_N / (wl * 16.0f)) * 4096.0f);
    const int32_t k2_q12 = (int32_t)lroundf(((float)SIN_N * 2.1f / (wl * 16.0f)) * 4096.0f);
    const int32_t wt1    = rad_to_u10(-t * w);
    const int32_t wt2    = rad_to_u10(-t * w * 1.6f);
    const int32_t amp_q8 = (int32_t)lroundf(A * 256.0f);

    const ribbon_pix_t *list = fx->r_list;
    const uint32_t n = fx->r_count;

    for (uint32_t i = 0; i < n; i++) {
        const ribbon_pix_t *rp = &list[i];
        int32_t p1 = ((int32_t)rp->arc_q4 * k1_q12) >> 12;
        int32_t p2 = ((int32_t)rp->arc_q4 * k2_q12) >> 12;
        int32_t s1 = sin_q14(fx, p1 + wt1);
        int32_t s2 = sin_q14(fx, p2 + wt2);
        int32_t wave_q14 = s1 + ((s2 * 77) >> 8); /* + 0.3 * s2 */

        /* a_q8 = amp_q8 * (gain_q12 / 4096) * (wave_q14 / 16384) */
        int32_t ag_q8 = (amp_q8 * (int32_t)rp->gain_q12) >> 12;
        int32_t a_q8  = (ag_q8 * wave_q14) >> 14;

        uint32_t idx = (uint32_t)rp->y * FW + (uint32_t)rp->x;
        fx->rdx_map[idx] = (int16_t)((a_q8 * (int32_t)rp->wx_q10) >> 10);
        fx->rdy_map[idx] = (int16_t)((a_q8 * (int32_t)rp->wy_q10) >> 10);
    }
}

/* ============================================================================
 * Stage 1C + 2 + 4: Single-Pass Internal-SRAM Fused Scanline Pipeline
 *   Per scanline y (inside circular screen [cx0..cx1]):
 *     1. Warp src_512 -> 1-cycle SRAM line_buf (or directly to dst if no fog/sheen)
 *     2. Dual-layer scrolling fog screen-blend in-place in SRAM line_buf
 *     3. Gyro + auto-sweep sheen additive-blend in-place in SRAM line_buf
 *     4. Single sequential memcpy(dst_466_row, line_buf) to PSRAM
 * ============================================================================ */

static FX_NOINLINE void render_warp_row(orb_frame_fx_t *fx,
                            const uint16_t *src_512,
                            uint16_t *out_row,
                            int y,
                            int x0,
                            int x1,
                            bool wind_on,
                            bool row_mode,
                            bool rib_on,
                            int32_t ox_q8,
                            int32_t oy_q8)
{
    bool row_has_rib = rib_on && (fx->r_row_x0[y] <= fx->r_row_x1[y]);

    /* Ultra-fast path: no wind (or row-mode wind) and no ribbons on this scanline */
    if (!row_has_rib && (!wind_on || row_mode)) {
        int iy = (y + (oy_q8 >> 8));
        if (iy < 0) iy = 0;
        else if (iy >= SRC_S) iy = SRC_S - 1;
        const uint16_t *srow = src_512 + (size_t)iy * SRC_S;
        int shift_x = (ox_q8 + (wind_on ? fx->row_dx[y] : 0)) >> 8;

        int sx_start = x0 + shift_x;
        int sx_end   = x1 + shift_x;
        if (sx_start >= 0 && sx_end < SRC_S) {
            memcpy(out_row + x0, srow + sx_start, (size_t)(x1 - x0 + 1) * sizeof(uint16_t));
        } else {
            for (int x = x0; x <= x1; x++) {
                int ix = x + shift_x;
                if (ix < 0) ix = 0;
                else if (ix >= SRC_S) ix = SRC_S - 1;
                out_row[x] = srow[ix];
            }
        }
        return;
    }

    /* Row-mode wind (or no wind) + v5 ribbons on this row */
    if (!wind_on || row_mode) {
        int shift_y = oy_q8 >> 8;
        int iy_base = y + shift_y;
        if (iy_base < 0) iy_base = 0;
        else if (iy_base >= SRC_S) iy_base = SRC_S - 1;
        const uint16_t *srow = src_512 + (size_t)iy_base * SRC_S;
        int shift_x = (ox_q8 + (wind_on ? fx->row_dx[y] : 0)) >> 8;

        int rx0 = fx->r_row_x0[y];
        int rx1 = fx->r_row_x1[y];
        if (rx0 < x0) rx0 = x0;
        if (rx1 > x1) rx1 = x1;

        if (x0 < rx0) {
            int sx_s = x0 + shift_x;
            int sx_e = (rx0 - 1) + shift_x;
            if (sx_s >= 0 && sx_e < SRC_S) {
                memcpy(out_row + x0, srow + sx_s, (size_t)(rx0 - x0) * sizeof(uint16_t));
            } else {
                for (int x = x0; x < rx0; x++) {
                    int ix = x + shift_x;
                    if (ix < 0) ix = 0; else if (ix >= SRC_S) ix = SRC_S - 1;
                    out_row[x] = srow[ix];
                }
            }
        }

        int32_t base_x_q8 = shift_x << 8;
        int32_t base_y_q8 = (y + shift_y) << 8;
        const int16_t *rdx = fx->rdx_map + (size_t)y * FW;
        const int16_t *rdy = fx->rdy_map + (size_t)y * FW;
        for (int x = rx0; x <= rx1; x++) {
            int16_t dx = rdx[x];
            int16_t dy = rdy[x];
            if ((dx | dy) == 0) {
                int ix = x + shift_x;
                if (ix < 0) ix = 0; else if (ix >= SRC_S) ix = SRC_S - 1;
                out_row[x] = srow[ix];
            } else {
                out_row[x] = sample_rgb565_bilerp(src_512,
                                                  (x << 8) + base_x_q8 - dx,
                                                  base_y_q8 - dy,
                                                  x, y);
            }
        }

        if (rx1 < x1) {
            int sx_s = (rx1 + 1) + shift_x;
            int sx_e = x1 + shift_x;
            if (sx_s >= 0 && sx_e < SRC_S) {
                memcpy(out_row + rx1 + 1, srow + sx_s, (size_t)(x1 - rx1) * sizeof(uint16_t));
            } else {
                for (int x = rx1 + 1; x <= x1; x++) {
                    int ix = x + shift_x;
                    if (ix < 0) ix = 0; else if (ix >= SRC_S) ix = SRC_S - 1;
                    out_row[x] = srow[ix];
                }
            }
        }
        return;
    }

    /* 2D Field Wind with zero-multiply horizontal span stepping (+ optional ribbons) */
    const int j   = y >> 4;
    const int fy  = y & 15;
    const int ify = 16 - fy;
    const int row_a = j * GRID_N;
    const int row_c = row_a + GRID_N;
    const int16_t *rdx = row_has_rib ? (fx->rdx_map + (size_t)y * FW) : NULL;
    const int16_t *rdy = row_has_rib ? (fx->rdy_map + (size_t)y * FW) : NULL;

    int x = x0;
    while (x <= x1) {
        int cell = x >> 4;
        int cell_end = (cell << 4) + 15;
        if (cell_end > x1) cell_end = x1;

        int a = row_a + cell, b = a + 1;
        int c = row_c + cell, d = c + 1;

        int32_t lx = (fx->fdx[a] * ify + fx->fdx[c] * fy) >> 4;
        int32_t rx = (fx->fdx[b] * ify + fx->fdx[d] * fy) >> 4;
        int32_t ly = (fx->fdy[a] * ify + fx->fdy[c] * fy) >> 4;
        int32_t ry = (fx->fdy[b] * ify + fx->fdy[d] * fy) >> 4;

        int32_t step_x_q12 = (rx - lx);
        int32_t step_y_q12 = (ry - ly);
        int fx0 = x & 15;
        int32_t wx_q12 = (lx << 4) + step_x_q12 * fx0;
        int32_t wy_q12 = (ly << 4) + step_y_q12 * fx0;
        int32_t by_q8  = (y << 8) + oy_q8;

        if (!row_has_rib) {
            for (; x <= cell_end; x++) {
                int ix = ((x << 8) + ox_q8 + (wx_q12 >> 4)) >> 8;
                int iy = (by_q8 + (wy_q12 >> 4)) >> 8;
                if (ix < 0) ix = 0; else if (ix >= SRC_S) ix = SRC_S - 1;
                if (iy < 0) iy = 0; else if (iy >= SRC_S) iy = SRC_S - 1;
                out_row[x] = src_512[(size_t)iy * SRC_S + (size_t)ix];
                wx_q12 += step_x_q12;
                wy_q12 += step_y_q12;
            }
        } else {
            for (; x <= cell_end; x++) {
                int16_t dx = rdx[x];
                int16_t dy = rdy[x];
                int32_t sx_q8 = (x << 8) + ox_q8 + (wx_q12 >> 4) - dx;
                int32_t sy_q8 = by_q8 + (wy_q12 >> 4) - dy;
                if ((dx | dy) != 0) {
                    out_row[x] = sample_rgb565_bilerp(src_512, sx_q8, sy_q8, x, y);
                } else {
                    int ix = sx_q8 >> 8;
                    int iy = sy_q8 >> 8;
                    if (ix < 0) ix = 0; else if (ix >= SRC_S) ix = SRC_S - 1;
                    if (iy < 0) iy = 0; else if (iy >= SRC_S) iy = SRC_S - 1;
                    out_row[x] = src_512[(size_t)iy * SRC_S + (size_t)ix];
                }
                wx_q12 += step_x_q12;
                wy_q12 += step_y_q12;
            }
        }
    }
}

/* ============================================================================
 * Stage 2: Scrolling Fog Strips (L1-Cached Quarter-Res, Branchless SRAM Blend)
 * ============================================================================ */

typedef struct {
    bool active;
    bool use_b;
    int  xs_a, y_a_top, y_a0, y_a1;
    int  xs_b, y_b_top, y_b0, y_b1;
} fog_frame_t;

static void sample_fog_strip_row(const uint8_t *strip, int local_y, uint8_t out_row[FOG_TEX_W + 128])
{
    int ty0 = local_y >> 2;
    if (ty0 < 0) ty0 = 0;
    if (ty0 >= FOG_TEX_H) ty0 = FOG_TEX_H - 1;
    int fy = local_y & 3;
    int ty1 = (ty0 + 1 < FOG_TEX_H) ? (ty0 + 1) : ty0;

    const uint8_t *r0 = strip + (size_t)ty0 * FOG_TEX_W;
    if (fy == 0 || ty0 == ty1) {
        memcpy(out_row, r0, FOG_TEX_W);
    } else {
        const uint8_t *r1 = strip + (size_t)ty1 * FOG_TEX_W;
        uint32_t ify = (uint32_t)(4 - fy);
        uint32_t ufy = (uint32_t)fy;
        for (int i = 0; i < FOG_TEX_W; i++) {
            out_row[i] = (uint8_t)(((uint32_t)r0[i] * ify + (uint32_t)r1[i] * ufy + 2u) >> 2);
        }
    }
    /* Duplicate wrap prefix (128 texels = 512 px > 466 px) so inner scanline loop never wraps */
    memcpy(out_row + FOG_TEX_W, out_row, 128);
}

static void prepare_fog_frame(orb_frame_fx_t *fx,
                              const orb_media_fx_t *cfg,
                              bool single_layer,
                              fog_frame_t *out)
{
    memset(out, 0, sizeof(*out));
    float dens = cfg->fog.density;
    if (dens <= 0.01f || !fx->fog_a) return;
    uint32_t dens_q8 = (uint32_t)lroundf((dens * 2.0f) * 256.0f);
    if (dens_q8 == 0u) return;
    if (dens_q8 > 512u) dens_q8 = 512u;

    fx_sram_t *sr = fx->sram;
    uint8_t cr = (uint8_t)((cfg->fog.color_rgb >> 16) & 0xFFu);
    uint8_t cg = (uint8_t)((cfg->fog.color_rgb >> 8)  & 0xFFu);
    uint8_t cb = (uint8_t)( cfg->fog.color_rgb        & 0xFFu);

    for (uint32_t i = 0; i < 256u; i++) {
        uint32_t s = (i * dens_q8) >> 8;
        if (s > 255u) s = 255u;
        sr->fog_scale[i] = (uint8_t)s;
        uint32_t ar = div255_u32((uint32_t)cr * i);
        uint32_t ag = div255_u32((uint32_t)cg * i);
        uint32_t ab = div255_u32((uint32_t)cb * i);
        uint32_t rq8 = ar + (ar >> 7); /* 0..256 (9 bits) */
        uint32_t gq8 = ag + (ag >> 7);
        uint32_t bq8 = ab + (ab >> 7);
        sr->fog_lut32[i] = (rq8 << 20) | (gq8 << 10) | bq8;
    }

    float par_mul = cfg->parallax.on ? cfg->parallax.depth : 0.0f;
    float pfx = fx->tilt_x * -16.0f * par_mul;
    float pfy = fx->tilt_y * -10.0f * par_mul;

    int a_off = (int)lroundf(fmodf(fx->t_sec * 9.0f, (float)FOG_W) - pfx);
    int xs_a = a_off % FOG_W;
    if (xs_a < 0) xs_a += FOG_W;
    int y_a_top = (int)lroundf(250.0f + pfy);
    int y_a0 = y_a_top < 0 ? 0 : y_a_top;
    int y_a1 = y_a_top + FOG_H - 1;
    if (y_a1 >= FH) y_a1 = FH - 1;

    out->xs_a    = xs_a;
    out->y_a_top = y_a_top;
    out->y_a0    = y_a0;
    out->y_a1    = y_a1;

    bool use_b = (!single_layer && fx->fog_b != NULL);
    if (use_b) {
        int b_off = (int)lroundf(-fmodf(fx->t_sec * 16.0f, (float)FOG_W) - pfx * 1.6f);
        int xs_b = b_off % FOG_W;
        if (xs_b < 0) xs_b += FOG_W;
        int y_b_top = (int)lroundf(300.0f + pfy * 1.4f);
        int y_b0 = y_b_top < 0 ? 0 : y_b_top;
        int y_b1 = y_b_top + FOG_H - 1;
        if (y_b1 >= FH) y_b1 = FH - 1;
        if (y_b0 <= y_b1) {
            out->use_b   = true;
            out->xs_b    = xs_b;
            out->y_b_top = y_b_top;
            out->y_b0    = y_b0;
            out->y_b1    = y_b1;
        }
    }

    out->active = (y_a0 <= y_a1) || out->use_b;
}

/* Upsample a quarter-res wrap-extended fog row into 1-px alpha values in 4-px blocks
 * with zero multiplies and zero branches in the inner loop. */
static FX_NOINLINE void upsample_fog_span(const uint8_t *r_tex,
                                          const uint8_t *fscale,
                                          uint8_t *out_a,
                                          int sx_start,
                                          int count,
                                          bool combine_screen)
{
    int x = 0;
    int sx = sx_start;

    /* Align to 4-px texel boundary (at most 3 leading pixels) */
    while (x < count && (sx & 3) != 0) {
        int i = sx >> 2;
        uint32_t sub = (uint32_t)(sx & 3);
        uint32_t f = ((uint32_t)r_tex[i] * (4u - sub) + (uint32_t)r_tex[i + 1] * sub + 2u) >> 2;
        uint32_t a = fscale[f];
        if (combine_screen) {
            uint32_t prev = out_a[x];
            a = prev + a - ((prev * a + 255u) >> 8);
        }
        out_a[x++] = (uint8_t)a;
        sx++;
    }

    /* Main 4-pixel block loop: 0 multiplies for upsampling */
    const uint8_t *tp = r_tex + (sx >> 2);
    if (!combine_screen) {
        while (x + 4 <= count) {
            uint32_t v0 = tp[0];
            uint32_t v1 = tp[1];
            tp++;
            if ((v0 | v1) == 0u) {
                out_a[x]     = 0;
                out_a[x + 1] = 0;
                out_a[x + 2] = 0;
                out_a[x + 3] = 0;
            } else {
                uint32_t mid = (v0 + v1 + 1u) >> 1;
                out_a[x]     = fscale[v0];
                out_a[x + 1] = fscale[(v0 + mid + 1u) >> 1];
                out_a[x + 2] = fscale[mid];
                out_a[x + 3] = fscale[(mid + v1 + 1u) >> 1];
            }
            x += 4;
        }
    } else {
        while (x + 4 <= count) {
            uint32_t v0 = tp[0];
            uint32_t v1 = tp[1];
            tp++;
            if ((v0 | v1) != 0u) {
                uint32_t mid = (v0 + v1 + 1u) >> 1;
                uint32_t a0 = fscale[v0];
                uint32_t a1 = fscale[(v0 + mid + 1u) >> 1];
                uint32_t a2 = fscale[mid];
                uint32_t a3 = fscale[(mid + v1 + 1u) >> 1];
                uint32_t p0 = out_a[x],     p1 = out_a[x + 1];
                uint32_t p2 = out_a[x + 2], p3 = out_a[x + 3];
                out_a[x]     = (uint8_t)(p0 + a0 - ((p0 * a0 + 255u) >> 8));
                out_a[x + 1] = (uint8_t)(p1 + a1 - ((p1 * a1 + 255u) >> 8));
                out_a[x + 2] = (uint8_t)(p2 + a2 - ((p2 * a2 + 255u) >> 8));
                out_a[x + 3] = (uint8_t)(p3 + a3 - ((p3 * a3 + 255u) >> 8));
            }
            x += 4;
        }
    }

    /* Trailing 0..3 pixels */
    sx = sx_start + x;
    while (x < count) {
        int i = sx >> 2;
        uint32_t sub = (uint32_t)(sx & 3);
        uint32_t f = ((uint32_t)r_tex[i] * (4u - sub) + (uint32_t)r_tex[i + 1] * sub + 2u) >> 2;
        uint32_t a = fscale[f];
        if (combine_screen) {
            uint32_t prev = out_a[x];
            a = prev + a - ((prev * a + 255u) >> 8);
        }
        out_a[x++] = (uint8_t)a;
        sx++;
    }
}

static FX_NOINLINE void apply_fog_row(orb_frame_fx_t *fx,
                                      const fog_frame_t *ff,
                                      uint16_t *lbuf,
                                      int y,
                                      int cx0,
                                      int cx1)
{
    bool has_a = (y >= ff->y_a0 && y <= ff->y_a1);
    bool has_b = (ff->use_b && y >= ff->y_b0 && y <= ff->y_b1);
    if (!has_a && !has_b) return;

    fx_sram_t *sr = fx->sram;
    int count = cx1 - cx0 + 1;
    uint8_t *alpha = sr->fog_alpha;

    if (has_a) {
        sample_fog_strip_row(fx->fog_a, y - ff->y_a_top, sr->fog_row_a);
        int sx_a = cx0 + ff->xs_a;
        if (sx_a >= FOG_W) sx_a -= FOG_W;
        upsample_fog_span(sr->fog_row_a, sr->fog_scale, alpha, sx_a, count, false);
    }
    if (has_b) {
        sample_fog_strip_row(fx->fog_b, y - ff->y_b_top, sr->fog_row_b);
        int sx_b = cx0 + ff->xs_b;
        if (sx_b >= FOG_W) sx_b -= FOG_W;
        upsample_fog_span(sr->fog_row_b, sr->fog_scale, alpha, sx_b, count, has_a);
    }

    const uint32_t *lut32 = sr->fog_lut32;
    const uint8_t *brow = sr->bayer8[y & 7];
    uint16_t *dst = lbuf + cx0;
    int bx = cx0 & 7;

    for (int i = 0; i < count; i++, bx = (bx + 1) & 7) {
        uint32_t ac = alpha[i];
        if (ac == 0u) continue;
        uint32_t pk = lut32[ac];
        uint32_t rq8 = (pk >> 20) & 0x1FFu;
        uint32_t gq8 = (pk >> 10) & 0x1FFu;
        uint32_t bq8 =  pk        & 0x1FFu;
        uint32_t d = dst[i];
        uint32_t r5 = (d >> 11) & 0x1Fu;
        uint32_t g6 = (d >> 5)  & 0x3Fu;
        uint32_t b5 =  d        & 0x1Fu;
        uint32_t dq8 = (uint32_t)brow[bx] << 2;
        uint32_t nr = ((r5 << 8) + (31u - r5) * rq8 + dq8) >> 8;
        uint32_t ng = ((g6 << 8) + (63u - g6) * gq8 + dq8) >> 8;
        uint32_t nb = ((b5 << 8) + (31u - b5) * bq8 + dq8) >> 8;
        dst[i] = (uint16_t)((nr << 11) | (ng << 5) | nb);
    }
}

/* ============================================================================
 * Stage 3: Floating Particles (Additive Blend + Parallax)
 * ============================================================================ */

static void render_particles(orb_frame_fx_t *fx,
                             uint16_t *dst_466,
                             uint32_t dst_stride_px,
                             const orb_media_fx_t *cfg,
                             uint32_t dt_ms,
                             bool half_count)
{
    if (cfg->particles.type == ORB_FX_PARTICLE_NONE || cfg->particles.count == 0) return;

    int count = (int)cfg->particles.count;
    if (count > MAX_PARTS) count = MAX_PARTS;
    if (half_count) count = (count + 1) / 2;

    int sprite_idx = 0;
    switch (cfg->particles.type) {
        case ORB_FX_PARTICLE_PETAL: sprite_idx = 1; break;
        case ORB_FX_PARTICLE_SNOW:  sprite_idx = 2; break;
        case ORB_FX_PARTICLE_EMBER: sprite_idx = 3; break;
        case ORB_FX_PARTICLE_STAR:  sprite_idx = 4; break;
        case ORB_FX_PARTICLE_DUST:
        default:                    sprite_idx = 0; break;
    }
    const uint8_t *spr = fx->dot_sprites[sprite_idx];

    uint8_t cr = (uint8_t)((cfg->particles.color_rgb >> 16) & 0xFFu);
    uint8_t cg = (uint8_t)((cfg->particles.color_rgb >> 8)  & 0xFFu);
    uint8_t cb = (uint8_t)( cfg->particles.color_rgb        & 0xFFu);
    uint32_t cr_r5_q8 = ((uint32_t)cr * 31u * 256u + 127u) / 255u;
    uint32_t cg_g6_q8 = ((uint32_t)cg * 63u * 256u + 127u) / 255u;
    uint32_t cb_b5_q8 = ((uint32_t)cb * 31u * 256u + 127u) / 255u;

    /* Match 60Hz demo velocity regardless of actual frame rate */
    float step = (float)dt_ms / 16.6667f;
    if (step > 4.0f) step = 4.0f;

    float par_mul = cfg->parallax.on ? cfg->parallax.depth : 0.0f;
    float t = fx->t_sec;
    uint32_t rng = (uint32_t)(t * 1000.0f) * 2654435761u + 17u;

    for (int i = 0; i < count; i++) {
        particle_t *p = &fx->parts[i];
        int32_t sway = sin_q14(fx, rad_to_u10(t * 0.6f + p->ph));
        float sway_f = (float)sway * (0.25f / 16384.0f);

        if (cfg->particles.dir == ORB_FX_DIR_DOWN) {
            p->y += p->v * p->d * step;
            p->x += sway_f * step;
            if (p->y > (float)(FH + 12)) {
                p->y = -12.0f;
                p->x = lcg_next(&rng) * (float)FW;
            }
        } else if (cfg->particles.dir == ORB_FX_DIR_DRIFT) {
            p->x += p->v * p->d * 0.85f * step;
            p->y += sway_f * step;
            if (p->x > (float)(FW + 12)) {
                p->x = -12.0f;
                p->y = lcg_next(&rng) * (float)FH;
            }
        } else {
            /* Default UP (exact v4 demo behavior) */
            p->y -= p->v * p->d * step;
            p->x += sway_f * step;
            if (p->y < -12.0f) {
                p->y = (float)(FH + 12);
                p->x = lcg_next(&rng) * (float)FW;
            }
        }

        int32_t tw_sin = sin_q14(fx, rad_to_u10(t * 2.2f + p->ph));
        float tw = 0.55f + 0.45f * ((float)tw_sin / 16384.0f);
        uint32_t alpha_q8 = (uint32_t)lroundf(tw * 0.9f * 256.0f);
        if (alpha_q8 > 255u) alpha_q8 = 255u;

        int sz = (int)lroundf((float)DOT_SZ * p->s);
        if (sz < 4) sz = 4;
        if (sz > 36) sz = 36;

        int dx0 = (int)lroundf(p->x - (float)sz * 0.5f + fx->tilt_x * -26.0f * par_mul * p->d);
        int dy0 = (int)lroundf(p->y - (float)sz * 0.5f + fx->tilt_y * -20.0f * par_mul * p->d);

        int y0 = dy0 < 0 ? 0 : dy0;
        int y1 = dy0 + sz - 1;
        if (y1 >= FH) y1 = FH - 1;
        if (y0 > y1) continue;

        uint32_t step_q16 = ((uint32_t)DOT_SZ << 16) / (uint32_t)sz;

        for (int y = y0; y <= y1; y++) {
            int cx0 = fx->circle_x0[y];
            int cx1 = fx->circle_x1[y];
            int x0 = dx0 > cx0 ? dx0 : cx0;
            int x1 = (dx0 + sz - 1) < cx1 ? (dx0 + sz - 1) : cx1;
            if (x0 > x1) continue;

            uint32_t sy = ((uint32_t)(y - dy0) * step_q16) >> 16;
            if (sy >= DOT_SZ) sy = DOT_SZ - 1;
            const uint8_t *srow = spr + sy * DOT_SZ;
            uint16_t *drow = dst_466 + (size_t)y * dst_stride_px;
            const uint8_t *brow = s_bayer8[y & 7];

            uint32_t sx_q16 = (uint32_t)(x0 - dx0) * step_q16;
            for (int x = x0; x <= x1; x++) {
                uint32_t sx = sx_q16 >> 16;
                sx_q16 += step_q16;
                if (sx >= DOT_SZ) sx = DOT_SZ - 1;
                uint8_t sa = srow[sx];
                if (sa < 3u) continue;
                uint32_t a = (sa * alpha_q8) >> 8;
                drow[x] = rgb565_add_dither_q8(drow[x],
                                               (cr_r5_q8 * a) >> 8,
                                               (cg_g6_q8 * a) >> 8,
                                               (cb_b5_q8 * a) >> 8,
                                               (uint32_t)brow[x & 7] << 2);
            }
        }
    }
}

/* ============================================================================
 * Stage 4: Full-Screen Sheen (Gyro + 6s Auto Sweep; 256-entry Gradient LUT)
 * ============================================================================ */

static void hsl_to_rgb(float h_deg, float s, float l, uint8_t *r, uint8_t *g, uint8_t *b)
{
    float h = fmodf(h_deg, 360.0f);
    if (h < 0.0f) h += 360.0f;
    float c = (1.0f - fabsf(2.0f * l - 1.0f)) * s;
    float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
    float m = l - c * 0.5f;
    float rf = 0, gf = 0, bf = 0;
    if (h < 60.0f)       { rf = c; gf = x; bf = 0; }
    else if (h < 120.0f) { rf = x; gf = c; bf = 0; }
    else if (h < 180.0f) { rf = 0; gf = c; bf = x; }
    else if (h < 240.0f) { rf = 0; gf = x; bf = c; }
    else if (h < 300.0f) { rf = x; gf = 0; bf = c; }
    else                 { rf = c; gf = 0; bf = x; }
    *r = (uint8_t)lroundf((rf + m) * 255.0f);
    *g = (uint8_t)lroundf((gf + m) * 255.0f);
    *b = (uint8_t)lroundf((bf + m) * 255.0f);
}

static void build_sheen_lut(uint32_t lut[256],
                            orb_fx_sheen_style_t style,
                            float A,
                            float t_sec,
                            float pp)
{
    /* Pack Q5 additive RGB565 increments into one uint32_t:
     *   [30:21] dr_q5 (0..992, 10 bits), [20:10] dg_q5 (0..2016, 11 bits), [9:0] db_q5 (0..992, 10 bits) */
    const float k_r5 = (31.0f * 32.0f) / 255.0f;
    const float k_g6 = (63.0f * 32.0f) / 255.0f;

    if (style == ORB_FX_SHEEN_HOLO) {
        /* 6 stops at 0.0, 0.2, 0.4, 0.6, 0.8, 1.0 matching v4 line 139-140 */
        float hs = fmodf(t_sec * 40.0f + pp * 120.0f, 360.0f);
        if (hs < 0.0f) hs += 360.0f;
        float sr[6] = {0}, sg[6] = {0}, sb[6] = {0};
        for (int i = 1; i <= 4; i++) {
            float s = (float)i * 0.2f;
            float hue = fmodf(hs + (float)i * 55.0f, 360.0f);
            float a = A * (1.0f - fabsf(s - 0.5f) * 1.6f);
            if (a < 0.0f) a = 0.0f;
            uint8_t r8, g8, b8;
            hsl_to_rgb(hue, 1.0f, 0.70f, &r8, &g8, &b8);
            sr[i] = (float)r8 * a;
            sg[i] = (float)g8 * a;
            sb[i] = (float)b8 * a;
        }
        for (int k = 0; k < 256; k++) {
            float u = (float)k / 255.0f;
            float seg_f = u * 5.0f;
            int seg = (int)seg_f;
            if (seg >= 5) seg = 4;
            float f = seg_f - (float)seg;
            float rv = sr[seg] + (sr[seg + 1] - sr[seg]) * f;
            float gv = sg[seg] + (sg[seg + 1] - sg[seg]) * f;
            float bv = sb[seg] + (sb[seg + 1] - sb[seg]) * f;
            if (rv > 255.0f) rv = 255.0f;
            if (gv > 255.0f) gv = 255.0f;
            if (bv > 255.0f) bv = 255.0f;
            uint32_t rq = (uint32_t)(int)(rv * k_r5 + 0.5f);
            uint32_t gq = (uint32_t)(int)(gv * k_g6 + 0.5f);
            uint32_t bq = (uint32_t)(int)(bv * k_r5 + 0.5f);
            if (rq > 992u)  rq = 992u;
            if (gq > 2016u) gq = 2016u;
            if (bq > 992u)  bq = 992u;
            lut[k] = (rq << 21) | (gq << 10) | bq;
        }
        return;
    }

    float cr = (style == ORB_FX_SHEEN_GOLD) ? 255.0f : 225.0f;
    float cg = (style == ORB_FX_SHEEN_GOLD) ? 226.0f : 240.0f;
    float cb = (style == ORB_FX_SHEEN_GOLD) ? 170.0f : 255.0f;

    /* Stops: 0->0, 0.42->0.55*A, 0.5->1.0*A, 0.58->0.55*A, 1.0->0 */
    for (int k = 0; k < 256; k++) {
        float u = (float)k / 255.0f;
        float w = 0.0f;
        if (u <= 0.42f)      w = (u / 0.42f) * 0.55f;
        else if (u <= 0.50f) w = 0.55f + ((u - 0.42f) / 0.08f) * 0.45f;
        else if (u <= 0.58f) w = 1.00f - ((u - 0.50f) / 0.08f) * 0.45f;
        else                 w = (1.0f - u) / 0.42f * 0.55f;
        float a = A * w;
        if (a < 0.0f) a = 0.0f;
        float rv = cr * a, gv = cg * a, bv = cb * a;
        if (rv > 255.0f) rv = 255.0f;
        if (gv > 255.0f) gv = 255.0f;
        if (bv > 255.0f) bv = 255.0f;
        uint32_t rq = (uint32_t)(int)(rv * k_r5 + 0.5f);
        uint32_t gq = (uint32_t)(int)(gv * k_g6 + 0.5f);
        uint32_t bq = (uint32_t)(int)(bv * k_r5 + 0.5f);
        if (rq > 992u)  rq = 992u;
        if (gq > 2016u) gq = 2016u;
        if (bq > 992u)  bq = 992u;
        lut[k] = (rq << 21) | (gq << 10) | bq;
    }
}

typedef struct {
    float   dx, dy;
    float   cx, cy;
    float   inv_2h;
    float   du_dx;
    float   inv_du_dx;
    float   u_min, u_max;
    int32_t du_dx_q16;
    int     min_k, max_k;
    bool    has_dx;
} sheen_band_t;

typedef struct {
    sheen_band_t bands[2];
    int          count;
} sheen_frame_t;

static void prepare_sheen_band(orb_frame_fx_t *fx,
                               int slot,
                               const orb_media_fx_t *cfg,
                               float pp,
                               float k_scale,
                               float ang,
                               sheen_frame_t *sf)
{
    float wid = cfg->sheen.width;
    if (wid < 0.05f) wid = 0.05f;
    float A = cfg->sheen.strength * k_scale;
    if (A <= 0.005f) return;

    uint32_t *lut = fx->sram->sheen_lut[slot];
    build_sheen_lut(lut, cfg->sheen.style, A, fx->t_sec, pp);

    int min_k = 256, max_k = -1;
    for (int k = 1; k < 255; k++) {
        if (lut[k] != 0u) {
            if (k < min_k) min_k = k;
            max_k = k;
        }
    }
    if (min_k > max_k) return;

    sheen_band_t *b = &sf->bands[slot];
    b->dx     = cosf(ang);
    b->dy     = sinf(ang);
    b->cx     = (float)FW * 0.5f + b->dx * pp * (float)FW * 0.62f;
    b->cy     = (float)FH * 0.5f + b->dy * pp * (float)FH * 0.62f;
    float h   = wid * (float)FW * 0.5f;
    b->inv_2h = 1.0f / (2.0f * h);
    b->du_dx  = b->dx * b->inv_2h;
    b->has_dx = (fabsf(b->du_dx) > 1e-6f);
    b->inv_du_dx = b->has_dx ? (1.0f / b->du_dx) : 0.0f;
    b->du_dx_q16 = (int32_t)lroundf(b->du_dx * 65536.0f);
    b->min_k  = min_k;
    b->max_k  = max_k;
    b->u_min  = (float)min_k / 256.0f;
    b->u_max  = (float)(max_k + 1) / 256.0f;
    sf->count = slot + 1;
}

static void prepare_sheen_frame(orb_frame_fx_t *fx,
                                const orb_media_fx_t *cfg,
                                sheen_frame_t *sf)
{
    sf->count = 0;
    float mag = sqrtf(fx->tilt_x * fx->tilt_x + fx->tilt_y * fx->tilt_y);
    if (mag > 1.0f) mag = 1.0f;

    bool has_gyro = false;
    float pos = 0.0f;
    float ang = 0.6f;
    if (cfg->sheen.gyro && mag > 0.05f) {
        has_gyro = true;
        pos = fx->tilt_x * 0.75f + fx->tilt_y * 0.45f;
        ang = 0.6f + fx->tilt_x * 0.35f - fx->tilt_y * 0.25f;
    }

    bool has_auto = false;
    float ap = 0.0f;
    if (cfg->sheen.auto_sweep) {
        float ph = fmodf(fx->t_sec, 6.0f) / 1.6f;
        if (ph < 1.0f) {
            has_auto = true;
            ap = -1.4f + ph * 2.8f;
        }
    }

    if (has_gyro) {
        float k = 0.35f + mag;
        if (k > 1.0f) k = 1.0f;
        prepare_sheen_band(fx, sf->count, cfg, pos, k, ang, sf);
    }
    if (has_auto && (!has_gyro || mag < 0.25f)) {
        prepare_sheen_band(fx, sf->count, cfg, ap, 1.0f, ang, sf);
    }
}

static inline bool sheen_row_span(const sheen_band_t *b, int y, int cx0, int cx1,
                                  int *out_x0, int *out_x1, int32_t *out_uq16)
{
    float u_base = 0.5f + (-b->cx * b->dx + ((float)y - b->cy) * b->dy) * b->inv_2h;
    int x0 = cx0;
    int x1 = cx1;
    if (b->has_dx) {
        float xa = (b->u_min - u_base) * b->inv_du_dx;
        float xb = (b->u_max - u_base) * b->inv_du_dx;
        float xmin = xa < xb ? xa : xb;
        float xmax = xa > xb ? xa : xb;
        int ix0 = (int)ceilf(xmin);
        int ix1 = (int)floorf(xmax);
        if (ix0 > x0) x0 = ix0;
        if (ix1 < x1) x1 = ix1;
    } else {
        if (u_base < b->u_min || u_base >= b->u_max) return false;
    }
    if (x0 > x1) return false;
    *out_x0 = x0;
    *out_x1 = x1;
    *out_uq16 = (int32_t)lroundf((u_base + (float)x0 * b->du_dx) * 65536.0f);
    return true;
}

static FX_NOINLINE void apply_sheen_band_row(const fx_sram_t *sr,
                                             int slot,
                                             const sheen_band_t *b,
                                             uint16_t *lbuf,
                                             int y,
                                             int x0,
                                             int x1,
                                             int32_t u_q16)
{
    const uint32_t *lut = sr->sheen_lut[slot];
    const uint8_t *brow = sr->bayer8[y & 7];
    const int32_t step = b->du_dx_q16;
    const int min_k = b->min_k;
    const int max_k = b->max_k;
    int bx = x0 & 7;

    for (int x = x0; x <= x1; x++, bx = (bx + 1) & 7) {
        int idx = u_q16 >> 8;
        u_q16 += step;
        if (idx < min_k || idx > max_k) continue;
        uint32_t pk = lut[idx];
        uint32_t dq5 = (uint32_t)brow[bx] >> 1;
        uint32_t d = lbuf[x];
        uint32_t r = ((((d >> 11) & 0x1Fu) << 5) + (pk >> 21) + dq5) >> 5;
        uint32_t g = ((((d >> 5)  & 0x3Fu) << 5) + ((pk >> 10) & 0x7FFu) + dq5) >> 5;
        uint32_t bl = (((d        & 0x1Fu) << 5) + (pk & 0x3FFu) + dq5) >> 5;
        if (r  > 31u) r  = 31u;
        if (g  > 63u) g  = 63u;
        if (bl > 31u) bl = 31u;
        lbuf[x] = (uint16_t)((r << 11) | (g << 5) | bl);
    }
}

/* ============================================================================
 * Stage 5: Ribbon Stroke Overlay (for Ribbon Drawing Mode)
 * ============================================================================ */

static void draw_aa_disc(uint16_t *dst, uint32_t stride, float cx, float cy, float r,
                         uint8_t cr, uint8_t cg, uint8_t cb, float max_alpha)
{
    int x0 = (int)floorf(cx - r - 1.5f);
    int x1 = (int)ceilf(cx + r + 1.5f);
    int y0 = (int)floorf(cy - r - 1.5f);
    int y1 = (int)ceilf(cy + r + 1.5f);
    if (x0 < 0) x0 = 0;
    if (x1 >= FW) x1 = FW - 1;
    if (y0 < 0) y0 = 0;
    if (y1 >= FH) y1 = FH - 1;
    for (int y = y0; y <= y1; y++) {
        float dy = (float)y - cy;
        uint16_t *row = dst + (size_t)y * stride;
        for (int x = x0; x <= x1; x++) {
            float dx = (float)x - cx;
            float d = sqrtf(dx * dx + dy * dy);
            float cov = (r + 1.0f - d);
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;
            row[x] = rgb565_blend_over(row[x], cr, cg, cb, (uint8_t)(cov * max_alpha * 255.0f));
        }
    }
}

static void draw_glow_segment(uint16_t *dst, uint32_t stride,
                              float ax, float ay, float bx, float by)
{
    const float rad = 7.5f;
    int x0 = (int)floorf((ax < bx ? ax : bx) - rad);
    int x1 = (int)ceilf((ax > bx ? ax : bx) + rad);
    int y0 = (int)floorf((ay < by ? ay : by) - rad);
    int y1 = (int)ceilf((ay > by ? ay : by) + rad);
    if (x0 < 0) x0 = 0;
    if (x1 >= FW) x1 = FW - 1;
    if (y0 < 0) y0 = 0;
    if (y1 >= FH) y1 = FH - 1;

    float vx = bx - ax, vy = by - ay;
    float l2 = vx * vx + vy * vy;
    if (l2 < 1e-4f) l2 = 1e-4f;

    for (int y = y0; y <= y1; y++) {
        uint16_t *row = dst + (size_t)y * stride;
        for (int x = x0; x <= x1; x++) {
            float u = (((float)x - ax) * vx + ((float)y - ay) * vy) / l2;
            if (u < 0.0f) u = 0.0f;
            else if (u > 1.0f) u = 1.0f;
            float dx = ax + u * vx - (float)x;
            float dy = ay + u * vy - (float)y;
            float d = sqrtf(dx * dx + dy * dy);
            if (d >= rad) continue;
            if (d <= 2.2f) {
                row[x] = rgb565_blend_over(row[x], 140, 232, 255, 235);
            } else {
                float glow = (1.0f - (d - 2.2f) / (rad - 2.2f));
                glow = glow * glow * 0.45f;
                row[x] = rgb565_add(row[x],
                                    (uint8_t)(68.0f * glow),
                                    (uint8_t)(204.0f * glow),
                                    (uint8_t)(255.0f * glow));
            }
        }
    }
}

static void draw_stroke_visual(uint16_t *dst, uint32_t stride, const orb_media_stroke_t *st)
{
    if (!st || st->count < 1) return;
    for (uint16_t i = 1; i < st->count; i++) {
        draw_glow_segment(dst, stride,
                          st->pts[i - 1].x, st->pts[i - 1].y,
                          st->pts[i].x, st->pts[i].y);
    }
    /* Root marker: bright green (#7f7) matching v4 */
    draw_aa_disc(dst, stride, st->pts[0].x, st->pts[0].y, 6.0f, 119, 255, 119, 0.96f);
    if (st->count >= 2) {
        /* Tip marker: coral pink (#f7a) matching v4 */
        const orb_media_pt_t *end = &st->pts[st->count - 1];
        draw_aa_disc(dst, stride, end->x, end->y, 6.0f, 255, 119, 170, 0.96f);
    }
}

/* ============================================================================
 * Main Render Entry + Auto-Degrade Governor
 * ============================================================================ */

static void update_auto_degrade(orb_frame_fx_t *fx, uint32_t total_us)
{
    if (fx->ema_us == 0) {
        fx->ema_us = total_us;
    } else {
        fx->ema_us = (fx->ema_us * 7u + total_us) >> 3;
    }
    fx->stats.avg_total_us = fx->ema_us;

    static const uint32_t k_up_thresh[3]   = { 38000u, 46000u, 55000u };
    static const uint32_t k_down_thresh[3] = { 26000u, 34000u, 42000u };

    uint8_t lvl = fx->stats.degrade_level;
    if (lvl < 3 && fx->ema_us > k_up_thresh[lvl]) {
        fx->under_budget_cnt = 0;
        if (++fx->over_budget_cnt >= 15u) {
            fx->stats.degrade_level = (uint8_t)(lvl + 1u);
            fx->over_budget_cnt = 0;
        }
    } else if (lvl > 0 && fx->ema_us < k_down_thresh[lvl - 1]) {
        fx->over_budget_cnt = 0;
        if (++fx->under_budget_cnt >= 60u) {
            fx->stats.degrade_level = (uint8_t)(lvl - 1u);
            fx->under_budget_cnt = 0;
        }
    } else {
        fx->over_budget_cnt = 0;
        fx->under_budget_cnt = 0;
    }
}

void orb_frame_fx_set_burnin_offset(orb_frame_fx_t *fx, float dx_px, float dy_px)
{
    if (!fx) return;
    if (dx_px < -12.0f) dx_px = -12.0f;
    if (dx_px >  12.0f) dx_px =  12.0f;
    if (dy_px < -12.0f) dy_px = -12.0f;
    if (dy_px >  12.0f) dy_px =  12.0f;
    fx->burnin_x = dx_px;
    fx->burnin_y = dy_px;
}

void orb_frame_fx_render(orb_frame_fx_t *fx,
                         const uint16_t *src_512,
                         uint16_t *dst_466,
                         uint32_t dst_stride_px,
                         const orb_media_fx_t *cfg,
                         uint32_t dt_ms,
                         float imu_tilt_x,
                         float imu_tilt_y,
                         bool draw_strokes_overlay,
                         const orb_media_stroke_t *active_stroke)
{
    if (!fx || !src_512 || !dst_466 || !cfg) return;

    uint32_t t0 = now_us();
    fx->t_sec += (float)dt_ms * 0.001f;

    /* Exponential tilt smoothing matching v4's 0.08 @ 60fps */
    float alpha = 1.0f - powf(0.92f, (float)dt_ms / 16.6667f);
    if (alpha > 1.0f) alpha = 1.0f;
    fx->tilt_x += (imu_tilt_x - fx->tilt_x) * alpha;
    fx->tilt_y += (imu_tilt_y - fx->tilt_y) * alpha;

    /* Fast bypass when master FX toggle is OFF: center 466x466 direct copy (+ burn-in shift) */
    if (!cfg->enabled) {
        int bx = SRC_MARGIN + (int)lroundf(fx->burnin_x);
        int by = SRC_MARGIN + (int)lroundf(fx->burnin_y);
        if (bx < 0) bx = 0;
        if (bx > SRC_S - FW) bx = SRC_S - FW;
        if (by < 0) by = 0;
        if (by > SRC_S - FH) by = SRC_S - FH;
        for (int y = 0; y < FH; y++) {
            memcpy(dst_466 + (size_t)y * dst_stride_px,
                   src_512 + (size_t)(y + by) * SRC_S + (size_t)bx,
                   FW * sizeof(uint16_t));
        }
        if (draw_strokes_overlay) {
            for (uint8_t s = 0; s < cfg->ribbons.stroke_count && s < ORB_MEDIA_MAX_STROKES; s++) {
                draw_stroke_visual(dst_466, dst_stride_px, &cfg->ribbons.strokes[s]);
            }
            if (active_stroke) draw_stroke_visual(dst_466, dst_stride_px, active_stroke);
        }
        uint32_t elapsed = now_us() - t0;
        fx->stats.wind_us = fx->stats.ribbon_us = fx->stats.fog_us = 0;
        fx->stats.particles_us = fx->stats.sheen_us = 0;
        fx->stats.warp_us = elapsed;
        fx->stats.total_us = elapsed;
        fx->stats.frames_rendered++;
        return;
    }

    const uint8_t dlvl = fx->stats.degrade_level;
    const bool wind_on  = cfg->wind.on && (cfg->wind.amp > 0.01f);
    const bool row_mode = (cfg->wind.mode == ORB_FX_WIND_ROW) || (dlvl >= 1);
    const bool rib_on   = cfg->ribbons.on && fx->has_ribbons && (cfg->ribbons.amp > 0.01f);
    const bool fog_on   = cfg->fog.on && (dlvl < 3);
    const bool part_on  = cfg->particles.on && (cfg->particles.type != ORB_FX_PARTICLE_NONE);
    const bool sheen_on = cfg->sheen.on && (cfg->sheen.strength > 0.005f);

    float par_mul = cfg->parallax.on ? cfg->parallax.depth : 0.0f;
    float ox_f = (float)SRC_MARGIN + fx->tilt_x * -9.0f * par_mul + fx->burnin_x;
    float oy_f = (float)SRC_MARGIN + fx->tilt_y * -9.0f * par_mul + fx->burnin_y;
    if (ox_f < 0.0f) ox_f = 0.0f;
    if (ox_f > (float)(SRC_S - FW)) ox_f = (float)(SRC_S - FW);
    if (oy_f < 0.0f) oy_f = 0.0f;
    if (oy_f > (float)(SRC_S - FH)) oy_f = (float)(SRC_S - FH);
    int32_t ox_q8 = (int32_t)lroundf(ox_f * 256.0f);
    int32_t oy_q8 = (int32_t)lroundf(oy_f * 256.0f);

    uint32_t ts = now_us();
    if (wind_on) compute_wind(fx, cfg, row_mode);
    uint32_t t1 = now_us();
    fx->stats.wind_us = wind_on ? (t1 - ts) : 0u;

    if (rib_on) compute_ribbons(fx, cfg);
    uint32_t t2 = now_us();
    fx->stats.ribbon_us = rib_on ? (t2 - t1) : 0u;

    fog_frame_t ff;
    ff.active = false;
    if (fog_on) prepare_fog_frame(fx, cfg, (dlvl >= 2), &ff);

    sheen_frame_t sf;
    sf.count = 0;
    if (sheen_on) prepare_sheen_frame(fx, cfg, &sf);

    /* Single-pass fused scanline loop: warp + fog + sheen in 1-cycle SRAM -> 1 PSRAM write */
    uint16_t *lbuf = fx->sram->line_buf;
#ifdef ESP_PLATFORM
    uint32_t cyc_warp = 0, cyc_fog = 0, cyc_sheen = 0;
#else
    uint32_t t_fused_start = now_us();
#endif

    for (int y = 0; y < FH; y++) {
        int cx0 = fx->circle_x0[y];
        int cx1 = fx->circle_x1[y];
        if (cx0 > cx1) continue;

        bool row_fog = ff.active &&
                       ((y >= ff.y_a0 && y <= ff.y_a1) ||
                        (ff.use_b && y >= ff.y_b0 && y <= ff.y_b1));
        int sh_x0[2], sh_x1[2];
        int32_t sh_u[2];
        bool sh_hit[2] = { false, false };
        bool row_sheen = false;
        for (int b = 0; b < sf.count; b++) {
            if (sheen_row_span(&sf.bands[b], y, cx0, cx1, &sh_x0[b], &sh_x1[b], &sh_u[b])) {
                sh_hit[b] = true;
                row_sheen = true;
            }
        }

        uint16_t *drow = dst_466 + (size_t)y * dst_stride_px;
        if (!row_fog && !row_sheen) {
#ifdef ESP_PLATFORM
            uint32_t c0 = esp_cpu_get_cycle_count();
#endif
            render_warp_row(fx, src_512, drow, y, cx0, cx1,
                            wind_on, row_mode, rib_on, ox_q8, oy_q8);
#ifdef ESP_PLATFORM
            cyc_warp += (esp_cpu_get_cycle_count() - c0);
#endif
            continue;
        }

#ifdef ESP_PLATFORM
        uint32_t c0 = esp_cpu_get_cycle_count();
#endif
        render_warp_row(fx, src_512, lbuf, y, cx0, cx1,
                        wind_on, row_mode, rib_on, ox_q8, oy_q8);
#ifdef ESP_PLATFORM
        uint32_t c1 = esp_cpu_get_cycle_count();
        cyc_warp += (c1 - c0);
#endif

        if (row_fog) {
            apply_fog_row(fx, &ff, lbuf, y, cx0, cx1);
        }
#ifdef ESP_PLATFORM
        uint32_t c2 = esp_cpu_get_cycle_count();
        if (row_fog) cyc_fog += (c2 - c1);
#endif

        if (row_sheen) {
            for (int b = 0; b < sf.count; b++) {
                if (sh_hit[b]) {
                    apply_sheen_band_row(fx->sram, b, &sf.bands[b], lbuf, y,
                                         sh_x0[b], sh_x1[b], sh_u[b]);
                }
            }
        }
#ifdef ESP_PLATFORM
        uint32_t c3 = esp_cpu_get_cycle_count();
        if (row_sheen) cyc_sheen += (c3 - c2);
#endif

        memcpy(drow + cx0, lbuf + cx0, (size_t)(cx1 - cx0 + 1) * sizeof(uint16_t));
#ifdef ESP_PLATFORM
        cyc_warp += (esp_cpu_get_cycle_count() - c3);
#endif
    }

#ifdef ESP_PLATFORM
    fx->stats.warp_us  = cyc_warp  / 240u;
    fx->stats.fog_us   = cyc_fog   / 240u;
    fx->stats.sheen_us = cyc_sheen / 240u;
#else
    fx->stats.warp_us  = now_us() - t_fused_start;
    fx->stats.fog_us   = 0u;
    fx->stats.sheen_us = 0u;
#endif

    /* Additive particles commute with additive sheen and touch only ~4K pixels total */
    uint32_t t4 = now_us();
    if (part_on) render_particles(fx, dst_466, dst_stride_px, cfg, dt_ms, (dlvl >= 1));
    uint32_t t5 = now_us();
    fx->stats.particles_us = part_on ? (t5 - t4) : 0u;

    if (draw_strokes_overlay) {
        for (uint8_t s = 0; s < cfg->ribbons.stroke_count && s < ORB_MEDIA_MAX_STROKES; s++) {
            draw_stroke_visual(dst_466, dst_stride_px, &cfg->ribbons.strokes[s]);
        }
        if (active_stroke) draw_stroke_visual(dst_466, dst_stride_px, active_stroke);
    }

    uint32_t total = now_us() - t0;
    fx->stats.total_us = total;
    fx->stats.frames_rendered++;
    update_auto_degrade(fx, total);
}

void orb_frame_fx_get_stats(const orb_frame_fx_t *fx, orb_frame_fx_stats_t *out)
{
    if (!fx || !out) return;
    *out = fx->stats;
}
