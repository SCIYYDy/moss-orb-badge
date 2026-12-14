#include "orb_frame_ribbon.h"
#include "orb_frame_jpeg.h"
#include "orb_theme.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "sdkconfig.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#endif

/* ============================================================================
 * Internal Constants & Compact Types
 * ============================================================================ */

#define RIB_MARGIN_X            ((int32_t)(ORB_RIBBON_CANVAS_W - ORB_SCREEN_W) / 2) /* 23 */
#define RIB_MARGIN_Y            ((int32_t)(ORB_RIBBON_CANVAS_H - ORB_SCREEN_H) / 2) /* 23 */

#define RIB_MAX_CHAIKIN_PTS     160u
#define RIB_MAX_RESAMPLED_PTS   64u
#define RIB_MAX_TILE_SEGS       64u
#define RIB_MAX_RAW_RECTS       384u
#define RIB_RESAMPLE_STEP_PX    16.0f

/* 4-byte compact tile-local active ribbon pixel (40,000 px = only 160 KB PSRAM) */
typedef struct {
    uint8_t lxy;      /**< (ly << 4) | lx inside its 16x16 tile */
    int8_t  tx;       /**< Unit flow tangent X quantized to [-127, +127] */
    int8_t  ty;       /**< Unit flow tangent Y quantized to [-127, +127] */
    uint8_t alpha;    /**< Cross-section + end smoothstep feather weight [1..255] */
} orb_ribbon_px_t;

_Static_assert(sizeof(orb_ribbon_px_t) == 4u, "orb_ribbon_px_t must stay 4 bytes");

/* 8-byte compact tile descriptor */
typedef struct {
    uint8_t  tx;       /**< Tile X (0..31) */
    uint8_t  ty;       /**< Tile Y (0..31) */
    uint8_t  interior; /**< 1 iff all advected bilinear samples stay strictly inside [0..510] */
    uint8_t  pad;
    uint16_t count;    /**< Active pixels inside this tile (1..256) */
    uint16_t pad2;
    uint32_t offset;   /**< Start offset into rb->pixels */
} rib_tile_hdr_t;

struct orb_frame_ribbon {
    uint16_t          *work_buf;      /**< 512x512 RGB565 working frame (PSRAM, NULL when idle) */
    orb_ribbon_px_t   *pixels;        /**< Sparse tile-grouped 4B active pixels (PSRAM, NULL when idle) */
    rib_tile_hdr_t    *tiles;         /**< Active tile descriptors (PSRAM, NULL when idle) */
    uint32_t           pixel_count;
    uint32_t           pixel_cap;
    uint32_t           tile_count;
    uint32_t           tile_cap;

    uint32_t           tile_mask[ORB_RIBBON_TILES_Y]; /**< 32x32 bitmask of active 16x16 tiles */

    orb_ribbon_rect_t  dirty_rects[ORB_RIBBON_MAX_DIRTY_RECTS];
    uint32_t           dirty_rect_count;
    uint32_t           dirty_area_px;
    uint32_t           target_interval_ms;

    float              flow_amp_px;    /**< Displacement amplitude in pixels (14..22 default 18) */
    float              cycle_rate_hz;  /**< Dual-phase cycles/sec (default ~0.65 Hz) */
    uint32_t           phase_q12;      /**< Current flow phase in Q12 [0..4095] */
    uint32_t           phase_rem_num;  /**< Fractional phase accumulator for drift-free stepping */
    bool               capped;
#if defined(ESP_PLATFORM) && CONFIG_PM_ENABLE
    esp_pm_lock_handle_t pm_cpu_lock;  /**< Scoped 240 MHz burst lock (released while idle) */
#endif
};

/* Transient build scratch (~19 KB): prefers fast internal SRAM, freed before build() returns */
typedef struct {
    uint16_t count;
    float    total_len;
    float    taper;
    float    inv_taper;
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
    float    min_x, max_x;
    float    min_y, max_y;
    float    tx0, ty0, dtx, dty;
    float    arc0, darc;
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
    uint8_t           blk_segs[RIB_MAX_TILE_SEGS];
} rib_build_scratch_t;

/* Packed 0x07E0F81Fu rounding & 4x4 Bayer dither offsets:
 *   Q4 rounding = (8 << 21) | (8 << 11) | 8 = 0x01004008u
 *   Q5 dither   = [1..31] (zero drift on solid colors, max G=63*32+31=2047 < 2048) */
#define RIB_PACK_MASK        0x07E0F81Fu
#define RIB_BILINEAR_ROUND4  0x01004008u
#define PACK_D(v) ((((uint32_t)(v)) << 21) | (((uint32_t)(v)) << 11) | ((uint32_t)(v)))

static const uint32_t k_bayer4_p5[4][4] = {
    { PACK_D( 1), PACK_D(17), PACK_D( 5), PACK_D(21) },
    { PACK_D(25), PACK_D( 9), PACK_D(29), PACK_D(13) },
    { PACK_D( 7), PACK_D(23), PACK_D( 3), PACK_D(19) },
    { PACK_D(31), PACK_D(15), PACK_D(27), PACK_D(11) },
};

#undef PACK_D

#if defined(__GNUC__) || defined(__clang__)
#define RIB_NOINLINE __attribute__((noinline))
#else
#define RIB_NOINLINE
#endif

static inline void rib_cpu_boost_enter(orb_frame_ribbon_t *rb)
{
#if defined(ESP_PLATFORM) && CONFIG_PM_ENABLE
    if (rb && rb->pm_cpu_lock) {
        (void)esp_pm_lock_acquire(rb->pm_cpu_lock);
    }
#else
    (void)rb;
#endif
}

static inline void rib_cpu_boost_exit(orb_frame_ribbon_t *rb)
{
#if defined(ESP_PLATFORM) && CONFIG_PM_ENABLE
    if (rb && rb->pm_cpu_lock) {
        (void)esp_pm_lock_release(rb->pm_cpu_lock);
    }
#else
    (void)rb;
#endif
}

static void *rib_fast_sram_calloc(size_t size, size_t min_headroom_bytes)
{
#ifdef ESP_PLATFORM
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (largest >= size + min_headroom_bytes) {
        void *p = heap_caps_calloc(1, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (p) return p;
    }
    return orb_frame_psram_calloc(1, size);
#else
    (void)min_headroom_bytes;
    return calloc(1, size);
#endif
}

static void rib_fast_free(void *p)
{
    if (!p) return;
#ifdef ESP_PLATFORM
    heap_caps_free(p);
#else
    free(p);
#endif
}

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

    /* 3. Compute total arc length */
    float total_len = 0.0f;
    for (uint16_t i = 0; i + 1u < n; i++) {
        float dx = sc->tmp_ax[i + 1u] - sc->tmp_ax[i];
        float dy = sc->tmp_ay[i + 1u] - sc->tmp_ay[i];
        total_len += sqrtf(dx * dx + dy * dy);
    }
    if (total_len < 6.0f) return false;

    /* 4. Uniform arc-length resampling (~16 px step, bounded to RIB_MAX_RESAMPLED_PTS) */
    uint16_t target_segs = (uint16_t)ceilf(total_len / RIB_RESAMPLE_STEP_PX);
    if (target_segs < 2u) target_segs = 2u;
    if (target_segs >= RIB_MAX_RESAMPLED_PTS) target_segs = RIB_MAX_RESAMPLED_PTS - 1u;
    float step = total_len / (float)target_segs;

    out->x[0]   = sc->tmp_ax[0];
    out->y[0]   = sc->tmp_ay[0];
    out->arc[0] = 0.0f;
    uint16_t out_n = 1;

    float accum = 0.0f;
    float next_d = step;
    for (uint16_t i = 0; i + 1u < n && out_n < target_segs; i++) {
        float x0 = sc->tmp_ax[i],      y0 = sc->tmp_ay[i];
        float x1 = sc->tmp_ax[i + 1u], y1 = sc->tmp_ay[i + 1u];
        float seg_dx = x1 - x0;
        float seg_dy = y1 - y0;
        float seg_len = sqrtf(seg_dx * seg_dx + seg_dy * seg_dy);
        if (seg_len < 1e-4f) continue;

        while (accum + seg_len >= next_d && out_n < target_segs) {
            float t = (next_d - accum) / seg_len;
            out->x[out_n]   = x0 + seg_dx * t;
            out->y[out_n]   = y0 + seg_dy * t;
            out->arc[out_n] = next_d;
            out_n++;
            next_d += step;
        }
        accum += seg_len;
    }

    out->x[out_n]   = sc->tmp_ax[n - 1u];
    out->y[out_n]   = sc->tmp_ay[n - 1u];
    out->arc[out_n] = total_len;
    out_n++;

    /* 5. Smooth central-difference unit tangents */
    for (uint16_t i = 0; i < out_n; i++) {
        uint16_t i0 = (i > 0u) ? (i - 1u) : 0u;
        uint16_t i1 = (i + 1u < out_n) ? (i + 1u) : (out_n - 1u);
        float dx = out->x[i1] - out->x[i0];
        float dy = out->y[i1] - out->y[i0];
        float len = sqrtf(dx * dx + dy * dy);
        if (len < 1e-4f) {
            if (i + 1u < out_n) {
                dx = out->x[i + 1u] - out->x[i];
                dy = out->y[i + 1u] - out->y[i];
            } else if (i > 0u) {
                dx = out->x[i] - out->x[i - 1u];
                dy = out->y[i] - out->y[i - 1u];
            }
            len = sqrtf(dx * dx + dy * dy);
        }
        if (len >= 1e-4f) {
            float inv = 1.0f / len;
            out->tx[i] = dx * inv;
            out->ty[i] = dy * inv;
        } else {
            out->tx[i] = 1.0f;
            out->ty[i] = 0.0f;
        }
    }

    out->count     = out_n;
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

        float taper = r_eff * 0.85f;
        if (taper > st->total_len * 0.22f) taper = st->total_len * 0.22f;
        st->taper     = taper;
        st->inv_taper = (taper > 1.0f) ? (1.0f / taper) : 0.0f;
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
            dst->min_x      = min_x - r_eff;
            dst->max_x      = max_x + r_eff;
            dst->min_y      = min_y - r_eff;
            dst->max_y      = max_y + r_eff;
            dst->tx0        = st->tx[i];
            dst->ty0        = st->ty[i];
            dst->dtx        = st->tx[i + 1u] - st->tx[i];
            dst->dty        = st->ty[i + 1u] - st->ty[i];
            dst->arc0       = st->arc[i];
            dst->darc       = st->arc[i + 1u] - st->arc[i];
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
                .x2 = (int16_t)((tx1 + 1u) * ORB_RIBBON_TILE_SIZE - 1u),
                .y2 = (int16_t)((ty1 + 1u) * ORB_RIBBON_TILE_SIZE - 1u),
            };
            if (raw_n < RIB_MAX_RAW_RECTS) {
                sc->raw_rects[raw_n++] = rect;
            } else {
                orb_ribbon_rect_t *last = &sc->raw_rects[raw_n - 1u];
                if (rect.x1 < last->x1) last->x1 = rect.x1;
                if (rect.y1 < last->y1) last->y1 = rect.y1;
                if (rect.x2 > last->x2) last->x2 = rect.x2;
                if (rect.y2 > last->y2) last->y2 = rect.y2;
            }
        }
    }

    /* Greedily merge minimum-waste rectangle pairs until count <= ORB_RIBBON_MAX_DIRTY_RECTS */
    while (raw_n > ORB_RIBBON_MAX_DIRTY_RECTS) {
        uint32_t best_i = 0, best_j = 1;
        uint32_t best_waste = 0xFFFFFFFFu;
        orb_ribbon_rect_t best_u = sc->raw_rects[0];

        for (uint32_t i = 0; i < raw_n; i++) {
            uint32_t ai = rect_area(&sc->raw_rects[i]);
            for (uint32_t j = i + 1u; j < raw_n; j++) {
                orb_ribbon_rect_t u;
                u.x1 = sc->raw_rects[i].x1 < sc->raw_rects[j].x1 ? sc->raw_rects[i].x1 : sc->raw_rects[j].x1;
                u.y1 = sc->raw_rects[i].y1 < sc->raw_rects[j].y1 ? sc->raw_rects[i].y1 : sc->raw_rects[j].y1;
                u.x2 = sc->raw_rects[i].x2 > sc->raw_rects[j].x2 ? sc->raw_rects[i].x2 : sc->raw_rects[j].x2;
                u.y2 = sc->raw_rects[i].y2 > sc->raw_rects[j].y2 ? sc->raw_rects[i].y2 : sc->raw_rects[j].y2;
                uint32_t au = rect_area(&u);
                uint32_t sum_ij = ai + rect_area(&sc->raw_rects[j]);
                uint32_t waste = (au > sum_ij) ? (au - sum_ij) : 0u;
                if (waste < best_waste) {
                    best_waste = waste;
                    best_i = i;
                    best_j = j;
                    best_u = u;
                    if (waste == 0u) break;
                }
            }
            if (best_waste == 0u) break;
        }

        sc->raw_rects[best_i] = best_u;
        sc->raw_rects[best_j] = sc->raw_rects[raw_n - 1u];
        raw_n--;
    }

    uint32_t area_sum = 0;
    for (uint32_t i = 0; i < raw_n; i++) {
        rb->dirty_rects[i] = sc->raw_rects[i];
        area_sum += rect_area(&sc->raw_rects[i]);
    }
    rb->dirty_rect_count = raw_n;
    rb->dirty_area_px    = area_sum;

    /* Adaptive gentle throttle keeping Core 0 touch headroom generous */
    if (area_sum > 62000u || rb->pixel_count > 30000u) {
        rb->target_interval_ms = 50u; /* ~20 fps for very dense strokes */
    } else if (area_sum > 34000u || rb->pixel_count > 20000u) {
        rb->target_interval_ms = 40u; /* ~25 fps for medium-large coverage */
    } else {
        rb->target_interval_ms = 33u; /* ~30 fps for typical 1-2 ribbons */
    }
}

/* ============================================================================
 * Tight, Branchless Packed-32b Dual-Phase Advection Kernels (Zero Float)
 * ============================================================================ */

static inline uint32_t pack_565_gap(uint32_t c)
{
    /* [26..21] = G (6b), [15..11] = R (5b), [4..0] = B (5b) — 5-bit gap above every channel */
    return (c | (c << 16)) & RIB_PACK_MASK;
}

static inline uint16_t unpack_565_gap(uint32_t p)
{
    return (uint16_t)(p | (p >> 16));
}

/* Branchless 4-tap bilinear on 512x512 RGB565 (caller guarantees 0 <= sx,sy <= 510<<8) */
static inline uint32_t sample_512_interior_p4(const uint16_t *src_512,
                                              uint32_t sx_q8,
                                              uint32_t sy_q8)
{
    uint32_t fx  = (sx_q8 >> 4) & 15u;
    uint32_t fy  = (sy_q8 >> 4) & 15u;
    uint32_t w11 = (fx * fy + 8u) >> 4;
    uint32_t w10 = fx - w11;
    uint32_t w01 = fy - w11;
    uint32_t w00 = 16u - fx - fy + w11;

    const uint16_t *p = src_512 + (((sy_q8 & ~0xFFu) << 1) | (sx_q8 >> 8));
    uint32_t acc = pack_565_gap(p[0])   * w00
                 + pack_565_gap(p[1])   * w10
                 + pack_565_gap(p[512]) * w01
                 + pack_565_gap(p[513]) * w11
                 + RIB_BILINEAR_ROUND4;
    return (acc >> 4) & RIB_PACK_MASK;
}

/* Boundary-safe 4-tap bilinear on 512x512 RGB565 for rare edge tiles */
static inline uint32_t sample_512_clamped_p4(const uint16_t *src_512,
                                             int32_t sx_q8,
                                             int32_t sy_q8)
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

    uint32_t fx  = ((uint32_t)sx_q8 >> 4) & 15u;
    uint32_t fy  = ((uint32_t)sy_q8 >> 4) & 15u;
    uint32_t w11 = (fx * fy + 8u) >> 4;
    uint32_t w10 = fx - w11;
    uint32_t w01 = fy - w11;
    uint32_t w00 = 16u - fx - fy + w11;

    const uint16_t *r0 = src_512 + ((size_t)y0 << 9);
    const uint16_t *r1 = src_512 + ((size_t)y1 << 9);
    uint32_t acc = pack_565_gap(r0[x0]) * w00
                 + pack_565_gap(r0[x1]) * w10
                 + pack_565_gap(r1[x0]) * w01
                 + pack_565_gap(r1[x1]) * w11
                 + RIB_BILINEAR_ROUND4;
    return (acc >> 4) & RIB_PACK_MASK;
}

/* Small, noinline hot kernel: 100% interior dual-phase advection (zero bounds checks, fits ICache) */
static RIB_NOINLINE void render_tile_dual_interior(const orb_ribbon_px_t *px,
                                                   uint32_t count,
                                                   uint32_t px0,
                                                   uint32_t py0,
                                                   const uint16_t *src_512,
                                                   uint16_t *dst_buf,
                                                   int32_t scale0_q8,
                                                   int32_t scale1_q8,
                                                   uint32_t w0_5,
                                                   uint32_t w1_5)
{
    const uint32_t px0_q8 = px0 << 8;
    const uint32_t py0_q8 = py0 << 8;
    const uint32_t base_idx = (py0 << 9) | px0;

    for (uint32_t i = 0; i < count; i++, px++) {
        uint32_t lxy = px->lxy;
        uint32_t lx  = lxy & 0x0Fu;
        uint32_t ly  = lxy >> 4;
        int32_t  tx  = (int32_t)px->tx;
        int32_t  ty  = (int32_t)px->ty;
        uint32_t d5  = k_bayer4_p5[ly & 3u][lx & 3u];

        uint32_t bx_q8 = px0_q8 + (lx << 8);
        uint32_t by_q8 = py0_q8 + (ly << 8);

        uint32_t sx0_q8 = (uint32_t)((int32_t)bx_q8 - ((tx * scale0_q8) >> 7));
        uint32_t sy0_q8 = (uint32_t)((int32_t)by_q8 - ((ty * scale0_q8) >> 7));
        uint32_t sx1_q8 = (uint32_t)((int32_t)bx_q8 - ((tx * scale1_q8) >> 7));
        uint32_t sy1_q8 = (uint32_t)((int32_t)by_q8 - ((ty * scale1_q8) >> 7));

        uint32_t p0 = sample_512_interior_p4(src_512, sx0_q8, sy0_q8);
        uint32_t p1 = sample_512_interior_p4(src_512, sx1_q8, sy1_q8);
        uint32_t flow_p = ((p0 * w0_5 + p1 * w1_5 + d5) >> 5) & RIB_PACK_MASK;

        size_t dst_idx = (size_t)(base_idx + (ly << 9) + lx);
        uint32_t a5 = ((uint32_t)px->alpha + 4u) >> 3;
        if (a5 < 32u) {
            uint32_t src_p = pack_565_gap(src_512[dst_idx]);
            flow_p = ((src_p * (32u - a5) + flow_p * a5 + d5) >> 5) & RIB_PACK_MASK;
        }
        dst_buf[dst_idx] = unpack_565_gap(flow_p);
    }
}

/* Single-phase interior fast kernel (when w0_5 == 0 or w0_5 == 32) */
static RIB_NOINLINE void render_tile_single_interior(const orb_ribbon_px_t *px,
                                                     uint32_t count,
                                                     uint32_t px0,
                                                     uint32_t py0,
                                                     const uint16_t *src_512,
                                                     uint16_t *dst_buf,
                                                     int32_t scale_q8)
{
    const uint32_t px0_q8 = px0 << 8;
    const uint32_t py0_q8 = py0 << 8;
    const uint32_t base_idx = (py0 << 9) | px0;

    for (uint32_t i = 0; i < count; i++, px++) {
        uint32_t lxy = px->lxy;
        uint32_t lx  = lxy & 0x0Fu;
        uint32_t ly  = lxy >> 4;
        int32_t  tx  = (int32_t)px->tx;
        int32_t  ty  = (int32_t)px->ty;

        uint32_t sx_q8 = (uint32_t)((int32_t)(px0_q8 + (lx << 8)) - ((tx * scale_q8) >> 7));
        uint32_t sy_q8 = (uint32_t)((int32_t)(py0_q8 + (ly << 8)) - ((ty * scale_q8) >> 7));
        uint32_t flow_p = sample_512_interior_p4(src_512, sx_q8, sy_q8);

        size_t dst_idx = (size_t)(base_idx + (ly << 9) + lx);
        uint32_t a5 = ((uint32_t)px->alpha + 4u) >> 3;
        if (a5 < 32u) {
            uint32_t d5    = k_bayer4_p5[ly & 3u][lx & 3u];
            uint32_t src_p = pack_565_gap(src_512[dst_idx]);
            flow_p = ((src_p * (32u - a5) + flow_p * a5 + d5) >> 5) & RIB_PACK_MASK;
        }
        dst_buf[dst_idx] = unpack_565_gap(flow_p);
    }
}

/* Clamped fallback kernel for rare border tiles near 512x512 canvas edge */
static RIB_NOINLINE void render_tile_clamped(const orb_ribbon_px_t *px,
                                             uint32_t count,
                                             int32_t px0,
                                             int32_t py0,
                                             const uint16_t *src_512,
                                             uint16_t *dst_buf,
                                             int32_t scale0_q8,
                                             int32_t scale1_q8,
                                             uint32_t w0_5,
                                             uint32_t w1_5)
{
    for (uint32_t i = 0; i < count; i++, px++) {
        uint32_t lxy = px->lxy;
        int32_t  x   = px0 + (int32_t)(lxy & 0x0Fu);
        int32_t  y   = py0 + (int32_t)(lxy >> 4);
        uint32_t d5  = k_bayer4_p5[y & 3][x & 3];

        int32_t bx_q8 = x << 8;
        int32_t by_q8 = y << 8;

        uint32_t flow_p;
        if (w0_5 == 0u) {
            flow_p = sample_512_clamped_p4(src_512,
                                           bx_q8 - (((int32_t)px->tx * scale1_q8) >> 7),
                                           by_q8 - (((int32_t)px->ty * scale1_q8) >> 7));
        } else if (w0_5 == 32u) {
            flow_p = sample_512_clamped_p4(src_512,
                                           bx_q8 - (((int32_t)px->tx * scale0_q8) >> 7),
                                           by_q8 - (((int32_t)px->ty * scale0_q8) >> 7));
        } else {
            uint32_t p0 = sample_512_clamped_p4(src_512,
                                                bx_q8 - (((int32_t)px->tx * scale0_q8) >> 7),
                                                by_q8 - (((int32_t)px->ty * scale0_q8) >> 7));
            uint32_t p1 = sample_512_clamped_p4(src_512,
                                                bx_q8 - (((int32_t)px->tx * scale1_q8) >> 7),
                                                by_q8 - (((int32_t)px->ty * scale1_q8) >> 7));
            flow_p = ((p0 * w0_5 + p1 * w1_5 + d5) >> 5) & RIB_PACK_MASK;
        }

        size_t dst_idx = ((size_t)y << 9) | (size_t)x;
        uint32_t a5 = ((uint32_t)px->alpha + 4u) >> 3;
        if (a5 < 32u) {
            uint32_t src_p = pack_565_gap(src_512[dst_idx]);
            flow_p = ((src_p * (32u - a5) + flow_p * a5 + d5) >> 5) & RIB_PACK_MASK;
        }
        dst_buf[dst_idx] = unpack_565_gap(flow_p);
    }
}

/* ============================================================================
 * Public API
 * ============================================================================ */

orb_frame_ribbon_t *orb_frame_ribbon_create(void)
{
    orb_frame_ribbon_t *rb = (orb_frame_ribbon_t *)calloc(1, sizeof(orb_frame_ribbon_t));
    if (!rb) return NULL;
    rb->flow_amp_px        = 18.0f;
    rb->cycle_rate_hz      = 0.65f;
    rb->target_interval_ms = 33u;
#if defined(ESP_PLATFORM) && CONFIG_PM_ENABLE
    (void)esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "orb_ribbon", &rb->pm_cpu_lock);
#endif
    return rb;
}

void orb_frame_ribbon_clear(orb_frame_ribbon_t *rb)
{
    if (!rb) return;
    orb_frame_psram_free(rb->pixels);
    rb->pixels      = NULL;
    rb->pixel_count = 0;
    rb->pixel_cap   = 0;

    orb_frame_psram_free(rb->tiles);
    rb->tiles      = NULL;
    rb->tile_count = 0;
    rb->tile_cap   = 0;

    orb_frame_psram_free(rb->work_buf);
    rb->work_buf = NULL;

    memset(rb->tile_mask, 0, sizeof(rb->tile_mask));
    rb->dirty_rect_count   = 0;
    rb->dirty_area_px      = 0;
    rb->target_interval_ms = 33u;
    rb->phase_q12          = 0;
    rb->phase_rem_num      = 0;
    rb->capped             = false;
}

void orb_frame_ribbon_destroy(orb_frame_ribbon_t *rb)
{
    if (!rb) return;
    orb_frame_ribbon_clear(rb);
#if defined(ESP_PLATFORM) && CONFIG_PM_ENABLE
    if (rb->pm_cpu_lock) {
        (void)esp_pm_lock_delete(rb->pm_cpu_lock);
        rb->pm_cpu_lock = NULL;
    }
#endif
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

    /* Release previous sparse arrays first to minimize peak PSRAM during rebuild */
    orb_frame_psram_free(rb->pixels);
    rb->pixels      = NULL;
    rb->pixel_count = 0;
    rb->pixel_cap   = 0;
    orb_frame_psram_free(rb->tiles);
    rb->tiles      = NULL;
    rb->tile_count = 0;
    rb->tile_cap   = 0;
    memset(rb->tile_mask, 0, sizeof(rb->tile_mask));
    rb->dirty_rect_count = 0;
    rb->dirty_area_px    = 0;
    rb->capped           = false;

    rib_build_scratch_t *sc = (rib_build_scratch_t *)rib_fast_sram_calloc(
        sizeof(rib_build_scratch_t), 20u * 1024u);
    if (!sc) {
        orb_frame_ribbon_clear(rb);
        return false;
    }

    rib_cpu_boost_enter(rb);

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
        rib_cpu_boost_exit(rb);
        rib_fast_free(sc);
        orb_frame_ribbon_clear(rb);
        return true;
    }

    /* Flow amplitude (14..22 px, default 18 px) & speed (default ~0.65 Hz) */
    float amp = (meta->fx.ribbons.amp > 0.1f) ? (meta->fx.ribbons.amp * 2.25f) : 18.0f;
    rb->flow_amp_px = clampf_val(amp, 14.0f, 22.0f);

    float spd = (meta->fx.ribbons.speed > 0.05f) ? (meta->fx.ribbons.speed * 1.3f) : 0.65f;
    rb->cycle_rate_hz = clampf_val(spd, 0.25f, 2.0f);

    /* Cross-section half-width with smooth auto-narrowing inside ORB_RIBBON_MAX_PIXELS */
    float base_radius = clampf_val(meta->fx.ribbons.radius > 1.0f ? meta->fx.ribbons.radius : 12.0f, 8.0f, 20.0f);
    float feather     = clampf_val(meta->fx.ribbons.feather >= 0.0f ? meta->fx.ribbons.feather : 1.5f, 0.3f, 2.5f);
    float r_eff       = clampf_val(base_radius * (1.0f + 0.45f * feather), 14.0f, 24.0f);
    float est_pixels  = total_stroke_len * (2.0f * r_eff) + (float)sc->stroke_count * 3.14159f * r_eff * r_eff;
    if (est_pixels > (float)ORB_RIBBON_MAX_PIXELS * 0.90f) {
        float scale = ((float)ORB_RIBBON_MAX_PIXELS * 0.90f) / est_pixels;
        r_eff = clampf_val(r_eff * scale, 7.5f, r_eff);
        rb->capped = true;
    }
    float r_core      = r_eff * 0.42f;
    float r_eff2      = r_eff * r_eff;
    float r_core2     = r_core * r_core;
    float inv_r2_span = 1.0f / (r_eff2 - r_core2);
    float blk_r2      = (r_eff + 3.0f) * (r_eff + 3.0f); /* 4x4 sub-block coarse reject radius */

    compute_stroke_bboxes(sc, r_eff);

    uint32_t cand_tiles = mark_candidate_tiles(sc, r_eff, sc->cand_mask);
    if (cand_tiles == 0u) {
        rib_cpu_boost_exit(rb);
        rib_fast_free(sc);
        orb_frame_ribbon_clear(rb);
        return true;
    }

    if (!rb->work_buf) {
        rb->work_buf = (uint16_t *)orb_frame_psram_malloc(
            (size_t)ORB_RIBBON_CANVAS_W * (size_t)ORB_RIBBON_CANVAS_H * sizeof(uint16_t));
        if (!rb->work_buf) {
            rib_cpu_boost_exit(rb);
            rib_fast_free(sc);
            orb_frame_ribbon_clear(rb);
            return false;
        }
    }

    uint32_t cap = cand_tiles * (ORB_RIBBON_TILE_SIZE * ORB_RIBBON_TILE_SIZE);
    if (cap > ORB_RIBBON_MAX_PIXELS) cap = ORB_RIBBON_MAX_PIXELS;

    rb->pixels = (orb_ribbon_px_t *)orb_frame_psram_malloc((size_t)cap * sizeof(orb_ribbon_px_t));
    rb->tiles  = (rib_tile_hdr_t *)orb_frame_psram_malloc((size_t)cand_tiles * sizeof(rib_tile_hdr_t));
    if (!rb->pixels || !rb->tiles) {
        rib_cpu_boost_exit(rb);
        rib_fast_free(sc);
        orb_frame_ribbon_clear(rb);
        return false;
    }
    rb->pixel_cap = cap;
    rb->tile_cap  = cand_tiles;

    int32_t safe_margin = (int32_t)ceilf(rb->flow_amp_px) + 2;

    /* Tile-by-tile sparse emission with 4x4 sub-block coarse segment culling */
    uint32_t emitted      = 0;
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

            /* Process each 16x16 tile as sixteen 4x4 sub-blocks for fast segment rejection */
            for (int32_t by = 0; by < (int32_t)ORB_RIBBON_TILE_SIZE && emitted < cap; by += 4) {
                float bcy = (float)(py0 + by) + 1.5f;
                for (int32_t bx = 0; bx < (int32_t)ORB_RIBBON_TILE_SIZE && emitted < cap; bx += 4) {
                    float bcx = (float)(px0 + bx) + 1.5f;

                    uint32_t bseg_n = 0;
                    for (uint32_t k = 0; k < n_seg; k++) {
                        const rib_tile_seg_t *sg = &sc->tile_segs[k];
                        if (bcx + 2.0f < sg->min_x || bcx - 2.0f > sg->max_x ||
                            bcy + 2.0f < sg->min_y || bcy - 2.0f > sg->max_y) {
                            continue;
                        }
                        float apx = bcx - sg->x0;
                        float apy = bcy - sg->y0;
                        float u   = (apx * sg->abx + apy * sg->aby) * sg->inv_ab2;
                        if (u < 0.0f) u = 0.0f;
                        else if (u > 1.0f) u = 1.0f;
                        float dx = apx - sg->abx * u;
                        float dy = apy - sg->aby * u;
                        if (dx * dx + dy * dy <= blk_r2) {
                            sc->blk_segs[bseg_n++] = (uint8_t)k;
                        }
                    }
                    if (bseg_n == 0u) continue;

                    for (int32_t ly = by; ly < by + 4 && emitted < cap; ly++) {
                        float fy = (float)(py0 + ly);
                        for (int32_t lx = bx; lx < bx + 4 && emitted < cap; lx++) {
                            float fx = (float)(px0 + lx);
                            uint8_t hit_mask = 0u;
                            uint8_t first_si = 0u;

                            for (uint32_t bk = 0; bk < bseg_n; bk++) {
                                const rib_tile_seg_t *sg = &sc->tile_segs[sc->blk_segs[bk]];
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
                                    first_si = si;
                                    sc->best_d2[si]  = d2;
                                    sc->best_tx[si]  = sg->tx0 + sg->dtx * u;
                                    sc->best_ty[si]  = sg->ty0 + sg->dty * u;
                                    sc->best_arc[si] = sg->arc0 + sg->darc * u;
                                }
                            }

                            if (hit_mask == 0u) continue;

                            float out_tx, out_ty, max_w;
                            if ((hit_mask & (uint8_t)(hit_mask - 1u)) == 0u) {
                                const rib_poly_t *st = &sc->strokes[first_si];
                                float d2 = sc->best_d2[first_si];
                                float w_rad = (d2 <= r_core2)
                                            ? 1.0f
                                            : (1.0f - smoothstep01((d2 - r_core2) * inv_r2_span));
                                float w_end = 1.0f;
                                if (st->inv_taper > 0.0f) {
                                    float a_pos = sc->best_arc[first_si];
                                    if (a_pos < st->taper) {
                                        w_end *= smoothstep01(a_pos * st->inv_taper);
                                    }
                                    float rem_len = st->total_len - a_pos;
                                    if (rem_len < st->taper) {
                                        w_end *= smoothstep01(rem_len * st->inv_taper);
                                    }
                                }
                                max_w = w_rad * w_end;
                                if (max_w <= 0.005f) continue;
                                out_tx = sc->best_tx[first_si];
                                out_ty = sc->best_ty[first_si];
                            } else {
                                float sum_tx = 0.0f;
                                float sum_ty = 0.0f;
                                max_w = 0.0f;
                                for (uint8_t s = 0; s < sc->stroke_count; s++) {
                                    if ((hit_mask & (uint8_t)(1u << s)) == 0u) continue;
                                    const rib_poly_t *st = &sc->strokes[s];
                                    float d2 = sc->best_d2[s];
                                    float w_rad = (d2 <= r_core2)
                                                ? 1.0f
                                                : (1.0f - smoothstep01((d2 - r_core2) * inv_r2_span));
                                    float w_end = 1.0f;
                                    if (st->inv_taper > 0.0f) {
                                        float a_pos = sc->best_arc[s];
                                        if (a_pos < st->taper) {
                                            w_end *= smoothstep01(a_pos * st->inv_taper);
                                        }
                                        float rem_len = st->total_len - a_pos;
                                        if (rem_len < st->taper) {
                                            w_end *= smoothstep01(rem_len * st->inv_taper);
                                        }
                                    }
                                    float w = w_rad * w_end;
                                    if (w <= 0.005f) continue;
                                    sum_tx += sc->best_tx[s] * w;
                                    sum_ty += sc->best_ty[s] * w;
                                    if (w > max_w) max_w = w;
                                }
                                if (max_w <= 0.005f) continue;
                                float norm = sqrtf(sum_tx * sum_tx + sum_ty * sum_ty);
                                if (norm < 1e-4f) continue;
                                float inv_n = 1.0f / norm;
                                out_tx = sum_tx * inv_n;
                                out_ty = sum_ty * inv_n;
                            }

                            float ftx = out_tx * 127.0f;
                            float fty = out_ty * 127.0f;
                            int32_t qtx = (int32_t)(ftx >= 0.0f ? (ftx + 0.5f) : (ftx - 0.5f));
                            int32_t qty = (int32_t)(fty >= 0.0f ? (fty + 0.5f) : (fty - 0.5f));
                            if (qtx < -127) qtx = -127;
                            else if (qtx > 127) qtx = 127;
                            if (qty < -127) qty = -127;
                            else if (qty > 127) qty = 127;

                            int32_t alpha_u8 = (int32_t)(max_w * 255.0f + 0.5f);
                            if (alpha_u8 < 1) continue;
                            if (alpha_u8 > 255) alpha_u8 = 255;

                            orb_ribbon_px_t *dst = &rb->pixels[emitted++];
                            dst->lxy   = (uint8_t)(((uint32_t)ly << 4) | (uint32_t)lx);
                            dst->tx    = (int8_t)qtx;
                            dst->ty    = (int8_t)qty;
                            dst->alpha = (uint8_t)alpha_u8;
                        }
                    }
                }
            }

            if (emitted > tile_start) {
                rb->tile_mask[ty] |= (1u << tx);
                bool is_interior = (px0 >= safe_margin) &&
                                   (py0 >= safe_margin) &&
                                   (px1 + safe_margin < (int32_t)ORB_RIBBON_CANVAS_W - 1) &&
                                   (py1 + safe_margin < (int32_t)ORB_RIBBON_CANVAS_H - 1);
                rib_tile_hdr_t *th = &rb->tiles[active_tiles++];
                th->tx       = (uint8_t)tx;
                th->ty       = (uint8_t)ty;
                th->interior = is_interior ? 1u : 0u;
                th->pad      = 0u;
                th->count    = (uint16_t)(emitted - tile_start);
                th->pad2     = 0u;
                th->offset   = tile_start;
            }
        }
    }

    if (emitted >= ORB_RIBBON_MAX_PIXELS) {
        rb->capped = true;
    }

    rb->pixel_count = emitted;
    rb->tile_count  = active_tiles;

    if (rb->pixel_count == 0u || rb->tile_count == 0u) {
        rib_cpu_boost_exit(rb);
        rib_fast_free(sc);
        orb_frame_ribbon_clear(rb);
        return true;
    }

    merge_dirty_tiles(rb, sc);
    rib_fast_free(sc);

    /* Seed untouched background pixels once from src_512 and render initial phase */
    memcpy(rb->work_buf, src_512,
           (size_t)ORB_RIBBON_CANVAS_W * (size_t)ORB_RIBBON_CANVAS_H * sizeof(uint16_t));
    rb->phase_q12     = 0u;
    rb->phase_rem_num = 0u;
    rib_cpu_boost_exit(rb);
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
    if (!rb || !src_512 || !rb->work_buf || !rb->pixels || !rb->tiles ||
        rb->pixel_count == 0u || rb->tile_count == 0u) {
        return false;
    }

    uint32_t p0_q12 = phase_q12 & 0xFFFu;
    uint32_t p1_q12 = (p0_q12 + 2048u) & 0xFFFu;

    /* Triangle cross-fade window w0_5 = 1 - |2 * p0 - 1| quantized to [0..32] */
    int32_t dist = (int32_t)p0_q12 - 2048;
    if (dist < 0) dist = -dist;
    uint32_t w0_5 = (uint32_t)(2048 - dist + 32) >> 6;
    if (w0_5 > 32u) w0_5 = 32u;
    uint32_t w1_5 = 32u - w0_5;

    int32_t amp_q8_norm = (int32_t)lroundf(rb->flow_amp_px * (256.0f * 128.0f / 127.0f));
    int32_t scale0_q8   = (int32_t)(((int64_t)amp_q8_norm * (int64_t)p0_q12) >> 12);
    int32_t scale1_q8   = (int32_t)(((int64_t)amp_q8_norm * (int64_t)p1_q12) >> 12);

    rib_cpu_boost_enter(rb);

    const uint32_t n_tiles = rb->tile_count;
    const rib_tile_hdr_t *th = rb->tiles;
    uint16_t *dst_buf = rb->work_buf;

    if (w0_5 == 0u || w0_5 == 32u) {
        int32_t sc_q8 = (w0_5 == 32u) ? scale0_q8 : scale1_q8;
        for (uint32_t ti = 0; ti < n_tiles; ti++, th++) {
            const orb_ribbon_px_t *tpx = rb->pixels + th->offset;
            uint32_t px0 = (uint32_t)th->tx * ORB_RIBBON_TILE_SIZE;
            uint32_t py0 = (uint32_t)th->ty * ORB_RIBBON_TILE_SIZE;
            if (th->interior) {
                render_tile_single_interior(tpx, th->count, px0, py0, src_512, dst_buf, sc_q8);
            } else {
                render_tile_clamped(tpx, th->count, (int32_t)px0, (int32_t)py0,
                                    src_512, dst_buf, scale0_q8, scale1_q8, w0_5, w1_5);
            }
        }
    } else {
        for (uint32_t ti = 0; ti < n_tiles; ti++, th++) {
            const orb_ribbon_px_t *tpx = rb->pixels + th->offset;
            uint32_t px0 = (uint32_t)th->tx * ORB_RIBBON_TILE_SIZE;
            uint32_t py0 = (uint32_t)th->ty * ORB_RIBBON_TILE_SIZE;
            if (th->interior) {
                render_tile_dual_interior(tpx, th->count, px0, py0, src_512, dst_buf,
                                          scale0_q8, scale1_q8, w0_5, w1_5);
            } else {
                render_tile_clamped(tpx, th->count, (int32_t)px0, (int32_t)py0,
                                    src_512, dst_buf, scale0_q8, scale1_q8, w0_5, w1_5);
            }
        }
    }

    rib_cpu_boost_exit(rb);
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
    return rb && rb->work_buf != NULL && rb->pixels != NULL &&
           rb->tiles != NULL && rb->pixel_count > 0u && rb->tile_count > 0u;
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
    if (rb->tiles) {
        bytes += (size_t)rb->tile_cap * sizeof(rib_tile_hdr_t);
    }
    out->psram_bytes = bytes;
}
