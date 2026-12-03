#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_theme.h"
#include "orb_orb_art.h"
#include <math.h>

typedef struct {
    lv_obj_t *glow;
    lv_obj_t *eye_l;
    lv_obj_t *eye_r;
    lv_obj_t *mouth;
    lv_obj_t *bars[5];
    lv_obj_t *status_lbl;
    uint32_t  elapsed_ms;
    uint32_t  dizzy_until_ms;
} moss_ctx_t;

static moss_ctx_t s_m;

static void moss_on_enter(lv_obj_t *parent)
{
    lv_memzero(&s_m, sizeof(s_m));

    /* Pre-rendered pink ambient radial glow centered on pure black */
    s_m.glow = lv_image_create(parent);
    lv_image_set_src(s_m.glow, orb_art_get_moss_glow());
    lv_obj_center(s_m.glow);
    lv_obj_remove_flag(s_m.glow, LV_OBJ_FLAG_CLICKABLE);

    /* Minimalist happy arched eyes (matching concept MOSS Live) */
    s_m.eye_l = lv_arc_create(parent);
    lv_obj_remove_style_all(s_m.eye_l);
    lv_obj_set_size(s_m.eye_l, 70, 70);
    lv_obj_set_pos(s_m.eye_l, ORB_SCREEN_CX - 102, 148);
    lv_arc_set_bg_angles(s_m.eye_l, 200, 340);
    lv_arc_set_angles(s_m.eye_l, 200, 340);
    lv_obj_set_style_arc_opa(s_m.eye_l, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_m.eye_l, orb_color_hex(0xFFFFFF), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_m.eye_l, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_m.eye_l, 11, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_m.eye_l, true, LV_PART_INDICATOR);
    lv_obj_remove_flag(s_m.eye_l, LV_OBJ_FLAG_CLICKABLE);

    s_m.eye_r = lv_arc_create(parent);
    lv_obj_remove_style_all(s_m.eye_r);
    lv_obj_set_size(s_m.eye_r, 70, 70);
    lv_obj_set_pos(s_m.eye_r, ORB_SCREEN_CX + 32, 148);
    lv_arc_set_bg_angles(s_m.eye_r, 200, 340);
    lv_arc_set_angles(s_m.eye_r, 200, 340);
    lv_obj_set_style_arc_opa(s_m.eye_r, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_m.eye_r, orb_color_hex(0xFFFFFF), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_m.eye_r, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_m.eye_r, 11, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_m.eye_r, true, LV_PART_INDICATOR);
    lv_obj_remove_flag(s_m.eye_r, LV_OBJ_FLAG_CLICKABLE);

    /* Soft pink cheeks */
    for (int i = 0; i < 2; i++) {
        lv_obj_t *cheek = lv_obj_create(parent);
        orb_theme_style_clean(cheek);
        lv_obj_set_size(cheek, 38, 16);
        lv_obj_set_style_radius(cheek, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(cheek, orb_color_hex(0xFF7AA8), 0);
        lv_obj_set_style_bg_opa(cheek, 0xA8, 0);
        lv_obj_set_pos(cheek, i == 0 ? (ORB_SCREEN_CX - 134) : (ORB_SCREEN_CX + 96), 214);
        lv_obj_remove_flag(cheek, LV_OBJ_FLAG_CLICKABLE);
    }

    /* Smiling mouth arc */
    s_m.mouth = lv_arc_create(parent);
    lv_obj_remove_style_all(s_m.mouth);
    lv_obj_set_size(s_m.mouth, 84, 72);
    lv_obj_set_pos(s_m.mouth, ORB_SCREEN_CX - 42, 198);
    lv_arc_set_bg_angles(s_m.mouth, 20, 160);
    lv_arc_set_angles(s_m.mouth, 20, 160);
    lv_obj_set_style_arc_opa(s_m.mouth, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_m.mouth, orb_color_hex(0xFFFFFF), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_m.mouth, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_m.mouth, 9, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_m.mouth, true, LV_PART_INDICATOR);
    lv_obj_remove_flag(s_m.mouth, LV_OBJ_FLAG_CLICKABLE);

    /* 5 animated voice wave bars at bottom */
    const int32_t bar_w = 6;
    const int32_t gap = 8;
    const int32_t start_x = ORB_SCREEN_CX - (5 * bar_w + 4 * gap) / 2;
    for (int i = 0; i < 5; i++) {
        s_m.bars[i] = lv_obj_create(parent);
        orb_theme_style_clean(s_m.bars[i]);
        lv_obj_set_size(s_m.bars[i], bar_w, 16);
        lv_obj_set_pos(s_m.bars[i], start_x + i * (bar_w + gap), 336);
        lv_obj_set_style_radius(s_m.bars[i], 3, 0);
        lv_obj_set_style_bg_color(s_m.bars[i], orb_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(s_m.bars[i], 0xB8, 0);
        lv_obj_remove_flag(s_m.bars[i], LV_OBJ_FLAG_CLICKABLE);
    }

    /* Subtle placeholder caption inside circular safe zone */
    s_m.status_lbl = lv_label_create(parent);
    lv_obj_set_width(s_m.status_lbl, 280);
    lv_obj_set_style_text_align(s_m.status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_m.status_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_m.status_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_opa(s_m.status_lbl, 0x80, 0);
    lv_obj_set_pos(s_m.status_lbl, (ORB_SCREEN_W - 280) / 2, 384);
    lv_label_set_text(s_m.status_lbl, "MOSS · 情绪引擎占位");
}

static void moss_on_exit(void)
{
    lv_memzero(&s_m, sizeof(s_m));
}

static void moss_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    s_m.elapsed_ms += dt_ms;

    if (imu && imu->shaken) {
        s_m.dizzy_until_ms = s_m.elapsed_ms + 2000;
        orb_feedback(ORB_FB_WARN, s_m.mouth);
        lv_label_set_text(s_m.status_lbl, "晃晕了 · 摇一摇互动");
    } else if (s_m.dizzy_until_ms > 0 && s_m.elapsed_ms > s_m.dizzy_until_ms) {
        s_m.dizzy_until_ms = 0;
        lv_label_set_text(s_m.status_lbl, "MOSS · 情绪引擎占位");
    }

    /* Animate 5 sound-wave bars gently (localized small-rect redraws) */
    for (int i = 0; i < 5; i++) {
        float phase = (float)s_m.elapsed_ms * 0.006f + (float)i * 0.85f;
        int32_t h = 8 + (int32_t)lroundf((0.5f + 0.5f * sinf(phase)) * 22.0f);
        lv_obj_set_height(s_m.bars[i], h);
        lv_obj_set_y(s_m.bars[i], 344 - h / 2);
    }
}

const orb_app_desc_t g_orb_app_moss = {
    .id               = "moss",
    .name             = "MOSS",
    .hint             = "轻点进入 · 左右滑切换",
    .art_id           = ORB_ART_MOSS,
    .accent_primary   = ORB_ACCENT_MOSS_1,
    .accent_secondary = ORB_ACCENT_MOSS_2,
    .show_moss_eyes   = true,
    .on_enter         = moss_on_enter,
    .on_exit          = moss_on_exit,
    .on_tick          = moss_on_tick,
    .on_button        = NULL,
};
