#pragma once

#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file snake_engine.h
 * @brief Ultra-fast Nokia monochrome pixel-art Snake engine with tile-level dirty-rect updates.
 *
 * Performance-first design for 466x466 CO5300 40 MHz QSPI AMOLED:
 *   - 16x16 grid, 16x16 px per cell (256x256 playfield) + 6 px monochrome pixel frame
 *     -> compact 268x268 RGB565 framebuffer (~140 KB PSRAM, 0 separate background buffer).
 *   - Even frame origin & 16x16 cell dimensions align with CO5300's 2-px rounder with zero waste.
 *   - Per-step dirty-rect tile update redraws only the 2-4 cells that actually changed
 *     (<= 1,024 px = 0.47% of full 466x466 screen), integer-only rendering (< 0.1 ms CPU).
 *   - 2-step FIFO direction queue prevents dropped rapid turns and strictly blocks 180-deg reversals.
 */

#define SNAKE_GRID_COLS      16
#define SNAKE_GRID_ROWS      16
#define SNAKE_MAX_CELLS      (SNAKE_GRID_COLS * SNAKE_GRID_ROWS) /* 256 */
#define SNAKE_CELL_PX        16
#define SNAKE_FRAME_BORDER   2
#define SNAKE_FRAME_GUTTER   4
#define SNAKE_FRAME_INSET    (SNAKE_FRAME_BORDER + SNAKE_FRAME_GUTTER) /* 6 px */
#define SNAKE_ARENA_SIZE     (SNAKE_GRID_COLS * SNAKE_CELL_PX + 2 * SNAKE_FRAME_INSET) /* 268 px */

#define SNAKE_DIR_QUEUE_CAP  2
#define SNAKE_BASE_STEP_MS   185u
#define SNAKE_MIN_STEP_MS    95u
#define SNAKE_SPEED_DEC_MS   4u
#define SNAKE_FOOD_BLINK_MS  500u
#define SNAKE_MAX_DIRTY_RECTS 6

typedef enum {
    SNAKE_DIR_UP = 0,
    SNAKE_DIR_RIGHT = 1,
    SNAKE_DIR_DOWN = 2,
    SNAKE_DIR_LEFT = 3,
} snake_dir_t;

typedef enum {
    SNAKE_EVT_NONE = 0,
    SNAKE_EVT_MOVED,
    SNAKE_EVT_ATE_FOOD,
    SNAKE_EVT_CRASHED,
    SNAKE_EVT_WON,
} snake_step_event_t;

typedef struct {
    uint8_t x;
    uint8_t y;
} snake_cell_t;

typedef struct {
    int16_t x1;
    int16_t y1;
    int16_t x2;
    int16_t y2;
} snake_rect_t;

typedef struct {
    lv_draw_buf_t *fb_buf;

    /* Ring buffer: tail_idx = tail tip .. head_idx = snake head */
    snake_cell_t   body[SNAKE_MAX_CELLS];
    uint8_t        occupied[SNAKE_MAX_CELLS];
    uint16_t       head_idx;
    uint16_t       tail_idx;
    uint16_t       length;

    snake_dir_t    dir;
    snake_dir_t    dir_queue[SNAKE_DIR_QUEUE_CAP];
    uint8_t        dir_q_len;

    bool           has_food;
    uint8_t        food_x;
    uint8_t        food_y;
    bool           food_blink_on;
    uint32_t       food_blink_accum_ms;

    int32_t        score;
    int32_t        foods_eaten;
    uint32_t       step_interval_ms;
    uint32_t       step_accum_ms;
    uint32_t       rng_state;

    /* Telemetry of dirty rects emitted by the most recent tick/step (local fb_buf coords) */
    snake_rect_t   last_dirty[SNAKE_MAX_DIRTY_RECTS];
    uint8_t        last_dirty_count;
    uint32_t       last_dirty_pixels;
} snake_engine_t;

/** Allocate compact 268x268 RGB565 framebuffer and initialize initial Nokia board state. */
bool snake_engine_init(snake_engine_t *eng);

/** Release framebuffer memory. */
void snake_engine_deinit(snake_engine_t *eng);

/** Reset snake, food, score, speed, and redraw full 268x268 board once. */
void snake_engine_reset(snake_engine_t *eng, lv_obj_t *img_obj);

/**
 * Push a cardinal direction into the 2-step input queue.
 * Rejects duplicates and 180-degree reversals relative to the last queued (or active) direction.
 * Returns true if enqueued, false if rejected or queue full.
 */
bool snake_engine_queue_dir(snake_engine_t *eng, snake_dir_t dir);

/** Execute exactly one discrete grid step immediately (also used by unit tests). */
snake_step_event_t snake_engine_step_cell(snake_engine_t *eng, lv_obj_t *img_obj);

/**
 * Advance simulation timer by `dt_ms`.
 * When `moving == false`, performs zero work and invalidates zero pixels.
 * When `moving == true`, executes at most one grid step per call when due and
 * invalidates only the 2-4 changed 16x16 tiles on `img_obj`.
 */
snake_step_event_t snake_engine_tick(snake_engine_t *eng,
                                     uint32_t dt_ms,
                                     bool moving,
                                     lv_obj_t *img_obj);

/** Read current snake head grid cell. */
snake_cell_t snake_engine_head(const snake_engine_t *eng);

/** Read current snake tail grid cell. */
snake_cell_t snake_engine_tail(const snake_engine_t *eng);

/** Read i-th body cell from tail (0 = tail tip, length-1 = head). */
snake_cell_t snake_engine_segment(const snake_engine_t *eng, uint16_t index_from_tail);

/** Returns true if `a` and `b` are 180-degree opposite cardinal directions. */
static inline bool snake_dir_is_opposite(snake_dir_t a, snake_dir_t b)
{
    return (((unsigned)a ^ (unsigned)b) == 2u);
}

#ifdef __cplusplus
}
#endif
