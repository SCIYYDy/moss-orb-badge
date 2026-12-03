#pragma once

#include "media/orb_media.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_frame_fx.h
 * @brief Fixed-point / LUT port of frame-motion-demo-v4 motion & FX engine (466x466 RGB565).
 *
 * Layer order (matches frame-motion-demo-v4.html):
 *   1. Parallax + Full-image Wind (field/row) + Hand-drawn Ribbons (single-pass RGB565 warp)
 *   2. Dual-layer scrolling Fog texture (screen blend)
 *   3. Floating Particles (additive blend + parallax)
 *   4. Full-screen Sheen (gyro-tracking + 6s auto sweep; holo/gold/white, additive blend)
 *   5. Optional ribbon stroke overlay (in ribbon-drawing edit mode)
 *
 * Auto-degradation policy (driven by EMA CPU render time):
 *   - Level 0 (full)  : field wind, full ribbons, 2-layer fog, full particles, sheen
 *   - Level 1 (>38ms) : wind field -> row mode, particle count halved
 *   - Level 2 (>46ms) : Level 1 + single-layer fog (fogA only)
 *   - Level 3 (>55ms) : Level 2 + fog disabled (keeps parallax, row wind, ribbons, sheen, 1/2 particles)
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
    uint8_t  degrade_level; /**< 0=full, 1=row+half-particles, 2=1-fog, 3=no-fog */
    uint32_t ribbon_pixels;
    uint32_t frames_rendered;
} orb_frame_fx_stats_t;

typedef struct orb_frame_fx orb_frame_fx_t;

orb_frame_fx_t *orb_frame_fx_create(void);
void            orb_frame_fx_destroy(orb_frame_fx_t *fx);

/** Rebuild hand-drawn ribbon influence zone (call ONLY when strokes or radius change). */
void orb_frame_fx_rebuild_ribbons(orb_frame_fx_t *fx, const orb_media_fx_t *cfg);

/** Reset time / tilt smoothing / particles / auto-degrade state (e.g. on new image load). */
void orb_frame_fx_reset(orb_frame_fx_t *fx);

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
