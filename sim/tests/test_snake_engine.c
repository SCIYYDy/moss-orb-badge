#include "orb_test.h"
#include "lvgl.h"
#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_platform.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "apps/snake/snake_engine.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

extern const orb_app_desc_t g_orb_app_snake;

/* ---- Deterministic LVGL + Platform Test Harness ---- */

#define TEST_W ORB_SCREEN_W
#define TEST_H ORB_SCREEN_H

static uint16_t        s_draw_buf[TEST_W * 20];
static uint16_t        s_ref_fb[SNAKE_ARENA_SIZE * SNAKE_ARENA_SIZE];
static lv_display_t   *s_disp           = NULL;
static lv_indev_t     *s_indev          = NULL;
static uint32_t        s_now_ms         = 1000u;
static bool            s_back_enabled   = true;
static bool            s_ptr_pressed    = false;
static int32_t         s_ptr_x          = TEST_W / 2;
static int32_t         s_ptr_y          = TEST_H / 2;
static int32_t         s_kv_best        = 0;
static bool            s_kv_has_best    = false;
static int             s_kv_write_cnt   = 0;
static orb_imu_state_t s_imu_state;

static uint32_t        s_disp_inv_rects = 0;
static uint64_t        s_disp_inv_px    = 0;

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
    /* Verify Snake never attaches heavy container-shake animations */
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

static uint32_t compare_fb_exact(const snake_engine_t *eng)
{
    snake_engine_render_full_to(eng, s_ref_fb, SNAKE_ARENA_SIZE);
    const uint16_t *actual = (const uint16_t *)eng->fb_buf->data;
    uint32_t stride_px = eng->fb_buf->header.stride / sizeof(uint16_t);
    uint32_t diffs = 0;
    for (int y = 0; y < SNAKE_ARENA_SIZE; y++) {
        const uint16_t *arow = actual + (uint32_t)y * stride_px;
        const uint16_t *rrow = s_ref_fb + (uint32_t)y * SNAKE_ARENA_SIZE;
        for (int x = 0; x < SNAKE_ARENA_SIZE; x++) {
            if (arow[x] != rrow[x]) diffs++;
        }
    }
    return diffs;
}

/* ---- Test 1: Circular Arena Geometry, Antipodal Portal Wrap-Around & Zero Cross-Screen Dirty ---- */

static void test_circular_arena_and_antipodal_wrap(void)
{
    snake_engine_t eng;
    ORB_TEST_CHECK(snake_engine_init(&eng));
    ORB_TEST_EQ_INT((int)eng.count, SNAKE_INIT_NODES);
    ORB_TEST_EQ_INT((int)compare_fb_exact(&eng), 0);

    /* 1. Verify circular pixel ring is gapless all 360 deg around and strictly inside R_safe = 215 */
    const uint16_t *fb = (const uint16_t *)eng.fb_buf->data;
    uint32_t stride_px = eng.fb_buf->header.stride / sizeof(uint16_t);
    for (int deg = 0; deg < 360; deg++) {
        float rad = (float)deg * (float)M_PI / 180.0f;
        bool hit_ring = false;
        for (int r = 193; r <= 199; r++) {
            int px = (int)lroundf(SNAKE_ARENA_CX + cosf(rad) * (float)r);
            int py = (int)lroundf(SNAKE_ARENA_CY + sinf(rad) * (float)r);
            if (px >= 0 && px < SNAKE_ARENA_SIZE && py >= 0 && py < SNAKE_ARENA_SIZE) {
                if (fb[(uint32_t)py * stride_px + (uint32_t)px] == 0xEF5Du) {
                    hit_ring = true;
                    break;
                }
            }
        }
        ORB_TEST_CHECK(hit_ring);
    }

    /* 2. Test antipodal wrap-around across 6 arbitrary 360-deg headings (cardinal + diagonal):
     *    - Crossing circular boundary NEVER ends the game (only self-collision can!)
     *    - Heading remains unchanged; entry point is antipodally opposite exit point
     *    - Next step moves strictly inward (zero rim bounce-back)
     *    - Zero cross-screen dirty rects on BOTH head wrap AND tail wrap
     *    - Zero bridge pixels across center & zero damaged ring / escaped exterior pixels
     *    - 0 pixel difference vs full-canvas reference render throughout wrap & split transit! */
    static const float test_angles[] = { 0.0f, 0.65f, 1.57f, 2.35f, -2.60f, -1.10f };
    for (size_t a = 0; a < sizeof(test_angles) / sizeof(test_angles[0]); a++) {
        snake_engine_reset(&eng, NULL);
        eng.has_food = false;
        eng.heading_rad = test_angles[a];
        for (uint16_t i = 0; i < eng.count; i++) {
            float back = (float)(eng.count - 1u - i) * SNAKE_SEG_DS;
            eng.nodes[i].x = SNAKE_ARENA_CX - cosf(test_angles[a]) * back;
            eng.nodes[i].y = SNAKE_ARENA_CY - sinf(test_angles[a]) * back;
            eng.nodes[i].gx = (int16_t)floorf(eng.nodes[i].x * 0.5f);
            eng.nodes[i].gy = (int16_t)floorf(eng.nodes[i].y * 0.5f);
        }
        eng.head_x = SNAKE_ARENA_CX;
        eng.head_y = SNAKE_ARENA_CY;
        eng.head_gx = (int16_t)floorf(eng.head_x * 0.5f);
        eng.head_gy = (int16_t)floorf(eng.head_y * 0.5f);
        snake_engine_render_full_to(&eng, (uint16_t *)eng.fb_buf->data, stride_px);

        snake_steer_t straight = { 0 };
        bool saw_wrap = false;
        float pre_ux = 0.0f, pre_uy = 0.0f;
        int post_wrap_steps = 0;
        float prev_r = 0.0f;

        /* Run 120 steps (~3.96 s): crosses boundary AND completes full tail wrap through portal! */
        for (int step = 0; step < 120; step++) {
            float bx = eng.head_x - SNAKE_ARENA_CX;
            float by = eng.head_y - SNAKE_ARENA_CY;
            float br = hypotf(bx, by);
            snake_step_event_t evt = snake_engine_step(&eng, 33, &straight, true, NULL);
            /* Crossing circular boundary must NEVER kill the snake */
            ORB_TEST_EQ_INT((int)evt, (int)SNAKE_EVT_MOVED);

            /* Verify every dirty rect is strictly local (NO cross-screen dirty bbox!) */
            for (uint8_t r = 0; r < eng.last_dirty_count; r++) {
                int w = eng.last_dirty[r].x2 - eng.last_dirty[r].x1 + 1;
                int h = eng.last_dirty[r].y2 - eng.last_dirty[r].y1 + 1;
                ORB_TEST_CHECK(w <= 44 && h <= 44);
            }
            ORB_TEST_CHECK(eng.last_dirty_pixels * 1000u < 20u * (uint64_t)(ORB_SCREEN_W * ORB_SCREEN_H));

            if (eng.last_wrapped) {
                saw_wrap = true;
                post_wrap_steps = 0;
                if (br > 1.0f) {
                    pre_ux = bx / br;
                    pre_uy = by / br;
                }
                /* Heading must remain unchanged across wrap */
                ORB_TEST_CHECK(fabsf(snake_wrap_pi(eng.heading_rad - test_angles[a])) < 1e-4f);
                /* Entry point must be antipodally opposite the exit point */
                float ax = eng.head_x - SNAKE_ARENA_CX;
                float ay = eng.head_y - SNAKE_ARENA_CY;
                float ar = hypotf(ax, ay);
                ORB_TEST_CHECK(ar >= SNAKE_PLAY_R - 4.5f && ar <= SNAKE_PLAY_R - 0.4f);
                float dot = (pre_ux * (ax / ar)) + (pre_uy * (ay / ar));
                ORB_TEST_CHECK(dot < -0.98f);
                prev_r = ar;

                /* Center of arena must stay clean (zero bridge/streak pixels across screen!) */
                uint16_t ctr_px = fb[(uint32_t)(SNAKE_GCY * SNAKE_PX) * stride_px + (uint32_t)(SNAKE_GCX * SNAKE_PX)];
                ORB_TEST_CHECK(ctr_px == 0x0000u || ctr_px == 0x2124u);
                /* Pixel-exact match right on wrap frame */
                ORB_TEST_EQ_INT((int)compare_fb_exact(&eng), 0);
            } else if (saw_wrap && post_wrap_steps < 10) {
                /* Immediately after wrap, head must travel smoothly INWARD (no rim bounce) */
                float ar = hypotf(eng.head_x - SNAKE_ARENA_CX, eng.head_y - SNAKE_ARENA_CY);
                ORB_TEST_CHECK(ar < prev_r);
                prev_r = ar;
                post_wrap_steps++;
            }
        }
        ORB_TEST_CHECK(saw_wrap);
        /* Pixel-exact match after entire snake + tail passed through portal */
        ORB_TEST_EQ_INT((int)compare_fb_exact(&eng), 0);

        /* Verify circular ring intact & zero pixels escaped outside circular border */
        for (int gy = 0; gy < SNAKE_GRID_N; gy++) {
            int dy = gy - SNAKE_GCY;
            for (int gx = 0; gx < SNAKE_GRID_N; gx++) {
                int dx = gx - SNAKE_GCX;
                int d2 = dx * dx + dy * dy;
                uint16_t c = fb[(uint32_t)(gy * SNAKE_PX) * stride_px + (uint32_t)(gx * SNAKE_PX)];
                if (d2 > SNAKE_RING_R_OUT_SQ) {
                    ORB_TEST_EQ_INT((int)c, 0);
                } else if (d2 >= SNAKE_RING_R_IN_SQ) {
                    ORB_TEST_EQ_INT((int)c, 0xEF5D);
                }
            }
        }
    }

    snake_engine_deinit(&eng);
}

/* ---- Test 2: 360-Deg Open Continuous Steering (Gyro Tilt + Touch Angle + Eyes/Mouth) ---- */

static void test_open_360_steering_and_head_features(void)
{
    snake_engine_t eng;
    ORB_TEST_CHECK(snake_engine_init(&eng));
    eng.has_food = false;

    /* 1. Deadzone: small gyro noise (< 0.14g) causes zero heading drift */
    float h0 = eng.heading_rad;
    snake_steer_t weak_tilt = { .use_angle = false, .tilt_x = 0.08f, .tilt_y = -0.09f };
    for (int i = 0; i < 10; i++) {
        ORB_TEST_EQ_INT((int)snake_engine_step(&eng, 33, &weak_tilt, true, NULL), (int)SNAKE_EVT_MOVED);
    }
    ORB_TEST_CHECK(fabsf(snake_wrap_pi(eng.heading_rad - h0)) < 1e-4f);

    /* 2. Continuous 360-deg gyro tilt toward arbitrary non-cardinal angle (+0.53 rad = 30.4 deg) */
    snake_engine_reset(&eng, NULL);
    eng.has_food = false;
    float target_gyro = 0.53f;
    snake_steer_t gyro = {
        .use_angle = false,
        .tilt_x = cosf(target_gyro) * 0.85f,
        .tilt_y = sinf(target_gyro) * 0.85f,
    };
    for (int i = 0; i < 20; i++) {
        ORB_TEST_EQ_INT((int)snake_engine_step(&eng, 33, &gyro, true, NULL), (int)SNAKE_EVT_MOVED);
    }
    ORB_TEST_CHECK(fabsf(snake_wrap_pi(eng.heading_rad - target_gyro)) < 0.05f);

    /* 3. Direct 360-deg touch target angle toward arbitrary non-cardinal angle (-2.17 rad) */
    snake_engine_reset(&eng, NULL);
    eng.has_food = false;
    float target_touch = -2.17f;
    snake_steer_t touch = {
        .use_angle = true,
        .target_rad = target_touch,
        .turn_rate_rad = SNAKE_TOUCH_TURN_RATE,
    };
    for (int i = 0; i < 20; i++) {
        ORB_TEST_EQ_INT((int)snake_engine_step(&eng, 33, &touch, true, NULL), (int)SNAKE_EVT_MOVED);
    }
    ORB_TEST_CHECK(fabsf(snake_wrap_pi(eng.heading_rad - target_touch)) < 0.05f);

    /* 4. Verify eye & open-mouth integer offsets across all 360 degrees:
     * eyes strictly inside 7x7 head, distinct from each other, mouth never overlaps eyes. */
    for (int deg = 0; deg < 360; deg += 5) {
        snake_engine_reset(&eng, NULL);
        float rad = (float)deg * (float)M_PI / 180.0f;
        eng.heading_rad = rad;
        eng.food_x = eng.head_x + cosf(rad) * 24.0f;
        eng.food_y = eng.head_y + sinf(rad) * 24.0f;
        eng.food_gx = (int16_t)floorf(eng.food_x * 0.5f);
        eng.food_gy = (int16_t)floorf(eng.food_y * 0.5f);
        eng.has_food = true;

        snake_steer_t hold = { .use_angle = true, .target_rad = rad };
        (void)snake_engine_step(&eng, 1, &hold, true, NULL);

        ORB_TEST_CHECK(abs(eng.eye1_dx) <= 2 && abs(eng.eye1_dy) <= 2);
        ORB_TEST_CHECK(abs(eng.eye2_dx) <= 2 && abs(eng.eye2_dy) <= 2);
        ORB_TEST_CHECK(eng.eye1_dx != eng.eye2_dx || eng.eye1_dy != eng.eye2_dy);
        ORB_TEST_CHECK(eng.mouth_open);
        ORB_TEST_CHECK(abs(eng.mouth_dx) <= 3 && abs(eng.mouth_dy) <= 3);
        ORB_TEST_CHECK(!(abs(eng.mouth_dx) == 3 && abs(eng.mouth_dy) == 3));
        ORB_TEST_CHECK(eng.mouth_dx != eng.eye1_dx || eng.mouth_dy != eng.eye1_dy);
        ORB_TEST_CHECK(eng.mouth_dx != eng.eye2_dx || eng.mouth_dy != eng.eye2_dy);
    }

    snake_engine_deinit(&eng);
}

/* ---- Test 3: Neck-Safe Tight Turns, Real Self-Collision & Food Growth ---- */

static void test_neck_safety_self_collision_and_growth(void)
{
    snake_engine_t eng;
    ORB_TEST_CHECK(snake_engine_init(&eng));
    eng.has_food = false;

    /* 1. Tightest possible continuous 360-deg spin on short snake: MUST NOT false self-collide! */
    for (int i = 0; i < 60; i++) {
        snake_steer_t hard_left = {
            .use_angle = true,
            .target_rad = snake_wrap_pi(eng.heading_rad + 1.5f),
            .turn_rate_rad = SNAKE_TOUCH_TURN_RATE,
        };
        snake_step_event_t evt = snake_engine_step(&eng, 33, &hard_left, true, NULL);
        ORB_TEST_EQ_INT((int)evt, (int)SNAKE_EVT_MOVED);
    }

    /* 2. Food eating, growth (+6 nodes), gentle acceleration, safe circular food spawn */
    snake_engine_reset(&eng, NULL);
    for (int eat = 0; eat < 12; eat++) {
        /* Place food directly 12 px ahead of snake head */
        float fx = eng.head_x + cosf(eng.heading_rad) * 12.0f;
        float fy = eng.head_y + sinf(eng.heading_rad) * 12.0f;
        eng.food_gx = (int16_t)floorf(fx * 0.5f);
        eng.food_gy = (int16_t)floorf(fy * 0.5f);
        eng.food_x = (float)(eng.food_gx * SNAKE_PX);
        eng.food_y = (float)(eng.food_gy * SNAKE_PX);
        eng.has_food = true;

        /* Gently steer toward center so we never hit the outer wall during 12 eats */
        float to_cx = SNAKE_ARENA_CX - eng.head_x;
        float to_cy = SNAKE_ARENA_CY - eng.head_y;
        float steer_ang = (hypotf(to_cx, to_cy) > 55.0f) ? atan2f(to_cy, to_cx) : eng.heading_rad;
        snake_steer_t s = { .use_angle = true, .target_rad = steer_ang, .turn_rate_rad = 2.0f };

        snake_step_event_t evt = SNAKE_EVT_NONE;
        for (int t = 0; t < 6; t++) {
            evt = snake_engine_step(&eng, 33, &s, true, NULL);
            if (evt == SNAKE_EVT_ATE_FOOD) break;
        }
        ORB_TEST_EQ_INT((int)evt, (int)SNAKE_EVT_ATE_FOOD);
        ORB_TEST_EQ_INT((int)eng.foods_eaten, eat + 1);
        ORB_TEST_EQ_INT((int)eng.score, (eat + 1) * 10);
        ORB_TEST_EQ_INT((int)eng.target_nodes, SNAKE_INIT_NODES + (eat + 1) * SNAKE_GROW_NODES);
        /* Newly spawned food must lie cleanly inside playable circle & outside top HUD band */
        float fr = hypotf(eng.food_x - SNAKE_ARENA_CX, eng.food_y - SNAKE_ARENA_CY);
        ORB_TEST_CHECK(fr <= SNAKE_PLAY_R - 20.0f);
        ORB_TEST_CHECK(!(eng.food_y < 96.0f && fabsf(eng.food_x - SNAKE_ARENA_CX) < 86.0f));
    }
    ORB_TEST_CHECK(eng.speed_px_s > SNAKE_BASE_SPEED);

    /* 3. True self-collision: grow snake to 40 nodes and loop tightly onto its own body */
    snake_engine_reset(&eng, NULL);
    eng.has_food = false;
    eng.target_nodes = 40;
    /* Let snake grow to 40 nodes moving in a gentle arc first */
    for (int i = 0; i < 38; i++) {
        snake_steer_t gentle = {
            .use_angle = true,
            .target_rad = snake_wrap_pi(eng.heading_rad + 0.25f),
            .turn_rate_rad = 1.6f,
        };
        ORB_TEST_EQ_INT((int)snake_engine_step(&eng, 33, &gentle, true, NULL), (int)SNAKE_EVT_MOVED);
    }
    ORB_TEST_EQ_INT((int)eng.count, 40);
    /* Now crank into a tight loop to intersect its own body */
    snake_step_event_t crash_evt = SNAKE_EVT_NONE;
    for (int i = 0; i < 60; i++) {
        snake_steer_t sharp = {
            .use_angle = true,
            .target_rad = snake_wrap_pi(eng.heading_rad + 1.6f),
            .turn_rate_rad = SNAKE_TOUCH_TURN_RATE,
        };
        crash_evt = snake_engine_step(&eng, 33, &sharp, true, NULL);
        if (crash_evt == SNAKE_EVT_CRASHED) break;
    }
    ORB_TEST_EQ_INT((int)crash_evt, (int)SNAKE_EVT_CRASHED);

    snake_engine_deinit(&eng);
}

/* ---- Test 4: Pixel-Exact Dirty-Rect Diff (Near Ring, Self-Adjacent, 80-Node) & <2.0% Budget ---- */

static void test_dirty_rect_exactness_and_budget(void)
{
    init_lvgl_once();

    lv_obj_t *scr = lv_screen_active();
    lv_obj_clean(scr);

    snake_engine_t eng;
    ORB_TEST_CHECK(snake_engine_init(&eng));

    lv_obj_t *img = lv_image_create(scr);
    lv_image_set_src(img, eng.fb_buf);
    lv_obj_set_pos(img, 30, 30);
    pump_lvgl(16);

    /* 1. Idle (moving == false): strictly 0 dirty rects and 0 dirty pixels */
    s_disp_inv_rects = 0;
    s_disp_inv_px = 0;
    snake_steer_t idle_s = { .use_angle = false, .tilt_x = 0.9f, .tilt_y = 0.0f };
    for (int i = 0; i < 20; i++) {
        ORB_TEST_EQ_INT((int)snake_engine_step(&eng, 33, &idle_s, false, img), (int)SNAKE_EVT_NONE);
        ORB_TEST_EQ_INT((int)eng.last_dirty_count, 0);
        ORB_TEST_EQ_INT((int)eng.last_dirty_pixels, 0);
    }
    ORB_TEST_EQ_INT((int)s_disp_inv_rects, 0);
    ORB_TEST_EQ_INT((int)s_disp_inv_px, 0);

    /* 2. Build an 80-node snake orbiting tightly near the circular border (r ~ 162 px),
     * verifying EVERY step has:
     *   - 2-px CO5300 even alignment (x1,y1 even; x2,y2 odd)
     *   - dirty area strictly < 2.0% of 466x466 (4,343 px)
     *   - 0 pixel difference vs full-canvas reference render (tail erasure NEVER damages
     *     adjacent snake loops, food, dot matrix, or circular pixel border!). */
    eng.target_nodes = 80;
    uint32_t max_step_px = 0;
    uint64_t sum_step_px = 0;
    int total_steps = 0;

    for (int step = 0; step < 180; step++) {
        /* Orbit smoothly around circle at r ~ 168 px (very close to circular pixel ring!) */
        float rx = eng.head_x - SNAKE_ARENA_CX;
        float ry = eng.head_y - SNAKE_ARENA_CY;
        float r = hypotf(rx, ry);
        float tang = atan2f(ry, rx) + (float)M_PI * 0.5f;
        float radial_pull = (r - 168.0f) * 0.015f;
        float desired = snake_wrap_pi(tang + radial_pull);
        snake_steer_t orbit = {
            .use_angle = true,
            .target_rad = desired,
            .turn_rate_rad = 5.0f,
        };

        s_disp_inv_rects = 0;
        s_disp_inv_px = 0;
        snake_step_event_t evt = snake_engine_step(&eng, 33, &orbit, true, img);
        ORB_TEST_CHECK(evt == SNAKE_EVT_MOVED || evt == SNAKE_EVT_ATE_FOOD);

        /* Strict CO5300 2-px alignment & bounds check on every emitted dirty rect */
        for (uint8_t i = 0; i < eng.last_dirty_count; i++) {
            snake_rect_t dr = eng.last_dirty[i];
            ORB_TEST_CHECK(dr.x1 >= 0 && dr.y1 >= 0);
            ORB_TEST_CHECK(dr.x2 < SNAKE_ARENA_SIZE && dr.y2 < SNAKE_ARENA_SIZE);
            ORB_TEST_EQ_INT((int)(dr.x1 & 1), 0);
            ORB_TEST_EQ_INT((int)(dr.y1 & 1), 0);
            ORB_TEST_EQ_INT((int)(dr.x2 & 1), 1);
            ORB_TEST_EQ_INT((int)(dr.y2 & 1), 1);
        }

        /* Strictly < 2.0% of 466x466 (4,343 px) */
        ORB_TEST_CHECK(eng.last_dirty_pixels * 1000u < 20u * (uint64_t)(ORB_SCREEN_W * ORB_SCREEN_H));
        ORB_TEST_CHECK(s_disp_inv_px * 1000u < 20u * (uint64_t)(ORB_SCREEN_W * ORB_SCREEN_H));

        if (eng.last_dirty_pixels > max_step_px) max_step_px = eng.last_dirty_pixels;
        sum_step_px += eng.last_dirty_pixels;
        total_steps++;

        /* Pixel-exact differential verification every 10 steps (including near-ring & 80-node tail) */
        if ((step % 10) == 9) {
            ORB_TEST_EQ_INT((int)compare_fb_exact(&eng), 0);
        }
    }
    ORB_TEST_EQ_INT((int)eng.count, 80);
    ORB_TEST_EQ_INT((int)compare_fb_exact(&eng), 0);
    /* Average dirty area should be well under 1.5% */
    ORB_TEST_CHECK((sum_step_px / (uint64_t)total_steps) < 2500u);
    (void)max_step_px;

    /* 3. Specifically test tail erasure passing directly over a self-adjacent body loop
     *    AND right beside the circular border -> 0 pixel corruption! */
    snake_engine_reset(&eng, img);
    eng.target_nodes = 40;
    eng.has_food = true;
    /* Place food near the tail so tail erasure box also touches food */
    snake_node_t t0 = snake_engine_node(&eng, 0);
    eng.food_gx = (int16_t)(t0.gx + 4);
    eng.food_gy = t0.gy;
    eng.food_x = (float)(eng.food_gx * SNAKE_PX);
    eng.food_y = (float)(eng.food_gy * SNAKE_PX);
    snake_engine_render_full_to(&eng, (uint16_t *)eng.fb_buf->data,
                                eng.fb_buf->header.stride / sizeof(uint16_t));
    snake_steer_t gentle = { .use_angle = true, .target_rad = -0.3f };
    for (int i = 0; i < 30; i++) {
        (void)snake_engine_step(&eng, 33, &gentle, true, img);
    }
    ORB_TEST_EQ_INT((int)compare_fb_exact(&eng), 0);

    lv_obj_clean(scr);
    snake_engine_deinit(&eng);
}

/* ---- Test 5: 10,000-Step Stress Test (Zero OOB / Zero Corruption) ---- */

static void test_10000_step_stress(void)
{
    snake_engine_t eng;
    ORB_TEST_CHECK(snake_engine_init(&eng));
    uint32_t rng = 0x13572468u;
    int crashes = 0;
    int wraps = 0;

    for (int step = 0; step < 10000; step++) {
        /* Vary target heading freely around 360 deg so snake wraps across circular portal often */
        rng = rng * 1664525u + 1013904223u;
        float target = snake_wrap_pi(eng.heading_rad + (((float)(rng & 0xFFu) / 255.0f) - 0.5f) * 1.1f);
        snake_steer_t st = {
            .use_angle = ((step & 1) == 0),
            .target_rad = target,
            .tilt_x = cosf(target) * 0.8f,
            .tilt_y = sinf(target) * 0.8f,
        };
        snake_step_event_t evt = snake_engine_step(&eng, 33, &st, true, NULL);
        ORB_TEST_CHECK(eng.count >= 1u && eng.count <= SNAKE_MAX_NODES);
        ORB_TEST_CHECK(eng.head_gx >= 0 && eng.head_gx < SNAKE_GRID_N);
        ORB_TEST_CHECK(eng.head_gy >= 0 && eng.head_gy < SNAKE_GRID_N);
        ORB_TEST_CHECK(eng.last_dirty_pixels * 1000u < 20u * (uint64_t)(ORB_SCREEN_W * ORB_SCREEN_H));
        if (eng.last_wrapped) wraps++;
        if (evt == SNAKE_EVT_CRASHED) {
            crashes++;
            snake_engine_reset(&eng, NULL);
        }
    }
    ORB_TEST_CHECK(wraps >= 40);
    ORB_TEST_EQ_INT((int)compare_fb_exact(&eng), 0);
    (void)crashes;

    snake_engine_deinit(&eng);
}

/* ---- Test 6: Full App Lifecycle, 360-Deg Touch Guidance, Gyro, Face-Down, KV & 10-Round Leak ---- */

static void sim_tap(int32_t x, int32_t y)
{
    s_ptr_x = x;
    s_ptr_y = y;
    s_ptr_pressed = true;
    pump_lvgl(32);
    s_ptr_pressed = false;
    pump_lvgl(32);
}

static void test_app_lifecycle_touch_gyro_and_kv(void)
{
    init_lvgl_once();

    lv_obj_t *scr = lv_screen_active();
    lv_obj_clean(scr);
    memset(&s_imu_state, 0, sizeof(s_imu_state));
    s_imu_state.raw.valid = true;
    s_imu_state.raw.az = 1.0f;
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

    /* 360-deg touch drag toward upper-left opening food (-2.65 rad) */
    s_ptr_x = 280; s_ptr_y = 250; s_ptr_pressed = true;
    pump_lvgl(16);
    s_ptr_x = 195; s_ptr_y = 205; /* dx = -85, dy = -45 -> ~ -2.65 rad */
    pump_lvgl(16);
    for (int i = 0; i < 85; i++) {
        g_orb_app_snake.on_tick(16, &s_imu_state);
        pump_lvgl(16);
    }
    /* Curve finger continuously right-up without lifting (trailing joystick anchor test) */
    s_ptr_x = 245; s_ptr_y = 175;
    pump_lvgl(16);
    for (int i = 0; i < 30; i++) {
        g_orb_app_snake.on_tick(16, &s_imu_state);
        pump_lvgl(16);
    }
    s_ptr_pressed = false;
    pump_lvgl(16);

    /* KV must NOT be written mid-game */
    ORB_TEST_EQ_INT(s_kv_write_cnt, 0);

    /* Face-down auto-pause re-enables back gesture & drops power hold */
    s_imu_state.face_down = true;
    g_orb_app_snake.on_tick(16, &s_imu_state);
    ORB_TEST_CHECK(s_back_enabled);
    ORB_TEST_CHECK((orb_power_get_holds() & ORB_POWER_HOLD_SNAKE) == 0u);

    /* Resume via tap */
    s_imu_state.face_down = false;
    g_orb_app_snake.on_tick(16, &s_imu_state);
    sim_tap(233, 233);
    ORB_TEST_CHECK(!s_back_enabled);

    /* Verify crossing the circular boundary via gyro tilt wraps cleanly and does NOT end game */
    s_imu_state.tilt_x = 0.92f;
    s_imu_state.tilt_y = 0.10f;
    for (int i = 0; i < 120; i++) {
        g_orb_app_snake.on_tick(16, &s_imu_state);
        pump_lvgl(16);
    }
    ORB_TEST_CHECK(!s_back_enabled);
    ORB_TEST_EQ_INT(s_kv_write_cnt, 0);

    /* Now trace a tight clockwise 360-deg touch circle so snake bites its own body -> OVER + KV */
    s_imu_state.tilt_x = 0.0f;
    s_imu_state.tilt_y = 0.0f;
    static const int32_t loop_pts[][2] = {
        { 233, 233 }, { 285, 233 }, { 285, 285 }, { 233, 285 },
        { 233, 233 }, { 285, 233 }, { 285, 285 }, { 233, 285 },
    };
    s_ptr_x = loop_pts[0][0];
    s_ptr_y = loop_pts[0][1];
    s_ptr_pressed = true;
    pump_lvgl(16);
    for (size_t seg = 1; seg < sizeof(loop_pts) / sizeof(loop_pts[0]) && !s_back_enabled; seg++) {
        int32_t sx = loop_pts[seg - 1][0], sy = loop_pts[seg - 1][1];
        int32_t ex = loop_pts[seg][0],     ey = loop_pts[seg][1];
        for (int k = 1; k <= 16 && !s_back_enabled; k++) {
            s_ptr_x = sx + (ex - sx) * k / 16;
            s_ptr_y = sy + (ey - sy) * k / 16;
            g_orb_app_snake.on_tick(16, &s_imu_state);
            pump_lvgl(16);
        }
    }
    s_ptr_pressed = false;
    pump_lvgl(16);

    ORB_TEST_CHECK(s_back_enabled);
    ORB_TEST_CHECK((orb_power_get_holds() & ORB_POWER_HOLD_SNAKE) == 0u);
    /* Score >= 10 from eating opening food -> KV written exactly once on self-collision game over */
    ORB_TEST_CHECK(s_kv_has_best);
    ORB_TEST_CHECK(s_kv_best >= 10);
    ORB_TEST_EQ_INT(s_kv_write_cnt, 1);

    /* Tap restarts cleanly */
    s_imu_state.tilt_x = 0.0f;
    s_imu_state.tilt_y = 0.0f;
    sim_tap(233, 233);
    ORB_TEST_CHECK(!s_back_enabled);

    g_orb_app_snake.on_exit();
    lv_obj_clean(scr);
    ORB_TEST_CHECK(s_back_enabled);
    ORB_TEST_CHECK((orb_power_get_holds() & ORB_POWER_HOLD_SNAKE) == 0u);

    /* 10-round enter/tick/exit churn under ASan/UBSan/leaks to verify 0 leaks */
    for (int r = 0; r < 10; r++) {
        g_orb_app_snake.on_enter(scr);
        pump_lvgl(16);
        sim_tap(233, 233);
        for (int t = 0; t < 20; t++) {
            g_orb_app_snake.on_tick(16, &s_imu_state);
            pump_lvgl(16);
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
    ORB_TEST_RUN(test_circular_arena_and_antipodal_wrap);
    ORB_TEST_RUN(test_open_360_steering_and_head_features);
    ORB_TEST_RUN(test_neck_safety_self_collision_and_growth);
    ORB_TEST_RUN(test_dirty_rect_exactness_and_budget);
    ORB_TEST_RUN(test_10000_step_stress);
    ORB_TEST_RUN(test_app_lifecycle_touch_gyro_and_kv);
    ORB_TEST_SUMMARY("snake_engine");
}
