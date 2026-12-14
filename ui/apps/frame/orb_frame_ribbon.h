#pragma once

#include "media/orb_media.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_frame_ribbon.h
 * @brief Lightweight pure Dual-Phase Flow-Map Advection engine for Electronic Frame.
 *
 * Design principles:
 *  - Pure pixel advection along user-drawn strokes ONLY (zero particles, sparkles,
 *    fog, sheen, or full-screen distortion).
 *  - Zero-copy idle mode: when no ribbon strokes are active, allocates 0 B of
 *    PSRAM working buffers and emits 0 dirty rectangles.
 *  - Strictly bounded PSRAM budget: sparse 4-byte tile-local active pixel table
 *    capped at ORB_RIBBON_MAX_PIXELS (40,000 px = 156.25 KB) + compact tile headers
 *    (<= 12 KB) + single 512x512 RGB565 work buffer (512 KB), tile-by-tile
 *    construction with zero full-screen staging arrays (< 685 KB total steady-state
 *    PSRAM even for 5 cross-screen strokes).
 *  - Dirty-tile invalidation: merges active 16x16 tiles into <= 24 tight
 *    rectangles in 512x512 canvas coordinates for partial `lv_obj_invalidate_area`.
 */

#define ORB_RIBBON_CANVAS_W        ORBM_CANVAS_W
#define ORB_RIBBON_CANVAS_H        ORBM_CANVAS_H
#define ORB_RIBBON_TILE_SIZE       16u
#define ORB_RIBBON_TILES_X         (ORB_RIBBON_CANVAS_W / ORB_RIBBON_TILE_SIZE) /* 32 */
#define ORB_RIBBON_TILES_Y         (ORB_RIBBON_CANVAS_H / ORB_RIBBON_TILE_SIZE) /* 32 */
#define ORB_RIBBON_MAX_PIXELS      40000u
#define ORB_RIBBON_MAX_DIRTY_RECTS 24u
#define ORB_RIBBON_UI_MAX_STROKES  5u

typedef struct {
    int16_t x1;
    int16_t y1;
    int16_t x2;
    int16_t y2;
} orb_ribbon_rect_t;

typedef struct {
    uint32_t pixel_count;       /**< Active sparse ribbon pixels (0..ORB_RIBBON_MAX_PIXELS) */
    uint32_t tile_count;        /**< Active 16x16 tiles */
    uint32_t dirty_rect_count;  /**< Merged dirty rectangles (<= ORB_RIBBON_MAX_DIRTY_RECTS) */
    uint32_t dirty_area_px;     /**< Sum of merged dirty rectangle areas in pixels */
    uint32_t target_interval_ms;/**< Recommended adaptive frame interval (33..50 ms) */
    size_t   psram_bytes;       /**< Current steady-state PSRAM allocation in bytes */
    bool     capped;            /**< True if auto-narrowing or pixel cap was triggered */
} orb_ribbon_stats_t;

typedef struct orb_frame_ribbon orb_frame_ribbon_t;

/** Allocate ribbon engine handle (no PSRAM working buffers until strokes are built). */
orb_frame_ribbon_t *orb_frame_ribbon_create(void);

/** Destroy ribbon engine and release all PSRAM/heap buffers. */
void orb_frame_ribbon_destroy(orb_frame_ribbon_t *rb);

/** Release all active ribbon data and work buffer, returning to 0 B PSRAM idle state. */
void orb_frame_ribbon_clear(orb_frame_ribbon_t *rb);

/**
 * Build sparse flow field from metadata strokes (in canonical 466x466 coordinates)
 * and seed the 512x512 RGB565 working buffer from `src_512`.
 *
 * If `meta` has 0 valid strokes (or `!meta->fx.ribbons.on`), calls `orb_frame_ribbon_clear()`
 * and returns true with `orb_frame_ribbon_is_active(rb) == false`.
 *
 * Returns false only on allocation failure (OOM), in which case the engine is left
 * cleanly cleared with 0 leaks.
 */
bool orb_frame_ribbon_build(orb_frame_ribbon_t *rb,
                            const uint16_t *src_512,
                            const orb_media_meta_t *meta);

/**
 * Refresh the untouched background pixels in `work_buf` from a new `src_512`
 * while keeping existing compiled ribbon geometry (no-op if inactive).
 */
void orb_frame_ribbon_sync_source(orb_frame_ribbon_t *rb, const uint16_t *src_512);

/**
 * Advance flow clock by `dt_ms` and render sparse ribbon pixels from `src_512`
 * into the internal 512x512 working buffer.
 *
 * Returns true if active pixels were updated and dirty rectangles should be
 * invalidated; false if inactive or `src_512 == NULL`.
 */
bool orb_frame_ribbon_step(orb_frame_ribbon_t *rb,
                           const uint16_t *src_512,
                           uint32_t dt_ms);

/**
 * Render sparse ribbon pixels at an explicit phase `phase_q12` in `[0, 4095]`
 * (deterministic helper for unit tests and first-frame seeding).
 */
bool orb_frame_ribbon_render_phase(orb_frame_ribbon_t *rb,
                                   const uint16_t *src_512,
                                   uint32_t phase_q12);

/** True iff >= 1 ribbon pixel is active and `work_buf` is valid. */
bool orb_frame_ribbon_is_active(const orb_frame_ribbon_t *rb);

/** Get 512x512 RGB565 working display buffer (NULL when inactive). */
const uint16_t *orb_frame_ribbon_get_frame(const orb_frame_ribbon_t *rb);

/** Get merged dirty rectangles in 512x512 canvas coordinates (inclusive [x1..x2, y1..y2]). */
const orb_ribbon_rect_t *orb_frame_ribbon_dirty_rects(const orb_frame_ribbon_t *rb,
                                                      uint32_t *out_count);

/** Get recommended adaptive tick interval in ms (33, 40, or 50 ms) for Core 0 headroom. */
uint32_t orb_frame_ribbon_target_interval_ms(const orb_frame_ribbon_t *rb);

/** Inspect active ribbon metrics & PSRAM footprint. */
void orb_frame_ribbon_get_stats(const orb_frame_ribbon_t *rb, orb_ribbon_stats_t *out);

#ifdef __cplusplus
}
#endif
