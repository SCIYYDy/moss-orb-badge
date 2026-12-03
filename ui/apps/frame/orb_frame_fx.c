#include "orb_frame_fx.h"
#include "orb_frame_jpeg.h"
#include "orb_theme.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

#define FOG_W       (FW * 2)           /* 932 px tileable strip */
#define FOG_H       220
#define MAX_PARTS   64
#define DOT_SZ      24

/* Compact per-pixel ribbon influence entry (12 bytes) */
typedef struct {
    uint16_t x;
    uint16_t y;
    uint16_t arc_q4;       /**< Arc distance from root in Q12.4 px */
    uint16_t gain_q12;     /**< pow(s, 1.3) * smoothstep(1 - d/R) in Q4.12 */
    int8_t   nx_q7;        /**< Unit normal X in Q1.7 (-127..127) */
    int8_t   ny_q7;        /**< Unit normal Y in Q1.7 (-127..127) */
    uint16_t reserved;
} ribbon_pix_t;

typedef struct {
    float x, y;
    float v;
    float s;
    float ph;
    float d;
} particle_t;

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
    ribbon_pix_t *r_list;
    uint32_t      r_count;
    uint32_t      r_cap;
    int16_t      *rdx_map;         /**< 466*466 Q8.8 px (allocated lazily when ribbons exist) */
    int16_t      *rdy_map;         /**< 466*466 Q8.8 px (allocated lazily when ribbons exist) */
    int16_t       r_row_x0[FH];
    int16_t       r_row_x1[FH];
    bool          has_ribbons;

    /* Pre-rendered tileable fog alpha maps (PSRAM, 1 byte/px) */
    uint8_t      *fog_a;
    uint8_t      *fog_b;

    /* Particle sprites (alpha 0..255, 24x24 each, small enough for SRAM) */
    uint8_t       dot_sprites[5][DOT_SZ * DOT_SZ];
    particle_t    parts[MAX_PARTS];

    /* Simulation state */
    float         t_sec;
    float         tilt_x;
    float         tilt_y;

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
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL);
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

static inline uint16_t rgb565_screen(uint16_t dst, uint8_t sr, uint8_t sg, uint8_t sb, uint8_t alpha)
{
    /* Screen blend: out = dst + src_scaled * (1 - dst) */
    uint32_t r5 = (dst >> 11) & 0x1Fu;
    uint32_t g6 = (dst >> 5)  & 0x3Fu;
    uint32_t b5 =  dst        & 0x1Fu;

    uint32_t ar = ((uint32_t)sr * alpha) >> 11; /* 0..31 */
    uint32_t ag = ((uint32_t)sg * alpha) >> 10; /* 0..63 */
    uint32_t ab = ((uint32_t)sb * alpha) >> 11; /* 0..31 */

    uint32_t nr = r5 + ((ar * (31u - r5) + 15u) >> 5);
    uint32_t ng = g6 + ((ag * (63u - g6) + 31u) >> 6);
    uint32_t nb = b5 + ((ab * (31u - b5) + 15u) >> 5);
    if (nr > 31u) nr = 31u;
    if (ng > 63u) ng = 63u;
    if (nb > 31u) nb = 31u;
    return (uint16_t)((nr << 11) | (ng << 5) | nb);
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

static void add_fog_blob(uint8_t *buf, float cx, float cy, float rad, float base_alpha)
{
    int x0 = (int)floorf(cx - rad);
    int x1 = (int)ceilf(cx + rad);
    int y0 = (int)floorf(cy - rad);
    int y1 = (int)ceilf(cy + rad);
    if (y0 < 0) y0 = 0;
    if (y1 >= FOG_H) y1 = FOG_H - 1;
    if (x0 < 0) x0 = 0;
    if (x1 >= FOG_W) x1 = FOG_W - 1;

    float inv_r = 1.0f / rad;
    for (int y = y0; y <= y1; y++) {
        float dy = (float)y - cy;
        uint8_t *row = buf + (size_t)y * FOG_W;
        for (int x = x0; x <= x1; x++) {
            float dx = (float)x - cx;
            float d = sqrtf(dx * dx + dy * dy) * inv_r;
            if (d >= 1.0f) continue;
            float a = base_alpha * (1.0f - d);
            /* Source-over alpha accumulation matching HTML canvas draw */
            float dst_a = (float)row[x] / 255.0f;
            float out_a = a + dst_a * (1.0f - a);
            int iv = (int)(out_a * 255.0f + 0.5f);
            row[x] = (uint8_t)(iv > 255 ? 255 : iv);
        }
    }
}

static void build_fog_strip(uint8_t *buf, uint32_t seed, float alpha)
{
    memset(buf, 0, (size_t)FOG_W * FOG_H);
    uint32_t r = seed;
    for (int i = 0; i < 90; i++) {
        float px = lcg_next(&r) * (float)FOG_W;
        float py = 60.0f + lcg_next(&r) * 140.0f;
        float rad = 40.0f + lcg_next(&r) * 90.0f;
        add_fog_blob(buf, px, py, rad, alpha);
        add_fog_blob(buf, (px < (float)FW) ? (px + (float)FOG_W) : (px - (float)FOG_W), py, rad, alpha);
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
    orb_frame_fx_t *fx = (orb_frame_fx_t *)calloc(1, sizeof(orb_frame_fx_t));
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

    fx->fog_a = (uint8_t *)orb_frame_psram_malloc((size_t)FOG_W * FOG_H);
    fx->fog_b = (uint8_t *)orb_frame_psram_malloc((size_t)FOG_W * FOG_H);
    if (fx->fog_a) build_fog_strip(fx->fog_a, 7u, 0.10f);
    if (fx->fog_b) build_fog_strip(fx->fog_b, 91u, 0.08f);

    build_particle_sprites(fx);
    init_particles(fx);
    return fx;
}

void orb_frame_fx_destroy(orb_frame_fx_t *fx)
{
    if (!fx) return;
    orb_frame_psram_free(fx->r_list);
    orb_frame_psram_free(fx->rdx_map);
    orb_frame_psram_free(fx->rdy_map);
    orb_frame_psram_free(fx->fog_a);
    orb_frame_psram_free(fx->fog_b);
    free(fx);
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
 * Hand-Drawn Ribbon Influence Zone Builder (only rebuilt when strokes change)
 * ============================================================================ */

void orb_frame_fx_rebuild_ribbons(orb_frame_fx_t *fx, const orb_media_fx_t *cfg)
{
    if (!fx) return;

    fx->r_count = 0;
    fx->has_ribbons = false;
    for (int y = 0; y < FH; y++) {
        fx->r_row_x0[y] = FW;
        fx->r_row_x1[y] = -1;
    }

    if (!cfg || cfg->ribbons.stroke_count == 0) {
        fx->stats.ribbon_pixels = 0;
        return;
    }

    float R = cfg->ribbons.radius;
    if (R < 6.0f) R = 6.0f;
    if (R > 80.0f) R = 80.0f;

    /* Count worst-case capacity across stroke bounding boxes */
    uint32_t est = 0;
    for (uint8_t s = 0; s < cfg->ribbons.stroke_count && s < ORB_MEDIA_MAX_STROKES; s++) {
        const orb_media_stroke_t *st = &cfg->ribbons.strokes[s];
        if (st->count < 2) continue;
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (uint16_t i = 0; i < st->count; i++) {
            if (st->pts[i].x < x0) x0 = st->pts[i].x;
            if (st->pts[i].y < y0) y0 = st->pts[i].y;
            if (st->pts[i].x > x1) x1 = st->pts[i].x;
            if (st->pts[i].y > y1) y1 = st->pts[i].y;
        }
        int ix0 = (int)(x0 - R); if (ix0 < 0) ix0 = 0;
        int iy0 = (int)(y0 - R); if (iy0 < 0) iy0 = 0;
        int ix1 = (int)(x1 + R); if (ix1 >= FW) ix1 = FW - 1;
        int iy1 = (int)(y1 + R); if (iy1 >= FH) iy1 = FH - 1;
        if (ix1 >= ix0 && iy1 >= iy0) {
            est += (uint32_t)(ix1 - ix0 + 1) * (uint32_t)(iy1 - iy0 + 1);
        }
    }
    if (est == 0) {
        fx->stats.ribbon_pixels = 0;
        return;
    }
    if (est > 120000u) est = 120000u;

    if (est > fx->r_cap) {
        orb_frame_psram_free(fx->r_list);
        fx->r_list = (ribbon_pix_t *)orb_frame_psram_malloc((size_t)est * sizeof(ribbon_pix_t));
        fx->r_cap = fx->r_list ? est : 0;
    }
    if (!fx->r_list) return;

    if (!fx->rdx_map) fx->rdx_map = (int16_t *)orb_frame_psram_calloc((size_t)FW * FH, sizeof(int16_t));
    if (!fx->rdy_map) fx->rdy_map = (int16_t *)orb_frame_psram_calloc((size_t)FW * FH, sizeof(int16_t));
    if (!fx->rdx_map || !fx->rdy_map) return;

    const float R2 = R * R;
    float cum[ORB_MEDIA_MAX_STROKE_PTS];

    for (uint8_t s = 0; s < cfg->ribbons.stroke_count && s < ORB_MEDIA_MAX_STROKES; s++) {
        const orb_media_stroke_t *st = &cfg->ribbons.strokes[s];
        if (st->count < 2) continue;

        cum[0] = 0.0f;
        float x0 = st->pts[0].x, y0 = st->pts[0].y;
        float x1 = x0, y1 = y0;
        for (uint16_t i = 1; i < st->count; i++) {
            float dx = st->pts[i].x - st->pts[i - 1].x;
            float dy = st->pts[i].y - st->pts[i - 1].y;
            cum[i] = cum[i - 1] + sqrtf(dx * dx + dy * dy);
            if (st->pts[i].x < x0) x0 = st->pts[i].x;
            if (st->pts[i].y < y0) y0 = st->pts[i].y;
            if (st->pts[i].x > x1) x1 = st->pts[i].x;
            if (st->pts[i].y > y1) y1 = st->pts[i].y;
        }
        float tot = cum[st->count - 1];
        if (tot < 1.0f) tot = 1.0f;

        int ix0 = (int)(x0 - R); if (ix0 < 0) ix0 = 0;
        int iy0 = (int)(y0 - R); if (iy0 < 0) iy0 = 0;
        int ix1 = (int)(x1 + R); if (ix1 >= FW) ix1 = FW - 1;
        int iy1 = (int)(y1 + R); if (iy1 >= FH) iy1 = FH - 1;

        for (int y = iy0; y <= iy1; y++) {
            int cx0 = fx->circle_x0[y];
            int cx1 = fx->circle_x1[y];
            int sx0 = ix0 > cx0 ? ix0 : cx0;
            int sx1 = ix1 < cx1 ? ix1 : cx1;
            for (int x = sx0; x <= sx1; x++) {
                float best = 1e9f, bs = 0.0f, bnx = 0.0f, bny = 0.0f;
                for (uint16_t i = 1; i < st->count; i++) {
                    float ax = st->pts[i - 1].x, ay = st->pts[i - 1].y;
                    float vx = st->pts[i].x - ax, vy = st->pts[i].y - ay;
                    float l2 = vx * vx + vy * vy;
                    if (l2 < 1e-4f) l2 = 1e-4f;
                    float u = (((float)x - ax) * vx + ((float)y - ay) * vy) / l2;
                    if (u < 0.0f) u = 0.0f;
                    else if (u > 1.0f) u = 1.0f;
                    float qx = ax + u * vx - (float)x;
                    float qy = ay + u * vy - (float)y;
                    float d2 = qx * qx + qy * qy;
                    if (d2 < best) {
                        best = d2;
                        float ln = sqrtf(l2);
                        bs = cum[i - 1] + u * ln;
                        bnx = -vy / ln;
                        bny =  vx / ln;
                    }
                }
                if (best >= R2) continue;
                if (fx->r_count >= fx->r_cap) break;

                float dd = sqrtf(best);
                float f = 1.0f - dd / R;
                float w = f * f * (3.0f - 2.0f * f);
                float s_norm = bs / tot;
                if (s_norm < 0.0f) s_norm = 0.0f;
                if (s_norm > 1.0f) s_norm = 1.0f;
                /* Precompute pow(s, 1.3) * smoothstep_w once! */
                float gain = powf(s_norm, 1.3f) * w;

                ribbon_pix_t *rp = &fx->r_list[fx->r_count++];
                rp->x = (uint16_t)x;
                rp->y = (uint16_t)y;
                float arc_scaled = bs * 16.0f;
                if (arc_scaled > 65535.0f) arc_scaled = 65535.0f;
                rp->arc_q4 = (uint16_t)lroundf(arc_scaled);
                int gq = (int)lroundf(gain * 4096.0f);
                rp->gain_q12 = (uint16_t)(gq > 4096 ? 4096 : gq);
                int nxq = (int)lroundf(bnx * 127.0f);
                int nyq = (int)lroundf(bny * 127.0f);
                rp->nx_q7 = (int8_t)(nxq < -127 ? -127 : (nxq > 127 ? 127 : nxq));
                rp->ny_q7 = (int8_t)(nyq < -127 ? -127 : (nyq > 127 ? 127 : nyq));
                rp->reserved = 0;

                if (x < fx->r_row_x0[y]) fx->r_row_x0[y] = (int16_t)x;
                if (x > fx->r_row_x1[y]) fx->r_row_x1[y] = (int16_t)x;
            }
        }
    }

    fx->has_ribbons = (fx->r_count > 0);
    fx->stats.ribbon_pixels = fx->r_count;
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
    const float wl = cfg->ribbons.wavelength > 10.0f ? cfg->ribbons.wavelength : 120.0f;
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
        fx->rdx_map[idx] = (int16_t)(fx->rdx_map[idx] + ((a_q8 * (int32_t)rp->nx_q7) >> 7));
        fx->rdy_map[idx] = (int16_t)(fx->rdy_map[idx] + ((a_q8 * (int32_t)rp->ny_q7) >> 7));
    }
}

/* ============================================================================
 * Stage 1C: Combined Single-Pass RGB565 Pixel Warp (512^2 -> 466^2)
 * ============================================================================ */

static void render_warp(orb_frame_fx_t *fx,
                        const uint16_t *src_512,
                        uint16_t *dst_466,
                        uint32_t dst_stride_px,
                        bool wind_on,
                        bool row_mode,
                        bool rib_on,
                        int32_t ox_q8,
                        int32_t oy_q8)
{
    for (int y = 0; y < FH; y++) {
        int x0 = fx->circle_x0[y];
        int x1 = fx->circle_x1[y];
        if (x0 > x1) continue;

        uint16_t *drow = dst_466 + (size_t)y * dst_stride_px;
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
                memcpy(drow + x0, srow + sx_start, (size_t)(x1 - x0 + 1) * sizeof(uint16_t));
            } else {
                for (int x = x0; x <= x1; x++) {
                    int ix = x + shift_x;
                    if (ix < 0) ix = 0;
                    else if (ix >= SRC_S) ix = SRC_S - 1;
                    drow[x] = srow[ix];
                }
            }
            continue;
        }

        /* Row-mode wind (or no wind) + ribbons on this row */
        if (!wind_on || row_mode) {
            int32_t base_x_q8 = ox_q8 + (wind_on ? fx->row_dx[y] : 0);
            int32_t base_y_q8 = (y << 8) + oy_q8;
            const int16_t *rdx = fx->rdx_map + (size_t)y * FW;
            const int16_t *rdy = fx->rdy_map + (size_t)y * FW;
            for (int x = x0; x <= x1; x++) {
                int ix = ((x << 8) + base_x_q8 - rdx[x]) >> 8;
                int iy = (base_y_q8 - rdy[x]) >> 8;
                if (ix < 0) ix = 0; else if (ix >= SRC_S) ix = SRC_S - 1;
                if (iy < 0) iy = 0; else if (iy >= SRC_S) iy = SRC_S - 1;
                drow[x] = src_512[(size_t)iy * SRC_S + (size_t)ix];
            }
            continue;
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

            /* Vertically interpolated left/right cell edge displacements (Q8.8) */
            int32_t lx = (fx->fdx[a] * ify + fx->fdx[c] * fy) >> 4;
            int32_t rx = (fx->fdx[b] * ify + fx->fdx[d] * fy) >> 4;
            int32_t ly = (fx->fdy[a] * ify + fx->fdy[c] * fy) >> 4;
            int32_t ry = (fx->fdy[b] * ify + fx->fdy[d] * fy) >> 4;

            /* Step across the 16-pixel span in Q12 precision */
            int32_t step_x_q12 = (rx - lx);      /* (rx - lx) * 16 / 16 */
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
                    drow[x] = src_512[(size_t)iy * SRC_S + (size_t)ix];
                    wx_q12 += step_x_q12;
                    wy_q12 += step_y_q12;
                }
            } else {
                for (; x <= cell_end; x++) {
                    int ix = ((x << 8) + ox_q8 + (wx_q12 >> 4) - rdx[x]) >> 8;
                    int iy = (by_q8 + (wy_q12 >> 4) - rdy[x]) >> 8;
                    if (ix < 0) ix = 0; else if (ix >= SRC_S) ix = SRC_S - 1;
                    if (iy < 0) iy = 0; else if (iy >= SRC_S) iy = SRC_S - 1;
                    drow[x] = src_512[(size_t)iy * SRC_S + (size_t)ix];
                    wx_q12 += step_x_q12;
                    wy_q12 += step_y_q12;
                }
            }
        }
    }
}

/* ============================================================================
 * Stage 2: Scrolling Fog Strips (Screen Blend)
 * ============================================================================ */

static void blit_fog_layer(const orb_frame_fx_t *fx,
                           const uint8_t *fog_strip,
                           uint16_t *dst_466,
                           uint32_t dst_stride_px,
                           int x_shift,
                           int y_top,
                           uint8_t cr, uint8_t cg, uint8_t cb,
                           uint32_t density_q8)
{
    if (!fog_strip || density_q8 == 0) return;

    int y0 = y_top < 0 ? 0 : y_top;
    int y1 = y_top + FOG_H - 1;
    if (y1 >= FH) y1 = FH - 1;
    if (y0 > y1) return;

    /* Normalize horizontal scroll offset into [0, FOG_W) */
    int xs = x_shift % FOG_W;
    if (xs < 0) xs += FOG_W;

    for (int y = y0; y <= y1; y++) {
        int cx0 = fx->circle_x0[y];
        int cx1 = fx->circle_x1[y];
        if (cx0 > cx1) continue;

        const uint8_t *frow = fog_strip + (size_t)(y - y_top) * FOG_W;
        uint16_t *drow = dst_466 + (size_t)y * dst_stride_px;

        int sx = cx0 + xs;
        if (sx >= FOG_W) sx -= FOG_W;

        for (int x = cx0; x <= cx1; x++) {
            uint8_t fa = frow[sx];
            if (++sx >= FOG_W) sx = 0;
            if (fa == 0) continue;
            uint32_t a = ((uint32_t)fa * density_q8) >> 8;
            if (a > 255u) a = 255u;
            drow[x] = rgb565_screen(drow[x], cr, cg, cb, (uint8_t)a);
        }
    }
}

static void render_fog(const orb_frame_fx_t *fx,
                       uint16_t *dst_466,
                       uint32_t dst_stride_px,
                       const orb_media_fx_t *cfg,
                       bool single_layer)
{
    float dens = cfg->fog.density;
    if (dens <= 0.01f) return;
    /* Demo baseline density is 0.5 -> scale = density / 0.5 */
    uint32_t dens_q8 = (uint32_t)lroundf((dens * 2.0f) * 256.0f);
    if (dens_q8 > 512u) dens_q8 = 512u;

    uint8_t cr = (uint8_t)((cfg->fog.color_rgb >> 16) & 0xFFu);
    uint8_t cg = (uint8_t)((cfg->fog.color_rgb >> 8)  & 0xFFu);
    uint8_t cb = (uint8_t)( cfg->fog.color_rgb        & 0xFFu);

    float par_mul = cfg->parallax.on ? cfg->parallax.depth : 0.0f;
    float pfx = fx->tilt_x * -16.0f * par_mul;
    float pfy = fx->tilt_y * -10.0f * par_mul;

    /* Layer A: scrolls left at 9 px/s, y=250 + fy */
    int a_off = (int)lroundf(fmodf(fx->t_sec * 9.0f, (float)FOG_W) - pfx);
    blit_fog_layer(fx, fx->fog_a, dst_466, dst_stride_px,
                   a_off, (int)lroundf(250.0f + pfy), cr, cg, cb, dens_q8);

    if (!single_layer) {
        /* Layer B: scrolls right at 16 px/s, y=300 + fy*1.4 */
        int b_off = (int)lroundf(-fmodf(fx->t_sec * 16.0f, (float)FOG_W) - pfx * 1.6f);
        blit_fog_layer(fx, fx->fog_b, dst_466, dst_stride_px,
                       b_off, (int)lroundf(300.0f + pfy * 1.4f), cr, cg, cb, dens_q8);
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

            uint32_t sx_q16 = (uint32_t)(x0 - dx0) * step_q16;
            for (int x = x0; x <= x1; x++) {
                uint32_t sx = sx_q16 >> 16;
                sx_q16 += step_q16;
                if (sx >= DOT_SZ) sx = DOT_SZ - 1;
                uint8_t sa = srow[sx];
                if (sa < 3u) continue;
                uint32_t a = (sa * alpha_q8) >> 8;
                uint8_t ar = (uint8_t)((cr * a) >> 8);
                uint8_t ag = (uint8_t)((cg * a) >> 8);
                uint8_t ab = (uint8_t)((cb * a) >> 8);
                drow[x] = rgb565_add(drow[x], ar, ag, ab);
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

static void build_sheen_lut(uint8_t lut[256][3],
                            orb_fx_sheen_style_t style,
                            float A,
                            float t_sec,
                            float pp)
{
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
            lut[k][0] = (uint8_t)(rv > 255.0f ? 255 : (int)(rv + 0.5f));
            lut[k][1] = (uint8_t)(gv > 255.0f ? 255 : (int)(gv + 0.5f));
            lut[k][2] = (uint8_t)(bv > 255.0f ? 255 : (int)(bv + 0.5f));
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
        lut[k][0] = (uint8_t)(rv > 255.0f ? 255 : (int)(rv + 0.5f));
        lut[k][1] = (uint8_t)(gv > 255.0f ? 255 : (int)(gv + 0.5f));
        lut[k][2] = (uint8_t)(bv > 255.0f ? 255 : (int)(bv + 0.5f));
    }
}

static void render_sheen_band(const orb_frame_fx_t *fx,
                              uint16_t *dst_466,
                              uint32_t dst_stride_px,
                              const orb_media_fx_t *cfg,
                              float pp,
                              float k_scale,
                              float ang)
{
    float wid = cfg->sheen.width;
    if (wid < 0.05f) wid = 0.05f;
    float A = cfg->sheen.strength * k_scale;
    if (A <= 0.005f) return;

    uint8_t lut[256][3];
    build_sheen_lut(lut, cfg->sheen.style, A, fx->t_sec, pp);

    float dx = cosf(ang);
    float dy = sinf(ang);
    float cx = (float)FW * 0.5f + dx * pp * (float)FW * 0.62f;
    float cy = (float)FH * 0.5f + dy * pp * (float)FH * 0.62f;
    float h  = wid * (float)FW * 0.5f;
    float inv_2h = 1.0f / (2.0f * h);

    /* u(x, y) = 0.5 + ((x - cx)*dx + (y - cy)*dy) / (2*h) in [0, 1] */
    float du_dx = dx * inv_2h;
    int32_t du_dx_q16 = (int32_t)lroundf(du_dx * 65536.0f);

    for (int y = 0; y < FH; y++) {
        int cx0 = fx->circle_x0[y];
        int cx1 = fx->circle_x1[y];
        if (cx0 > cx1) continue;

        float u_base = 0.5f + (-cx * dx + ((float)y - cy) * dy) * inv_2h;

        /* Clip x to exact interval where 0 < u < 1 */
        int x0 = cx0;
        int x1 = cx1;
        if (fabsf(du_dx) > 1e-6f) {
            float xa = (0.0f - u_base) / du_dx;
            float xb = (1.0f - u_base) / du_dx;
            float xmin = xa < xb ? xa : xb;
            float xmax = xa > xb ? xa : xb;
            int ix0 = (int)ceilf(xmin);
            int ix1 = (int)floorf(xmax);
            if (ix0 > x0) x0 = ix0;
            if (ix1 < x1) x1 = ix1;
        } else {
            if (u_base <= 0.0f || u_base >= 1.0f) continue;
        }
        if (x0 > x1) continue;

        int32_t u_q16 = (int32_t)lroundf((u_base + (float)x0 * du_dx) * 65536.0f);
        uint16_t *drow = dst_466 + (size_t)y * dst_stride_px;

        for (int x = x0; x <= x1; x++) {
            int idx = u_q16 >> 8;
            u_q16 += du_dx_q16;
            if (idx <= 0 || idx >= 255) continue;
            const uint8_t *c = lut[idx];
            if ((c[0] | c[1] | c[2]) == 0) continue;
            drow[x] = rgb565_add(drow[x], c[0], c[1], c[2]);
        }
    }
}

static void render_sheen(const orb_frame_fx_t *fx,
                         uint16_t *dst_466,
                         uint32_t dst_stride_px,
                         const orb_media_fx_t *cfg)
{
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
        render_sheen_band(fx, dst_466, dst_stride_px, cfg, pos, k, ang);
    }
    if (has_auto && (!has_gyro || mag < 0.25f)) {
        render_sheen_band(fx, dst_466, dst_stride_px, cfg, ap, 1.0f, ang);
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

    /* Fast bypass when master FX toggle is OFF: center 466x466 direct copy */
    if (!cfg->enabled) {
        for (int y = 0; y < FH; y++) {
            memcpy(dst_466 + (size_t)y * dst_stride_px,
                   src_512 + (size_t)(y + SRC_MARGIN) * SRC_S + SRC_MARGIN,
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
    float ox_f = (float)SRC_MARGIN + fx->tilt_x * -9.0f * par_mul;
    float oy_f = (float)SRC_MARGIN + fx->tilt_y * -9.0f * par_mul;
    int32_t ox_q8 = (int32_t)lroundf(ox_f * 256.0f);
    int32_t oy_q8 = (int32_t)lroundf(oy_f * 256.0f);

    uint32_t ts = now_us();
    if (wind_on) compute_wind(fx, cfg, row_mode);
    uint32_t t1 = now_us();
    fx->stats.wind_us = wind_on ? (t1 - ts) : 0u;

    if (rib_on) compute_ribbons(fx, cfg);
    uint32_t t2 = now_us();
    fx->stats.ribbon_us = rib_on ? (t2 - t1) : 0u;

    render_warp(fx, src_512, dst_466, dst_stride_px, wind_on, row_mode, rib_on, ox_q8, oy_q8);
    uint32_t t3 = now_us();
    fx->stats.warp_us = t3 - t2;

    if (fog_on) render_fog(fx, dst_466, dst_stride_px, cfg, (dlvl >= 2));
    uint32_t t4 = now_us();
    fx->stats.fog_us = fog_on ? (t4 - t3) : 0u;

    if (part_on) render_particles(fx, dst_466, dst_stride_px, cfg, dt_ms, (dlvl >= 1));
    uint32_t t5 = now_us();
    fx->stats.particles_us = part_on ? (t5 - t4) : 0u;

    if (sheen_on) render_sheen(fx, dst_466, dst_stride_px, cfg);
    uint32_t t6 = now_us();
    fx->stats.sheen_us = sheen_on ? (t6 - t5) : 0u;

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
