#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_platform.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "snake/snake_engine.h"
#include <stdio.h>
#include <stdlib.h>

#define SNAKE_KV_BEST_KEY "snake_best"
#define SNAKE_STEP_MS     33

typedef enum {
    SNAKE_STATE_READY = 0,
    SNAKE_STATE_PLAYING,
    SNAKE_STATE_PAUSED,
    SNAKE_STATE_OVER,
} snake_state_t;

typedef struct {
    lv_obj_t *arena_wrap;
    lv_obj_t *arena_img;
    lv_obj_t *score_lbl;
    lv_obj_t *best_lbl;
    lv_obj_t *ready_pill;
    lv_obj_t *pause_card;
    lv_obj_t *pause_title_lbl;
    lv_obj_t *pause_sub_lbl;
    lv_obj_t *over_card;
    lv_obj_t *over_score_lbl;
    lv_obj_t *over_best_lbl;
    lv_obj_t *touch_layer;

    snake_engine_t eng;
    snake_state_t  state;
    int32_t        best_score;
    bool           new_record;
    bool           paused_by_facedown;
    bool           prev_face_down;
    uint32_t       step_accum_ms;

    /* Tap detection */
    bool           moved_far;
    int32_t        press_x;
    int32_t        press_y;
    uint32_t       press_ms;
} snake_ctx_t;

static snake_ctx_t s_s;

static void update_hud_scores(void)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", (int)s_s.eng.score);
    lv_label_set_text(s_s.score_lbl, buf);

    int32_t display_best = s_s.eng.score > s_s.best_score ? s_s.eng.score : s_s.best_score;
    snprintf(buf, sizeof(buf), "最高分 %d", (int)display_best);
    lv_label_set_text(s_s.best_lbl, buf);
}

static void sync_overlays(void)
{
    orb_power_hold(ORB_POWER_HOLD_SNAKE, s_s.state == SNAKE_STATE_PLAYING);
    lv_obj_add_flag(s_s.ready_pill, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_s.pause_card, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_s.over_card, LV_OBJ_FLAG_HIDDEN);

    switch (s_s.state) {
        case SNAKE_STATE_READY:
            lv_obj_remove_flag(s_s.ready_pill, LV_OBJ_FLAG_HIDDEN);
            break;

        case SNAKE_STATE_PLAYING:
            break;

        case SNAKE_STATE_PAUSED:
            lv_label_set_text(s_s.pause_title_lbl, "已暂停");
            lv_label_set_text(s_s.pause_sub_lbl,
                              s_s.paused_by_facedown ? "扣放自动暂停 · 轻点继续" : "轻点继续");
            lv_obj_remove_flag(s_s.pause_card, LV_OBJ_FLAG_HIDDEN);
            break;

        case SNAKE_STATE_OVER: {
            char buf[32];
            snprintf(buf, sizeof(buf), "%d", (int)s_s.eng.score);
            lv_label_set_text(s_s.over_score_lbl, buf);
            if (s_s.new_record) {
                snprintf(buf, sizeof(buf), "新纪录 · %d", (int)s_s.best_score);
                lv_obj_set_style_text_color(s_s.over_best_lbl, orb_color_hex(ORB_ACCENT_SNAKE_1), 0);
            } else {
                snprintf(buf, sizeof(buf), "最高分 %d", (int)s_s.best_score);
                lv_obj_set_style_text_color(s_s.over_best_lbl, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);
            }
            lv_label_set_text(s_s.over_best_lbl, buf);
            lv_obj_remove_flag(s_s.over_card, LV_OBJ_FLAG_HIDDEN);
            break;
        }
    }
}

static void handle_tap(void)
{
    if (s_s.state == SNAKE_STATE_READY) {
        s_s.state = SNAKE_STATE_PLAYING;
        s_s.paused_by_facedown = false;
        sync_overlays();
        orb_feedback(ORB_FB_TICK, s_s.score_lbl);
    } else if (s_s.state == SNAKE_STATE_PLAYING) {
        s_s.state = SNAKE_STATE_PAUSED;
        s_s.paused_by_facedown = false;
        sync_overlays();
        orb_feedback(ORB_FB_TICK, s_s.score_lbl);
    } else if (s_s.state == SNAKE_STATE_PAUSED) {
        s_s.state = SNAKE_STATE_PLAYING;
        s_s.paused_by_facedown = false;
        sync_overlays();
        orb_feedback(ORB_FB_TICK, s_s.score_lbl);
    } else if (s_s.state == SNAKE_STATE_OVER) {
        s_s.new_record = false;
        s_s.paused_by_facedown = false;
        snake_engine_reset(&s_s.eng, s_s.arena_img);
        s_s.state = SNAKE_STATE_PLAYING;
        update_hud_scores();
        sync_overlays();
        orb_feedback(ORB_FB_TICK, s_s.score_lbl);
    }
}

static void touch_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    lv_point_t pt = {ORB_SCREEN_CX, ORB_SCREEN_CY};
    if (indev) {
        lv_indev_get_point(indev, &pt);
    }

    if (code == LV_EVENT_PRESSED) {
        s_s.press_x = pt.x;
        s_s.press_y = pt.y;
        s_s.press_ms = orb_platform_uptime_ms();
        s_s.moved_far = false;
    } else if (code == LV_EVENT_PRESSING) {
        if (abs(pt.x - s_s.press_x) > 16 || abs(pt.y - s_s.press_y) > 16) {
            s_s.moved_far = true;
        }
    } else if (code == LV_EVENT_RELEASED) {
        if (!s_s.moved_far && (orb_platform_uptime_ms() - s_s.press_ms) <= 450u) {
            handle_tap();
        }
    }
}

static void snake_on_enter(lv_obj_t *parent)
{
    lv_memzero(&s_s, sizeof(s_s));
    s_s.state = SNAKE_STATE_READY;
    const orb_imu_state_t *init_imu = orb_app_get_imu_state();
    s_s.prev_face_down = (init_imu && init_imu->face_down);

    int32_t saved_best = 0;
    if (orb_platform_kv_get_i32(SNAKE_KV_BEST_KEY, &saved_best) && saved_best > 0) {
        s_s.best_score = saved_best;
    }

    /* Arena container (shaken horizontally on collision via orb_feedback WARN) */
    s_s.arena_wrap = lv_obj_create(parent);
    orb_theme_style_clean(s_s.arena_wrap);
    lv_obj_set_size(s_s.arena_wrap, SNAKE_ARENA_SIZE, SNAKE_ARENA_SIZE);
    lv_obj_center(s_s.arena_wrap);
    lv_obj_remove_flag(s_s.arena_wrap, LV_OBJ_FLAG_CLICKABLE);

    if (snake_engine_init(&s_s.eng)) {
        s_s.arena_img = lv_image_create(s_s.arena_wrap);
        lv_image_set_src(s_s.arena_img, s_s.eng.fb_buf);
        lv_obj_set_pos(s_s.arena_img, 0, 0);
        lv_obj_remove_flag(s_s.arena_img, LV_OBJ_FLAG_CLICKABLE);
    }

    /* Minimal floating score HUD at top of circular arena */
    s_s.score_lbl = lv_label_create(parent);
    lv_obj_set_width(s_s.score_lbl, 180);
    lv_obj_set_pos(s_s.score_lbl, (ORB_SCREEN_W - 180) / 2, 48);
    lv_obj_set_style_text_align(s_s.score_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.score_lbl, ORB_FONT_TITLE, 0);
    lv_obj_set_style_text_color(s_s.score_lbl, orb_color_hex(0xFFFFFF), 0);

    s_s.best_lbl = lv_label_create(parent);
    lv_obj_set_width(s_s.best_lbl, 180);
    lv_obj_set_pos(s_s.best_lbl, (ORB_SCREEN_W - 180) / 2, 86);
    lv_obj_set_style_text_align(s_s.best_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.best_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_s.best_lbl, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);

    /* Ready pill at bottom of arena */
    s_s.ready_pill = lv_obj_create(parent);
    orb_theme_style_clean(s_s.ready_pill);
    lv_obj_set_size(s_s.ready_pill, 232, 40);
    lv_obj_set_pos(s_s.ready_pill, (ORB_SCREEN_W - 232) / 2, 366);
    lv_obj_set_style_radius(s_s.ready_pill, ORB_RADIUS_PILL, 0);
    lv_obj_set_style_bg_color(s_s.ready_pill, orb_color_hex(ORB_COLOR_SURFACE_HEX), 0);
    lv_obj_set_style_bg_opa(s_s.ready_pill, 220, 0);
    lv_obj_set_style_border_color(s_s.ready_pill, orb_color_hex(ORB_ACCENT_SNAKE_1), 0);
    lv_obj_set_style_border_opa(s_s.ready_pill, 90, 0);
    lv_obj_set_style_border_width(s_s.ready_pill, 1, 0);
    lv_obj_remove_flag(s_s.ready_pill, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *ready_lbl = lv_label_create(s_s.ready_pill);
    lv_obj_center(ready_lbl);
    lv_obj_set_style_text_font(ready_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(ready_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_label_set_text(ready_lbl, "倾斜转向 · 轻点开始");

    /* Pause overlay card */
    s_s.pause_card = lv_obj_create(parent);
    orb_theme_style_clean(s_s.pause_card);
    lv_obj_set_size(s_s.pause_card, 232, 96);
    lv_obj_center(s_s.pause_card);
    lv_obj_set_style_radius(s_s.pause_card, ORB_RADIUS_CARD, 0);
    lv_obj_set_style_bg_color(s_s.pause_card, orb_color_hex(ORB_COLOR_SURFACE_HEX), 0);
    lv_obj_set_style_bg_opa(s_s.pause_card, 230, 0);
    lv_obj_set_style_border_color(s_s.pause_card, orb_color_hex(ORB_ACCENT_SNAKE_1), 0);
    lv_obj_set_style_border_opa(s_s.pause_card, 110, 0);
    lv_obj_set_style_border_width(s_s.pause_card, 1, 0);
    lv_obj_remove_flag(s_s.pause_card, LV_OBJ_FLAG_CLICKABLE);

    s_s.pause_title_lbl = lv_label_create(s_s.pause_card);
    lv_obj_set_width(s_s.pause_title_lbl, 212);
    lv_obj_set_pos(s_s.pause_title_lbl, 10, 20);
    lv_obj_set_style_text_align(s_s.pause_title_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.pause_title_lbl, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(s_s.pause_title_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_label_set_text(s_s.pause_title_lbl, "已暂停");

    s_s.pause_sub_lbl = lv_label_create(s_s.pause_card);
    lv_obj_set_width(s_s.pause_sub_lbl, 212);
    lv_obj_set_pos(s_s.pause_sub_lbl, 10, 56);
    lv_obj_set_style_text_align(s_s.pause_sub_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.pause_sub_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_s.pause_sub_lbl, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);
    lv_label_set_text(s_s.pause_sub_lbl, "轻点继续");

    /* Game Over overlay card */
    s_s.over_card = lv_obj_create(parent);
    orb_theme_style_clean(s_s.over_card);
    lv_obj_set_size(s_s.over_card, 252, 214);
    lv_obj_center(s_s.over_card);
    lv_obj_set_style_radius(s_s.over_card, ORB_RADIUS_CARD, 0);
    lv_obj_set_style_bg_color(s_s.over_card, orb_color_hex(ORB_COLOR_SURFACE_HEX), 0);
    lv_obj_set_style_bg_opa(s_s.over_card, 232, 0);
    lv_obj_set_style_border_color(s_s.over_card, orb_color_hex(ORB_ACCENT_SNAKE_1), 0);
    lv_obj_set_style_border_opa(s_s.over_card, 110, 0);
    lv_obj_set_style_border_width(s_s.over_card, 1, 0);
    lv_obj_remove_flag(s_s.over_card, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *over_title = lv_label_create(s_s.over_card);
    lv_obj_set_width(over_title, 220);
    lv_obj_set_pos(over_title, 16, 20);
    lv_obj_set_style_text_align(over_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(over_title, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(over_title, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);
    lv_label_set_text(over_title, "游戏结束");

    s_s.over_score_lbl = lv_label_create(s_s.over_card);
    lv_obj_set_width(s_s.over_score_lbl, 220);
    lv_obj_set_pos(s_s.over_score_lbl, 16, 52);
    lv_obj_set_style_text_align(s_s.over_score_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.over_score_lbl, ORB_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(s_s.over_score_lbl, orb_color_hex(0xFFFFFF), 0);

    s_s.over_best_lbl = lv_label_create(s_s.over_card);
    lv_obj_set_width(s_s.over_best_lbl, 220);
    lv_obj_set_pos(s_s.over_best_lbl, 16, 134);
    lv_obj_set_style_text_align(s_s.over_best_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.over_best_lbl, ORB_FONT_BODY, 0);

    lv_obj_t *over_retry = lv_label_create(s_s.over_card);
    lv_obj_set_width(over_retry, 220);
    lv_obj_set_pos(over_retry, 16, 168);
    lv_obj_set_style_text_align(over_retry, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(over_retry, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(over_retry, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    lv_label_set_text(over_retry, "轻点再来一局");

    /* Full-screen transparent touch layer */
    s_s.touch_layer = lv_obj_create(parent);
    orb_theme_style_clean(s_s.touch_layer);
    lv_obj_set_size(s_s.touch_layer, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_set_pos(s_s.touch_layer, 0, 0);
    lv_obj_add_flag(s_s.touch_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_s.touch_layer, touch_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_s.touch_layer, touch_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_s.touch_layer, touch_event_cb, LV_EVENT_RELEASED, NULL);

    update_hud_scores();
    sync_overlays();
}

static void snake_on_exit(void)
{
    orb_power_hold(ORB_POWER_HOLD_SNAKE, false);
    snake_engine_deinit(&s_s.eng);
    lv_memzero(&s_s, sizeof(s_s));
}

static void snake_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    /* Auto-pause on transition to face-down */
    bool face_down = (imu && imu->face_down);
    bool flipped_down = face_down && !s_s.prev_face_down;
    s_s.prev_face_down = face_down;
    if (s_s.state == SNAKE_STATE_PLAYING && flipped_down) {
        s_s.state = SNAKE_STATE_PAUSED;
        s_s.paused_by_facedown = true;
        sync_overlays();
        orb_feedback(ORB_FB_TICK, s_s.arena_wrap);
        return;
    }

    if (s_s.state == SNAKE_STATE_OVER) {
        return;
    }

    s_s.step_accum_ms += dt_ms;
    if (s_s.step_accum_ms < SNAKE_STEP_MS) {
        return;
    }
    uint32_t step_ms = s_s.step_accum_ms;
    s_s.step_accum_ms = 0;

    float tx = (imu && imu->raw.valid) ? imu->tilt_x : 0.0f;
    float ty = (imu && imu->raw.valid) ? imu->tilt_y : 0.0f;
    bool moving = (s_s.state == SNAKE_STATE_PLAYING);

    snake_step_event_t evt = snake_engine_step(&s_s.eng, step_ms, tx, ty, moving, s_s.arena_img);
    if (evt == SNAKE_EVT_ATE_FOOD) {
        update_hud_scores();
        orb_feedback(ORB_FB_TICK, s_s.score_lbl);
    } else if (evt == SNAKE_EVT_ATE_BONUS) {
        update_hud_scores();
        orb_feedback(ORB_FB_SUCCESS, s_s.score_lbl);
    } else if (evt == SNAKE_EVT_CRASHED) {
        s_s.state = SNAKE_STATE_OVER;
        if (s_s.eng.score > s_s.best_score) {
            s_s.best_score = s_s.eng.score;
            s_s.new_record = true;
            orb_platform_kv_set_i32(SNAKE_KV_BEST_KEY, s_s.best_score);
        }
        update_hud_scores();
        sync_overlays();
        orb_feedback(ORB_FB_WARN, s_s.arena_wrap);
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
