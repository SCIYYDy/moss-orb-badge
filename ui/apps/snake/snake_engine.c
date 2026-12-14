#include "snake_engine.h"
#include <string.h>

/* Pure monochrome Nokia AMOLED palette (RGB565, zero color noise) */
#define SNAKE_COL_BG        0x0000u /* #000000 pure AMOLED black */
#define SNAKE_COL_GRID_DOT  0x2104u /* #202020 subtle 2x2 matrix dot */
#define SNAKE_COL_TICK      0x4A49u /* #484848 subtle corner ticks */
#define SNAKE_COL_FRAME     0xE71Cu /* #E4E4E0 crisp 2px pixel outer border */
#define SNAKE_COL_TAIL      0xCE59u /* #CCCCCC subtle tapered tail tip */
#define SNAKE_COL_BODY      0xF79Eu /* #F4F4F0 Nokia bright pixel white */
#define SNAKE_COL_HEAD      0xFFFFu /* #FFFFFF pure peak white head */
#define SNAKE_COL_EYE       0x0000u /* #000000 directional pixel eyes / mouth */
#define SNAKE_COL_FOOD      0xFFFFu /* #FFFFFF classic Nokia 3310 cross food */
#define SNAKE_COL_FOOD_CTR  0x528Au /* #505050 gentle 2 Hz center pixel pulse */

static inline uint32_t xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x ? x : 0xCAFEBABEu;
    return *state;
}

static inline uint16_t cell_index(uint8_t x, uint8_t y)
{
    return (uint16_t)((uint16_t)y * SNAKE_GRID_COLS + (uint16_t)x);
}

static void fill_rect_565(uint16_t *fb, uint32_t stride_px,
                          int x, int y, int w, int h, uint16_t color)
{
    if (w <= 0 || h <= 0) return;
    int x2 = x + w - 1;
    int y2 = y + h - 1;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x2 >= SNAKE_ARENA_SIZE) x2 = SNAKE_ARENA_SIZE - 1;
    if (y2 >= SNAKE_ARENA_SIZE) y2 = SNAKE_ARENA_SIZE - 1;
    if (x > x2 || y > y2) return;

    for (int py = y; py <= y2; py++) {
        uint16_t *row = fb + (uint32_t)py * stride_px;
        for (int px = x; px <= x2; px++) {
            row[px] = color;
        }
    }
}

static inline void put_px_565(uint16_t *fb, uint32_t stride_px, int x, int y, uint16_t color)
{
    if (x >= 0 && x < SNAKE_ARENA_SIZE && y >= 0 && y < SNAKE_ARENA_SIZE) {
        fb[(uint32_t)y * stride_px + (uint32_t)x] = color;
    }
}

static void draw_static_frame(snake_engine_t *eng)
{
    if (!eng || !eng->fb_buf) return;
    uint16_t *fb = (uint16_t *)eng->fb_buf->data;
    uint32_t stride_px = eng->fb_buf->header.stride / sizeof(uint16_t);

    /* Clear full 268x268 buffer to true AMOLED black */
    fill_rect_565(fb, stride_px, 0, 0, SNAKE_ARENA_SIZE, SNAKE_ARENA_SIZE, SNAKE_COL_BG);

    /* Crisp 2px pixel outer border */
    fill_rect_565(fb, stride_px, 0, 0, SNAKE_ARENA_SIZE, SNAKE_FRAME_BORDER, SNAKE_COL_FRAME);
    fill_rect_565(fb, stride_px, 0, SNAKE_ARENA_SIZE - SNAKE_FRAME_BORDER,
                  SNAKE_ARENA_SIZE, SNAKE_FRAME_BORDER, SNAKE_COL_FRAME);
    fill_rect_565(fb, stride_px, 0, 0, SNAKE_FRAME_BORDER, SNAKE_ARENA_SIZE, SNAKE_COL_FRAME);
    fill_rect_565(fb, stride_px, SNAKE_ARENA_SIZE - SNAKE_FRAME_BORDER, 0,
                  SNAKE_FRAME_BORDER, SNAKE_ARENA_SIZE, SNAKE_COL_FRAME);

    /* Subtle 1px outer pixel chamfer at the 4 corners for refined hardware feel */
    put_px_565(fb, stride_px, 0, 0, SNAKE_COL_BG);
    put_px_565(fb, stride_px, SNAKE_ARENA_SIZE - 1, 0, SNAKE_COL_BG);
    put_px_565(fb, stride_px, 0, SNAKE_ARENA_SIZE - 1, SNAKE_COL_BG);
    put_px_565(fb, stride_px, SNAKE_ARENA_SIZE - 1, SNAKE_ARENA_SIZE - 1, SNAKE_COL_BG);

    /* Subtle 2x2 inner registration corner ticks inside the 4px gutter */
    fill_rect_565(fb, stride_px, 3, 3, 2, 2, SNAKE_COL_TICK);
    fill_rect_565(fb, stride_px, SNAKE_ARENA_SIZE - 5, 3, 2, 2, SNAKE_COL_TICK);
    fill_rect_565(fb, stride_px, 3, SNAKE_ARENA_SIZE - 5, 2, 2, SNAKE_COL_TICK);
    fill_rect_565(fb, stride_px, SNAKE_ARENA_SIZE - 5, SNAKE_ARENA_SIZE - 5, 2, 2, SNAKE_COL_TICK);
}

static bool head_facing_food(const snake_engine_t *eng, uint8_t hx, uint8_t hy)
{
    if (!eng->has_food) return false;
    int nx = (int)hx;
    int ny = (int)hy;
    switch (eng->dir) {
        case SNAKE_DIR_UP:    ny--; break;
        case SNAKE_DIR_RIGHT: nx++; break;
        case SNAKE_DIR_DOWN:  ny++; break;
        case SNAKE_DIR_LEFT:  nx--; break;
    }
    return (nx == (int)eng->food_x && ny == (int)eng->food_y);
}

static void draw_cell_pixels(const snake_engine_t *eng, uint8_t col, uint8_t row)
{
    if (!eng || !eng->fb_buf) return;
    if (col >= SNAKE_GRID_COLS || row >= SNAKE_GRID_ROWS) return;

    uint16_t *fb = (uint16_t *)eng->fb_buf->data;
    uint32_t stride_px = eng->fb_buf->header.stride / sizeof(uint16_t);
    int ox = SNAKE_FRAME_INSET + (int)col * SNAKE_CELL_PX;
    int oy = SNAKE_FRAME_INSET + (int)row * SNAKE_CELL_PX;

    /* Always start clean with true black */
    fill_rect_565(fb, stride_px, ox, oy, SNAKE_CELL_PX, SNAKE_CELL_PX, SNAKE_COL_BG);

    snake_cell_t head = eng->body[eng->head_idx];
    snake_cell_t tail = eng->body[eng->tail_idx];

    if (eng->length > 0 && col == head.x && row == head.y) {
        /* Nokia pixel head: 14x14 pure white block with chamfered nose & directional 3x3 eyes */
        fill_rect_565(fb, stride_px, ox + 1, oy + 1, 14, 14, SNAKE_COL_HEAD);
        /* 1px back-corner chamfer */
        put_px_565(fb, stride_px, ox + 1, oy + 1, SNAKE_COL_BG);
        put_px_565(fb, stride_px, ox + 14, oy + 1, SNAKE_COL_BG);
        put_px_565(fb, stride_px, ox + 1, oy + 14, SNAKE_COL_BG);
        put_px_565(fb, stride_px, ox + 14, oy + 14, SNAKE_COL_BG);

        bool open_mouth = head_facing_food(eng, col, row);

        switch (eng->dir) {
            case SNAKE_DIR_UP:
                /* Extra nose chamfer at top corners */
                fill_rect_565(fb, stride_px, ox + 1, oy + 1, 2, 2, SNAKE_COL_BG);
                fill_rect_565(fb, stride_px, ox + 13, oy + 1, 2, 2, SNAKE_COL_BG);
                /* Eyes */
                fill_rect_565(fb, stride_px, ox + 3, oy + 4, 3, 3, SNAKE_COL_EYE);
                fill_rect_565(fb, stride_px, ox + 10, oy + 4, 3, 3, SNAKE_COL_EYE);
                if (open_mouth) {
                    fill_rect_565(fb, stride_px, ox + 6, oy + 1, 4, 3, SNAKE_COL_EYE);
                }
                break;

            case SNAKE_DIR_DOWN:
                fill_rect_565(fb, stride_px, ox + 1, oy + 13, 2, 2, SNAKE_COL_BG);
                fill_rect_565(fb, stride_px, ox + 13, oy + 13, 2, 2, SNAKE_COL_BG);
                fill_rect_565(fb, stride_px, ox + 3, oy + 9, 3, 3, SNAKE_COL_EYE);
                fill_rect_565(fb, stride_px, ox + 10, oy + 9, 3, 3, SNAKE_COL_EYE);
                if (open_mouth) {
                    fill_rect_565(fb, stride_px, ox + 6, oy + 12, 4, 3, SNAKE_COL_EYE);
                }
                break;

            case SNAKE_DIR_LEFT:
                fill_rect_565(fb, stride_px, ox + 1, oy + 1, 2, 2, SNAKE_COL_BG);
                fill_rect_565(fb, stride_px, ox + 1, oy + 13, 2, 2, SNAKE_COL_BG);
                fill_rect_565(fb, stride_px, ox + 4, oy + 3, 3, 3, SNAKE_COL_EYE);
                fill_rect_565(fb, stride_px, ox + 4, oy + 10, 3, 3, SNAKE_COL_EYE);
                if (open_mouth) {
                    fill_rect_565(fb, stride_px, ox + 1, oy + 6, 3, 4, SNAKE_COL_EYE);
                }
                break;

            case SNAKE_DIR_RIGHT:
                fill_rect_565(fb, stride_px, ox + 13, oy + 1, 2, 2, SNAKE_COL_BG);
                fill_rect_565(fb, stride_px, ox + 13, oy + 13, 2, 2, SNAKE_COL_BG);
                fill_rect_565(fb, stride_px, ox + 9, oy + 3, 3, 3, SNAKE_COL_EYE);
                fill_rect_565(fb, stride_px, ox + 9, oy + 10, 3, 3, SNAKE_COL_EYE);
                if (open_mouth) {
                    fill_rect_565(fb, stride_px, ox + 12, oy + 6, 3, 4, SNAKE_COL_EYE);
                }
                break;
        }
        return;
    }

    if (eng->length > 1 && col == tail.x && row == tail.y) {
        /* Slightly tapered 10x10 pixel tail tip so direction is instantly legible */
        fill_rect_565(fb, stride_px, ox + 3, oy + 3, 10, 10, SNAKE_COL_TAIL);
        put_px_565(fb, stride_px, ox + 3, oy + 3, SNAKE_COL_BG);
        put_px_565(fb, stride_px, ox + 12, oy + 3, SNAKE_COL_BG);
        put_px_565(fb, stride_px, ox + 3, oy + 12, SNAKE_COL_BG);
        put_px_565(fb, stride_px, ox + 12, oy + 12, SNAKE_COL_BG);
        return;
    }

    if (eng->occupied[cell_index(col, row)] != 0u) {
        /* Classic Nokia solid pixel segment: 14x14 block -> crisp 2px black inter-cell seam */
        fill_rect_565(fb, stride_px, ox + 1, oy + 1, 14, 14, SNAKE_COL_BODY);
        put_px_565(fb, stride_px, ox + 1, oy + 1, SNAKE_COL_BG);
        put_px_565(fb, stride_px, ox + 14, oy + 1, SNAKE_COL_BG);
        put_px_565(fb, stride_px, ox + 1, oy + 14, SNAKE_COL_BG);
        put_px_565(fb, stride_px, ox + 14, oy + 14, SNAKE_COL_BG);
        return;
    }

    if (eng->has_food && col == eng->food_x && row == eng->food_y) {
        /* Iconic Nokia 3310 4-petal cross pixel food */
        fill_rect_565(fb, stride_px, ox + 6, oy + 2, 4, 4, SNAKE_COL_FOOD);  /* Top */
        fill_rect_565(fb, stride_px, ox + 6, oy + 10, 4, 4, SNAKE_COL_FOOD); /* Bottom */
        fill_rect_565(fb, stride_px, ox + 2, oy + 6, 4, 4, SNAKE_COL_FOOD);  /* Left */
        fill_rect_565(fb, stride_px, ox + 10, oy + 6, 4, 4, SNAKE_COL_FOOD); /* Right */
        if (eng->food_blink_on) {
            fill_rect_565(fb, stride_px, ox + 7, oy + 7, 2, 2, SNAKE_COL_FOOD_CTR);
        }
        return;
    }

    /* Empty cell: ultra-subtle 2x2 pixel matrix center dot */
    fill_rect_565(fb, stride_px, ox + 7, oy + 7, 2, 2, SNAKE_COL_GRID_DOT);
}

static void redraw_cell(snake_engine_t *eng, lv_obj_t *img_obj, uint8_t col, uint8_t row)
{
    if (!eng || !eng->fb_buf) return;
    if (col >= SNAKE_GRID_COLS || row >= SNAKE_GRID_ROWS) return;

    draw_cell_pixels(eng, col, row);

    int16_t x1 = (int16_t)(SNAKE_FRAME_INSET + (int)col * SNAKE_CELL_PX);
    int16_t y1 = (int16_t)(SNAKE_FRAME_INSET + (int)row * SNAKE_CELL_PX);
    int16_t x2 = (int16_t)(x1 + SNAKE_CELL_PX - 1);
    int16_t y2 = (int16_t)(y1 + SNAKE_CELL_PX - 1);

    lv_area_t local_a = { .x1 = x1, .y1 = y1, .x2 = x2, .y2 = y2 };
    lv_draw_buf_flush_cache(eng->fb_buf, &local_a);

    if (eng->last_dirty_count < SNAKE_MAX_DIRTY_RECTS) {
        snake_rect_t *r = &eng->last_dirty[eng->last_dirty_count++];
        r->x1 = x1;
        r->y1 = y1;
        r->x2 = x2;
        r->y2 = y2;
    }
    eng->last_dirty_pixels += (uint32_t)(SNAKE_CELL_PX * SNAKE_CELL_PX);

    if (img_obj) {
        lv_area_t obj_coords;
        lv_obj_get_coords(img_obj, &obj_coords);
        lv_area_t scr_a = {
            .x1 = obj_coords.x1 + x1,
            .y1 = obj_coords.y1 + y1,
            .x2 = obj_coords.x1 + x2,
            .y2 = obj_coords.y1 + y2,
        };
        lv_obj_invalidate_area(img_obj, &scr_a);
    }
}

static bool spawn_food_cell(snake_engine_t *eng)
{
    uint16_t free_count = 0;
    for (uint16_t i = 0; i < SNAKE_MAX_CELLS; i++) {
        if (eng->occupied[i] == 0u) {
            free_count++;
        }
    }
    if (free_count == 0u) {
        eng->has_food = false;
        return false;
    }

    uint16_t pick = (uint16_t)(xorshift32(&eng->rng_state) % free_count);
    for (uint16_t i = 0; i < SNAKE_MAX_CELLS; i++) {
        if (eng->occupied[i] == 0u) {
            if (pick == 0u) {
                eng->food_x = (uint8_t)(i % SNAKE_GRID_COLS);
                eng->food_y = (uint8_t)(i / SNAKE_GRID_COLS);
                eng->has_food = true;
                return true;
            }
            pick--;
        }
    }
    eng->has_food = false;
    return false;
}

static uint32_t compute_step_interval(int32_t foods_eaten)
{
    uint32_t dec = (foods_eaten > 0) ? ((uint32_t)foods_eaten * SNAKE_SPEED_DEC_MS) : 0u;
    if (dec >= SNAKE_BASE_STEP_MS - SNAKE_MIN_STEP_MS) {
        return SNAKE_MIN_STEP_MS;
    }
    return SNAKE_BASE_STEP_MS - dec;
}

bool snake_engine_init(snake_engine_t *eng)
{
    if (!eng) return false;
    memset(eng, 0, sizeof(*eng));
    eng->rng_state = 0x5EED1234u;

    eng->fb_buf = lv_draw_buf_create(SNAKE_ARENA_SIZE, SNAKE_ARENA_SIZE, LV_COLOR_FORMAT_RGB565, 0);
    if (!eng->fb_buf) {
        return false;
    }

    snake_engine_reset(eng, NULL);
    return true;
}

void snake_engine_deinit(snake_engine_t *eng)
{
    if (!eng) return;
    if (eng->fb_buf) {
        lv_draw_buf_destroy(eng->fb_buf);
        eng->fb_buf = NULL;
    }
}

void snake_engine_reset(snake_engine_t *eng, lv_obj_t *img_obj)
{
    if (!eng || !eng->fb_buf) return;

    memset(eng->occupied, 0, sizeof(eng->occupied));
    eng->score = 0;
    eng->foods_eaten = 0;
    eng->step_interval_ms = SNAKE_BASE_STEP_MS;
    eng->step_accum_ms = 0;
    eng->dir = SNAKE_DIR_UP;
    eng->dir_q_len = 0;
    eng->food_blink_on = false;
    eng->food_blink_accum_ms = 0;
    eng->last_dirty_count = 0;
    eng->last_dirty_pixels = 0;

    /* Iconic L-shaped Nokia opening posture (length 5, head at (9,9) facing UP) */
    static const snake_cell_t k_init_body[5] = {
        { 7, 11 }, /* tail */
        { 8, 11 },
        { 9, 11 },
        { 9, 10 },
        { 9,  9 }, /* head */
    };
    eng->tail_idx = 0;
    eng->head_idx = 4;
    eng->length   = 5;
    for (uint16_t i = 0; i < 5; i++) {
        eng->body[i] = k_init_body[i];
        eng->occupied[cell_index(k_init_body[i].x, k_init_body[i].y)] = 1u;
    }

    /* Classic opening food in upper-left, cleanly aligned for immediate play */
    eng->has_food = true;
    eng->food_x   = 5;
    eng->food_y   = 9;

    /* Full render occurs ONLY once on init / reset (never during gameplay) */
    draw_static_frame(eng);
    for (uint8_t r = 0; r < SNAKE_GRID_ROWS; r++) {
        for (uint8_t c = 0; c < SNAKE_GRID_COLS; c++) {
            draw_cell_pixels(eng, c, r);
        }
    }
    lv_draw_buf_flush_cache(eng->fb_buf, NULL);
    if (img_obj) {
        lv_obj_invalidate(img_obj);
    }
}

bool snake_engine_queue_dir(snake_engine_t *eng, snake_dir_t dir)
{
    if (!eng) return false;
    if ((unsigned)dir > (unsigned)SNAKE_DIR_LEFT) return false;
    if (eng->dir_q_len >= SNAKE_DIR_QUEUE_CAP) return false;

    snake_dir_t ref = (eng->dir_q_len > 0) ? eng->dir_queue[eng->dir_q_len - 1] : eng->dir;
    if (dir == ref || snake_dir_is_opposite(dir, ref)) {
        return false;
    }

    eng->dir_queue[eng->dir_q_len++] = dir;
    return true;
}

snake_step_event_t snake_engine_step_cell(snake_engine_t *eng, lv_obj_t *img_obj)
{
    if (!eng || !eng->fb_buf || eng->length == 0u) return SNAKE_EVT_NONE;

    eng->last_dirty_count = 0;
    eng->last_dirty_pixels = 0;

    /* Consume next valid buffered turn if queued */
    if (eng->dir_q_len > 0u) {
        snake_dir_t next_dir = eng->dir_queue[0];
        eng->dir_q_len--;
        if (eng->dir_q_len > 0u) {
            eng->dir_queue[0] = eng->dir_queue[1];
        }
        if (!snake_dir_is_opposite(next_dir, eng->dir)) {
            eng->dir = next_dir;
        }
    }

    snake_cell_t old_head = eng->body[eng->head_idx];
    snake_cell_t old_tail = eng->body[eng->tail_idx];

    int nx = (int)old_head.x;
    int ny = (int)old_head.y;
    switch (eng->dir) {
        case SNAKE_DIR_UP:    ny--; break;
        case SNAKE_DIR_RIGHT: nx++; break;
        case SNAKE_DIR_DOWN:  ny++; break;
        case SNAKE_DIR_LEFT:  nx--; break;
    }

    /* 1. Solid pixel-wall collision check */
    if (nx < 0 || nx >= SNAKE_GRID_COLS || ny < 0 || ny >= SNAKE_GRID_ROWS) {
        return SNAKE_EVT_CRASHED;
    }

    uint8_t ux = (uint8_t)nx;
    uint8_t uy = (uint8_t)ny;
    bool will_eat = (eng->has_food && ux == eng->food_x && uy == eng->food_y);

    /* 2. Self-collision check (tail vacates its cell on the same tick when not eating) */
    if (!will_eat) {
        eng->occupied[cell_index(old_tail.x, old_tail.y)] = 0u;
    }
    if (eng->occupied[cell_index(ux, uy)] != 0u) {
        if (!will_eat) {
            eng->occupied[cell_index(old_tail.x, old_tail.y)] = 1u;
        }
        return SNAKE_EVT_CRASHED;
    }

    /* 3. Commit O(1) ring-buffer advance */
    eng->head_idx = (uint16_t)((eng->head_idx + 1u) % SNAKE_MAX_CELLS);
    eng->body[eng->head_idx].x = ux;
    eng->body[eng->head_idx].y = uy;
    eng->occupied[cell_index(ux, uy)] = 1u;

    snake_step_event_t evt = SNAKE_EVT_MOVED;

    if (!will_eat) {
        eng->tail_idx = (uint16_t)((eng->tail_idx + 1u) % SNAKE_MAX_CELLS);
        snake_cell_t new_tail = eng->body[eng->tail_idx];

        /* Erase vacated old tail unless new head just stepped into it (tail-chase) */
        if (old_tail.x != ux || old_tail.y != uy) {
            redraw_cell(eng, img_obj, old_tail.x, old_tail.y);
        }
        /* Re-render new tail tip (tapered block) if distinct from old_head & new_head */
        if (eng->length >= 2u &&
            (new_tail.x != old_head.x || new_tail.y != old_head.y) &&
            (new_tail.x != ux || new_tail.y != uy)) {
            redraw_cell(eng, img_obj, new_tail.x, new_tail.y);
        }
    } else {
        eng->length++;
        eng->foods_eaten++;
        eng->score += 10;
        eng->step_interval_ms = compute_step_interval(eng->foods_eaten);
        eng->food_blink_on = false;
        eng->food_blink_accum_ms = 0;

        if (spawn_food_cell(eng)) {
            redraw_cell(eng, img_obj, eng->food_x, eng->food_y);
            evt = SNAKE_EVT_ATE_FOOD;
        } else {
            evt = SNAKE_EVT_WON;
        }
    }

    /* Convert old head to regular body segment (or tail if length==2) */
    redraw_cell(eng, img_obj, old_head.x, old_head.y);
    /* Draw new directional head */
    redraw_cell(eng, img_obj, ux, uy);

    return evt;
}

snake_step_event_t snake_engine_tick(snake_engine_t *eng,
                                     uint32_t dt_ms,
                                     bool moving,
                                     lv_obj_t *img_obj)
{
    if (!eng || !eng->fb_buf) return SNAKE_EVT_NONE;

    eng->last_dirty_count = 0;
    eng->last_dirty_pixels = 0;

    if (!moving) {
        /* Idle states (READY / PAUSED / OVER): strictly 0 work, 0 dirty rects */
        return SNAKE_EVT_NONE;
    }

    eng->step_accum_ms += dt_ms;
    snake_step_event_t evt = SNAKE_EVT_NONE;
    bool stepped = false;

    if (eng->step_accum_ms >= eng->step_interval_ms) {
        eng->step_accum_ms -= eng->step_interval_ms;
        /* Cap catch-up backlog to avoid teleporting after a long stall */
        if (eng->step_accum_ms >= eng->step_interval_ms) {
            eng->step_accum_ms = 0;
        }
        evt = snake_engine_step_cell(eng, img_obj);
        stepped = true;
    }

    /* Subtle low-frequency food center pulse (2 Hz), single 16x16 cell only */
    if (eng->has_food && evt != SNAKE_EVT_CRASHED && evt != SNAKE_EVT_WON && evt != SNAKE_EVT_ATE_FOOD) {
        eng->food_blink_accum_ms += dt_ms;
        if (eng->food_blink_accum_ms >= SNAKE_FOOD_BLINK_MS) {
            eng->food_blink_accum_ms -= SNAKE_FOOD_BLINK_MS;
            if (eng->food_blink_accum_ms >= SNAKE_FOOD_BLINK_MS) {
                eng->food_blink_accum_ms = 0;
            }
            eng->food_blink_on = !eng->food_blink_on;
            if (!stepped || eng->last_dirty_count < SNAKE_MAX_DIRTY_RECTS) {
                redraw_cell(eng, img_obj, eng->food_x, eng->food_y);
            }
        }
    }

    return evt;
}

snake_cell_t snake_engine_head(const snake_engine_t *eng)
{
    snake_cell_t c = { 0, 0 };
    if (!eng || eng->length == 0u) return c;
    return eng->body[eng->head_idx];
}

snake_cell_t snake_engine_tail(const snake_engine_t *eng)
{
    snake_cell_t c = { 0, 0 };
    if (!eng || eng->length == 0u) return c;
    return eng->body[eng->tail_idx];
}

snake_cell_t snake_engine_segment(const snake_engine_t *eng, uint16_t index_from_tail)
{
    snake_cell_t c = { 0, 0 };
    if (!eng || index_from_tail >= eng->length) return c;
    uint16_t idx = (uint16_t)((eng->tail_idx + index_from_tail) % SNAKE_MAX_CELLS);
    return eng->body[idx];
}
