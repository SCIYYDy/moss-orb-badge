#pragma once

#include "media/orb_media.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_frame_fx.h
 * @brief Fixed-point / LUT port of frame-motion-demo-v5 motion & FX engine (466x466 RGB565).
 *
 * Layer order (matches frame-motion-demo-v5.html):
 *   1. Parallax + Optional Full-image Wind (default OFF) + Hand-drawn Ribbons v5
 *      (Chaikin smooth + smootherstep + interpolated tangent normals + 2-pass box blur
 *       + RGB565 bilinear sampling inside ribbon zone, fast memcpy outside)
 *   2. Dual-layer scrolling Fog texture (dithered screen blend)
 *   3. Floating Particles (dithered additive blend + parallax)
 *   4. Full-screen Sheen (gyro-tracking + 6s auto sweep; holo/gold/white, dithered additive blend)
 *   5. Optional ribbon stroke overlay (in ribbon-drawing edit mode)
 *
 * Auto-degradation policy (driven by EMA CPU render time):
 *   - Level 0 (full)  : full wind (if enabled), v5 ribbons, 2-layer fog, full particles, sheen
 *   - Level 1 (>38ms) : wind field -> row mode, particle count halved
 *   - Level 2 (>46ms) : Level 1 + single-layer fog (fogA only)
 *   - Level 3 (>55ms) : Level 2 + fog disabled (keeps parallax, ribbons, sheen, 1/2 particles)
 */

typedef struct {
    uint32_t wind_us;
    uint32_t ribbon_us;
    uint32_t warp_us;
    uint32_t fog_us;
    uint32_t particles_us;
    uint32_t sheen_us;
    uint32_t total_us;
    uint32_t avg_total_us;
    uint32_t ribbon_rebuild_us;     /**< Total CPU time of last ribbon influence zone rebuild */
    uint32_t ribbon_rebuild_chunks; /**< Number of chunked steps taken by last rebuild */
    uint8_t  degrade_level;         /**< 0=full, 1=row+half-particles, 2=1-fog, 3=no-fog */
    uint32_t ribbon_pixels;
    uint32_t frames_rendered;
} orb_frame_fx_stats_t;

typedef struct orb_frame_fx orb_frame_fx_t;

orb_frame_fx_t *orb_frame_fx_create(void);
void            orb_frame_fx_destroy(orb_frame_fx_t *fx);

/** Rebuild hand-drawn ribbon influence zone synchronously (e.g. on initial image load). */
void orb_frame_fx_rebuild_ribbons(orb_frame_fx_t *fx, const orb_media_fx_t *cfg);

/**
 * Start a non-blocking chunked v5 ribbon influence zone rebuild.
 * Keeps the previous influence zone active until orb_frame_fx_rebuild_step() completes.
 */
void orb_frame_fx_rebuild_ribbons_async(orb_frame_fx_t *fx, const orb_media_fx_t *cfg);

/**
 * Advance an in-flight chunked ribbon rebuild by up to `budget_us` microseconds.
 * Returns true if the rebuild finished and swapped in the new influence zone on this call.
 */
bool orb_frame_fx_rebuild_step(orb_frame_fx_t *fx, uint32_t budget_us);

/** Query whether a chunked ribbon rebuild is currently in progress. */
bool orb_frame_fx_is_rebuilding(const orb_frame_fx_t *fx);

/** Reset time / tilt smoothing / particles / auto-degrade state (e.g. on new image load). */
void orb_frame_fx_reset(orb_frame_fx_t *fx);

/** Set smooth AMOLED burn-in pixel shift offset in source pixels (clamped to [-12, +12]). */
void orb_frame_fx_set_burnin_offset(orb_frame_fx_t *fx, float dx_px, float dy_px);

/**
 * Render one 466x466 RGB565 frame from 512x512 RGB565 source `src_512` into `dst_466`.
 * `dst_stride_px` is the row stride of `dst_466` in uint16_t pixels (typically 466).
 * If `draw_strokes_overlay` is true, renders ribbon strokes + root/tip markers on top.
 * If `active_stroke != NULL`, also draws the in-progress finger stroke live.
 */
void orb_frame_fx_render(orb_frame_fx_t *fx,
                         const uint16_t *src_512,
                         uint16_t *dst_466,
                         uint32_t dst_stride_px,
                         const orb_media_fx_t *cfg,
                         uint32_t dt_ms,
                         float imu_tilt_x,
                         float imu_tilt_y,
                         bool draw_strokes_overlay,
                         const orb_media_stroke_t *active_stroke);

/** Retrieve latest per-stage CPU timing & degradation stats. */
void orb_frame_fx_get_stats(const orb_frame_fx_t *fx, orb_frame_fx_stats_t *out);

#ifdef __cplusplus
}
#endif
