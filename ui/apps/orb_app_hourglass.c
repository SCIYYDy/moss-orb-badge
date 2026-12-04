#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_platform.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "hourglass/hg_sand.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define HG_KV_MINUTES_KEY   "hg_min"
#define HG_DEFAULT_MINUTES  25
#define HG_MIN_MINUTES      1
#define HG_MAX_MINUTES      60
#define HG_DIAL_DEG_PER_MIN 15.0f
#define HG_RING_SIZE        436
#define HG_SAND_STEP_MS     33

typedef enum {
    HG_STATE_IDLE = 0,
    HG_STATE_RUNNING,
    HG_STATE_PAUSED,
    HG_STATE_DONE,
} hg_state_t;

typedef struct {
    lv_obj_t *ring;
    lv_obj_t *ring_glow;
    lv_obj_t *dial_dot;
    lv_obj_t *tag_lbl;
    lv_obj_t *time_lbl;
    lv_obj_t *hint_lbl;
    lv_obj_t *sand_img;
    lv_obj_t *touch_layer;

    hg_sand_sim_t sand;
    hg_state_t    state;

    int32_t  duration_min;
    uint32_t total_ms;
    uint32_t remain_ms;
    int32_t  last_shown_sec;

    bool     invert_flow;
    float    filt_gx;
    float    filt_gy;
    uint32_t sand_accum_ms;
    uint32_t pulse_ms;

    bool     chime_pending;
    uint32_t chime_delay_ms;

    /* Rim crown dial & tap state */
    bool     dial_active;
    bool     moved_far;
    int32_t  press_x;
    int32_t  press_y;
    uint32_t press_ms;
    float    dial_last_ang;
    float    dial_accum_deg;
} hourglass_ctx_t;

static hourglass_ctx_t s_h;

static float wrap_pi(float a)
{
    while (a >  (float)M_PI) a -= 2.0f * (float)M_PI;
    while (a < -(float)M_PI) a += 2.0f * (float)M_PI;
    return a;
}

static void update_time_label(bool force)
{
    uint32_t sec_ceil = (s_h.remain_ms + 999u) / 1000u;
    if (s_h.state == HG_STATE_DONE) sec_ceil = 0;
    if (!force && (int32_t)sec_ceil == s_h.last_shown_sec) return;
    s_h.last_shown_sec = (int32_t)sec_ceil;

    uint32_t m = sec_ceil / 60u;
    uint32_t s = sec_ceil % 60u;
    char buf[16];
    snprintf(buf, sizeof(buf), "%02u:%02u", (unsigned)m, (unsigned)s);
    lv_label_set_text(s_h.time_lbl, buf);
}

static void update_ring_progress(void)
{
    if (s_h.state == HG_STATE_IDLE) {
        /* Show dialed minutes out of 60 on the outer crown ring */
        lv_arc_set_range(s_h.ring, 0, HG_MAX_MINUTES);
        lv_arc_set_value(s_h.ring, s_h.duration_min);
    } else if (s_h.state == HG_STATE_DONE) {
        lv_arc_set_range(s_h.ring, 0, 1000);
        lv_arc_set_value(s_h.ring, 1000);
    } else {
        lv_arc_set_range(s_h.ring, 0, 1000);
        int32_t v = (s_h.total_ms > 0)
                    ? (int32_t)(((uint64_t)s_h.remain_ms * 1000ULL) / s_h.total_ms)
                    : 0;
        lv_arc_set_value(s_h.ring, v);
    }
}

static void sync_labels_for_state(void)
{
    orb_power_hold(ORB_POWER_HOLD_HOURGLASS, s_h.state == HG_STATE_RUNNING);
    lv_obj_set_style_arc_width(s_h.ring, 8, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_h.ring, orb_color_hex(ORB_ACCENT_HOURGLASS_1), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_h.ring, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_add_flag(s_h.ring_glow, LV_OBJ_FLAG_HIDDEN);

    switch (s_h.state) {
        case HG_STATE_IDLE:
            if (s_h.dial_active) {
                char buf[32];
                snprintf(buf, sizeof(buf), "设定时长 · %d 分钟", (int)s_h.duration_min);
                lv_label_set_text(s_h.tag_lbl, buf);
            } else {
                lv_label_set_text(s_h.tag_lbl, "准备就绪");
            }
            lv_obj_set_style_text_color(s_h.tag_lbl, orb_color_hex(ORB_ACCENT_HOURGLASS_2), 0);
            lv_obj_set_style_text_opa(s_h.tag_lbl, 0xCC, 0);
            lv_obj_set_style_text_color(s_h.time_lbl, orb_color_hex(0xFFFFFF), 0);
            lv_label_set_text(s_h.hint_lbl, "拨动边缘调时 · 翻转开始");
            break;

        case HG_STATE_RUNNING:
            lv_label_set_text(s_h.tag_lbl, "FOCUS");
            lv_obj_set_style_text_color(s_h.tag_lbl, orb_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_text_opa(s_h.tag_lbl, 0xA8, 0);
            lv_obj_set_style_text_color(s_h.time_lbl, orb_color_hex(0xFFFFFF), 0);
            lv_label_set_text(s_h.hint_lbl, "轻点暂停 · 翻转重开");
            break;

        case HG_STATE_PAUSED:
            lv_label_set_text(s_h.tag_lbl, "已暂停");
            lv_obj_set_style_text_color(s_h.tag_lbl, orb_color_hex(ORB_ACCENT_HOURGLASS_2), 0);
            lv_obj_set_style_text_opa(s_h.tag_lbl, 0xE0, 0);
            lv_obj_set_style_text_color(s_h.time_lbl, orb_color_hex(ORB_ACCENT_HOURGLASS_2), 0);
            lv_label_set_text(s_h.hint_lbl, "轻点继续 · 翻转重开");
            break;

        case HG_STATE_DONE:
            lv_label_set_text(s_h.tag_lbl, "时间到");
            lv_obj_set_style_text_color(s_h.tag_lbl, orb_color_hex(ORB_ACCENT_HOURGLASS_2), 0);
            lv_obj_set_style_text_opa(s_h.tag_lbl, LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(s_h.time_lbl, orb_color_hex(ORB_ACCENT_HOURGLASS_2), 0);
            lv_label_set_text(s_h.hint_lbl, "翻转重开 · 轻点重置");
            lv_obj_remove_flag(s_h.ring_glow, LV_OBJ_FLAG_HIDDEN);
            break;
    }
}

static void position_dial_dot(float angle_rad)
{
    const float r = (float)(HG_RING_SIZE / 2) - 4.0f;
    int32_t cx = ORB_SCREEN_CX + (int32_t)lroundf(cosf(angle_rad) * r);
    int32_t cy = ORB_SCREEN_CY + (int32_t)lroundf(sinf(angle_rad) * r);
    lv_obj_set_pos(s_h.dial_dot, cx - 8, cy - 8);
    lv_obj_remove_flag(s_h.dial_dot, LV_OBJ_FLAG_HIDDEN);
}

static void reset_to_idle(bool reset_sand)
{
    s_h.state = HG_STATE_IDLE;
    s_h.invert_flow = false;
    s_h.total_ms = (uint32_t)s_h.duration_min * 60000u;
    s_h.remain_ms = s_h.total_ms;
    s_h.chime_pending = false;
    s_h.pulse_ms = 0;
    if (reset_sand) {
        hg_sand_reset(&s_h.sand, true, s_h.sand_img);
    }
    update_time_label(true);
    update_ring_progress();
    sync_labels_for_state();
}

static void start_or_restart_on_flip(bool from_flip_event)
{
    if (s_h.state == HG_STATE_IDLE) {
        s_h.invert_flow = false;
    } else if (from_flip_event) {
        /* Flipping reverses flow direction (bottom->top or top->bottom) */
        s_h.invert_flow = !s_h.invert_flow;
    }

    s_h.total_ms = (uint32_t)s_h.duration_min * 60000u;
    s_h.remain_ms = s_h.total_ms;
    s_h.state = HG_STATE_RUNNING;
    s_h.chime_pending = false;
    s_h.pulse_ms = 0;

    hg_sand_reset(&s_h.sand, !s_h.invert_flow, s_h.sand_img);
    update_time_label(true);
    update_ring_progress();
    sync_labels_for_state();
    orb_feedback(ORB_FB_TICK, s_h.time_lbl);
}

static void adjust_minutes(int delta)
{
    int32_t next = s_h.duration_min + delta;
    if (next < HG_MIN_MINUTES) next = HG_MIN_MINUTES;
    if (next > HG_MAX_MINUTES) next = HG_MAX_MINUTES;
    if (next == s_h.duration_min && s_h.state == HG_STATE_IDLE) return;

    bool was_done = (s_h.state == HG_STATE_DONE);
    s_h.duration_min = next;
    orb_platform_kv_set_i32(HG_KV_MINUTES_KEY, s_h.duration_min);
    reset_to_idle(was_done);
    orb_feedback(ORB_FB_TICK, s_h.time_lbl);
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
        float dx = (float)(pt.x - ORB_SCREEN_CX);
        float dy = (float)(pt.y - ORB_SCREEN_CY);
        float r = hypotf(dx, dy);
        s_h.press_x = pt.x;
        s_h.press_y = pt.y;
        s_h.press_ms = orb_platform_uptime_ms();
        s_h.moved_far = false;
        s_h.dial_active = false;

        if ((s_h.state == HG_STATE_IDLE || s_h.state == HG_STATE_DONE) && r >= 120.0f) {
            s_h.dial_active = true;
            s_h.dial_last_ang = atan2f(dy, dx);
            s_h.dial_accum_deg = 0.0f;
            position_dial_dot(s_h.dial_last_ang);
            sync_labels_for_state();
        }
    } else if (code == LV_EVENT_PRESSING) {
        if (abs(pt.x - s_h.press_x) > 14 || abs(pt.y - s_h.press_y) > 14) {
            s_h.moved_far = true;
        }
        if (s_h.dial_active) {
            float dx = (float)(pt.x - ORB_SCREEN_CX);
            float dy = (float)(pt.y - ORB_SCREEN_CY);
            if (hypotf(dx, dy) >= 55.0f) {
                float ang = atan2f(dy, dx);
                float d_ang = wrap_pi(ang - s_h.dial_last_ang);
                s_h.dial_last_ang = ang;
                s_h.dial_accum_deg += d_ang * (180.0f / (float)M_PI);

                while (s_h.dial_accum_deg >= HG_DIAL_DEG_PER_MIN) {
                    s_h.dial_accum_deg -= HG_DIAL_DEG_PER_MIN;
                    adjust_minutes(1);
                }
                while (s_h.dial_accum_deg <= -HG_DIAL_DEG_PER_MIN) {
                    s_h.dial_accum_deg += HG_DIAL_DEG_PER_MIN;
                    adjust_minutes(-1);
                }
                position_dial_dot(ang);
            }
        }
    } else if (code == LV_EVENT_RELEASED) {
        if (s_h.dial_active) {
            s_h.dial_active = false;
            lv_obj_add_flag(s_h.dial_dot, LV_OBJ_FLAG_HIDDEN);
            sync_labels_for_state();
        } else if (!s_h.moved_far && (orb_platform_uptime_ms() - s_h.press_ms) <= 450u) {
            if (s_h.state == HG_STATE_IDLE) {
                start_or_restart_on_flip(false);
            } else if (s_h.state == HG_STATE_RUNNING) {
                s_h.state = HG_STATE_PAUSED;
                sync_labels_for_state();
                orb_feedback(ORB_FB_TICK, s_h.time_lbl);
            } else if (s_h.state == HG_STATE_PAUSED) {
                s_h.state = HG_STATE_RUNNING;
                sync_labels_for_state();
                orb_feedback(ORB_FB_TICK, s_h.time_lbl);
            } else if (s_h.state == HG_STATE_DONE) {
                reset_to_idle(true);
                orb_feedback(ORB_FB_TICK, s_h.time_lbl);
            }
        }
    } else if (code == LV_EVENT_PRESS_LOST) {
        if (s_h.dial_active) {
            s_h.dial_active = false;
            lv_obj_add_flag(s_h.dial_dot, LV_OBJ_FLAG_HIDDEN);
            sync_labels_for_state();
        }
    }
}

static void hourglass_on_enter(lv_obj_t *parent)
{
    lv_memzero(&s_h, sizeof(s_h));

    int32_t saved_min = HG_DEFAULT_MINUTES;
    if (orb_platform_kv_get_i32(HG_KV_MINUTES_KEY, &saved_min) &&
        saved_min >= HG_MIN_MINUTES && saved_min <= HG_MAX_MINUTES) {
        s_h.duration_min = saved_min;
    } else {
        s_h.duration_min = HG_DEFAULT_MINUTES;
    }
    s_h.total_ms = (uint32_t)s_h.duration_min * 60000u;
    s_h.remain_ms = s_h.total_ms;
    s_h.state = HG_STATE_IDLE;
    s_h.filt_gy = 0.65f;
    s_h.last_shown_sec = -1;

    /* Outer pulsing glow ring (visible when timer completes) */
    s_h.ring_glow = lv_arc_create(parent);
    lv_obj_remove_style_all(s_h.ring_glow);
    lv_obj_set_size(s_h.ring_glow, HG_RING_SIZE + 12, HG_RING_SIZE + 12);
    lv_obj_center(s_h.ring_glow);
    lv_arc_set_rotation(s_h.ring_glow, 270);
    lv_arc_set_bg_angles(s_h.ring_glow, 0, 360);
    lv_arc_set_angles(s_h.ring_glow, 0, 360);
    lv_obj_set_style_arc_opa(s_h.ring_glow, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_h.ring_glow, orb_color_hex(ORB_ACCENT_HOURGLASS_2), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_h.ring_glow, 90, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_h.ring_glow, 20, LV_PART_INDICATOR);
    lv_obj_remove_flag(s_h.ring_glow, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_h.ring_glow, LV_OBJ_FLAG_HIDDEN);

    /* Glowing amber rim progress ring */
    s_h.ring = lv_arc_create(parent);
    lv_obj_remove_style_all(s_h.ring);
    lv_obj_set_size(s_h.ring, HG_RING_SIZE, HG_RING_SIZE);
    lv_obj_center(s_h.ring);
    lv_arc_set_rotation(s_h.ring, 270);
    lv_arc_set_bg_angles(s_h.ring, 0, 360);
    lv_obj_set_style_arc_color(s_h.ring, orb_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_h.ring, 0x1A, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_h.ring, 8, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_h.ring, orb_color_hex(ORB_ACCENT_HOURGLASS_1), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_h.ring, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_h.ring, 8, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_h.ring, true, LV_PART_INDICATOR);
    lv_obj_remove_flag(s_h.ring, LV_OBJ_FLAG_CLICKABLE);

    /* Crown dial thumb dot */
    s_h.dial_dot = lv_obj_create(parent);
    orb_theme_style_clean(s_h.dial_dot);
    lv_obj_set_size(s_h.dial_dot, 16, 16);
    lv_obj_set_style_radius(s_h.dial_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_h.dial_dot, orb_color_hex(ORB_ACCENT_HOURGLASS_2), 0);
    lv_obj_set_style_bg_opa(s_h.dial_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_h.dial_dot, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(s_h.dial_dot, 2, 0);
    lv_obj_remove_flag(s_h.dial_dot, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_h.dial_dot, LV_OBJ_FLAG_HIDDEN);

    /* Top status label */
    s_h.tag_lbl = lv_label_create(parent);
    lv_obj_set_width(s_h.tag_lbl, 260);
    lv_obj_set_pos(s_h.tag_lbl, (ORB_SCREEN_W - 260) / 2, 34);
    lv_obj_set_style_text_align(s_h.tag_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_h.tag_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_letter_space(s_h.tag_lbl, 2, 0);

    /* Giant ExtraLight tabular numerals */
    s_h.time_lbl = lv_label_create(parent);
    lv_obj_set_width(s_h.time_lbl, 320);
    lv_obj_set_pos(s_h.time_lbl, (ORB_SCREEN_W - 320) / 2, 60);
    lv_obj_set_style_text_align(s_h.time_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_h.time_lbl, ORB_FONT_DISPLAY, 0);
    lv_obj_set_style_text_letter_space(s_h.time_lbl, 2, 0);

    /* Cellular-automaton hourglass silhouette canvas */
    if (hg_sand_init(&s_h.sand, true)) {
        s_h.sand_img = lv_image_create(parent);
        lv_image_set_src(s_h.sand_img, s_h.sand.fb_buf);
        lv_obj_set_pos(s_h.sand_img, (ORB_SCREEN_W - HG_CANVAS_W) / 2, 142);
        lv_obj_remove_flag(s_h.sand_img, LV_OBJ_FLAG_CLICKABLE);
    }

    /* Subtle bottom hint inside safe bezel */
    s_h.hint_lbl = lv_label_create(parent);
    lv_obj_set_width(s_h.hint_lbl, 240);
    lv_obj_set_pos(s_h.hint_lbl, (ORB_SCREEN_W - 240) / 2, 398);
    lv_obj_set_style_text_align(s_h.hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_h.hint_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_h.hint_lbl, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);

    /* Full-screen transparent touch capture layer */
    s_h.touch_layer = lv_obj_create(parent);
    orb_theme_style_clean(s_h.touch_layer);
    lv_obj_set_size(s_h.touch_layer, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_set_pos(s_h.touch_layer, 0, 0);
    lv_obj_add_flag(s_h.touch_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_h.touch_layer, touch_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_h.touch_layer, touch_event_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_h.touch_layer, touch_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_h.touch_layer, touch_event_cb, LV_EVENT_PRESS_LOST, NULL);

    update_time_label(true);
    update_ring_progress();
    sync_labels_for_state();
}

static void hourglass_on_exit(void)
{
    orb_power_hold(ORB_POWER_HOLD_HOURGLASS, false);
    hg_sand_deinit(&s_h.sand);
    lv_memzero(&s_h, sizeof(s_h));
}

static void hourglass_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    /* 1. Flip event starts or restarts countdown */
    if (imu && imu->flipped) {
        start_or_restart_on_flip(true);
    }

    /* 2. Countdown update */
    if (s_h.state == HG_STATE_RUNNING) {
        if (s_h.remain_ms > dt_ms) {
            s_h.remain_ms -= dt_ms;
            update_time_label(false);
            update_ring_progress();
        } else {
            s_h.remain_ms = 0;
            s_h.state = HG_STATE_DONE;
            s_h.pulse_ms = 0;
            s_h.chime_pending = true;
            s_h.chime_delay_ms = 140;
            update_time_label(true);
            update_ring_progress();
            sync_labels_for_state();
            orb_power_notify_activity(ORB_POWER_ACT_APP);
            orb_feedback(ORB_FB_SUCCESS, s_h.time_lbl);
        }
    }

    /* 3. Secondary speaker chime note after timer completion */
    if (s_h.chime_pending) {
        if (s_h.chime_delay_ms > dt_ms) {
            s_h.chime_delay_ms -= dt_ms;
        } else {
            s_h.chime_pending = false;
            if (!orb_feedback_is_muted()) {
                orb_platform_play_tone(1568, 90);
            }
        }
    }

    /* 4. Outer ring glowing pulse when timer is done */
    if (s_h.state == HG_STATE_DONE) {
        s_h.pulse_ms += dt_ms;
        float s = 0.5f + 0.5f * sinf((float)s_h.pulse_ms * 0.0055f);
        lv_opa_t g_opa = (lv_opa_t)(35 + (int32_t)lroundf(s * 125.0f));
        lv_obj_set_style_arc_opa(s_h.ring_glow, g_opa, LV_PART_INDICATOR);
        lv_obj_set_style_arc_width(s_h.ring_glow, 16 + (int32_t)lroundf(s * 8.0f), LV_PART_INDICATOR);
        lv_obj_set_style_arc_width(s_h.ring, 8 + (int32_t)lroundf(s * 4.0f), LV_PART_INDICATOR);
        uint8_t mix = (uint8_t)lroundf(s * 160.0f);
        lv_color_t c = lv_color_mix(orb_color_hex(0xFFF3C4), orb_color_hex(ORB_ACCENT_HOURGLASS_1), mix);
        lv_obj_set_style_arc_color(s_h.ring, c, LV_PART_INDICATOR);
    }

    /* 5. Compute smooth 2D gravity vector from IMU tilt & flow inversion */
    float base_gy = s_h.invert_flow ? -0.68f : 0.68f;
    float raw_gx = (imu && imu->raw.valid) ? (imu->tilt_x * 1.15f) : 0.0f;
    float raw_gy = (imu && imu->raw.valid && fabsf(imu->tilt_y) > 0.22f)
                   ? (imu->tilt_y * 1.15f)
                   : base_gy;
    s_h.filt_gx = s_h.filt_gx * 0.75f + raw_gx * 0.25f;
    s_h.filt_gy = s_h.filt_gy * 0.75f + raw_gy * 0.25f;

    /* 6. Step cellular automaton at ~30 fps */
    s_h.sand_accum_ms += dt_ms;
    if (s_h.sand_accum_ms >= HG_SAND_STEP_MS) {
        uint32_t step_ms = s_h.sand_accum_ms;
        s_h.sand_accum_ms = 0;

        bool valve_open = (s_h.state == HG_STATE_RUNNING) || (s_h.state == HG_STATE_DONE);
        float frac = (s_h.total_ms > 0)
                     ? ((float)s_h.remain_ms / (float)s_h.total_ms)
                     : 0.0f;
        if (s_h.state == HG_STATE_IDLE || s_h.state == HG_STATE_PAUSED) {
            frac = (s_h.total_ms > 0) ? ((float)s_h.remain_ms / (float)s_h.total_ms) : 1.0f;
        }
        hg_sand_step(&s_h.sand,
                     step_ms,
                     s_h.filt_gx,
                     s_h.filt_gy,
                     valve_open,
                     !s_h.invert_flow,
                     frac,
                     s_h.sand_img);
    }
}

const orb_app_desc_t g_orb_app_hourglass = {
    .id               = "hourglass",
    .name             = "电子沙漏",
    .hint             = "轻点进入 · 左右滑切换",
    .art_id           = ORB_ART_HOURGLASS,
    .accent_primary   = ORB_ACCENT_HOURGLASS_1,
    .accent_secondary = ORB_ACCENT_HOURGLASS_2,
    .show_moss_eyes   = false,
    .on_enter         = hourglass_on_enter,
    .on_exit          = hourglass_on_exit,
    .on_tick          = hourglass_on_tick,
    .on_button        = NULL,
};
