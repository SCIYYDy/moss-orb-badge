#include "orb_frame_ribbon.h"
#include "orb_frame_jpeg.h"
#include "orb_theme.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Internal Constants & Compact Types
 * ============================================================================ */

#define RIB_MARGIN_X          ((int32_t)(ORB_RIBBON_CANVAS_W - ORB_SCREEN_W) / 2) /* 23 */
#define RIB_MARGIN_Y          ((int32_t)(ORB_RIBBON_CANVAS_H - ORB_SCREEN_H) / 2) /* 23 */

#define RIB_MAX_CHAIKIN_PTS   256u
#define RIB_MAX_RESAMPLED_PTS 160u
#define RIB_MAX_TILE_SEGS     256u
#define RIB_MAX_RAW_RECTS     512u
#define RIB_RESAMPLE_STEP_PX  4.0f

/* 8-byte naturally aligned sparse active ribbon pixel */
typedef struct {
    uint16_t x;       /**< 0..511 canvas X */
    uint16_t y;       /**< 0..511 canvas Y */
    int8_t   tx;      /**< Unit flow tangent X quantized to [-127, +127] */
    int8_t   ty;      /**< Unit flow tangent Y quantized to [-127, +127] */
    uint8_t  alpha;   /**< Cross-section + end smoothstep feather weight [1..255] */
    uint8_t  pad;     /**< Reserved (0) for 8-byte alignment */
} orb_ribbon_px_t;

_Static_assert(sizeof(orb_ribbon_px_t) == 8u, "orb_ribbon_px_t must stay 8 bytes");

struct orb_frame_ribbon {
    uint16_t          *work_buf;      /**< 512x512 RGB565 working frame (PSRAM, NULL when idle) */
    orb_ribbon_px_t   *pixels;        /**< Sparse tile-ordered active pixels (PSRAM, NULL when idle) */
    uint32_t           pixel_count;
    uint32_t           pixel_cap;

    uint32_t           tile_mask[ORB_RIBBON_TILES_Y]; /**< 32x32 bitmask of active 16x16 tiles */
    uint32_t           tile_count;

    orb_ribbon_rect_t  dirty_rects[ORB_RIBBON_MAX_DIRTY_RECTS];
    uint32_t           dirty_rect_count;
    uint32_t           dirty_area_px;
    uint32_t           target_interval_ms;

    float              flow_amp_px;    /**< Displacement amplitude in pixels (14..20 default 16) */
    float              cycle_rate_hz;  /**< Dual-phase cycles/sec (default ~0.65 Hz) */
    uint32_t           phase_q12;      /**< Current flow phase in Q12 [0..4095] */
    uint32_t           phase_rem_num;  /**< Fractional phase accumulator for drift-free stepping */
    bool               capped;
};

/* Transient build scratch allocated on heap/PSRAM (~40 KB) and freed before build() returns */
typedef struct {
    uint16_t count;
    float    total_len;
    int16_t  bx0, by0, bx1, by1;
    float    x[RIB_MAX_RESAMPLED_PTS];
    float    y[RIB_MAX_RESAMPLED_PTS];
    float    tx[RIB_MAX_RESAMPLED_PTS];
    float    ty[RIB_MAX_RESAMPLED_PTS];
    float    arc[RIB_MAX_RESAMPLED_PTS];
} rib_poly_t;

typedef struct {
    uint8_t  stroke_idx;
    float    x0, y0;
    float    abx, aby;
    float    inv_ab2;
    float    tx0, ty0, dtx, dty;
    float    arc0, darc;
    float    total_len;
} rib_tile_seg_t;

typedef struct {
    uint8_t           stroke_count;
    rib_poly_t        strokes[ORB_MEDIA_MAX_STROKES];
    float             tmp_ax[RIB_MAX_CHAIKIN_PTS];
    float             tmp_ay[RIB_MAX_CHAIKIN_PTS];
    float             tmp_bx[RIB_MAX_CHAIKIN_PTS];
    float             tmp_by[RIB_MAX_CHAIKIN_PTS];
    rib_tile_seg_t    tile_segs[RIB_MAX_TILE_SEGS];
    orb_ribbon_rect_t raw_rects[RIB_MAX_RAW_RECTS];
    uint32_t          cand_mask[ORB_RIBBON_TILES_Y];
    uint32_t          rem_mask[ORB_RIBBON_TILES_Y];
    float             best_d2[ORB_MEDIA_MAX_STROKES];
    float             best_tx[ORB_MEDIA_MAX_STROKES];
    float             best_ty[ORB_MEDIA_MAX_STROKES];
    float             best_arc[ORB_MEDIA_MAX_STROKES];
    float             best_len[ORB_MEDIA_MAX_STROKES];
} rib_build_scratch_t;

/* 4x4 Bayer ordered dither offsets in Q8 [8..248], mean = 128 (zero shift on solid colors) */
static const uint16_t k_bayer4_q8[4][4] = {
    {   8u, 136u,  40u, 168u },
    { 200u,  72u, 232u, 104u },
    {  56u, 184u,  24u, 152u },
    { 248u, 120u, 216u,  88u },
};

/* ============================================================================
 * Geometry & Smoothing Helpers (Build-Time Only)
 * ============================================================================ */

static inline float clampf_val(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static inline float smoothstep01(float t)
{
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

static int ctz32_u(uint32_t v)
{
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctz(v);
#else
    int n = 0;
    while ((v & 1u) == 0u) {
        v >>= 1;
        n++;
    }
    return n;
#endif
}

static bool smooth_and_resample_stroke(const orb_media_stroke_t *raw,
                                       rib_build_scratch_t *sc,
                                       rib_poly_t *out)
{
    if (!raw || raw->count < 2u) return false;

    uint16_t n_in = raw->count;
    if (n_in > ORB_MEDIA_MAX_STROKE_PTS) n_in = ORB_MEDIA_MAX_STROKE_PTS;

    /* 1. Convert canonical 466x466 display coords -> 512x512 canvas coords & deduplicate */
    uint16_t n = 0;
    for (uint16_t i = 0; i < n_in; i++) {
        float cx = clampf_val(raw->pts[i].x + (float)RIB_MARGIN_X, 0.0f, (float)(ORB_RIBBON_CANVAS_W - 1u));
        float cy = clampf_val(raw->pts[i].y + (float)RIB_MARGIN_Y, 0.0f, (float)(ORB_RIBBON_CANVAS_H - 1u));
        if (n > 0) {
            float dx = cx - sc->tmp_ax[n - 1u];
            float dy = cy - sc->tmp_ay[n - 1u];
            if (dx * dx + dy * dy < 0.25f) continue;
        }
        sc->tmp_ax[n] = cx;
        sc->tmp_ay[n] = cy;
        n++;
    }
    if (n < 2u) return false;

    /* 2. Two passes of endpoint-pinned Chaikin corner cutting for silky curves */
    for (int pass = 0; pass < 2; pass++) {
        if (n < 3u || (uint32_t)(n * 2u) > RIB_MAX_CHAIKIN_PTS) break;
        uint16_t m = 0;
        sc->tmp_bx[m] = sc->tmp_ax[0];
        sc->tmp_by[m] = sc->tmp_ay[0];
        m++;
        for (uint16_t i = 0; i + 1u < n && m + 2u < RIB_MAX_CHAIKIN_PTS; i++) {
            float x0 = sc->tmp_ax[i],      y0 = sc->tmp_ay[i];
            float x1 = sc->tmp_ax[i + 1u], y1 = sc->tmp_ay[i + 1u];
            sc->tmp_bx[m] = 0.75f * x0 + 0.25f * x1;
            sc->tmp_by[m] = 0.75f * y0 + 0.25f * y1;
            m++;
            sc->tmp_bx[m] = 0.25f * x0 + 0.75f * x1;
            sc->tmp_by[m] = 0.25f * y0 + 0.75f * y1;
            m++;
        }
        sc->tmp_bx[m] = sc->tmp_ax[n - 1u];
        sc->tmp_by[m] = sc->tmp_ay[n - 1u];
        m++;
        memcpy(sc->tmp_ax, sc->tmp_bx, (size_t)m * sizeof(float));
        memcpy(sc->tmp_ay, sc->tmp_by, (size_t)m * sizeof(float));
        n = m;
    }

    /* 3. Compute total polyline length and uniform arc-length resample */
    float total_len = 0.0f;
    for (uint16_t i = 0; i + 1u < n; i++) {
        float dx = sc->tmp_ax[i + 1u] - sc->tmp_ax[i];
        float dy = sc->tmp_ay[i + 1u] - sc->tmp_ay[i];
        total_len += sqrtf(dx * dx + dy * dy);
    }
    if (total_len < 4.0f) return false;

    float step = total_len / (float)(RIB_MAX_RESAMPLED_PTS - 1u);
    if (step < RIB_RESAMPLE_STEP_PX) step = RIB_RESAMPLE_STEP_PX;

    uint16_t out_n = 0;
    out->x[0]   = sc->tmp_ax[0];
    out->y[0]   = sc->tmp_ay[0];
    out->arc[0] = 0.0f;
    out_n = 1;

    float accum = 0.0f;
    float next_d = step;
    for (uint16_t i = 0; i + 1u < n && out_n + 1u < RIB_MAX_RESAMPLED_PTS; i++) {
        float x0 = sc->tmp_ax[i],      y0 = sc->tmp_ay[i];
        float x1 = sc->tmp_ax[i + 1u], y1 = sc->tmp_ay[i + 1u];
        float dx = x1 - x0;
        float dy = y1 - y0;
        float seg_len = sqrtf(dx * dx + dy * dy);
        if (seg_len < 1e-4f) continue;

        while (accum + seg_len >= next_d && out_n + 1u < RIB_MAX_RESAMPLED_PTS) {
            float u = (next_d - accum) / seg_len;
            out->x[out_n]   = x0 + dx * u;
            out->y[out_n]   = y0 + dy * u;
            out->arc[out_n] = next_d;
            out_n++;
            next_d += step;
        }
        accum += seg_len;
    }

    /* Ensure exact final endpoint is always present */
    float end_dx = sc->tmp_ax[n - 1u] - out->x[out_n - 1u];
    float end_dy = sc->tmp_ay[n - 1u] - out->y[out_n - 1u];
    if (end_dx * end_dx + end_dy * end_dy > 0.25f && out_n < RIB_MAX_RESAMPLED_PTS) {
        out->x[out_n]   = sc->tmp_ax[n - 1u];
        out->y[out_n]   = sc->tmp_ay[n - 1u];
        out->arc[out_n] = total_len;
        out_n++;
    } else {
        out->x[out_n - 1u]   = sc->tmp_ax[n - 1u];
        out->y[out_n - 1u]   = sc->tmp_ay[n - 1u];
        out->arc[out_n - 1u] = total_len;
    }
    if (out_n < 2u) return false;

    /* 4. Compute smoothed unit tangents (+/- 2 sample window) */
    for (uint16_t i = 0; i < out_n; i++) {
        uint16_t i0 = (i >= 2u) ? (uint16_t)(i - 2u) : 0u;
        uint16_t i1 = (i + 2u < out_n) ? (uint16_t)(i + 2u) : (uint16_t)(out_n - 1u);
        float dx = out->x[i1] - out->x[i0];
        float dy = out->y[i1] - out->y[i0];
        float len = sqrtf(dx * dx + dy * dy);
        if (len < 1e-4f) {
            if (i + 1u < out_n) {
                dx = out->x[i + 1u] - out->x[i];
                dy = out->y[i + 1u] - out->y[i];
            } else {
                dx = out->x[i] - out->x[i - 1u];
                dy = out->y[i] - out->y[i - 1u];
            }
            len = sqrtf(dx * dx + dy * dy);
        }
        if (len >= 1e-4f) {
            out->tx[i] = dx / len;
            out->ty[i] = dy / len;
        } else {
            out->tx[i] = 1.0f;
            out->ty[i] = 0.0f;
        }
    }

    out->count = out_n;
    out->total_len = total_len;
    return true;
}

static void compute_stroke_bboxes(rib_build_scratch_t *sc, float r_eff)
{
    int32_t pad = (int32_t)ceilf(r_eff) + 1;
    for (uint8_t s = 0; s < sc->stroke_count; s++) {
        rib_poly_t *st = &sc->strokes[s];
        float min_x = st->x[0], max_x = st->x[0];
        float min_y = st->y[0], max_y = st->y[0];
        for (uint16_t i = 1; i < st->count; i++) {
            if (st->x[i] < min_x) min_x = st->x[i];
            if (st->x[i] > max_x) max_x = st->x[i];
            if (st->y[i] < min_y) min_y = st->y[i];
            if (st->y[i] > max_y) max_y = st->y[i];
        }
        int32_t bx0 = (int32_t)floorf(min_x) - pad;
        int32_t by0 = (int32_t)floorf(min_y) - pad;
        int32_t bx1 = (int32_t)ceilf(max_x)  + pad;
        int32_t by1 = (int32_t)ceilf(max_y)  + pad;
        if (bx0 < 0) bx0 = 0;
        if (by0 < 0) by0 = 0;
        if (bx1 >= (int32_t)ORB_RIBBON_CANVAS_W) bx1 = (int32_t)ORB_RIBBON_CANVAS_W - 1;
        if (by1 >= (int32_t)ORB_RIBBON_CANVAS_H) by1 = (int32_t)ORB_RIBBON_CANVAS_H - 1;
        st->bx0 = (int16_t)bx0;
        st->by0 = (int16_t)by0;
        st->bx1 = (int16_t)bx1;
        st->by1 = (int16_t)by1;
    }
}

static uint32_t mark_candidate_tiles(const rib_build_scratch_t *sc,
                                     float r_eff,
                                     uint32_t cand_mask[ORB_RIBBON_TILES_Y])
{
    memset(cand_mask, 0, ORB_RIBBON_TILES_Y * sizeof(uint32_t));
    int32_t pad = (int32_t)ceilf(r_eff) + 1;

    for (uint8_t s = 0; s < sc->stroke_count; s++) {
        const rib_poly_t *st = &sc->strokes[s];
        for (uint16_t i = 0; i + 1u < st->count; i++) {
            float x0 = st->x[i],      y0 = st->y[i];
            float x1 = st->x[i + 1u], y1 = st->y[i + 1u];
            int32_t sx0 = (int32_t)floorf(x0 < x1 ? x0 : x1) - pad;
            int32_t sy0 = (int32_t)floorf(y0 < y1 ? y0 : y1) - pad;
            int32_t sx1 = (int32_t)ceilf(x0 > x1 ? x0 : x1)  + pad;
            int32_t sy1 = (int32_t)ceilf(y0 > y1 ? y0 : y1)  + pad;
            if (sx0 < 0) sx0 = 0;
            if (sy0 < 0) sy0 = 0;
            if (sx1 >= (int32_t)ORB_RIBBON_CANVAS_W) sx1 = (int32_t)ORB_RIBBON_CANVAS_W - 1;
            if (sy1 >= (int32_t)ORB_RIBBON_CANVAS_H) sy1 = (int32_t)ORB_RIBBON_CANVAS_H - 1;

            uint32_t tx0 = (uint32_t)sx0 / ORB_RIBBON_TILE_SIZE;
            uint32_t ty0 = (uint32_t)sy0 / ORB_RIBBON_TILE_SIZE;
            uint32_t tx1 = (uint32_t)sx1 / ORB_RIBBON_TILE_SIZE;
            uint32_t ty1 = (uint32_t)sy1 / ORB_RIBBON_TILE_SIZE;
            uint32_t row_bits = ((tx1 - tx0) == 31u)
                              ? 0xFFFFFFFFu
                              : (((1u << (tx1 - tx0 + 1u)) - 1u) << tx0);
            for (uint32_t ty = ty0; ty <= ty1; ty++) {
                cand_mask[ty] |= row_bits;
            }
        }
    }

    uint32_t count = 0;
    for (uint32_t ty = 0; ty < ORB_RIBBON_TILES_Y; ty++) {
        uint32_t m = cand_mask[ty];
        while (m) {
            m &= (m - 1u);
            count++;
        }
    }
    return count;
}

static uint32_t collect_tile_segments(rib_build_scratch_t *sc,
                                      int32_t tx0, int32_t ty0,
                                      int32_t tx1, int32_t ty1,
                                      float r_eff)
{
    uint32_t n_seg = 0;
    float f_tx0 = (float)tx0 - r_eff - 1.0f;
    float f_ty0 = (float)ty0 - r_eff - 1.0f;
    float f_tx1 = (float)tx1 + r_eff + 1.0f;
    float f_ty1 = (float)ty1 + r_eff + 1.0f;

    for (uint8_t s = 0; s < sc->stroke_count; s++) {
        const rib_poly_t *st = &sc->strokes[s];
        if (st->bx1 < tx0 || st->bx0 > tx1 || st->by1 < ty0 || st->by0 > ty1) {
            continue;
        }
        for (uint16_t i = 0; i + 1u < st->count && n_seg < RIB_MAX_TILE_SEGS; i++) {
            float x0 = st->x[i],      y0 = st->y[i];
            float x1 = st->x[i + 1u], y1 = st->y[i + 1u];
            float min_x = x0 < x1 ? x0 : x1;
            float max_x = x0 > x1 ? x0 : x1;
            float min_y = y0 < y1 ? y0 : y1;
            float max_y = y0 > y1 ? y0 : y1;
            if (max_x < f_tx0 || min_x > f_tx1 || max_y < f_ty0 || min_y > f_ty1) {
                continue;
            }
            float abx = x1 - x0;
            float aby = y1 - y0;
            float ab2 = abx * abx + aby * aby;
            if (ab2 < 1e-4f) continue;

            rib_tile_seg_t *dst = &sc->tile_segs[n_seg++];
            dst->stroke_idx = s;
            dst->x0         = x0;
            dst->y0         = y0;
            dst->abx        = abx;
            dst->aby        = aby;
            dst->inv_ab2    = 1.0f / ab2;
            dst->tx0        = st->tx[i];
            dst->ty0        = st->ty[i];
            dst->dtx        = st->tx[i + 1u] - st->tx[i];
            dst->dty        = st->ty[i + 1u] - st->ty[i];
            dst->arc0       = st->arc[i];
            dst->darc       = st->arc[i + 1u] - st->arc[i];
            dst->total_len  = st->total_len;
        }
    }
    return n_seg;
}

static inline uint32_t rect_area(const orb_ribbon_rect_t *r)
{
    return (uint32_t)(r->x2 - r->x1 + 1) * (uint32_t)(r->y2 - r->y1 + 1);
}

static void merge_dirty_tiles(orb_frame_ribbon_t *rb, rib_build_scratch_t *sc)
{
    uint32_t *rem = sc->rem_mask;
    memcpy(rem, rb->tile_mask, ORB_RIBBON_TILES_Y * sizeof(uint32_t));

    uint32_t raw_n = 0;
    for (uint32_t ty = 0; ty < ORB_RIBBON_TILES_Y; ty++) {
        while (rem[ty] != 0u) {
            uint32_t tx0 = (uint32_t)ctz32_u(rem[ty]);
            uint32_t tx1 = tx0;
            while (tx1 + 1u < ORB_RIBBON_TILES_X && (rem[ty] & (1u << (tx1 + 1u)))) {
                tx1++;
            }
            uint32_t run_mask = ((tx1 - tx0) == 31u)
                              ? 0xFFFFFFFFu
                              : (((1u << (tx1 - tx0 + 1u)) - 1u) << tx0);
            uint32_t ty1 = ty;
            while (ty1 + 1u < ORB_RIBBON_TILES_Y && (rem[ty1 + 1u] & run_mask) == run_mask) {
                ty1++;
            }
            for (uint32_t r = ty; r <= ty1; r++) {
                rem[r] &= ~run_mask;
            }

            orb_ribbon_rect_t rect = {
                .x1 = (int16_t)(tx0 * ORB_RIBBON_TILE_SIZE),
                .y1 = (int16_t)(ty  * ORB_RIBBON_TILE_SIZE),
                .x2 = (int16_t)(tx1 * ORB_RIBBON_TILE_SIZE + ORB_RIBBON_TILE_SIZE - 1u),
                .y2 = (int16_t)(ty1 * ORB_RIBBON_TILE_SIZE + ORB_RIBBON_TILE_SIZE - 1u),
            };
            if (raw_n < RIB_MAX_RAW_RECTS) {
                sc->raw_rects[raw_n++] = rect;
            } else {
                /* Union into last rect if raw limit ever reached (never drops coverage) */
                orb_ribbon_rect_t *last = &sc->raw_rects[RIB_MAX_RAW_RECTS - 1u];
                if (rect.x1 < last->x1) last->x1 = rect.x1;
                if (rect.y1 < last->y1) last->y1 = rect.y1;
                if (rect.x2 > last->x2) last->x2 = rect.x2;
                if (rect.y2 > last->y2) last->y2 = rect.y2;
            }
        }
    }

    /* Coalesce down to <= ORB_RIBBON_MAX_DIRTY_RECTS (24 < LV_INV_BUF_SIZE=32)
     * by greedily merging the pair with minimum bounding-box area overhead. */
    while (raw_n > ORB_RIBBON_MAX_DIRTY_RECTS) {
        uint32_t best_i = 0, best_j = 1;
        uint32_t best_cost = UINT32_MAX;
        for (uint32_t i = 0; i < raw_n; i++) {
            uint32_t ai = rect_area(&sc->raw_rects[i]);
            for (uint32_t j = i + 1u; j < raw_n; j++) {
                const orb_ribbon_rect_t *ri = &sc->raw_rects[i];
                const orb_ribbon_rect_t *rj = &sc->raw_rects[j];
                orb_ribbon_rect_t u = {
                    .x1 = ri->x1 < rj->x1 ? ri->x1 : rj->x1,
                    .y1 = ri->y1 < rj->y1 ? ri->y1 : rj->y1,
                    .x2 = ri->x2 > rj->x2 ? ri->x2 : rj->x2,
                    .y2 = ri->y2 > rj->y2 ? ri->y2 : rj->y2,
                };
                uint32_t au = rect_area(&u);
                uint32_t aj = rect_area(rj);
                uint32_t cost = (au > ai + aj) ? (au - ai - aj) : 0u;
                if (cost < best_cost) {
                    best_cost = cost;
                    best_i = i;
                    best_j = j;
                    if (cost == 0u) break;
                }
            }
            if (best_cost == 0u) break;
        }
        orb_ribbon_rect_t *ri = &sc->raw_rects[best_i];
        const orb_ribbon_rect_t *rj = &sc->raw_rects[best_j];
        if (rj->x1 < ri->x1) ri->x1 = rj->x1;
        if (rj->y1 < ri->y1) ri->y1 = rj->y1;
        if (rj->x2 > ri->x2) ri->x2 = rj->x2;
        if (rj->y2 > ri->y2) ri->y2 = rj->y2;
        sc->raw_rects[best_j] = sc->raw_rects[raw_n - 1u];
        raw_n--;
    }

    rb->dirty_rect_count = raw_n;
    rb->dirty_area_px = 0;
    for (uint32_t i = 0; i < raw_n; i++) {
        rb->dirty_rects[i] = sc->raw_rects[i];
        rb->dirty_area_px += rect_area(&sc->raw_rects[i]);
    }

    /* Adaptive frame pacing so Core 0 always retains generous IDLE/touch headroom */
    if (rb->dirty_area_px <= 42000u && rb->pixel_count <= 22000u) {
        rb->target_interval_ms = 33u; /* ~30 fps for typical 1-2 ribbons */
    } else if (rb->dirty_area_px <= 70000u && rb->pixel_count <= 33000u) {
        rb->target_interval_ms = 40u; /* ~25 fps for medium coverage */
    } else {
        rb->target_interval_ms = 50u; /* ~20 fps for heavy 4-5 full-screen ribbons */
    }
}

/* ============================================================================
 * Fixed-Point Dual-Phase Bilinear Advection Inner Loop (Zero float / Zero trig)
 * ============================================================================ */

static inline void sample_rgb565_q8(const uint16_t *src,
                                    int32_t sx_q8,
                                    int32_t sy_q8,
                                    uint32_t *out_r_q8,
                                    uint32_t *out_g_q8,
                                    uint32_t *out_b_q8)
{
    const int32_t max_q8 = (int32_t)(ORB_RIBBON_CANVAS_W - 1u) << 8;
    if (sx_q8 < 0) sx_q8 = 0;
    else if (sx_q8 > max_q8) sx_q8 = max_q8;
    if (sy_q8 < 0) sy_q8 = 0;
    else if (sy_q8 > max_q8) sy_q8 = max_q8;

    uint32_t x0 = (uint32_t)sx_q8 >> 8;
    uint32_t y0 = (uint32_t)sy_q8 >> 8;
    uint32_t x1 = (x0 + 1u < ORB_RIBBON_CANVAS_W) ? (x0 + 1u) : x0;
    uint32_t y1 = (y0 + 1u < ORB_RIBBON_CANVAS_H) ? (y0 + 1u) : y0;

    uint32_t fx  = (uint32_t)sx_q8 & 0xFFu;
    uint32_t fy  = (uint32_t)sy_q8 & 0xFFu;
    uint32_t ifx = 256u - fx;
    uint32_t ify = 256u - fy;

    /* Guaranteed: w10 + w01 + w11 <= 255 and w00 + w10 + w01 + w11 == 256 */
    uint32_t w10 = (fx  * ify) >> 8;
    uint32_t w01 = (ifx * fy)  >> 8;
    uint32_t w11 = (fx  * fy)  >> 8;
    uint32_t w00 = 256u - w10 - w01 - w11;

    const uint16_t *r0 = src + ((size_t)y0 << 9);
    const uint16_t *r1 = src + ((size_t)y1 << 9);
    uint32_t c00 = r0[x0];
    uint32_t c10 = r0[x1];
    uint32_t c01 = r1[x0];
    uint32_t c11 = r1[x1];

    /* Pack R (bits 20..16) and B (bits 4..0) in one 32-bit word: max 31*256 = 7936 < 65536 */
    uint32_t rb00 = ((c00 & 0xF800u) << 5) | (c00 & 0x001Fu);
    uint32_t rb10 = ((c10 & 0xF800u) << 5) | (c10 & 0x001Fu);
    uint32_t rb01 = ((c01 & 0xF800u) << 5) | (c01 & 0x001Fu);
    uint32_t rb11 = ((c11 & 0xF800u) << 5) | (c11 & 0x001Fu);

    uint32_t rb = rb00 * w00 + rb10 * w10 + rb01 * w01 + rb11 * w11;
    uint32_t g  = (((c00 >> 5) & 0x3Fu) * w00 +
                   ((c10 >> 5) & 0x3Fu) * w10 +
                   ((c01 >> 5) & 0x3Fu) * w01 +
                   ((c11 >> 5) & 0x3Fu) * w11);

    *out_r_q8 = rb >> 16;
    *out_g_q8 = g;
    *out_b_q8 = rb & 0xFFFFu;
}

/* ============================================================================
 * Public API
 * ============================================================================ */

orb_frame_ribbon_t *orb_frame_ribbon_create(void)
{
    orb_frame_ribbon_t *rb = (orb_frame_ribbon_t *)calloc(1, sizeof(orb_frame_ribbon_t));
    if (!rb) return NULL;
    rb->flow_amp_px        = 16.0f;
    rb->cycle_rate_hz      = 0.65f;
    rb->target_interval_ms = 33u;
    return rb;
}

void orb_frame_ribbon_clear(orb_frame_ribbon_t *rb)
{
    if (!rb) return;
    orb_frame_psram_free(rb->pixels);
    rb->pixels = NULL;
    rb->pixel_count = 0;
    rb->pixel_cap = 0;

    orb_frame_psram_free(rb->work_buf);
    rb->work_buf = NULL;

    memset(rb->tile_mask, 0, sizeof(rb->tile_mask));
    rb->tile_count = 0;
    rb->dirty_rect_count = 0;
    rb->dirty_area_px = 0;
    rb->target_interval_ms = 33u;
    rb->phase_q12 = 0;
    rb->phase_rem_num = 0;
    rb->capped = false;
}

void orb_frame_ribbon_destroy(orb_frame_ribbon_t *rb)
{
    if (!rb) return;
    orb_frame_ribbon_clear(rb);
    free(rb);
}

bool orb_frame_ribbon_build(orb_frame_ribbon_t *rb,
                            const uint16_t *src_512,
                            const orb_media_meta_t *meta)
{
    if (!rb) return false;
    if (!src_512 || !meta || !meta->fx.ribbons.on || meta->fx.ribbons.stroke_count == 0u) {
        orb_frame_ribbon_clear(rb);
        return true;
    }

    /* Release previous sparse pixel buffer first to minimize peak PSRAM during rebuild */
    orb_frame_psram_free(rb->pixels);
    rb->pixels = NULL;
    rb->pixel_count = 0;
    rb->pixel_cap = 0;
    memset(rb->tile_mask, 0, sizeof(rb->tile_mask));
    rb->tile_count = 0;
    rb->dirty_rect_count = 0;
    rb->dirty_area_px = 0;
    rb->capped = false;

    rib_build_scratch_t *sc = (rib_build_scratch_t *)orb_frame_psram_calloc(1, sizeof(rib_build_scratch_t));
    if (!sc) {
        orb_frame_ribbon_clear(rb);
        return false;
    }

    uint8_t max_s = meta->fx.ribbons.stroke_count;
    if (max_s > ORB_MEDIA_MAX_STROKES) max_s = ORB_MEDIA_MAX_STROKES;

    float total_stroke_len = 0.0f;
    for (uint8_t s = 0; s < max_s; s++) {
        if (smooth_and_resample_stroke(&meta->fx.ribbons.strokes[s], sc, &sc->strokes[sc->stroke_count])) {
            total_stroke_len += sc->strokes[sc->stroke_count].total_len;
            sc->stroke_count++;
        }
    }

    if (sc->stroke_count == 0u) {
        orb_frame_psram_free(sc);
        orb_frame_ribbon_clear(rb);
        return true;
    }

    /* Compute flow amplitude (14..20 px, default 18 px) & speed (default ~0.65 Hz) */
    float amp = (meta->fx.ribbons.amp > 0.1f) ? (meta->fx.ribbons.amp * 2.25f) : 18.0f;
    rb->flow_amp_px = clampf_val(amp, 14.0f, 22.0f);

    float spd = (meta->fx.ribbons.speed > 0.05f) ? (meta->fx.ribbons.speed * 1.3f) : 0.65f;
    rb->cycle_rate_hz = clampf_val(spd, 0.25f, 2.0f);

    /* Determine cross-section half-width and smoothly auto-narrow if many long strokes
     * would otherwise saturate ORB_RIBBON_MAX_PIXELS so ALL strokes stay complete end-to-end. */
    float base_radius = clampf_val(meta->fx.ribbons.radius > 1.0f ? meta->fx.ribbons.radius : 12.0f, 8.0f, 20.0f);
    float feather     = clampf_val(meta->fx.ribbons.feather >= 0.0f ? meta->fx.ribbons.feather : 1.5f, 0.3f, 2.5f);
    float r_eff       = clampf_val(base_radius * (1.0f + 0.45f * feather), 14.0f, 24.0f);
    float est_pixels  = total_stroke_len * (2.0f * r_eff) + (float)sc->stroke_count * 3.14159f * r_eff * r_eff;
    if (est_pixels > (float)ORB_RIBBON_MAX_PIXELS * 0.90f) {
        float scale = ((float)ORB_RIBBON_MAX_PIXELS * 0.90f) / est_pixels;
        r_eff = clampf_val(r_eff * scale, 7.5f, r_eff);
        rb->capped = true;
    }
    float r_core = r_eff * 0.42f;
    float inv_feather_span = 1.0f / (r_eff - r_core);
    float r_eff2  = r_eff * r_eff;
    float r_core2 = r_core * r_core;

    compute_stroke_bboxes(sc, r_eff);

    uint32_t cand_tiles = mark_candidate_tiles(sc, r_eff, sc->cand_mask);
    if (cand_tiles == 0u) {
        orb_frame_psram_free(sc);
        orb_frame_ribbon_clear(rb);
        return true;
    }

    /* Ensure single 512x512 RGB565 working display buffer (reuse across rebuilds) */
    if (!rb->work_buf) {
        rb->work_buf = (uint16_t *)orb_frame_psram_malloc(
            (size_t)ORB_RIBBON_CANVAS_W * (size_t)ORB_RIBBON_CANVAS_H * sizeof(uint16_t));
        if (!rb->work_buf) {
            orb_frame_psram_free(sc);
            orb_frame_ribbon_clear(rb);
            return false;
        }
    }

    uint32_t cap = cand_tiles * (ORB_RIBBON_TILE_SIZE * ORB_RIBBON_TILE_SIZE);
    if (cap > ORB_RIBBON_MAX_PIXELS) cap = ORB_RIBBON_MAX_PIXELS;

    rb->pixels = (orb_ribbon_px_t *)orb_frame_psram_malloc((size_t)cap * sizeof(orb_ribbon_px_t));
    if (!rb->pixels) {
        orb_frame_psram_free(sc);
        orb_frame_ribbon_clear(rb);
        return false;
    }
    rb->pixel_cap = cap;

    /* Tile-by-tile sparse emission (zero full-screen temporary arrays, cache-friendly scan order) */
    uint32_t emitted = 0;
    uint32_t active_tiles = 0;

    for (uint32_t ty = 0; ty < ORB_RIBBON_TILES_Y && emitted < cap; ty++) {
        uint32_t row_bits = sc->cand_mask[ty];
        while (row_bits != 0u && emitted < cap) {
            uint32_t tx = (uint32_t)ctz32_u(row_bits);
            row_bits &= ~(1u << tx);

            int32_t px0 = (int32_t)(tx * ORB_RIBBON_TILE_SIZE);
            int32_t py0 = (int32_t)(ty * ORB_RIBBON_TILE_SIZE);
            int32_t px1 = px0 + (int32_t)ORB_RIBBON_TILE_SIZE - 1;
            int32_t py1 = py0 + (int32_t)ORB_RIBBON_TILE_SIZE - 1;

            uint32_t n_seg = collect_tile_segments(sc, px0, py0, px1, py1, r_eff);
            if (n_seg == 0u) continue;

            uint32_t tile_start = emitted;

            for (int32_t y = py0; y <= py1 && emitted < cap; y++) {
                float fy = (float)y;
                for (int32_t x = px0; x <= px1 && emitted < cap; x++) {
                    float fx = (float)x;

                    /* Track closest segment independently per stroke so overlapping strokes blend smoothly */
                    uint8_t hit_mask = 0u;

                    for (uint32_t k = 0; k < n_seg; k++) {
                        const rib_tile_seg_t *sg = &sc->tile_segs[k];
                        float apx = fx - sg->x0;
                        float apy = fy - sg->y0;
                        float u = (apx * sg->abx + apy * sg->aby) * sg->inv_ab2;
                        if (u < 0.0f) u = 0.0f;
                        else if (u > 1.0f) u = 1.0f;

                        float dx = apx - sg->abx * u;
                        float dy = apy - sg->aby * u;
                        float d2 = dx * dx + dy * dy;
                        if (d2 >= r_eff2) continue;

                        uint8_t si = sg->stroke_idx;
                        uint8_t bit = (uint8_t)(1u << si);
                        if ((hit_mask & bit) == 0u || d2 < sc->best_d2[si]) {
                            hit_mask |= bit;
                            sc->best_d2[si]  = d2;
                            sc->best_tx[si]  = sg->tx0 + sg->dtx * u;
                            sc->best_ty[si]  = sg->ty0 + sg->dty * u;
                            sc->best_arc[si] = sg->arc0 + sg->darc * u;
                            sc->best_len[si] = sg->total_len;
                        }
                    }

                    if (hit_mask == 0u) continue;

                    float sum_tx = 0.0f;
                    float sum_ty = 0.0f;
                    float max_w  = 0.0f;

                    for (uint8_t s = 0; s < sc->stroke_count; s++) {
                        if ((hit_mask & (uint8_t)(1u << s)) == 0u) continue;
                        float d2 = sc->best_d2[s];
                        float w_rad;
                        if (d2 <= r_core2) {
                            w_rad = 1.0f;
                        } else {
                            float d = sqrtf(d2);
                            float t = (d - r_core) * inv_feather_span;
                            w_rad = 1.0f - smoothstep01(t);
                        }

                        /* Gentle root/tip longitudinal fade so flow enters and dissolves without hard seam */
                        float L = sc->best_len[s];
                        float taper = r_eff * 0.85f;
                        if (taper > L * 0.22f) taper = L * 0.22f;
                        float w_end = 1.0f;
                        if (taper > 1.0f) {
                            float a_pos = sc->best_arc[s];
                            float w_start = smoothstep01(a_pos / taper);
                            float w_stop  = smoothstep01((L - a_pos) / taper);
                            w_end = w_start * w_stop;
                        }

                        float w = w_rad * w_end;
                        if (w <= 0.005f) continue;

                        sum_tx += sc->best_tx[s] * w;
                        sum_ty += sc->best_ty[s] * w;
                        if (w > max_w) max_w = w;
                    }

                    uint32_t alpha_u8 = (uint32_t)lroundf(max_w * 255.0f);
                    if (alpha_u8 < 2u) continue;
                    if (alpha_u8 > 255u) alpha_u8 = 255u;

                    float tlen = sqrtf(sum_tx * sum_tx + sum_ty * sum_ty);
                    if (tlen < 1e-4f) continue;
                    float inv_t = 127.0f / tlen;
                    int32_t qtx = (int32_t)lroundf(sum_tx * inv_t);
                    int32_t qty = (int32_t)lroundf(sum_ty * inv_t);
                    if (qtx < -127) qtx = -127;
                    else if (qtx > 127) qtx = 127;
                    if (qty < -127) qty = -127;
                    else if (qty > 127) qty = 127;

                    orb_ribbon_px_t *dst = &rb->pixels[emitted++];
                    dst->x     = (uint16_t)x;
                    dst->y     = (uint16_t)y;
                    dst->tx    = (int8_t)qtx;
                    dst->ty    = (int8_t)qty;
                    dst->alpha = (uint8_t)alpha_u8;
                    dst->pad   = 0u;
                }
            }

            if (emitted > tile_start) {
                rb->tile_mask[ty] |= (1u << tx);
                active_tiles++;
            }
        }
    }

    if (emitted >= ORB_RIBBON_MAX_PIXELS) {
        rb->capped = true;
    }

    rb->pixel_count = emitted;
    rb->tile_count  = active_tiles;

    if (rb->pixel_count == 0u) {
        orb_frame_psram_free(sc);
        orb_frame_ribbon_clear(rb);
        return true;
    }

    merge_dirty_tiles(rb, sc);
    orb_frame_psram_free(sc);

    /* Seed untouched background pixels once from src_512 and render initial phase */
    memcpy(rb->work_buf, src_512,
           (size_t)ORB_RIBBON_CANVAS_W * (size_t)ORB_RIBBON_CANVAS_H * sizeof(uint16_t));
    rb->phase_q12 = 0u;
    rb->phase_rem_num = 0u;
    (void)orb_frame_ribbon_render_phase(rb, src_512, rb->phase_q12);
    return true;
}

void orb_frame_ribbon_sync_source(orb_frame_ribbon_t *rb, const uint16_t *src_512)
{
    if (!rb || !src_512 || !rb->work_buf || rb->pixel_count == 0u) return;
    memcpy(rb->work_buf, src_512,
           (size_t)ORB_RIBBON_CANVAS_W * (size_t)ORB_RIBBON_CANVAS_H * sizeof(uint16_t));
    (void)orb_frame_ribbon_render_phase(rb, src_512, rb->phase_q12);
}

bool orb_frame_ribbon_render_phase(orb_frame_ribbon_t *rb,
                                   const uint16_t *src_512,
                                   uint32_t phase_q12)
{
    if (!rb || !src_512 || !rb->work_buf || !rb->pixels || rb->pixel_count == 0u) {
        return false;
    }

    uint32_t p0_q12 = phase_q12 & 0xFFFu;
    uint32_t p1_q12 = (p0_q12 + 2048u) & 0xFFFu;

    /* Triangle cross-fade window w0 = 1 - |2 * p0 - 1| in [0..256]:
     *   p0 = 0 (wrap point)    -> w0 = 0   (100% phase 1 at mid-cycle 0.5)
     *   p0 = 0.5 (mid-cycle)   -> w0 = 256 (100% phase 0, hiding phase 1 wrap!) */
    int32_t dist = (int32_t)p0_q12 - 2048;
    if (dist < 0) dist = -dist;
    uint32_t w0 = (uint32_t)(2048 - dist) >> 3;
    uint32_t w1 = 256u - w0;

    /* Precompute Q8 unit-tangent displacement scales ONCE per frame.
     * tx, ty are stored in [-127, 127], so multiply by 128/127 to get exact amplitude. */
    int32_t amp_q8_norm = (int32_t)lroundf(rb->flow_amp_px * (256.0f * 128.0f / 127.0f));
    int32_t scale0_q8   = (int32_t)(((int64_t)amp_q8_norm * (int64_t)p0_q12) >> 12);
    int32_t scale1_q8   = (int32_t)(((int64_t)amp_q8_norm * (int64_t)p1_q12) >> 12);

    const orb_ribbon_px_t *px = rb->pixels;
    uint32_t count = rb->pixel_count;
    uint16_t *dst_buf = rb->work_buf;

    for (uint32_t i = 0; i < count; i++, px++) {
        int32_t bx_q8 = (int32_t)px->x << 8;
        int32_t by_q8 = (int32_t)px->y << 8;

        uint32_t r_flow, g_flow, b_flow;
        if (w0 == 0u) {
            int32_t sx1_q8 = bx_q8 - ((int32_t)px->tx * scale1_q8) / 128;
            int32_t sy1_q8 = by_q8 - ((int32_t)px->ty * scale1_q8) / 128;
            sample_rgb565_q8(src_512, sx1_q8, sy1_q8, &r_flow, &g_flow, &b_flow);
        } else if (w0 == 256u) {
            int32_t sx0_q8 = bx_q8 - ((int32_t)px->tx * scale0_q8) / 128;
            int32_t sy0_q8 = by_q8 - ((int32_t)px->ty * scale0_q8) / 128;
            sample_rgb565_q8(src_512, sx0_q8, sy0_q8, &r_flow, &g_flow, &b_flow);
        } else {
            uint32_t r0, g0, b0, r1, g1, b1;
            int32_t sx0_q8 = bx_q8 - ((int32_t)px->tx * scale0_q8) / 128;
            int32_t sy0_q8 = by_q8 - ((int32_t)px->ty * scale0_q8) / 128;
            int32_t sx1_q8 = bx_q8 - ((int32_t)px->tx * scale1_q8) / 128;
            int32_t sy1_q8 = by_q8 - ((int32_t)px->ty * scale1_q8) / 128;
            sample_rgb565_q8(src_512, sx0_q8, sy0_q8, &r0, &g0, &b0);
            sample_rgb565_q8(src_512, sx1_q8, sy1_q8, &r1, &g1, &b1);
            r_flow = (r0 * w0 + r1 * w1 + 128u) >> 8;
            g_flow = (g0 * w0 + g1 * w1 + 128u) >> 8;
            b_flow = (b0 * w0 + b1 * w1 + 128u) >> 8;
        }

        size_t dst_idx = ((size_t)px->y << 9) | (size_t)px->x;
        uint32_t a = px->alpha;
        uint32_t r_out, g_out, b_out;
        if (a >= 255u) {
            r_out = r_flow;
            g_out = g_flow;
            b_out = b_flow;
        } else {
            uint32_t sp = src_512[dst_idx];
            uint32_t sr = (sp >> 11) << 8;
            uint32_t sg = ((sp >> 5) & 0x3Fu) << 8;
            uint32_t sb = (sp & 0x1Fu) << 8;
            uint32_t ia = 256u - a;
            r_out = (sr * ia + r_flow * a + 128u) >> 8;
            g_out = (sg * ia + g_flow * a + 128u) >> 8;
            b_out = (sb * ia + b_flow * a + 128u) >> 8;
        }

        uint32_t d  = k_bayer4_q8[px->y & 3u][px->x & 3u];
        uint32_t r5 = (r_out + d) >> 8;
        uint32_t g6 = (g_out + d) >> 8;
        uint32_t b5 = (b_out + d) >> 8;
        if (r5 > 31u) r5 = 31u;
        if (g6 > 63u) g6 = 63u;
        if (b5 > 31u) b5 = 31u;
        dst_buf[dst_idx] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
    }

    return true;
}

bool orb_frame_ribbon_step(orb_frame_ribbon_t *rb,
                           const uint16_t *src_512,
                           uint32_t dt_ms)
{
    if (!rb || !src_512 || !rb->work_buf || !rb->pixels || rb->pixel_count == 0u) {
        return false;
    }

    if (dt_ms > 200u) dt_ms = 200u; /* Clamp huge dt jumps (e.g. fast_forward / wake) */
    uint32_t rate_q12_per_s = (uint32_t)lroundf(rb->cycle_rate_hz * 4096.0f);
    uint64_t num = (uint64_t)rb->phase_rem_num + (uint64_t)dt_ms * (uint64_t)rate_q12_per_s;
    uint32_t dp  = (uint32_t)(num / 1000u);
    rb->phase_rem_num = (uint32_t)(num % 1000u);
    rb->phase_q12 = (rb->phase_q12 + dp) & 0xFFFu;

    return orb_frame_ribbon_render_phase(rb, src_512, rb->phase_q12);
}

bool orb_frame_ribbon_is_active(const orb_frame_ribbon_t *rb)
{
    return rb && rb->work_buf != NULL && rb->pixels != NULL && rb->pixel_count > 0u;
}

const uint16_t *orb_frame_ribbon_get_frame(const orb_frame_ribbon_t *rb)
{
    return orb_frame_ribbon_is_active(rb) ? rb->work_buf : NULL;
}

const orb_ribbon_rect_t *orb_frame_ribbon_dirty_rects(const orb_frame_ribbon_t *rb,
                                                      uint32_t *out_count)
{
    if (!rb || !orb_frame_ribbon_is_active(rb)) {
        if (out_count) *out_count = 0u;
        return NULL;
    }
    if (out_count) *out_count = rb->dirty_rect_count;
    return rb->dirty_rects;
}

uint32_t orb_frame_ribbon_target_interval_ms(const orb_frame_ribbon_t *rb)
{
    return rb ? rb->target_interval_ms : 33u;
}

void orb_frame_ribbon_get_stats(const orb_frame_ribbon_t *rb, orb_ribbon_stats_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!rb) return;

    out->pixel_count        = rb->pixel_count;
    out->tile_count         = rb->tile_count;
    out->dirty_rect_count   = rb->dirty_rect_count;
    out->dirty_area_px      = rb->dirty_area_px;
    out->target_interval_ms = rb->target_interval_ms;
    out->capped             = rb->capped;

    size_t bytes = 0;
    if (rb->work_buf) {
        bytes += (size_t)ORB_RIBBON_CANVAS_W * (size_t)ORB_RIBBON_CANVAS_H * sizeof(uint16_t);
    }
    if (rb->pixels) {
        bytes += (size_t)rb->pixel_cap * sizeof(orb_ribbon_px_t);
    }
    out->psram_bytes = bytes;
}
