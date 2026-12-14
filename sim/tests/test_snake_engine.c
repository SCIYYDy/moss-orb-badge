#include "orb_test.h"
#include "lvgl.h"
#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_platform.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "apps/snake/snake_engine.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const orb_app_desc_t g_orb_app_snake;

/* ---- Deterministic LVGL + Platform Test Harness ---- */

#define TEST_W ORB_SCREEN_W
#define TEST_H ORB_SCREEN_H

static uint16_t      s_draw_buf[TEST_W * 20];
static lv_display_t *s_disp          = NULL;
static lv_indev_t   *s_indev         = NULL;
static uint32_t      s_now_ms        = 1000u;
static bool          s_back_enabled  = true;
static bool          s_ptr_pressed   = false;
static int32_t       s_ptr_x         = TEST_W / 2;
static int32_t       s_ptr_y         = TEST_H / 2;
static int32_t       s_kv_best       = 0;
static bool          s_kv_has_best   = false;
static int           s_kv_write_cnt  = 0;
static orb_imu_state_t s_imu_state;

static uint32_t      s_disp_inv_rects = 0;
static uint64_t      s_disp_inv_px    = 0;

static void disp_flush_dummy(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    (void)area;
    (void)px_map;
    lv_display_flush_ready(disp);
}

static void disp_inv_cb(lv_event_t *e)
{
    lv_area_t *a = (lv_area_t *)lv_event_get_param(e);
    if (a && a->x2 >= a->x1 && a->y2 >= a->y1) {
        s_disp_inv_rects++;
        s_disp_inv_px += (uint64_t)(a->x2 - a->x1 + 1) * (uint64_t)(a->y2 - a->y1 + 1);
    }
}

static void ptr_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point.x = s_ptr_x;
    data->point.y = s_ptr_y;
    data->state = s_ptr_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static uint32_t test_tick_cb(void) { return s_now_ms; }

/* ---- Platform / App / Feedback Stubs ---- */

bool orb_platform_imu_read(orb_imu_data_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->az = 1.0f;
    out->valid = true;
    return true;
}

bool orb_platform_btn_poll(orb_btn_event_t *out) { (void)out; return false; }
void orb_platform_play_sound(orb_sound_id_t sound) { (void)sound; }
void orb_platform_play_tone(uint32_t freq_hz, uint32_t duration_ms) { (void)freq_hz; (void)duration_ms; }
uint32_t orb_platform_uptime_ms(void) { return s_now_ms; }
bool orb_platform_wall_time(orb_wall_time_t *out) { (void)out; return false; }

bool orb_platform_kv_get_i32(const char *key, int32_t *out_val)
{
    if (key && strcmp(key, "snake_best") == 0 && s_kv_has_best && out_val) {
        *out_val = s_kv_best;
        return true;
    }
    return false;
}

bool orb_platform_kv_set_i32(const char *key, int32_t val)
{
    if (key && strcmp(key, "snake_best") == 0) {
        s_kv_best = val;
        s_kv_has_best = true;
        s_kv_write_cnt++;
        return true;
    }
    return false;
}

bool orb_platform_kv_get_str(const char *key, char *out_buf, size_t buf_len)
{
    (void)key; (void)out_buf; (void)buf_len;
    return false;
}

bool orb_platform_kv_set_str(const char *key, const char *val)
{
    (void)key; (void)val;
    return true;
}

bool orb_platform_power_read(orb_power_status_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    return true;
}

void orb_platform_set_brightness(uint8_t percent) { (void)percent; }
void orb_platform_display_sleep(bool sleep) { (void)sleep; }
void orb_platform_request_power_off(void) {}
void orb_platform_enter_light_sleep(void) {}

void orb_app_set_back_gesture_enabled(bool enabled) { s_back_enabled = enabled; }
bool orb_app_is_back_gesture_enabled(void) { return s_back_enabled; }
const orb_imu_state_t *orb_app_get_imu_state(void) { return &s_imu_state; }

void orb_feedback(orb_feedback_type_t type, lv_obj_t *target)
{
    (void)type;
    /* Verify Snake never passes heavy widget animation targets */
    ORB_TEST_CHECK(target == NULL);
}

static void init_lvgl_once(void)
{
    if (s_disp) return;
    lv_init();
    lv_tick_set_cb(test_tick_cb);

    s_disp = lv_display_create(TEST_W, TEST_H);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(s_disp, disp_flush_dummy);
    lv_display_set_buffers(s_disp, s_draw_buf, NULL, sizeof(s_draw_buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_add_event_cb(s_disp, disp_inv_cb, LV_EVENT_INVALIDATE_AREA, NULL);

    s_indev = lv_indev_create();
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, ptr_read_cb);
    lv_indev_set_display(s_indev, s_disp);

    orb_power_init(lv_screen_active());
}

static void pump_lvgl(uint32_t step_ms)
{
    s_now_ms += step_ms;
    lv_timer_handler();
}

static uint16_t count_occupied(const snake_engine_t *eng)
{
    uint16_t n = 0;
    for (uint16_t i = 0; i < SNAKE_MAX_CELLS; i++) {
        if (eng->occupied[i]) n++;
    }
    return n;
}

/* ---- Test 1: Direction 2-Step Queue & Anti-180 Reversal ---- */

static void test_dir_queue_and_anti_180(void)
{
    snake_engine_t eng;
    ORB_TEST_CHECK(snake_engine_init(&eng));
    ORB_TEST_EQ_INT((int)eng.dir, (int)SNAKE_DIR_UP);
    ORB_TEST_EQ_INT((int)eng.length, 5);
    ORB_TEST_EQ_INT((int)count_occupied(&eng), 5);

    /* Reject duplicate & direct 180-deg reversal */
    ORB_TEST_CHECK(!snake_engine_queue_dir(&eng, SNAKE_DIR_UP));
    ORB_TEST_CHECK(!snake_engine_queue_dir(&eng, SNAKE_DIR_DOWN));
    ORB_TEST_EQ_INT((int)eng.dir_q_len, 0);

    /* Rapid 2-step combo: UP -> RIGHT -> DOWN */
    ORB_TEST_CHECK(snake_engine_queue_dir(&eng, SNAKE_DIR_RIGHT));
    ORB_TEST_EQ_INT((int)eng.dir_q_len, 1);

    /* Reject 180-deg opposite of queued RIGHT (LEFT) and duplicate RIGHT */
    ORB_TEST_CHECK(!snake_engine_queue_dir(&eng, SNAKE_DIR_LEFT));
    ORB_TEST_CHECK(!snake_engine_queue_dir(&eng, SNAKE_DIR_RIGHT));
    ORB_TEST_EQ_INT((int)eng.dir_q_len, 1);

    /* Queue valid second step DOWN (90 deg from RIGHT) */
    ORB_TEST_CHECK(snake_engine_queue_dir(&eng, SNAKE_DIR_DOWN));
    ORB_TEST_EQ_INT((int)eng.dir_q_len, 2);

    /* Queue full (cap=2): reject third turn without clobbering */
    ORB_TEST_CHECK(!snake_engine_queue_dir(&eng, SNAKE_DIR_LEFT));
    ORB_TEST_EQ_INT((int)eng.dir_q_len, 2);

    /* Step 1 executes RIGHT */
    snake_cell_t h0 = snake_engine_head(&eng);
    ORB_TEST_EQ_INT((int)snake_engine_step_cell(&eng, NULL), (int)SNAKE_EVT_MOVED);
    ORB_TEST_EQ_INT((int)eng.dir, (int)SNAKE_DIR_RIGHT);
    ORB_TEST_EQ_INT((int)eng.dir_q_len, 1);
    snake_cell_t h1 = snake_engine_head(&eng);
    ORB_TEST_EQ_INT((int)h1.x, (int)h0.x + 1);
    ORB_TEST_EQ_INT((int)h1.y, (int)h0.y);

    /* Step 2 executes DOWN */
    ORB_TEST_EQ_INT((int)snake_engine_step_cell(&eng, NULL), (int)SNAKE_EVT_MOVED);
    ORB_TEST_EQ_INT((int)eng.dir, (int)SNAKE_DIR_DOWN);
    ORB_TEST_EQ_INT((int)eng.dir_q_len, 0);
    snake_cell_t h2 = snake_engine_head(&eng);
    ORB_TEST_EQ_INT((int)h2.x, (int)h1.x);
    ORB_TEST_EQ_INT((int)h2.y, (int)h1.y + 1);
    ORB_TEST_EQ_INT((int)count_occupied(&eng), (int)eng.length);

    snake_engine_deinit(&eng);
}

/* ---- Test 2: Eating Food, Growth, Speed Curve & Unoccupied Food Spawn ---- */

static void test_eat_growth_speed_and_spawn(void)
{
    snake_engine_t eng;
    ORB_TEST_CHECK(snake_engine_init(&eng));
    ORB_TEST_EQ_INT((int)eng.step_interval_ms, (int)SNAKE_BASE_STEP_MS);

    /* Place food directly above initial head (9, 9) -> (9, 8) */
    eng.food_x = 9;
    eng.food_y = 8;
    eng.has_food = true;

    snake_cell_t old_tail = snake_engine_tail(&eng);
    ORB_TEST_EQ_INT((int)snake_engine_step_cell(&eng, NULL), (int)SNAKE_EVT_ATE_FOOD);
    ORB_TEST_EQ_INT((int)eng.score, 10);
    ORB_TEST_EQ_INT((int)eng.foods_eaten, 1);
    ORB_TEST_EQ_INT((int)eng.length, 6);
    ORB_TEST_EQ_INT((int)count_occupied(&eng), 6);
    ORB_TEST_EQ_INT((int)eng.step_interval_ms, (int)(SNAKE_BASE_STEP_MS - SNAKE_SPEED_DEC_MS));
    /* Tail must not have advanced on eat */
    snake_cell_t new_tail = snake_engine_tail(&eng);
    ORB_TEST_EQ_INT((int)new_tail.x, (int)old_tail.x);
    ORB_TEST_EQ_INT((int)new_tail.y, (int)old_tail.y);
    /* Newly spawned food must be in bounds and not occupied */
    ORB_TEST_CHECK(eng.has_food);
    ORB_TEST_CHECK(eng.food_x < SNAKE_GRID_COLS && eng.food_y < SNAKE_GRID_ROWS);
    ORB_TEST_EQ_INT((int)eng.occupied[eng.food_y * SNAKE_GRID_COLS + eng.food_x], 0);
    /* Dirty rect count on eat must be 3 cells (new food, old head, new head) = 768 px */
    ORB_TEST_EQ_INT((int)eng.last_dirty_count, 3);
    ORB_TEST_EQ_INT((int)eng.last_dirty_pixels, 3 * SNAKE_CELL_PX * SNAKE_CELL_PX);

    /* Eat 30 times in a row by teleporting food ahead and looping safely around center */
    snake_engine_reset(&eng, NULL);
    for (int i = 0; i < 30; i++) {
        snake_cell_t h = snake_engine_head(&eng);
        static const int dx[4] = { 0, 1, 0, -1 };
        static const int dy[4] = { -1, 0, 1, 0 };
        bool stepped = false;
        for (int d = 0; d < 4; d++) {
            snake_dir_t cand = (snake_dir_t)d;
            if (snake_dir_is_opposite(cand, eng.dir)) continue;
            int nx = (int)h.x + dx[d];
            int ny = (int)h.y + dy[d];
            if (nx < 0 || nx >= SNAKE_GRID_COLS || ny < 0 || ny >= SNAKE_GRID_ROWS) continue;
            if (eng.occupied[ny * SNAKE_GRID_COLS + nx]) continue;
            eng.dir_q_len = 0;
            if (cand != eng.dir) ORB_TEST_CHECK(snake_engine_queue_dir(&eng, cand));
            eng.food_x = (uint8_t)nx;
            eng.food_y = (uint8_t)ny;
            eng.has_food = true;
            ORB_TEST_EQ_INT((int)snake_engine_step_cell(&eng, NULL), (int)SNAKE_EVT_ATE_FOOD);
            ORB_TEST_CHECK(eng.has_food);
            ORB_TEST_CHECK(eng.food_x < SNAKE_GRID_COLS && eng.food_y < SNAKE_GRID_ROWS);
            ORB_TEST_EQ_INT((int)eng.occupied[eng.food_y * SNAKE_GRID_COLS + eng.food_x], 0);
            stepped = true;
            break;
        }
        ORB_TEST_CHECK(stepped);
    }
    ORB_TEST_EQ_INT((int)eng.foods_eaten, 30);
    ORB_TEST_EQ_INT((int)eng.score, 300);
    ORB_TEST_EQ_INT((int)eng.step_interval_ms, (int)SNAKE_MIN_STEP_MS);
    ORB_TEST_EQ_INT((int)count_occupied(&eng), (int)eng.length);

    snake_engine_deinit(&eng);
}

/* ---- Test 3: All 4 Wall Collisions, Self-Collision, Legal Tail-Chase & Full-Board Win ---- */

static void test_collisions_tail_chase_and_win(void)
{
    snake_engine_t eng;
    ORB_TEST_CHECK(snake_engine_init(&eng));

    /* Top wall crash */
    eng.has_food = false;
    snake_step_event_t evt = SNAKE_EVT_NONE;
    for (int i = 0; i < 20; i++) {
        evt = snake_engine_step_cell(&eng, NULL);
        if (evt == SNAKE_EVT_CRASHED) break;
    }
    ORB_TEST_EQ_INT((int)evt, (int)SNAKE_EVT_CRASHED);
    ORB_TEST_EQ_INT((int)snake_engine_head(&eng).y, 0);

    /* Right wall crash */
    snake_engine_reset(&eng, NULL);
    eng.has_food = false;
    ORB_TEST_CHECK(snake_engine_queue_dir(&eng, SNAKE_DIR_RIGHT));
    evt = SNAKE_EVT_NONE;
    for (int i = 0; i < 20; i++) {
        evt = snake_engine_step_cell(&eng, NULL);
        if (evt == SNAKE_EVT_CRASHED) break;
    }
    ORB_TEST_EQ_INT((int)evt, (int)SNAKE_EVT_CRASHED);
    ORB_TEST_EQ_INT((int)snake_engine_head(&eng).x, SNAKE_GRID_COLS - 1);

    /* Left wall crash */
    snake_engine_reset(&eng, NULL);
    eng.has_food = false;
    ORB_TEST_CHECK(snake_engine_queue_dir(&eng, SNAKE_DIR_LEFT));
    evt = SNAKE_EVT_NONE;
    for (int i = 0; i < 20; i++) {
        evt = snake_engine_step_cell(&eng, NULL);
        if (evt == SNAKE_EVT_CRASHED) break;
    }
    ORB_TEST_EQ_INT((int)evt, (int)SNAKE_EVT_CRASHED);
    ORB_TEST_EQ_INT((int)snake_engine_head(&eng).x, 0);

    /* Bottom wall crash */
    snake_engine_reset(&eng, NULL);
    eng.has_food = false;
    ORB_TEST_CHECK(snake_engine_queue_dir(&eng, SNAKE_DIR_RIGHT));
    ORB_TEST_CHECK(snake_engine_queue_dir(&eng, SNAKE_DIR_DOWN));
    evt = SNAKE_EVT_NONE;
    for (int i = 0; i < 20; i++) {
        evt = snake_engine_step_cell(&eng, NULL);
        if (evt == SNAKE_EVT_CRASHED) break;
    }
    ORB_TEST_EQ_INT((int)evt, (int)SNAKE_EVT_CRASHED);
    ORB_TEST_EQ_INT((int)snake_engine_head(&eng).y, SNAKE_GRID_ROWS - 1);

    /* Legal 2x2 tail-chase (length 4, stepping into vacated tail cell) */
    snake_engine_reset(&eng, NULL);
    memset(eng.occupied, 0, sizeof(eng.occupied));
    eng.has_food = false;
    eng.length = 4;
    eng.tail_idx = 0;
    eng.head_idx = 3;
    eng.body[0] = (snake_cell_t){ 5, 6 }; /* tail */
    eng.body[1] = (snake_cell_t){ 6, 6 };
    eng.body[2] = (snake_cell_t){ 6, 5 };
    eng.body[3] = (snake_cell_t){ 5, 5 }; /* head */
    for (int i = 0; i < 4; i++) eng.occupied[eng.body[i].y * SNAKE_GRID_COLS + eng.body[i].x] = 1;
    eng.dir = SNAKE_DIR_DOWN; /* (5,5) -> (5,6) which is old_tail! */
    ORB_TEST_EQ_INT((int)snake_engine_step_cell(&eng, NULL), (int)SNAKE_EVT_MOVED);
    ORB_TEST_EQ_INT((int)snake_engine_head(&eng).x, 5);
    ORB_TEST_EQ_INT((int)snake_engine_head(&eng).y, 6);
    ORB_TEST_EQ_INT((int)count_occupied(&eng), 4);

    /* Self-collision (length 5 turning into own body) */
    snake_engine_reset(&eng, NULL);
    memset(eng.occupied, 0, sizeof(eng.occupied));
    eng.has_food = false;
    eng.length = 5;
    eng.tail_idx = 0;
    eng.head_idx = 4;
    eng.body[0] = (snake_cell_t){ 4, 6 }; /* tail */
    eng.body[1] = (snake_cell_t){ 5, 6 };
    eng.body[2] = (snake_cell_t){ 6, 6 };
    eng.body[3] = (snake_cell_t){ 6, 5 };
    eng.body[4] = (snake_cell_t){ 5, 5 }; /* head */
    for (int i = 0; i < 5; i++) eng.occupied[eng.body[i].y * SNAKE_GRID_COLS + eng.body[i].x] = 1;
    eng.dir = SNAKE_DIR_DOWN; /* (5,5) -> (5,6) which is body[1], NOT tail! */
    ORB_TEST_EQ_INT((int)snake_engine_step_cell(&eng, NULL), (int)SNAKE_EVT_CRASHED);
    ORB_TEST_EQ_INT((int)count_occupied(&eng), 5);

    /* Full-board win (255 cells occupied, food on last free cell -> SNAKE_EVT_WON) */
    snake_engine_reset(&eng, NULL);
    memset(eng.occupied, 0, sizeof(eng.occupied));
    uint16_t idx = 0;
    for (uint8_t r = 0; r < SNAKE_GRID_ROWS; r++) {
        for (uint8_t c = 0; c < SNAKE_GRID_COLS; c++) {
            uint8_t col = (r & 1u) ? (uint8_t)(SNAKE_GRID_COLS - 1 - c) : c;
            if (idx < SNAKE_MAX_CELLS - 1) {
                eng.body[idx] = (snake_cell_t){ col, r };
                eng.occupied[r * SNAKE_GRID_COLS + col] = 1;
            } else {
                eng.food_x = col;
                eng.food_y = r;
                eng.has_food = true;
            }
            idx++;
        }
    }
    eng.tail_idx = 0;
    eng.head_idx = SNAKE_MAX_CELLS - 2; /* at (1, 15) */
    eng.length = SNAKE_MAX_CELLS - 1;
    eng.dir = SNAKE_DIR_LEFT; /* next cell is (0, 15), the food! */
    ORB_TEST_EQ_INT((int)snake_engine_step_cell(&eng, NULL), (int)SNAKE_EVT_WON);
    ORB_TEST_CHECK(!eng.has_food);
    ORB_TEST_EQ_INT((int)eng.length, (int)SNAKE_MAX_CELLS);

    snake_engine_deinit(&eng);
}

/* ---- Test 4: Strict Dirty-Rect Bounds, Alignment & <1.5% Pixel Budget ---- */

static void test_dirty_rect_bounds_and_budget(void)
{
    init_lvgl_once();

    lv_obj_t *scr = lv_screen_active();
    lv_obj_clean(scr);

    snake_engine_t eng;
    ORB_TEST_CHECK(snake_engine_init(&eng));

    lv_obj_t *img = lv_image_create(scr);
    lv_image_set_src(img, eng.fb_buf);
    lv_obj_set_pos(img, 98, 100);
    pump_lvgl(16);

    /* 1. Idle (moving == false): strictly 0 dirty rects and 0 dirty pixels */
    s_disp_inv_rects = 0;
    s_disp_inv_px = 0;
    for (int i = 0; i < 20; i++) {
        ORB_TEST_EQ_INT((int)snake_engine_tick(&eng, 16, false, img), (int)SNAKE_EVT_NONE);
        ORB_TEST_EQ_INT((int)eng.last_dirty_count, 0);
        ORB_TEST_EQ_INT((int)eng.last_dirty_pixels, 0);
    }
    ORB_TEST_EQ_INT((int)s_disp_inv_rects, 0);
    ORB_TEST_EQ_INT((int)s_disp_inv_px, 0);

    /* 2. Playing between steps (dt < 185ms): 0 dirty rects */
    ORB_TEST_EQ_INT((int)snake_engine_tick(&eng, 16, true, img), (int)SNAKE_EVT_NONE);
    ORB_TEST_EQ_INT((int)eng.last_dirty_count, 0);
    ORB_TEST_EQ_INT((int)eng.last_dirty_pixels, 0);

    /* 3. Advance to step boundary: <= 4 dirty cells, <= 1,024 px (< 0.5% of 466x466 = 217,156) */
    s_disp_inv_rects = 0;
    s_disp_inv_px = 0;
    ORB_TEST_EQ_INT((int)snake_engine_tick(&eng, SNAKE_BASE_STEP_MS, true, img), (int)SNAKE_EVT_MOVED);
    ORB_TEST_CHECK(eng.last_dirty_count >= 2 && eng.last_dirty_count <= 4);
    ORB_TEST_CHECK(eng.last_dirty_pixels <= 1024u);
    /* Verify < 1.5% of 466x466 (3,257 px) */
    ORB_TEST_CHECK(s_disp_inv_px <= 1024u);
    ORB_TEST_CHECK(s_disp_inv_px * 1000u < 15u * (uint64_t)(ORB_SCREEN_W * ORB_SCREEN_H));

    /* Verify every dirty rect is strictly inside grid inset & 2-px CO5300 even-aligned */
    for (uint8_t i = 0; i < eng.last_dirty_count; i++) {
        snake_rect_t r = eng.last_dirty[i];
        ORB_TEST_CHECK(r.x1 >= SNAKE_FRAME_INSET);
        ORB_TEST_CHECK(r.y1 >= SNAKE_FRAME_INSET);
        ORB_TEST_CHECK(r.x2 < SNAKE_ARENA_SIZE - SNAKE_FRAME_INSET);
        ORB_TEST_CHECK(r.y2 < SNAKE_ARENA_SIZE - SNAKE_FRAME_INSET);
        ORB_TEST_EQ_INT((int)(r.x1 & 1), 0);
        ORB_TEST_EQ_INT((int)(r.y1 & 1), 0);
        ORB_TEST_EQ_INT((int)(r.x2 - r.x1 + 1), SNAKE_CELL_PX);
        ORB_TEST_EQ_INT((int)(r.y2 - r.y1 + 1), SNAKE_CELL_PX);
    }

    /* 4. Food blink tick (500 ms accumulated): only 1 single 16x16 cell (256 px = 0.12%) */
    eng.step_accum_ms = 0;
    eng.food_blink_accum_ms = SNAKE_FOOD_BLINK_MS - 10u;
    s_disp_inv_rects = 0;
    s_disp_inv_px = 0;
    ORB_TEST_EQ_INT((int)snake_engine_tick(&eng, 16, true, img), (int)SNAKE_EVT_NONE);
    ORB_TEST_EQ_INT((int)eng.last_dirty_count, 1);
    ORB_TEST_EQ_INT((int)eng.last_dirty_pixels, SNAKE_CELL_PX * SNAKE_CELL_PX);
    ORB_TEST_EQ_INT((int)s_disp_inv_px, SNAKE_CELL_PX * SNAKE_CELL_PX);

    lv_obj_clean(scr);
    snake_engine_deinit(&eng);
}

/* ---- Test 5: Full App Lifecycle, Touch Swipe, Face-Down Pause, KV Best & 10-Round Leak ---- */

static void sim_tap(int32_t x, int32_t y)
{
    s_ptr_x = x;
    s_ptr_y = y;
    s_ptr_pressed = true;
    pump_lvgl(32);
    s_ptr_pressed = false;
    pump_lvgl(32);
}

static void test_app_lifecycle_touch_and_kv(void)
{
    init_lvgl_once();

    lv_obj_t *scr = lv_screen_active();
    lv_obj_clean(scr);
    memset(&s_imu_state, 0, sizeof(s_imu_state));
    s_kv_best = 0;
    s_kv_has_best = false;
    s_kv_write_cnt = 0;

    g_orb_app_snake.on_enter(scr);
    pump_lvgl(16);

    /* READY state: back gesture enabled, power hold off */
    ORB_TEST_CHECK(s_back_enabled);
    ORB_TEST_CHECK((orb_power_get_holds() & ORB_POWER_HOLD_SNAKE) == 0u);

    /* Tap to start PLAYING: back gesture disabled, power hold on */
    sim_tap(233, 233);
    ORB_TEST_CHECK(!s_back_enabled);
    ORB_TEST_CHECK((orb_power_get_holds() & ORB_POWER_HOLD_SNAKE) != 0u);

    /* Continuous swipe LEFT to steer toward initial food (5, 9) */
    s_ptr_x = 260; s_ptr_y = 233; s_ptr_pressed = true;
    pump_lvgl(16);
    s_ptr_x = 200; s_ptr_y = 233; /* dx = -60 -> LEFT */
    pump_lvgl(16);
    s_ptr_pressed = false;
    pump_lvgl(16);

    /* Run 4 steps (4 * 185 ms = 740 ms) to eat initial food at (5, 9) */
    for (int i = 0; i < 50; i++) {
        g_orb_app_snake.on_tick(16, &s_imu_state);
        pump_lvgl(16);
    }
    /* KV should NOT be written mid-game */
    ORB_TEST_EQ_INT(s_kv_write_cnt, 0);

    /* Face-down auto-pause re-enables back gesture */
    s_imu_state.face_down = true;
    g_orb_app_snake.on_tick(16, &s_imu_state);
    ORB_TEST_CHECK(s_back_enabled);
    ORB_TEST_CHECK((orb_power_get_holds() & ORB_POWER_HOLD_SNAKE) == 0u);

    /* Tap resumes playing */
    s_imu_state.face_down = false;
    g_orb_app_snake.on_tick(16, &s_imu_state);
    sim_tap(233, 233);
    ORB_TEST_CHECK(!s_back_enabled);

    /* Keep moving left until wall crash -> OVER, KV persisted once with score >= 10 */
    for (int i = 0; i < 160; i++) {
        g_orb_app_snake.on_tick(16, &s_imu_state);
        pump_lvgl(16);
        if (s_back_enabled) break;
    }
    ORB_TEST_CHECK(s_back_enabled);
    ORB_TEST_CHECK(s_kv_has_best);
    ORB_TEST_CHECK(s_kv_best >= 10);
    ORB_TEST_EQ_INT(s_kv_write_cnt, 1);

    /* Tap restarts cleanly */
    sim_tap(233, 233);
    ORB_TEST_CHECK(!s_back_enabled);

    g_orb_app_snake.on_exit();
    lv_obj_clean(scr);
    ORB_TEST_CHECK(s_back_enabled);
    ORB_TEST_CHECK((orb_power_get_holds() & ORB_POWER_HOLD_SNAKE) == 0u);

    /* 10-round enter/tick/exit churn under ASan to verify zero leaks */
    for (int r = 0; r < 10; r++) {
        g_orb_app_snake.on_enter(scr);
        pump_lvgl(16);
        sim_tap(233, 233);
        for (int t = 0; t < 15; t++) {
            g_orb_app_snake.on_tick(16, &s_imu_state);
        }
        g_orb_app_snake.on_exit();
        lv_obj_clean(scr);
        pump_lvgl(16);
    }
}

int main(void)
{
    printf("=== test_snake_engine ===\n");
    init_lvgl_once();
    ORB_TEST_RUN(test_dir_queue_and_anti_180);
    ORB_TEST_RUN(test_eat_growth_speed_and_spawn);
    ORB_TEST_RUN(test_collisions_tail_chase_and_win);
    ORB_TEST_RUN(test_dirty_rect_bounds_and_budget);
    ORB_TEST_RUN(test_app_lifecycle_touch_and_kv);
    ORB_TEST_SUMMARY("snake_engine");
}
