#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_platform.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "snake/snake_engine.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define SNAKE_KV_BEST_KEY        "snake_best"

/* Even screen origin (98, 100) for 268x268 arena -> exact 2-px CO5300 rounder alignment */
#define SNAKE_ARENA_X            98
#define SNAKE_ARENA_Y            100

/* Touch swipe & optional strong-tilt fallback thresholds */
#define SNAKE_SWIPE_THRESH_PX    24
#define SNAKE_TILT_TOUCH_HOLD_MS 1500u
#define SNAKE_TILT_ENGAGE        0.48f
#define SNAKE_TILT_SECONDARY     0.42f
#define SNAKE_TILT_RELEASE       0.28f

/* Pure Nokia monochrome UI colors */
#define SNAKE_UI_BG_HEX          0x000000u
#define SNAKE_UI_FG_HEX          0xFFFFFFu
#define SNAKE_UI_FG_SOFT_HEX     0xF4F4F0u
#define SNAKE_UI_BORDER_HEX      0xE4E4E0u
#define SNAKE_UI_SUB_HEX         0xA8A8A4u
#define SNAKE_UI_MUT_HEX         0x787874u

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
    bool           won_game;
    bool           paused_by_facedown;
    bool           prev_face_down;

    /* Touch swipe & tap detection */
    bool           moved_far;
    bool           swipe_fired;
    int32_t        press_x;
    int32_t        press_y;
    int32_t        swipe_x;
    int32_t        swipe_y;
    uint32_t       press_ms;
    uint32_t       last_touch_steer_ms;

    /* Hysteresis latch for optional tilt steering */
    bool           tilt_latched;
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
    /* Disable global right-swipe back while actively swiping to steer; re-enable in READY/PAUSED/OVER */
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
            lv_label_set_text(s_s.over_title_lbl, s_s.won_game ? "满屏通关" : "游戏结束");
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

static void handle_tap(void)
{
    if (s_s.state == SNAKE_STATE_READY) {
        s_s.state = SNAKE_STATE_PLAYING;
        s_s.paused_by_facedown = false;
        s_s.tilt_latched = false;
        sync_overlays();
        orb_feedback(ORB_FB_TICK, NULL);
    } else if (s_s.state == SNAKE_STATE_PLAYING) {
        s_s.state = SNAKE_STATE_PAUSED;
        s_s.paused_by_facedown = false;
        sync_overlays();
        orb_feedback(ORB_FB_TICK, NULL);
    } else if (s_s.state == SNAKE_STATE_PAUSED) {
        s_s.state = SNAKE_STATE_PLAYING;
        s_s.paused_by_facedown = false;
        s_s.tilt_latched = false;
        sync_overlays();
        orb_feedback(ORB_FB_TICK, NULL);
    } else if (s_s.state == SNAKE_STATE_OVER) {
        s_s.new_record = false;
        s_s.won_game = false;
        s_s.paused_by_facedown = false;
        s_s.tilt_latched = false;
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

    if (code == LV_EVENT_PRESSED) {
        s_s.press_x = pt.x;
        s_s.press_y = pt.y;
        s_s.swipe_x = pt.x;
        s_s.swipe_y = pt.y;
        s_s.press_ms = orb_platform_uptime_ms();
        s_s.moved_far = false;
        s_s.swipe_fired = false;
    } else if (code == LV_EVENT_PRESSING) {
        if (abs(pt.x - s_s.press_x) > 16 || abs(pt.y - s_s.press_y) > 16) {
            s_s.moved_far = true;
        }
        if (s_s.state == SNAKE_STATE_PLAYING) {
            int32_t dx = pt.x - s_s.swipe_x;
            int32_t dy = pt.y - s_s.swipe_y;
            int32_t adx = abs(dx);
            int32_t ady = abs(dy);
            if (adx >= SNAKE_SWIPE_THRESH_PX || ady >= SNAKE_SWIPE_THRESH_PX) {
                snake_dir_t dir;
                if (adx >= ady) {
                    dir = (dx > 0) ? SNAKE_DIR_RIGHT : SNAKE_DIR_LEFT;
                } else {
                    dir = (dy > 0) ? SNAKE_DIR_DOWN : SNAKE_DIR_UP;
                }
                (void)snake_engine_queue_dir(&s_s.eng, dir);
                /* Advance swipe anchor so chained L-swipes (e.g. Right->Down) queue cleanly */
                s_s.swipe_x = pt.x;
                s_s.swipe_y = pt.y;
                s_s.swipe_fired = true;
                s_s.moved_far = true;
                s_s.last_touch_steer_ms = orb_platform_uptime_ms();
            }
        }
    } else if (code == LV_EVENT_RELEASED) {
        if (!s_s.moved_far && !s_s.swipe_fired &&
            (orb_platform_uptime_ms() - s_s.press_ms) <= 450u) {
            handle_tap();
        }
    }
}

static void apply_tilt_steering(const orb_imu_state_t *imu, uint32_t now_ms)
{
    if (!imu || !imu->raw.valid) return;
    /* Touch swipe takes priority over tilt to eliminate hand-tilt drift after swiping */
    if (s_s.last_touch_steer_ms != 0u &&
        (now_ms - s_s.last_touch_steer_ms) < SNAKE_TILT_TOUCH_HOLD_MS) {
        return;
    }

    float tx = imu->tilt_x;
    float ty = imu->tilt_y;
    float ax = fabsf(tx);
    float ay = fabsf(ty);
    float peak = (ax >= ay) ? ax : ay;

    if (peak < SNAKE_TILT_RELEASE) {
        s_s.tilt_latched = false;
        return;
    }
    if (peak < SNAKE_TILT_ENGAGE) {
        return;
    }
    if (s_s.eng.dir_q_len > 0u) {
        return;
    }

    snake_dir_t primary = (ax >= ay)
        ? ((tx > 0.0f) ? SNAKE_DIR_RIGHT : SNAKE_DIR_LEFT)
        : ((ty > 0.0f) ? SNAKE_DIR_DOWN  : SNAKE_DIR_UP);

    snake_dir_t chosen = primary;
    bool has_choice = true;

    if (primary == s_s.eng.dir) {
        has_choice = false;
    } else if (snake_dir_is_opposite(primary, s_s.eng.dir)) {
        /* Intentional diagonal tilt while opposing current heading: turn via secondary axis */
        float sec_mag = (ax >= ay) ? ay : ax;
        if (sec_mag >= SNAKE_TILT_SECONDARY) {
            chosen = (ax >= ay)
                ? ((ty > 0.0f) ? SNAKE_DIR_DOWN  : SNAKE_DIR_UP)
                : ((tx > 0.0f) ? SNAKE_DIR_RIGHT : SNAKE_DIR_LEFT);
            if (chosen == s_s.eng.dir || snake_dir_is_opposite(chosen, s_s.eng.dir)) {
                has_choice = false;
            }
        } else {
            has_choice = false;
        }
    }

    if (has_choice && snake_engine_queue_dir(&s_s.eng, chosen)) {
        s_s.tilt_latched = true;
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

    /* Square pixel arena centered inside the circular safe zone (zero corner clipping) */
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

    /* Minimal monochrome pixel HUD in top circular safe arc (never overlaps board) */
    s_s.score_tag_lbl = lv_label_create(parent);
    lv_obj_set_width(s_s.score_tag_lbl, 140);
    lv_obj_set_pos(s_s.score_tag_lbl, (ORB_SCREEN_W - 140) / 2, 24);
    lv_obj_set_style_text_align(s_s.score_tag_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.score_tag_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_letter_space(s_s.score_tag_lbl, 3, 0);
    lv_obj_set_style_text_color(s_s.score_tag_lbl, orb_color_hex(SNAKE_UI_MUT_HEX), 0);
    lv_label_set_text(s_s.score_tag_lbl, "SCORE");

    s_s.score_lbl = lv_label_create(parent);
    lv_obj_set_width(s_s.score_lbl, 180);
    lv_obj_set_pos(s_s.score_lbl, (ORB_SCREEN_W - 180) / 2, 39);
    lv_obj_set_style_text_align(s_s.score_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.score_lbl, ORB_FONT_TITLE, 0);
    lv_obj_set_style_text_letter_space(s_s.score_lbl, 2, 0);
    lv_obj_set_style_text_color(s_s.score_lbl, orb_color_hex(SNAKE_UI_FG_HEX), 0);

    s_s.best_lbl = lv_label_create(parent);
    lv_obj_set_width(s_s.best_lbl, 180);
    lv_obj_set_pos(s_s.best_lbl, (ORB_SCREEN_W - 180) / 2, 78);
    lv_obj_set_style_text_align(s_s.best_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.best_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_letter_space(s_s.best_lbl, 2, 0);
    lv_obj_set_style_text_color(s_s.best_lbl, orb_color_hex(SNAKE_UI_SUB_HEX), 0);

    /* Ready prompt bar strictly below the board in bottom safe arc */
    s_s.ready_bar = lv_obj_create(parent);
    style_nokia_box(s_s.ready_bar, 226, 36, 120, 382);

    lv_obj_t *ready_lbl = lv_label_create(s_s.ready_bar);
    lv_obj_center(ready_lbl);
    lv_obj_set_style_text_font(ready_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(ready_lbl, orb_color_hex(SNAKE_UI_FG_SOFT_HEX), 0);
    lv_label_set_text(ready_lbl, "轻点开始 · 滑动转向");

    /* Pause overlay dialog (opaque Nokia monochrome frame, zero alpha blend cost) */
    s_s.pause_card = lv_obj_create(parent);
    style_nokia_box(s_s.pause_card, 224, 102, 120, 182);

    s_s.pause_title_lbl = lv_label_create(s_s.pause_card);
    lv_obj_set_width(s_s.pause_title_lbl, 204);
    lv_obj_set_pos(s_s.pause_title_lbl, 8, 18);
    lv_obj_set_style_text_align(s_s.pause_title_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.pause_title_lbl, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(s_s.pause_title_lbl, orb_color_hex(SNAKE_UI_FG_HEX), 0);
    lv_label_set_text(s_s.pause_title_lbl, "已暂停");

    s_s.pause_sub_lbl = lv_label_create(s_s.pause_card);
    lv_obj_set_width(s_s.pause_sub_lbl, 204);
    lv_obj_set_pos(s_s.pause_sub_lbl, 8, 56);
    lv_obj_set_style_text_align(s_s.pause_sub_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.pause_sub_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_s.pause_sub_lbl, orb_color_hex(SNAKE_UI_SUB_HEX), 0);
    lv_label_set_text(s_s.pause_sub_lbl, "轻点继续");

    /* Game Over overlay dialog (centered cleanly inside arena, zero clipping) */
    s_s.over_card = lv_obj_create(parent);
    style_nokia_box(s_s.over_card, 232, 202, 116, 132);

    s_s.over_title_lbl = lv_label_create(s_s.over_card);
    lv_obj_set_width(s_s.over_title_lbl, 212);
    lv_obj_set_pos(s_s.over_title_lbl, 8, 16);
    lv_obj_set_style_text_align(s_s.over_title_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.over_title_lbl, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(s_s.over_title_lbl, orb_color_hex(SNAKE_UI_FG_SOFT_HEX), 0);
    lv_label_set_text(s_s.over_title_lbl, "游戏结束");

    s_s.over_score_lbl = lv_label_create(s_s.over_card);
    lv_obj_set_width(s_s.over_score_lbl, 212);
    lv_obj_set_pos(s_s.over_score_lbl, 8, 48);
    lv_obj_set_style_text_align(s_s.over_score_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.over_score_lbl, ORB_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(s_s.over_score_lbl, orb_color_hex(SNAKE_UI_FG_HEX), 0);

    s_s.over_best_lbl = lv_label_create(s_s.over_card);
    lv_obj_set_width(s_s.over_best_lbl, 212);
    lv_obj_set_pos(s_s.over_best_lbl, 8, 132);
    lv_obj_set_style_text_align(s_s.over_best_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.over_best_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_letter_space(s_s.over_best_lbl, 2, 0);

    lv_obj_t *over_retry = lv_label_create(s_s.over_card);
    lv_obj_set_width(over_retry, 212);
    lv_obj_set_pos(over_retry, 8, 158);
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
    /* Auto-pause on transition to face-down */
    bool face_down = (imu && imu->face_down);
    bool flipped_down = face_down && !s_s.prev_face_down;
    s_s.prev_face_down = face_down;
    if (s_s.state == SNAKE_STATE_PLAYING && flipped_down) {
        s_s.state = SNAKE_STATE_PAUSED;
        s_s.paused_by_facedown = true;
        sync_overlays();
        orb_feedback(ORB_FB_TICK, NULL);
        return;
    }

    if (s_s.state != SNAKE_STATE_PLAYING) {
        return;
    }

    apply_tilt_steering(imu, orb_platform_uptime_ms());

    snake_step_event_t evt = snake_engine_tick(&s_s.eng, dt_ms, true, s_s.arena_img);
    if (evt == SNAKE_EVT_ATE_FOOD) {
        update_hud_scores(false);
        orb_feedback(ORB_FB_TICK, NULL);
    } else if (evt == SNAKE_EVT_CRASHED || evt == SNAKE_EVT_WON) {
        s_s.state = SNAKE_STATE_OVER;
        s_s.won_game = (evt == SNAKE_EVT_WON);
        if (s_s.eng.score > s_s.best_score) {
            s_s.best_score = s_s.eng.score;
            s_s.new_record = true;
            orb_platform_kv_set_i32(SNAKE_KV_BEST_KEY, s_s.best_score);
        }
        update_hud_scores(false);
        sync_overlays();
        orb_feedback(s_s.won_game ? ORB_FB_SUCCESS : ORB_FB_WARN, NULL);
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
