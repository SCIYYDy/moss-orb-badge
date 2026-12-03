#pragma once

#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file hg_sand.h
 * @brief Cellular automaton sand physics & dirty-rect RGB565 renderer for Hourglass.
 *
 * Conservative 30 FPS budget on ESP32-S3 (240MHz + Octal PSRAM):
 *   - Canvas: 216x240 RGB565 (51,840 px)
 *   - Cell size: 3x3 px -> 72x80 grid (5,760 cells)
 *   - Total sand grains: 640 (fits comfortably in one bulb with room to slosh)
 *   - Dirty tracking: 8 horizontal bands (each 30 px tall), flushing only
 *     changed cell bounding boxes + trickle stream to LVGL.
 */

#define HG_CANVAS_W     216
#define HG_CANVAS_H     240
#define HG_CELL_PX      3
#define HG_GRID_W       (HG_CANVAS_W / HG_CELL_PX) /* 72 */
#define HG_GRID_H       (HG_CANVAS_H / HG_CELL_PX) /* 80 */
#define HG_BAND_ROWS    10                         /* 30 px per band */
#define HG_NUM_BANDS    (HG_GRID_H / HG_BAND_ROWS) /* 8 */
#define HG_TOTAL_GRAINS 640

typedef struct {
    lv_draw_buf_t *fb_buf;
    uint16_t      *bg_pixels;

    uint8_t        grid[HG_GRID_W * HG_GRID_H];
    uint8_t        prev_grid[HG_GRID_W * HG_GRID_H];
    uint8_t        wall_mask[HG_GRID_W * HG_GRID_H];

    /* Continuous golden trickle particles for slow timers (e.g. 25–60 min) */
    bool           trickle_active[3];
    float          trickle_x[3];
    float          trickle_y[3];
    float          trickle_prev_x[3];
    float          trickle_prev_y[3];
    uint32_t       trickle_timer_ms;

    uint32_t       total_grains;
    uint32_t       frame_idx;
    uint32_t       rng_state;
} hg_sand_sim_t;

/** Allocate buffers, pre-render smoked-glass hourglass background, and fill top bulb. */
bool hg_sand_init(hg_sand_sim_t *sim, bool start_in_top);

/** Release allocated draw/background buffers. */
void hg_sand_deinit(hg_sand_sim_t *sim);

/** Reset all grains into top (start_in_top=true) or bottom bulb and redraw full canvas. */
void hg_sand_reset(hg_sand_sim_t *sim, bool start_in_top, lv_obj_t *img_obj);

/**
 * Advance cellular automaton sand physics by one frame.
 *
 * @param sim           Simulation state
 * @param dt_ms         Frame delta in ms
 * @param gx            Normalized lateral gravity (-1.5 .. +1.5, +right)
 * @param gy            Normalized vertical gravity (-1.5 .. +1.5, +down)
 * @param valve_open    True when timer is actively counting down
 * @param src_is_top    True when source bulb is the top bulb
 * @param target_remain_frac Target fraction [0..1] remaining in source bulb
 * @param img_obj       LVGL image displaying sim->fb_buf (only dirty rects invalidated)
 */
void hg_sand_step(hg_sand_sim_t *sim,
                  uint32_t dt_ms,
                  float gx,
                  float gy,
                  bool valve_open,
                  bool src_is_top,
                  float target_remain_frac,
                  lv_obj_t *img_obj);

#ifdef __cplusplus
}
#endif
