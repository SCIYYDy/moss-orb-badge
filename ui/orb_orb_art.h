#pragma once

#include "lvgl.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_orb_art.h
 * @brief One-time procedural bitmap cache for luminous orbs, halos, and gradients.
 *
 * All heavy gradient/SDF/halo shading is computed once at boot into LVGL draw
 * buffers (allocated in PSRAM on ESP32-S3) so runtime rendering performs only
 * fast bitmap blits at 30+ fps with zero per-frame blur overhead.
 */

typedef enum {
    ORB_ART_MOSS = 0,
    ORB_ART_FRAME,
    ORB_ART_HOURGLASS,
    ORB_ART_SNAKE,
    ORB_ART_MEETING,
    ORB_ART_SETTINGS,
    ORB_ART_COUNT
} orb_art_id_t;

#define ORB_HERO_CANVAS_SIZE  264  /**< 192px sphere + 36px radial glow halo each side */
#define ORB_HERO_SPHERE_R     96
#define ORB_PEEK_CANVAS_SIZE  96   /**< 88px soft gradient neighbor sphere + 4px feather */
#define ORB_PEEK_SPHERE_R     44

/** Pre-render all cached orb & accent art buffers (idempotent). */
bool orb_art_init(void);

/** Get pre-rendered 264x264 ARGB8888 hero luminous orb for an app. */
const lv_draw_buf_t *orb_art_get_hero(orb_art_id_t id);

/** Get pre-rendered 96x96 ARGB8888 soft edge-peek sphere for an app. */
const lv_draw_buf_t *orb_art_get_peek(orb_art_id_t id);

/** Get pre-rendered 320x320 ARGB8888 pink/violet ambient glow for MOSS Live. */
const lv_draw_buf_t *orb_art_get_moss_glow(void);

/** Get pre-rendered 466x466 RGB565 sunset mountain artwork for Frame placeholder. */
const lv_draw_buf_t *orb_art_get_frame_sunset(void);

/** Get pre-rendered 260x100 ARGB8888 glowing golden sand mound for Hourglass. */
const lv_draw_buf_t *orb_art_get_hourglass_sand(void);

#ifdef __cplusplus
}
#endif
