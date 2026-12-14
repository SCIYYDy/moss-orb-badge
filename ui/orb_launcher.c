#include "orb_launcher.h"
#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_theme.h"
#include "orb_orb_art.h"
#include "orb_platform.h"
#include "orb_power.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define LAUNCHER_ORB_CY      204
#define LAUNCHER_TITLE_Y     312
#define LAUNCHER_HINT_Y      360
#define LAUNCHER_DOTS_Y      424
#define LAUNCHER_BATT_Y      34
#define LAUNCHER_BATT_W      108
#define LAUNCHER_BATT_H      28
#define LAUNCHER_SLIDE_STRIDE 340

typedef struct {
    lv_obj_t *root;
    lv_obj_t *peek_left;
    lv_obj_t *peek_right;

    lv_obj_t *hero_curr;
    lv_obj_t *hero_next;
    lv_obj_t *eyes_curr[2];
    lv_obj_t *eyes_next[2];

    lv_obj_t *title_curr;
    lv_obj_t *title_next;
    lv_obj_t *hint_label;

    lv_obj_t *dots_row;
    lv_obj_t *dots[ORB_MAX_APPS];

    /* Restrained top-arc battery indicator (only shown on <15% low battery or charging) */
    lv_obj_t *batt_pill;
    lv_obj_t *batt_body;
    lv_obj_t *batt_cap;
    lv_obj_t *batt_fill;
    lv_obj_t *batt_bolt;
    lv_obj_t *batt_lbl;
    int32_t   batt_last_pct;
    int8_t    batt_last_mode; /* 0=hidden, 1=low, 2=charging */

    /* Burn-in micro-shift for static launcher elements */
    int32_t   shift_x;
    int32_t   shift_y;

    orb_launcher_select_cb_t on_select;

    uint32_t current_idx;
    int32_t  drag_offset;      /* px: negative = swiping left (to next), positive = swiping right (to prev) */
    int32_t  incoming_dir;     /* -1 (prev on left), +1 (next on right), 0 (none) */
    uint32_t incoming_idx;
    bool     animating;
    bool     neighbors_dirty;

    /* Pointer tracking */
    bool     was_pressed;
    bool     dragging;
    bool     tap_candidate;
    int32_t  start_x;
    int32_t  start_y;
    int32_t  last_x;
    uint32_t press_ms;
    uint32_t last_move_ms;
    float    vel_x;            /* px/s */

    /* Subtle idle animation state */
    int32_t  float_dy;
    uint32_t last_blink_ms;
} launcher_ctx_t;

static launcher_ctx_t s_l;

static uint32_t wrap_idx(int32_t idx)
{
    uint32_t n = orb_app_count();
    if (n == 0) return 0;
    int32_t m = idx % (int32_t)n;
    if (m < 0) m += (int32_t)n;
    return (uint32_t)m;
}

static void style_eye(lv_obj_t *eye)
{
    orb_theme_style_clean(eye);
    lv_obj_set_size(eye, 20, 32);
    lv_obj_set_style_radius(eye, 11, 0);
    lv_obj_set_style_bg_color(eye, orb_color_hex(0x0B0B18), 0);
    lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
    lv_obj_remove_flag(eye, LV_OBJ_FLAG_CLICKABLE);
}

static void position_eyes_on_orb(lv_obj_t *eyes[2], bool visible)
{
    if (!visible) {
        lv_obj_add_flag(eyes[0], LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(eyes[1], LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(eyes[0], LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(eyes[1], LV_OBJ_FLAG_HIDDEN);
    const int32_t half = ORB_HERO_CANVAS_SIZE / 2;
    lv_obj_set_pos(eyes[0], half - 26 - 10, half - 16);
    lv_obj_set_pos(eyes[1], half + 26 - 10, half - 16);
}

static void update_dots(uint32_t active_idx, float transition_t, uint32_t target_idx)
{
    uint32_t n = orb_app_count();
    if (n == 0) return;

    /* Compute total width to center dots manually (avoids flex re-layout jitter) */
    int32_t widths[ORB_MAX_APPS];
    int32_t total_w = 0;
    const int32_t gap = 10;

    for (uint32_t i = 0; i < n; i++) {
        float w = 10.0f;
        if (i == active_idx) {
            w = 28.0f - 18.0f * transition_t;
        } else if (transition_t > 0.01f && i == target_idx) {
            w = 10.0f + 18.0f * transition_t;
        }
        widths[i] = (int32_t)lroundf(w);
        total_w += widths[i];
        if (i + 1 < n) total_w += gap;
    }

    int32_t x = (ORB_SCREEN_W - total_w) / 2 + s_l.shift_x;
    int32_t y = LAUNCHER_DOTS_Y + s_l.shift_y;
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t *d = s_l.dots[i];
        lv_obj_set_pos(d, x, y);
        lv_obj_set_size(d, widths[i], 10);

        float opa_f = 0.26f;
        if (i == active_idx) {
            opa_f = 1.0f - 0.74f * transition_t;
        } else if (transition_t > 0.01f && i == target_idx) {
            opa_f = 0.26f + 0.74f * transition_t;
        }
        lv_obj_set_style_bg_opa(d, (lv_opa_t)lroundf(opa_f * 255.0f), 0);
        x += widths[i] + gap;
    }
}

static void bind_static_neighbors(void)
{
    uint32_t n = orb_app_count();
    if (n == 0) return;

    const orb_app_desc_t *curr = orb_app_get(s_l.current_idx);
    uint32_t prev_idx = wrap_idx((int32_t)s_l.current_idx - 1);
    uint32_t next_idx = wrap_idx((int32_t)s_l.current_idx + 1);
    const orb_app_desc_t *prev_app = orb_app_get(prev_idx);
    const orb_app_desc_t *next_app = orb_app_get(next_idx);

    if (curr) {
        lv_image_set_src(s_l.hero_curr, orb_art_get_hero(curr->art_id));
        position_eyes_on_orb(s_l.eyes_curr, curr->show_moss_eyes);
        lv_label_set_text(s_l.title_curr, curr->name);
    }
    if (prev_app) {
        lv_image_set_src(s_l.peek_left, orb_art_get_peek(prev_app->art_id));
    }
    if (next_app) {
        lv_image_set_src(s_l.peek_right, orb_art_get_peek(next_app->art_id));
    }
}

static void apply_layout(int32_t offset_px)
{
    s_l.drag_offset = offset_px;

    const int32_t half_hero = ORB_HERO_CANVAS_SIZE / 2;
    const int32_t hero_y = LAUNCHER_ORB_CY - half_hero + s_l.float_dy;

    float progress = fabsf((float)offset_px) / (float)LAUNCHER_SLIDE_STRIDE;
    if (progress > 1.0f) progress = 1.0f;

    /* Current hero orb position & opacity */
    int32_t curr_cx = ORB_SCREEN_CX + offset_px;
    lv_obj_set_pos(s_l.hero_curr, curr_cx - half_hero, hero_y);
    lv_opa_t curr_opa = (lv_opa_t)lroundf((1.0f - 0.65f * progress) * 255.0f);
    lv_obj_set_style_opa(s_l.hero_curr, curr_opa, 0);

    /* Current title */
    int32_t title_dx = (int32_t)lroundf((float)offset_px * 0.42f) + s_l.shift_x;
    lv_obj_set_pos(s_l.title_curr, title_dx, LAUNCHER_TITLE_Y + s_l.shift_y);
    float title_curr_opa = 1.0f - progress * 1.45f;
    if (title_curr_opa < 0.0f) title_curr_opa = 0.0f;
    lv_obj_set_style_text_opa(s_l.title_curr, (lv_opa_t)lroundf(title_curr_opa * 255.0f), 0);

    /* Incoming orb & title when dragging/animating */
    if (offset_px != 0 && orb_app_count() > 1) {
        int32_t dir = (offset_px < 0) ? +1 : -1;
        uint32_t target = wrap_idx((int32_t)s_l.current_idx + dir);

        if (dir != s_l.incoming_dir || target != s_l.incoming_idx) {
            s_l.incoming_dir = dir;
            s_l.incoming_idx = target;
            const orb_app_desc_t *inc = orb_app_get(target);
            if (inc) {
                lv_image_set_src(s_l.hero_next, orb_art_get_hero(inc->art_id));
                position_eyes_on_orb(s_l.eyes_next, inc->show_moss_eyes);
                lv_label_set_text(s_l.title_next, inc->name);
            }
        }

        int32_t next_cx = ORB_SCREEN_CX + dir * LAUNCHER_SLIDE_STRIDE + offset_px;
        lv_obj_remove_flag(s_l.hero_next, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_l.hero_next, next_cx - half_hero, LAUNCHER_ORB_CY - half_hero);
        lv_opa_t next_opa = (lv_opa_t)lroundf((0.20f + 0.80f * progress) * 255.0f);
        lv_obj_set_style_opa(s_l.hero_next, next_opa, 0);

        lv_obj_remove_flag(s_l.title_next, LV_OBJ_FLAG_HIDDEN);
        int32_t next_title_dx = (int32_t)lroundf((float)(dir * LAUNCHER_SLIDE_STRIDE + offset_px) * 0.42f);
        lv_obj_set_pos(s_l.title_next, next_title_dx, LAUNCHER_TITLE_Y);
        float title_next_opa = (progress - 0.30f) / 0.70f;
        if (title_next_opa < 0.0f) title_next_opa = 0.0f;
        if (title_next_opa > 1.0f) title_next_opa = 1.0f;
        lv_obj_set_style_text_opa(s_l.title_next, (lv_opa_t)lroundf(title_next_opa * 255.0f), 0);

        /* Fade edge peek spheres out quickly & shift them outward to avoid overlap with incoming orb */
        float peek_f = 1.0f - progress * 4.5f;
        if (peek_f < 0.0f) peek_f = 0.0f;
        lv_opa_t peek_opa = (lv_opa_t)lroundf(peek_f * 255.0f);
        const int32_t peek_y = LAUNCHER_ORB_CY - ORB_PEEK_CANVAS_SIZE / 2;
        int32_t shift_out = (int32_t)lroundf(progress * 60.0f);
        lv_obj_set_pos(s_l.peek_left, -24 - shift_out, peek_y);
        lv_obj_set_pos(s_l.peek_right, ORB_SCREEN_W - ORB_PEEK_CANVAS_SIZE + 24 + shift_out, peek_y);
        lv_obj_set_style_opa(s_l.peek_left, peek_opa, 0);
        lv_obj_set_style_opa(s_l.peek_right, peek_opa, 0);

        update_dots(s_l.current_idx, progress, target);
    } else {
        s_l.incoming_dir = 0;
        lv_obj_add_flag(s_l.hero_next, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_l.title_next, LV_OBJ_FLAG_HIDDEN);

        /* Edge peek positions matching concept (.ghost l/r at -10px*2 = -20px) */
        const int32_t peek_y = LAUNCHER_ORB_CY - ORB_PEEK_CANVAS_SIZE / 2;
        lv_obj_set_pos(s_l.peek_left, -24, peek_y);
        lv_obj_set_pos(s_l.peek_right, ORB_SCREEN_W - ORB_PEEK_CANVAS_SIZE + 24, peek_y);
        lv_obj_set_style_opa(s_l.peek_left, LV_OPA_COVER, 0);
        lv_obj_set_style_opa(s_l.peek_right, LV_OPA_COVER, 0);

        update_dots(s_l.current_idx, 0.0f, s_l.current_idx);
    }
}

static void snap_anim_exec_cb(void *var, int32_t v)
{
    (void)var;
    apply_layout(v);
}

static void snap_commit_ready_cb(lv_anim_t *a)
{
    (void)a;
    if (s_l.incoming_dir != 0) {
        s_l.current_idx = wrap_idx((int32_t)s_l.current_idx + s_l.incoming_dir);
    }
    s_l.incoming_dir = 0;
    s_l.animating = false;
    bind_static_neighbors();
    apply_layout(0);
    /* Tactile-replacement feedback on carousel page snap settle */
    orb_feedback(ORB_FB_TICK, s_l.hero_curr);
}

static void snap_cancel_ready_cb(lv_anim_t *a)
{
    (void)a;
    s_l.incoming_dir = 0;
    s_l.animating = false;
    apply_layout(0);
}

static void animate_to_offset(int32_t target_px, bool commit)
{
    lv_anim_delete(&s_l, snap_anim_exec_cb);
    s_l.animating = true;

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &s_l);
    lv_anim_set_exec_cb(&a, snap_anim_exec_cb);
    lv_anim_set_values(&a, s_l.drag_offset, target_px);
    lv_anim_set_duration(&a, commit ? ORB_ANIM_SNAP_MS : ORB_ANIM_FAST_MS);
    lv_anim_set_path_cb(&a, commit ? orb_anim_path_ease_out_cubic : orb_anim_path_spring);
    lv_anim_set_completed_cb(&a, commit ? snap_commit_ready_cb : snap_cancel_ready_cb);
    lv_anim_start(&a);
}

static void update_battery_indicator(uint32_t now_ms, bool force)
{
    if (!s_l.batt_pill) return;

    orb_power_status_t st;
    int8_t mode = 0; /* 0 = hidden (normal 15..100%), 1 = low (<15%), 2 = charging */
    int32_t pct = -1;

    if (orb_power_get_battery(&st)) {
        pct = st.percent;
        if (st.charging) {
            mode = 2;
        } else if (st.percent >= 0 && st.percent < ORB_POWER_LOW_BATT_PERCENT) {
            mode = 1;
        }
    }

    if (force || mode != s_l.batt_last_mode || pct != s_l.batt_last_pct) {
        s_l.batt_last_mode = mode;
        s_l.batt_last_pct = pct;

        if (mode == 0) {
            lv_obj_add_flag(s_l.batt_pill, LV_OBJ_FLAG_HIDDEN);
            return;
        }

        lv_obj_remove_flag(s_l.batt_pill, LV_OBJ_FLAG_HIDDEN);
        char buf[16];
        if (mode == 1) {
            /* Restrained warm coral low-battery pill */
            lv_obj_set_style_bg_color(s_l.batt_pill, orb_color_hex(0x1E0D10), 0);
            lv_obj_set_style_border_color(s_l.batt_pill, orb_color_hex(0xFF5A65), 0);
            lv_obj_set_style_border_opa(s_l.batt_pill, 128, 0);
            lv_obj_set_style_text_color(s_l.batt_lbl, orb_color_hex(0xFF8A94), 0);
            lv_obj_remove_flag(s_l.batt_body, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_l.batt_cap, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_l.batt_bolt, LV_OBJ_FLAG_HIDDEN);

            int32_t fill_w = (pct * 14 + 50) / 100;
            if (fill_w < 2) fill_w = 2;
            if (fill_w > 14) fill_w = 14;
            lv_obj_set_width(s_l.batt_fill, fill_w);
            lv_obj_set_style_bg_color(s_l.batt_fill, orb_color_hex(0xFF5A65), 0);
            snprintf(buf, sizeof(buf), "%d%%", (int)pct);
        } else {
            /* Restrained emerald charging pill */
            lv_obj_set_style_bg_color(s_l.batt_pill, orb_color_hex(0x0B1D16), 0);
            lv_obj_set_style_border_color(s_l.batt_pill, orb_color_hex(0x34D399), 0);
            lv_obj_set_style_border_opa(s_l.batt_pill, 120, 0);
            lv_obj_set_style_text_color(s_l.batt_lbl, orb_color_hex(0x6EE7B7), 0);
            lv_obj_add_flag(s_l.batt_body, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_l.batt_cap, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_l.batt_bolt, LV_OBJ_FLAG_HIDDEN);
            if (pct >= 0) {
                snprintf(buf, sizeof(buf), "%d%%", (int)pct);
            } else {
                snprintf(buf, sizeof(buf), "充电");
            }
        }
        lv_label_set_text(s_l.batt_lbl, buf);
    }

    /* Gentle breathing opacity on charging bolt / low-battery fill */
    if (mode == 2 && s_l.batt_bolt) {
        float phase = (float)(now_ms % 2200u) / 2200.0f;
        lv_opa_t opa = (lv_opa_t)(165 + (int32_t)lroundf(90.0f * (0.5f + 0.5f * sinf(phase * 6.2831853f))));
        lv_obj_set_style_line_opa(s_l.batt_bolt, opa, 0);
    }
}

void orb_launcher_create(lv_obj_t *parent, orb_launcher_select_cb_t on_select)
{
    lv_memzero(&s_l, sizeof(s_l));
    s_l.root = parent;
    s_l.on_select = on_select;

    orb_theme_style_screen(parent);

    /* Adjacent edge peek spheres (behind hero orbs) */
    s_l.peek_left = lv_image_create(parent);
    lv_obj_remove_flag(s_l.peek_left, LV_OBJ_FLAG_CLICKABLE);
    s_l.peek_right = lv_image_create(parent);
    lv_obj_remove_flag(s_l.peek_right, LV_OBJ_FLAG_CLICKABLE);

    /* Incoming hero orb (hidden when idle) */
    s_l.hero_next = lv_image_create(parent);
    lv_obj_remove_flag(s_l.hero_next, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_l.hero_next, LV_OBJ_FLAG_HIDDEN);
    for (int i = 0; i < 2; i++) {
        s_l.eyes_next[i] = lv_obj_create(s_l.hero_next);
        style_eye(s_l.eyes_next[i]);
    }

    /* Active hero orb */
    s_l.hero_curr = lv_image_create(parent);
    lv_obj_remove_flag(s_l.hero_curr, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < 2; i++) {
        s_l.eyes_curr[i] = lv_obj_create(s_l.hero_curr);
        style_eye(s_l.eyes_curr[i]);
    }

    /* App titles (curr + incoming for smooth crossfade) */
    s_l.title_curr = lv_label_create(parent);
    lv_obj_set_width(s_l.title_curr, ORB_SCREEN_W);
    lv_obj_set_style_text_align(s_l.title_curr, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_l.title_curr, ORB_FONT_TITLE, 0);
    lv_obj_set_style_text_color(s_l.title_curr, orb_color_hex(ORB_COLOR_TEXT_HEX), 0);
    lv_obj_set_style_text_letter_space(s_l.title_curr, 1, 0);

    s_l.title_next = lv_label_create(parent);
    lv_obj_set_width(s_l.title_next, ORB_SCREEN_W);
    lv_obj_set_style_text_align(s_l.title_next, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_l.title_next, ORB_FONT_TITLE, 0);
    lv_obj_set_style_text_color(s_l.title_next, orb_color_hex(ORB_COLOR_TEXT_HEX), 0);
    lv_obj_set_style_text_letter_space(s_l.title_next, 1, 0);
    lv_obj_add_flag(s_l.title_next, LV_OBJ_FLAG_HIDDEN);

    /* Subtle hint matching concept */
    s_l.hint_label = lv_label_create(parent);
    lv_obj_set_width(s_l.hint_label, ORB_SCREEN_W);
    lv_obj_set_pos(s_l.hint_label, 0, LAUNCHER_HINT_Y);
    lv_obj_set_style_text_align(s_l.hint_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_l.hint_label, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_l.hint_label, orb_color_hex(ORB_COLOR_TEXT_HEX), 0);
    lv_obj_set_style_text_opa(s_l.hint_label, 0x72, 0);
    lv_label_set_text(s_l.hint_label, "轻点进入 · 左右滑切换");

    /* Pagination dots */
    uint32_t n = orb_app_count();
    for (uint32_t i = 0; i < n && i < ORB_MAX_APPS; i++) {
        s_l.dots[i] = lv_obj_create(parent);
        orb_theme_style_clean(s_l.dots[i]);
        lv_obj_set_style_radius(s_l.dots[i], 5, 0);
        lv_obj_set_style_bg_color(s_l.dots[i], orb_color_hex(ORB_COLOR_TEXT_HEX), 0);
        lv_obj_set_style_bg_opa(s_l.dots[i], LV_OPA_30, 0);
        lv_obj_remove_flag(s_l.dots[i], LV_OBJ_FLAG_CLICKABLE);
    }

    /* Restrained top-arc battery indicator (hidden unless <15% or charging) */
    s_l.batt_last_pct = -2;
    s_l.batt_last_mode = -1;
    s_l.batt_pill = lv_obj_create(parent);
    orb_theme_style_clean(s_l.batt_pill);
    lv_obj_set_size(s_l.batt_pill, LAUNCHER_BATT_W, LAUNCHER_BATT_H);
    lv_obj_set_pos(s_l.batt_pill, (ORB_SCREEN_W - LAUNCHER_BATT_W) / 2, LAUNCHER_BATT_Y);
    lv_obj_set_style_radius(s_l.batt_pill, ORB_RADIUS_PILL, 0);
    lv_obj_set_style_bg_opa(s_l.batt_pill, 224, 0);
    lv_obj_set_style_border_width(s_l.batt_pill, 1, 0);
    lv_obj_remove_flag(s_l.batt_pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_l.batt_pill, LV_OBJ_FLAG_HIDDEN);

    s_l.batt_body = lv_obj_create(s_l.batt_pill);
    orb_theme_style_clean(s_l.batt_body);
    lv_obj_set_size(s_l.batt_body, 18, 10);
    lv_obj_set_pos(s_l.batt_body, 14, 9);
    lv_obj_set_style_radius(s_l.batt_body, 2, 0);
    lv_obj_set_style_bg_opa(s_l.batt_body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_l.batt_body, 1, 0);
    lv_obj_set_style_border_color(s_l.batt_body, orb_color_hex(0xFF7A85), 0);
    lv_obj_set_style_border_opa(s_l.batt_body, 210, 0);
    lv_obj_remove_flag(s_l.batt_body, LV_OBJ_FLAG_CLICKABLE);

    s_l.batt_fill = lv_obj_create(s_l.batt_body);
    orb_theme_style_clean(s_l.batt_fill);
    lv_obj_set_size(s_l.batt_fill, 3, 6);
    lv_obj_set_pos(s_l.batt_fill, 1, 1);
    lv_obj_set_style_radius(s_l.batt_fill, 1, 0);
    lv_obj_set_style_bg_opa(s_l.batt_fill, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_l.batt_fill, LV_OBJ_FLAG_CLICKABLE);

    s_l.batt_cap = lv_obj_create(s_l.batt_pill);
    orb_theme_style_clean(s_l.batt_cap);
    lv_obj_set_size(s_l.batt_cap, 2, 4);
    lv_obj_set_pos(s_l.batt_cap, 33, 12);
    lv_obj_set_style_radius(s_l.batt_cap, 1, 0);
    lv_obj_set_style_bg_color(s_l.batt_cap, orb_color_hex(0xFF7A85), 0);
    lv_obj_set_style_bg_opa(s_l.batt_cap, 200, 0);
    lv_obj_remove_flag(s_l.batt_cap, LV_OBJ_FLAG_CLICKABLE);

    static const lv_point_precise_t bolt_pts[4] = {
        { 24, 6 }, { 18, 15 }, { 25, 15 }, { 19, 22 }
    };
    s_l.batt_bolt = lv_line_create(s_l.batt_pill);
    lv_line_set_points(s_l.batt_bolt, bolt_pts, 4);
    lv_obj_set_style_line_width(s_l.batt_bolt, 2, 0);
    lv_obj_set_style_line_color(s_l.batt_bolt, orb_color_hex(0x34D399), 0);
    lv_obj_set_style_line_rounded(s_l.batt_bolt, true, 0);
    lv_obj_add_flag(s_l.batt_bolt, LV_OBJ_FLAG_HIDDEN);

    s_l.batt_lbl = lv_label_create(s_l.batt_pill);
    lv_obj_set_width(s_l.batt_lbl, 60);
    lv_obj_set_pos(s_l.batt_lbl, 38, 3);
    lv_obj_set_style_text_align(s_l.batt_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_l.batt_lbl, ORB_FONT_BODY, 0);
    lv_label_set_text(s_l.batt_lbl, "");

    bind_static_neighbors();
    apply_layout(0);
    update_battery_indicator(0, true);
}

void orb_launcher_tick(uint32_t now_ms)
{
    if (!s_l.root || lv_obj_has_flag(s_l.root, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }

    if (s_l.neighbors_dirty) {
        s_l.neighbors_dirty = false;
        bind_static_neighbors();
        apply_layout(0);
    }

    /* Update restrained battery/charging pill */
    update_battery_indicator(now_ms, false);

    /* Apply subtle burn-in pixel shift (+/-2 px) to static Home elements */
    if (!s_l.dragging && !s_l.animating && s_l.drag_offset == 0) {
        int32_t sx = 0, sy = 0;
        orb_power_get_ui_shift(&sx, &sy);
        if (sx != s_l.shift_x || sy != s_l.shift_y) {
            s_l.shift_x = sx;
            s_l.shift_y = sy;
            lv_obj_set_pos(s_l.title_curr, sx, LAUNCHER_TITLE_Y + sy);
            lv_obj_set_pos(s_l.hint_label, sx, LAUNCHER_HINT_Y + sy);
            lv_obj_set_pos(s_l.batt_pill, (ORB_SCREEN_W - LAUNCHER_BATT_W) / 2 + sx, LAUNCHER_BATT_Y + sy);
            update_dots(s_l.current_idx, 0.0f, s_l.current_idx);
        }
    }

    /* Gentle localized breathing float when idle (only touches hero orb y) */
    if (!s_l.dragging && !s_l.animating && s_l.drag_offset == 0) {
        float phase = (float)(now_ms % ORB_ANIM_BREATHE_MS) / (float)ORB_ANIM_BREATHE_MS;
        int32_t dy = (int32_t)lroundf(sinf(phase * 6.2831853f) * 3.5f);
        if (dy != s_l.float_dy) {
            s_l.float_dy = dy;
            const int32_t half_hero = ORB_HERO_CANVAS_SIZE / 2;
            lv_obj_set_y(s_l.hero_curr, LAUNCHER_ORB_CY - half_hero + dy);
        }

        /* Occasional cute eye blink on MOSS orb every 4.0s (150ms blink) */
        const orb_app_desc_t *curr = orb_app_get(s_l.current_idx);
        if (curr && curr->show_moss_eyes) {
            uint32_t cyc = now_ms % 4000;
            int32_t h = 32;
            if (cyc >= 3700 && cyc < 3860) {
                float u = (float)(cyc - 3700) / 160.0f;
                float close_f = sinf(u * 3.1415926f);
                h = (int32_t)lroundf(32.0f - 28.0f * close_f);
                if (h < 4) h = 4;
            }
            if (lv_obj_get_height(s_l.eyes_curr[0]) != h) {
                const int32_t half = ORB_HERO_CANVAS_SIZE / 2;
                lv_obj_set_height(s_l.eyes_curr[0], h);
                lv_obj_set_height(s_l.eyes_curr[1], h);
                lv_obj_set_y(s_l.eyes_curr[0], half - h / 2);
                lv_obj_set_y(s_l.eyes_curr[1], half - h / 2);
            }
        }
    }
}

void orb_launcher_handle_pointer(bool pressed, int32_t x, int32_t y, uint32_t now_ms)
{
    if (!s_l.root) return;

    if (pressed && !s_l.was_pressed) {
        /* Touch down */
        if (s_l.animating) {
            lv_anim_delete(&s_l, snap_anim_exec_cb);
            if (s_l.incoming_dir != 0 && abs(s_l.drag_offset) > LAUNCHER_SLIDE_STRIDE / 2) {
                s_l.current_idx = wrap_idx((int32_t)s_l.current_idx + s_l.incoming_dir);
                bind_static_neighbors();
            }
            s_l.animating = false;
            s_l.incoming_dir = 0;
            s_l.drag_offset = 0;
            apply_layout(0);
        }
        s_l.was_pressed = true;
        s_l.dragging = false;
        s_l.tap_candidate = true;
        s_l.start_x = x;
        s_l.start_y = y;
        s_l.last_x = x;
        s_l.press_ms = now_ms;
        s_l.last_move_ms = now_ms;
        s_l.vel_x = 0.0f;
    } else if (pressed && s_l.was_pressed) {
        /* Touch moving */
        int32_t dx = x - s_l.start_x;
        int32_t dy = y - s_l.start_y;
        uint32_t dt = now_ms - s_l.last_move_ms;
        if (dt > 0 && x != s_l.last_x) {
            float inst_v = (float)(x - s_l.last_x) * 1000.0f / (float)dt;
            s_l.vel_x = s_l.vel_x * 0.5f + inst_v * 0.5f;
            s_l.last_x = x;
            s_l.last_move_ms = now_ms;
        }

        if (abs(dx) > ORB_GESTURE_TAP_SLOP_PX || abs(dy) > ORB_GESTURE_TAP_SLOP_PX) {
            s_l.tap_candidate = false;
        }

        if (!s_l.dragging && abs(dx) >= ORB_GESTURE_DRAG_LOCK_PX &&
            abs(dx) * 10 >= abs(dy) * 11) {
            s_l.dragging = true;
            s_l.float_dy = 0;
        }

        if (s_l.dragging) {
            /* Clamp drag range to one full stride */
            if (dx > LAUNCHER_SLIDE_STRIDE) dx = LAUNCHER_SLIDE_STRIDE;
            if (dx < -LAUNCHER_SLIDE_STRIDE) dx = -LAUNCHER_SLIDE_STRIDE;
            apply_layout(dx);
        }
    } else if (!pressed && s_l.was_pressed) {
        /* Touch released */
        s_l.was_pressed = false;
        int32_t dx = s_l.drag_offset;
        uint32_t dur = now_ms - s_l.press_ms;

        if (s_l.dragging) {
            s_l.dragging = false;
            bool commit_next = (dx <= -ORB_GESTURE_CAROUSEL_SNAP_PX) ||
                               (s_l.vel_x <= -(float)ORB_GESTURE_CAROUSEL_FLICK_PX_S && dx <= -24);
            bool commit_prev = (dx >= ORB_GESTURE_CAROUSEL_SNAP_PX) ||
                               (s_l.vel_x >= (float)ORB_GESTURE_CAROUSEL_FLICK_PX_S && dx >= 24);

            if (commit_next && orb_app_count() > 1) {
                s_l.incoming_dir = +1;
                animate_to_offset(-LAUNCHER_SLIDE_STRIDE, true);
            } else if (commit_prev && orb_app_count() > 1) {
                s_l.incoming_dir = -1;
                animate_to_offset(+LAUNCHER_SLIDE_STRIDE, true);
            } else {
                animate_to_offset(0, false);
            }
        } else if (s_l.tap_candidate && dur <= ORB_GESTURE_TAP_MAX_MS) {
            /* Check tap falls roughly inside central interactive disc (radius 195 from center) */
            int32_t rx = s_l.start_x - ORB_SCREEN_CX;
            int32_t ry = s_l.start_y - ORB_SCREEN_CY;
            if (rx * rx + ry * ry <= 195 * 195) {
                /* Tactile-replacement feedback on tap-to-enter */
                orb_feedback(ORB_FB_TICK, s_l.hero_curr);
                if (s_l.on_select) {
                    s_l.on_select(s_l.current_idx);
                }
            }
        }
        s_l.tap_candidate = false;
    }
}

void orb_launcher_set_backdrop_progress(int32_t reveal_opa)
{
    if (!s_l.root) return;
    if (s_l.neighbors_dirty && reveal_opa > 0 && !lv_obj_has_flag(s_l.root, LV_OBJ_FLAG_HIDDEN)) {
        s_l.neighbors_dirty = false;
        bind_static_neighbors();
        apply_layout(0);
    }
    if (reveal_opa < 0) reveal_opa = 0;
    if (reveal_opa > 255) reveal_opa = 255;
    lv_obj_set_style_opa(s_l.root, (lv_opa_t)reveal_opa, 0);
}

void orb_launcher_set_index(uint32_t index, bool animated)
{
    if (orb_app_count() == 0) return;
    uint32_t target = wrap_idx((int32_t)index);
    if (!animated || target == s_l.current_idx) {
        lv_anim_delete(&s_l, snap_anim_exec_cb);
        s_l.animating = false;
        s_l.current_idx = target;
        s_l.incoming_dir = 0;
        if (s_l.root && lv_obj_has_flag(s_l.root, LV_OBJ_FLAG_HIDDEN)) {
            s_l.neighbors_dirty = true;
            return;
        }
        s_l.neighbors_dirty = false;
        bind_static_neighbors();
        apply_layout(0);
        return;
    }
    int32_t diff = (int32_t)target - (int32_t)s_l.current_idx;
    s_l.incoming_dir = (diff > 0) ? +1 : -1;
    s_l.incoming_idx = target;
    const orb_app_desc_t *inc = orb_app_get(target);
    if (inc) {
        lv_image_set_src(s_l.hero_next, orb_art_get_hero(inc->art_id));
        position_eyes_on_orb(s_l.eyes_next, inc->show_moss_eyes);
        lv_label_set_text(s_l.title_next, inc->name);
    }
    animate_to_offset(s_l.incoming_dir > 0 ? -LAUNCHER_SLIDE_STRIDE : +LAUNCHER_SLIDE_STRIDE, true);
}

uint32_t orb_launcher_get_index(void)
{
    return s_l.current_idx;
}
