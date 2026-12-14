#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_platform.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "snake/snake_engine.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define SNAKE_KV_BEST_KEY           "snake_best"
#define SNAKE_STEP_MS               33u /* ~30 fps continuous open-path cadence */

/* Even screen origin (30, 30) for 406x406 circular arena:
 * exact screen center (233, 233) & exact 2-px CO5300 hardware alignment. */
#define SNAKE_ARENA_X               30
#define SNAKE_ARENA_Y               30

/* 360-degree touch drag vector & gyro handoff tuning */
#define SNAKE_TOUCH_DRAG_PX         12
#define SNAKE_TOUCH_ANCHOR_MAX_PX   26
#define SNAKE_TOUCH_ANCHOR_TRAIL_PX 20.0f
#define SNAKE_TOUCH_FLICK_HOLD_MS   550u
#define SNAKE_TILT_TOUCH_HOLD_MS    1000u
#define SNAKE_TILT_OVERRIDE_G       0.45f

/* Pure Nokia monochrome UI colors */
#define SNAKE_UI_BG_HEX             0x000000u
#define SNAKE_UI_FG_HEX             0xFFFFFFu
#define SNAKE_UI_FG_SOFT_HEX        0xF4F4F0u
#define SNAKE_UI_BORDER_HEX         0xE4E4E0u
#define SNAKE_UI_SUB_HEX            0xA8A8A4u
#define SNAKE_UI_MUT_HEX            0x787874u

typedef enum {
    SNAKE_STATE_READY = 0,
    SNAKE_STATE_PLAYING,
    SNAKE_STATE_PAUSED,
    SNAKE_STATE_OVER,
} snake_state_t;

typedef struct {
    lv_obj_t *arena_wrap;
    lv_obj_t *arena_img;
    lv_obj_t *score_tag_lbl;
    lv_obj_t *score_lbl;
    lv_obj_t *best_lbl;
    lv_obj_t *ready_bar;
    lv_obj_t *pause_card;
    lv_obj_t *pause_title_lbl;
    lv_obj_t *pause_sub_lbl;
    lv_obj_t *over_card;
    lv_obj_t *over_title_lbl;
    lv_obj_t *over_score_lbl;
    lv_obj_t *over_best_lbl;
    lv_obj_t *touch_layer;

    snake_engine_t eng;
    snake_state_t  state;
    int32_t        best_score;
    int32_t        hud_last_score;
    int32_t        hud_last_best;
    bool           new_record;
    bool           paused_by_facedown;
    bool           prev_face_down;
    uint32_t       step_accum_ms;

    /* Touch tap & continuous 360-degree drag guidance */
    bool           moved_far;
    bool           touch_dragging;
    bool           touch_steer_active;
    int32_t        press_x;
    int32_t        press_y;
    float          anchor_x;
    float          anchor_y;
    float          touch_target_rad;
    uint32_t       press_ms;
    uint32_t       last_touch_steer_ms;
    uint32_t       touch_hold_until_ms;
} snake_ctx_t;

static snake_ctx_t s_s;

static void update_hud_scores(bool force)
{
    int32_t score = s_s.eng.score;
    int32_t display_best = (score > s_s.best_score) ? score : s_s.best_score;
    char buf[32];

    if (force || score != s_s.hud_last_score) {
        s_s.hud_last_score = score;
        snprintf(buf, sizeof(buf), "%03d", (int)score);
        lv_label_set_text(s_s.score_lbl, buf);
    }

    if (force || display_best != s_s.hud_last_best) {
        s_s.hud_last_best = display_best;
        snprintf(buf, sizeof(buf), "BEST %03d", (int)display_best);
        lv_label_set_text(s_s.best_lbl, buf);
    }
}

static void sync_overlays(void)
{
    bool playing = (s_s.state == SNAKE_STATE_PLAYING);
    orb_power_hold(ORB_POWER_HOLD_SNAKE, playing);
    /* Disable global right-swipe back during 360-deg touch steering; restore in READY/PAUSED/OVER */
    orb_app_set_back_gesture_enabled(!playing);

    lv_obj_add_flag(s_s.ready_bar, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_s.pause_card, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_s.over_card, LV_OBJ_FLAG_HIDDEN);

    switch (s_s.state) {
        case SNAKE_STATE_READY:
            lv_obj_remove_flag(s_s.ready_bar, LV_OBJ_FLAG_HIDDEN);
            break;

        case SNAKE_STATE_PLAYING:
            break;

        case SNAKE_STATE_PAUSED:
            lv_label_set_text(s_s.pause_title_lbl, "已暂停");
            lv_label_set_text(s_s.pause_sub_lbl,
                              s_s.paused_by_facedown ? "扣放暂停 · 轻点继续" : "轻点继续");
            lv_obj_remove_flag(s_s.pause_card, LV_OBJ_FLAG_HIDDEN);
            break;

        case SNAKE_STATE_OVER: {
            char buf[32];
            lv_label_set_text(s_s.over_title_lbl, "游戏结束");
            snprintf(buf, sizeof(buf), "%d", (int)s_s.eng.score);
            lv_label_set_text(s_s.over_score_lbl, buf);
            if (s_s.new_record) {
                snprintf(buf, sizeof(buf), "NEW BEST %03d", (int)s_s.best_score);
                lv_obj_set_style_text_color(s_s.over_best_lbl, orb_color_hex(SNAKE_UI_FG_HEX), 0);
            } else {
                snprintf(buf, sizeof(buf), "BEST %03d", (int)s_s.best_score);
                lv_obj_set_style_text_color(s_s.over_best_lbl, orb_color_hex(SNAKE_UI_SUB_HEX), 0);
            }
            lv_label_set_text(s_s.over_best_lbl, buf);
            lv_obj_remove_flag(s_s.over_card, LV_OBJ_FLAG_HIDDEN);
            break;
        }
    }
}

static void clear_touch_steer(void)
{
    s_s.touch_dragging = false;
    s_s.touch_steer_active = false;
    s_s.last_touch_steer_ms = 0u;
    s_s.touch_hold_until_ms = 0u;
}

static void handle_tap(void)
{
    if (s_s.state == SNAKE_STATE_READY) {
        s_s.state = SNAKE_STATE_PLAYING;
        s_s.paused_by_facedown = false;
        s_s.step_accum_ms = 0u;
        clear_touch_steer();
        sync_overlays();
        orb_feedback(ORB_FB_TICK, NULL);
    } else if (s_s.state == SNAKE_STATE_PLAYING) {
        s_s.state = SNAKE_STATE_PAUSED;
        s_s.paused_by_facedown = false;
        clear_touch_steer();
        sync_overlays();
        orb_feedback(ORB_FB_TICK, NULL);
    } else if (s_s.state == SNAKE_STATE_PAUSED) {
        s_s.state = SNAKE_STATE_PLAYING;
        s_s.paused_by_facedown = false;
        s_s.step_accum_ms = 0u;
        clear_touch_steer();
        sync_overlays();
        orb_feedback(ORB_FB_TICK, NULL);
    } else if (s_s.state == SNAKE_STATE_OVER) {
        s_s.new_record = false;
        s_s.paused_by_facedown = false;
        s_s.step_accum_ms = 0u;
        clear_touch_steer();
        snake_engine_reset(&s_s.eng, s_s.arena_img);
        s_s.state = SNAKE_STATE_PLAYING;
        update_hud_scores(false);
        sync_overlays();
        orb_feedback(ORB_FB_TICK, NULL);
    }
}

static void touch_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    lv_point_t pt = { ORB_SCREEN_CX, ORB_SCREEN_CY };
    if (indev) {
        lv_indev_get_point(indev, &pt);
    }

    uint32_t now_ms = orb_platform_uptime_ms();

    if (code == LV_EVENT_PRESSED) {
        s_s.press_x = pt.x;
        s_s.press_y = pt.y;
        s_s.anchor_x = (float)pt.x;
        s_s.anchor_y = (float)pt.y;
        s_s.press_ms = now_ms;
        s_s.moved_far = false;
        s_s.touch_dragging = false;
    } else if (code == LV_EVENT_PRESSING) {
        if (abs(pt.x - s_s.press_x) > 16 || abs(pt.y - s_s.press_y) > 16) {
            s_s.moved_far = true;
        }
        if (s_s.state == SNAKE_STATE_PLAYING) {
            float dx = (float)pt.x - s_s.anchor_x;
            float dy = (float)pt.y - s_s.anchor_y;
            float d2 = dx * dx + dy * dy;
            if (d2 >= (float)(SNAKE_TOUCH_DRAG_PX * SNAKE_TOUCH_DRAG_PX)) {
                s_s.touch_dragging = true;
                s_s.moved_far = true;
                s_s.touch_steer_active = true;
                s_s.touch_target_rad = atan2f(dy, dx);
                s_s.last_touch_steer_ms = now_ms;
                s_s.touch_hold_until_ms = now_ms + SNAKE_TOUCH_FLICK_HOLD_MS;

                /* Trailing virtual anchor lets one finger trace arbitrary 360-deg curves smoothly */
                if (d2 > (float)(SNAKE_TOUCH_ANCHOR_MAX_PX * SNAKE_TOUCH_ANCHOR_MAX_PX)) {
                    float inv_d = SNAKE_TOUCH_ANCHOR_TRAIL_PX / sqrtf(d2);
                    s_s.anchor_x = (float)pt.x - dx * inv_d;
                    s_s.anchor_y = (float)pt.y - dy * inv_d;
                }
            }
        }
    } else if (code == LV_EVENT_RELEASED) {
        if (s_s.touch_dragging) {
            s_s.touch_dragging = false;
            s_s.touch_hold_until_ms = now_ms + SNAKE_TOUCH_FLICK_HOLD_MS;
        } else if (!s_s.moved_far && (now_ms - s_s.press_ms) <= 450u) {
            handle_tap();
        }
    }
}

static void build_steering(const orb_imu_state_t *imu, uint32_t now_ms, snake_steer_t *out)
{
    lv_memzero(out, sizeof(*out));

    bool imu_valid = (imu && imu->raw.valid);
    float tx = imu_valid ? imu->tilt_x : 0.0f;
    float ty = imu_valid ? imu->tilt_y : 0.0f;
    float gyro_mag2 = tx * tx + ty * ty;
    bool strong_tilt = imu_valid && (gyro_mag2 >= SNAKE_TILT_OVERRIDE_G * SNAKE_TILT_OVERRIDE_G);

    if (!s_s.touch_dragging && s_s.touch_steer_active) {
        float rem_ang = fabsf(snake_wrap_pi(s_s.touch_target_rad - s_s.eng.heading_rad));
        bool hold_expired = ((int32_t)(now_ms - s_s.touch_hold_until_ms) >= 0);
        if (strong_tilt || hold_expired || rem_ang < 0.05f) {
            s_s.touch_steer_active = false;
        }
    }

    if (s_s.touch_dragging || s_s.touch_steer_active) {
        out->use_angle = true;
        out->target_rad = s_s.touch_target_rad;
        out->turn_rate_rad = SNAKE_TOUCH_TURN_RATE;
        return;
    }

    /* Suppress weak hand-tilt drift briefly after touch guidance unless deliberate strong tilt */
    if (s_s.last_touch_steer_ms != 0u &&
        (now_ms - s_s.last_touch_steer_ms) < SNAKE_TILT_TOUCH_HOLD_MS &&
        !strong_tilt) {
        return;
    }

    if (imu_valid) {
        out->use_angle = false;
        out->tilt_x = tx;
        out->tilt_y = ty;
        out->turn_rate_rad = SNAKE_MAX_TURN_RATE;
    }
}

static void style_nokia_box(lv_obj_t *obj, int32_t w, int32_t h, int32_t x, int32_t y)
{
    orb_theme_style_clean(obj);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_bg_color(obj, orb_color_hex(SNAKE_UI_BG_HEX), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(obj, orb_color_hex(SNAKE_UI_BORDER_HEX), 0);
    lv_obj_set_style_border_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(obj, 2, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
}

static void snake_on_enter(lv_obj_t *parent)
{
    lv_memzero(&s_s, sizeof(s_s));
    s_s.state = SNAKE_STATE_READY;
    s_s.hud_last_score = -1;
    s_s.hud_last_best = -1;

    const orb_imu_state_t *init_imu = orb_app_get_imu_state();
    s_s.prev_face_down = (init_imu && init_imu->face_down);

    int32_t saved_best = 0;
    if (orb_platform_kv_get_i32(SNAKE_KV_BEST_KEY, &saved_best) && saved_best > 0) {
        s_s.best_score = saved_best;
    }

    /* Full circular pixel arena centered at (30, 30) -> exact screen center (233, 233) */
    s_s.arena_wrap = lv_obj_create(parent);
    orb_theme_style_clean(s_s.arena_wrap);
    lv_obj_set_size(s_s.arena_wrap, SNAKE_ARENA_SIZE, SNAKE_ARENA_SIZE);
    lv_obj_set_pos(s_s.arena_wrap, SNAKE_ARENA_X, SNAKE_ARENA_Y);
    lv_obj_remove_flag(s_s.arena_wrap, LV_OBJ_FLAG_CLICKABLE);

    if (snake_engine_init(&s_s.eng)) {
        s_s.arena_img = lv_image_create(s_s.arena_wrap);
        lv_image_set_src(s_s.arena_img, s_s.eng.fb_buf);
        lv_obj_set_pos(s_s.arena_img, 0, 0);
        lv_obj_remove_flag(s_s.arena_img, LV_OBJ_FLAG_CLICKABLE);
    }

    /* Minimal monochrome pixel SCORE / BEST HUD in top safe circular arc inside ring */
    s_s.score_tag_lbl = lv_label_create(parent);
    lv_obj_set_width(s_s.score_tag_lbl, 120);
    lv_obj_set_pos(s_s.score_tag_lbl, (ORB_SCREEN_W - 120) / 2, 49);
    lv_obj_set_style_text_align(s_s.score_tag_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.score_tag_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_letter_space(s_s.score_tag_lbl, 3, 0);
    lv_obj_set_style_text_color(s_s.score_tag_lbl, orb_color_hex(SNAKE_UI_MUT_HEX), 0);
    lv_label_set_text(s_s.score_tag_lbl, "SCORE");

    s_s.score_lbl = lv_label_create(parent);
    lv_obj_set_width(s_s.score_lbl, 160);
    lv_obj_set_pos(s_s.score_lbl, (ORB_SCREEN_W - 160) / 2, 63);
    lv_obj_set_style_text_align(s_s.score_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.score_lbl, ORB_FONT_TITLE, 0);
    lv_obj_set_style_text_letter_space(s_s.score_lbl, 2, 0);
    lv_obj_set_style_text_color(s_s.score_lbl, orb_color_hex(SNAKE_UI_FG_HEX), 0);

    s_s.best_lbl = lv_label_create(parent);
    lv_obj_set_width(s_s.best_lbl, 160);
    lv_obj_set_pos(s_s.best_lbl, (ORB_SCREEN_W - 160) / 2, 101);
    lv_obj_set_style_text_align(s_s.best_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.best_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_letter_space(s_s.best_lbl, 2, 0);
    lv_obj_set_style_text_color(s_s.best_lbl, orb_color_hex(SNAKE_UI_SUB_HEX), 0);

    /* Crisp 2px monochrome pixel Ready bar cleanly inside bottom arc of ring */
    s_s.ready_bar = lv_obj_create(parent);
    style_nokia_box(s_s.ready_bar, 238, 38, 114, 340);

    lv_obj_t *ready_lbl = lv_label_create(s_s.ready_bar);
    lv_obj_center(ready_lbl);
    lv_obj_set_style_text_font(ready_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(ready_lbl, orb_color_hex(SNAKE_UI_FG_SOFT_HEX), 0);
    lv_label_set_text(ready_lbl, "轻点开始 · 倾斜/划屏");

    /* Pause overlay dialog (opaque 2px monochrome pixel border, zero alpha blend cost) */
    s_s.pause_card = lv_obj_create(parent);
    style_nokia_box(s_s.pause_card, 228, 104, 118, 180);

    s_s.pause_title_lbl = lv_label_create(s_s.pause_card);
    lv_obj_set_width(s_s.pause_title_lbl, 208);
    lv_obj_set_pos(s_s.pause_title_lbl, 8, 18);
    lv_obj_set_style_text_align(s_s.pause_title_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.pause_title_lbl, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(s_s.pause_title_lbl, orb_color_hex(SNAKE_UI_FG_HEX), 0);
    lv_label_set_text(s_s.pause_title_lbl, "已暂停");

    s_s.pause_sub_lbl = lv_label_create(s_s.pause_card);
    lv_obj_set_width(s_s.pause_sub_lbl, 208);
    lv_obj_set_pos(s_s.pause_sub_lbl, 8, 58);
    lv_obj_set_style_text_align(s_s.pause_sub_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.pause_sub_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_s.pause_sub_lbl, orb_color_hex(SNAKE_UI_SUB_HEX), 0);
    lv_label_set_text(s_s.pause_sub_lbl, "轻点继续");

    /* Game Over overlay dialog (opaque 2px monochrome pixel border, centered in ring) */
    s_s.over_card = lv_obj_create(parent);
    style_nokia_box(s_s.over_card, 236, 204, 114, 130);

    s_s.over_title_lbl = lv_label_create(s_s.over_card);
    lv_obj_set_width(s_s.over_title_lbl, 216);
    lv_obj_set_pos(s_s.over_title_lbl, 8, 16);
    lv_obj_set_style_text_align(s_s.over_title_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.over_title_lbl, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(s_s.over_title_lbl, orb_color_hex(SNAKE_UI_FG_SOFT_HEX), 0);
    lv_label_set_text(s_s.over_title_lbl, "游戏结束");

    s_s.over_score_lbl = lv_label_create(s_s.over_card);
    lv_obj_set_width(s_s.over_score_lbl, 216);
    lv_obj_set_pos(s_s.over_score_lbl, 8, 48);
    lv_obj_set_style_text_align(s_s.over_score_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.over_score_lbl, ORB_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(s_s.over_score_lbl, orb_color_hex(SNAKE_UI_FG_HEX), 0);

    s_s.over_best_lbl = lv_label_create(s_s.over_card);
    lv_obj_set_width(s_s.over_best_lbl, 216);
    lv_obj_set_pos(s_s.over_best_lbl, 8, 134);
    lv_obj_set_style_text_align(s_s.over_best_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.over_best_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_letter_space(s_s.over_best_lbl, 2, 0);

    lv_obj_t *over_retry = lv_label_create(s_s.over_card);
    lv_obj_set_width(over_retry, 216);
    lv_obj_set_pos(over_retry, 8, 160);
    lv_obj_set_style_text_align(over_retry, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(over_retry, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(over_retry, orb_color_hex(SNAKE_UI_SUB_HEX), 0);
    lv_label_set_text(over_retry, "轻点再来一局");

    /* Full-screen transparent touch capture layer */
    s_s.touch_layer = lv_obj_create(parent);
    orb_theme_style_clean(s_s.touch_layer);
    lv_obj_set_size(s_s.touch_layer, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_set_pos(s_s.touch_layer, 0, 0);
    lv_obj_add_flag(s_s.touch_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_s.touch_layer, touch_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_s.touch_layer, touch_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_s.touch_layer, touch_event_cb, LV_EVENT_RELEASED, NULL);

    update_hud_scores(true);
    sync_overlays();
}

static void snake_on_exit(void)
{
    orb_power_hold(ORB_POWER_HOLD_SNAKE, false);
    orb_app_set_back_gesture_enabled(true);
    snake_engine_deinit(&s_s.eng);
    lv_memzero(&s_s, sizeof(s_s));
}

static void snake_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    /* Auto-pause on rising edge of face-down */
    bool face_down = (imu && imu->face_down);
    bool flipped_down = face_down && !s_s.prev_face_down;
    s_s.prev_face_down = face_down;
    if (s_s.state == SNAKE_STATE_PLAYING && flipped_down) {
        s_s.state = SNAKE_STATE_PAUSED;
        s_s.paused_by_facedown = true;
        clear_touch_steer();
        sync_overlays();
        orb_feedback(ORB_FB_TICK, NULL);
        return;
    }

    if (s_s.state != SNAKE_STATE_PLAYING) {
        /* Strictly 0 work & 0 Hz redraw in READY / PAUSED / OVER */
        return;
    }

    s_s.step_accum_ms += dt_ms;
    if (s_s.step_accum_ms < SNAKE_STEP_MS) {
        return;
    }
    s_s.step_accum_ms -= SNAKE_STEP_MS;
    if (s_s.step_accum_ms >= SNAKE_STEP_MS) {
        /* Cap backlog after any stall to prevent teleportation */
        s_s.step_accum_ms = 0u;
    }

    snake_steer_t steer;
    build_steering(imu, orb_platform_uptime_ms(), &steer);

    snake_step_event_t evt = snake_engine_step(&s_s.eng, SNAKE_STEP_MS, &steer, true, s_s.arena_img);
    if (evt == SNAKE_EVT_ATE_FOOD) {
        update_hud_scores(false);
        orb_feedback(ORB_FB_TICK, NULL);
    } else if (evt == SNAKE_EVT_CRASHED) {
        s_s.state = SNAKE_STATE_OVER;
        clear_touch_steer();
        if (s_s.eng.score > s_s.best_score) {
            s_s.best_score = s_s.eng.score;
            s_s.new_record = true;
            orb_platform_kv_set_i32(SNAKE_KV_BEST_KEY, s_s.best_score);
        }
        update_hud_scores(false);
        sync_overlays();
        orb_feedback(ORB_FB_WARN, NULL);
    }
}

const orb_app_desc_t g_orb_app_snake = {
    .id               = "snake",
    .name             = "贪吃蛇",
    .hint             = "轻点进入 · 左右滑切换",
    .art_id           = ORB_ART_SNAKE,
    .accent_primary   = ORB_ACCENT_SNAKE_1,
    .accent_secondary = ORB_ACCENT_SNAKE_2,
    .show_moss_eyes   = false,
    .on_enter         = snake_on_enter,
    .on_exit          = snake_on_exit,
    .on_tick          = snake_on_tick,
    .on_button        = NULL,
};
