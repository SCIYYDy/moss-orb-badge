#pragma once

#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file snake_engine.h
 * @brief Circular-arena continuous-steering neon Snake engine & dirty-rect renderer.
 *
 * Conservative 30 FPS budget on ESP32-S3:
 *   - Arena canvas: 404x404 RGB565 (R_arena = 196 px)
 *   - Per-frame dirty rects: only head (~44x44), fading tail tip (~56x56),
 *     and pulsing food (~34x34) are re-composited & invalidated (~13 KB/frame).
 */

#define SNAKE_ARENA_SIZE   404
#define SNAKE_ARENA_CX     (SNAKE_ARENA_SIZE * 0.5f)
#define SNAKE_ARENA_CY     (SNAKE_ARENA_SIZE * 0.5f)
#define SNAKE_ARENA_R      195.0f
#define SNAKE_HEAD_R       7.2f
#define SNAKE_SEG_DS       4.0f
#define SNAKE_MAX_PTS      512

typedef enum {
    SNAKE_EVT_NONE = 0,
    SNAKE_EVT_ATE_FOOD,
    SNAKE_EVT_ATE_BONUS,
    SNAKE_EVT_CRASHED,
} snake_step_event_t;

typedef struct {
    float x;
    float y;
} snake_pt_t;

typedef struct {
    lv_draw_buf_t *fb_buf;
    uint16_t      *bg_pixels;

    /* Path ring buffer: [0]=tail .. [count-1]=head */
    snake_pt_t     pts[SNAKE_MAX_PTS];
    int            pt_count;
    int            target_pts;

    float          head_x;
    float          head_y;
    float          heading_rad;
    float          speed_px_s;
    float          dist_accum;

    /* Normal food */
    float          food_x;
    float          food_y;

    /* Timed bonus fruit */
    bool           bonus_active;
    float          bonus_x;
    float          bonus_y;
    uint32_t       bonus_remain_ms;
    uint32_t       bonus_total_ms;

    int32_t        score;
    int32_t        foods_eaten;
    uint32_t       anim_ms;
    uint32_t       rng_state;

    /* Previous frame dirty rects for clean erasure */
    lv_area_t      prev_tail_box;
    bool           has_prev_tail;
    lv_area_t      prev_bonus_box;
    bool           has_prev_bonus;
} snake_engine_t;

bool snake_engine_init(snake_engine_t *eng);
void snake_engine_deinit(snake_engine_t *eng);
void snake_engine_reset(snake_engine_t *eng, lv_obj_t *img_obj);

/** Advance snake simulation and invalidate only dirty areas on `img_obj`. */
snake_step_event_t snake_engine_step(snake_engine_t *eng,
                                     uint32_t dt_ms,
                                     float tilt_x,
                                     float tilt_y,
                                     bool moving,
                                     lv_obj_t *img_obj);

/** Force-spawn bonus fruit (useful when demo/testing or triggered by food count). */
void snake_engine_spawn_bonus(snake_engine_t *eng);

#ifdef __cplusplus
}
#endif
