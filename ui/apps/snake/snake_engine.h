#pragma once

#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file snake_engine.h
 * @brief Circular-arena 360-deg open-path Nokia monochrome pixel Snake engine.
 *
 * Performance & visual architecture for 466x466 CO5300 40 MHz QSPI AMOLED @ 30 FPS:
 *   - Single 406x406 RGB565 framebuffer (~322 KB PSRAM, zero second bg_pixels copy).
 *   - Centered at even screen origin (30, 30) with 2x2 virtual Nokia pixels
 *     (203x203 blocks) so every local dirty rect naturally satisfies CO5300's
 *     2-px hardware alignment rule with zero rounding waste.
 *   - Pure-integer local dirty-rect renderer: deterministic integer restoration of
 *     the sparse dot matrix, cardinal ticks, and stepped circular pixel ring, plus
 *     AABB-culled pixel-art stamps (zero per-pixel float SDF, zero expf/sqrtf in
 *     pixel loops, zero large stack arrays).
 *   - O(1) power-of-2 ring buffer of equal-arc-length continuous 360-deg body nodes,
 *     supporting both continuous gyroscope tilt and 360-deg touch direction guidance.
 */

#define SNAKE_ARENA_SIZE       406
#define SNAKE_PX               2
#define SNAKE_GRID_N           (SNAKE_ARENA_SIZE / SNAKE_PX)   /* 203 virtual pixels */
#define SNAKE_GCX              (SNAKE_GRID_N / 2)              /* 101 -> phys center 203 */
#define SNAKE_GCY              (SNAKE_GRID_N / 2)              /* 101 -> phys center 203 */
#define SNAKE_ARENA_CX         ((float)(SNAKE_GCX * SNAKE_PX + 1)) /* 203.0f */
#define SNAKE_ARENA_CY         ((float)(SNAKE_GCY * SNAKE_PX + 1)) /* 203.0f */

/* Stepped Nokia circular pixel ring on 2x2 virtual grid:
 * centerline R = 98 vpx (196 px), inner wall ~194 px, outer edge ~198 px
 * (strictly inside ORB_SAFE_RADIUS = 215 px with zero circular bezel clipping). */
#define SNAKE_RING_GR          98
#define SNAKE_RING_R_IN_SQ     9487  /* ceil(97.4^2) -> gapless 1-2 vpx pixel circle */
#define SNAKE_RING_R_OUT_SQ    9722  /* floor(98.6^2) */
#define SNAKE_ARENA_R          196.0f
#define SNAKE_HEAD_R           7.0f
#define SNAKE_PLAY_R           190.0f /* antipodal portal wrap radius (just inside inner ring ~194.8 px) */
#define SNAKE_SEG_DS           4.0f   /* equal arc-length spacing between body nodes */
#define SNAKE_SELF_HIT_R       8.5f
#define SNAKE_FOOD_HIT_R       15.0f
#define SNAKE_NECK_SKIP        8      /* skip ~32 px behind head anchor -> safe sharp turns */

#define SNAKE_MAX_NODES        512    /* power of 2 -> O(1) bitmask ring buffer */
#define SNAKE_NODE_MASK        (SNAKE_MAX_NODES - 1u)
#define SNAKE_INIT_NODES       16
#define SNAKE_GROW_NODES       8

#define SNAKE_BASE_SPEED       92.0f
#define SNAKE_MAX_SPEED        196.0f
#define SNAKE_SPEED_INC        4.5f
#define SNAKE_MAX_TURN_RATE    4.6f   /* rad/s for continuous 360-deg gyro tilt */
#define SNAKE_TOUCH_TURN_RATE  6.2f   /* rad/s for snappy 360-deg touch guidance */
#define SNAKE_TILT_DEADZONE    0.14f
#define SNAKE_FOOD_BLINK_MS    500u
#define SNAKE_MAX_DIRTY_RECTS  8

typedef enum {
    SNAKE_EVT_NONE = 0,
    SNAKE_EVT_MOVED,
    SNAKE_EVT_ATE_FOOD,
    SNAKE_EVT_CRASHED,
} snake_step_event_t;

typedef struct {
    bool  use_angle;      /**< true: steer directly toward target_rad (360-deg touch) */
    float target_rad;     /**< desired heading in radians [-pi, pi] when use_angle == true */
    float turn_rate_rad;  /**< optional turn-rate override (<= 0 uses default) */
    float tilt_x;         /**< continuous tilt X [-1, 1] when use_angle == false */
    float tilt_y;         /**< continuous tilt Y [-1, 1] when use_angle == false */
} snake_steer_t;

typedef struct {
    float    x;
    float    y;
    int16_t  gx;          /**< snapped 2-px virtual grid X [0..SNAKE_GRID_N-1] */
    int16_t  gy;          /**< snapped 2-px virtual grid Y [0..SNAKE_GRID_N-1] */
    uint16_t seq;         /**< immutable birth sequence -> flicker-free dorsal texture */
    uint16_t reserved;
} snake_node_t;

typedef struct {
    int16_t x1;
    int16_t y1;
    int16_t x2;
    int16_t y2;
} snake_rect_t;

typedef struct {
    lv_draw_buf_t *fb_buf;

    /* O(1) ring buffer of frozen equal-arc-length body nodes: tail_idx .. newest */
    snake_node_t   nodes[SNAKE_MAX_NODES];
    uint16_t       tail_idx;
    uint16_t       count;
    uint16_t       target_nodes;
    uint16_t       next_seq;

    /* Live continuous 360-degree snake head */
    float          head_x;
    float          head_y;
    int16_t        head_gx;
    int16_t        head_gy;
    float          heading_rad;
    float          speed_px_s;

    /* Integer virtual-pixel eye & open-mouth offsets derived from heading_rad */
    int8_t         eye1_dx;
    int8_t         eye1_dy;
    int8_t         eye2_dx;
    int8_t         eye2_dy;
    bool           mouth_open;
    int8_t         mouth_dx;
    int8_t         mouth_dy;

    /* Classic Nokia 4-petal cross pixel food */
    bool           has_food;
    float          food_x;
    float          food_y;
    int16_t        food_gx;
    int16_t        food_gy;
    bool           food_blink_on;
    uint32_t       food_blink_accum_ms;

    int32_t        score;
    int32_t        foods_eaten;
    uint32_t       rng_state;

    /* Telemetry of local dirty rects emitted by the most recent step */
    snake_rect_t   last_dirty[SNAKE_MAX_DIRTY_RECTS];
    uint8_t        last_dirty_count;
    uint32_t       last_dirty_pixels;
    bool           last_wrapped;
} snake_engine_t;

/** Allocate single 406x406 RGB565 framebuffer and initialize circular Nokia arena. */
bool snake_engine_init(snake_engine_t *eng);

/** Release framebuffer memory. */
void snake_engine_deinit(snake_engine_t *eng);

/** Reset snake, food, score, speed, and render full circular arena once. */
void snake_engine_reset(snake_engine_t *eng, lv_obj_t *img_obj);

/**
 * Advance continuous 360-degree simulation by `dt_ms` and perform pure-integer
 * local dirty-rect updates on `eng->fb_buf` and `img_obj`.
 * When `moving == false`, performs zero work and invalidates zero pixels.
 */
snake_step_event_t snake_engine_step(snake_engine_t *eng,
                                     uint32_t dt_ms,
                                     const snake_steer_t *steer,
                                     bool moving,
                                     lv_obj_t *img_obj);

/** Read i-th frozen body node from tail (0 = tail tip, count-1 = neck anchor). */
snake_node_t snake_engine_node(const snake_engine_t *eng, uint16_t index_from_tail);

/**
 * Render the entire 406x406 arena into `dst_fb` (RGB565, `stride_px` pixels per row).
 * Enables bit-exact differential verification against incremental dirty-rect updates.
 */
void snake_engine_render_full_to(const snake_engine_t *eng,
                                 uint16_t *dst_fb,
                                 uint32_t stride_px);

/** Wrap angle in radians to [-pi, pi]. */
float snake_wrap_pi(float a);

#ifdef __cplusplus
}
#endif
