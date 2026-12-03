#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_theme.h"
#include "orb_orb_art.h"
#include <stdio.h>

typedef struct {
    lv_obj_t *ring;
    lv_obj_t *time_lbl;
    lv_obj_t *tag_lbl;
    lv_obj_t *grains[4];
    uint32_t  elapsed_ms;
    int32_t   remain_sec;
} hourglass_ctx_t;

static hourglass_ctx_t s_h;

static void update_time_text(void)
{
    int m = s_h.remain_sec / 60;
    int s = s_h.remain_sec % 60;
    char buf[16];
    snprintf(buf, sizeof(buf), "%02d:%02d", m, s);
    lv_label_set_text(s_h.time_lbl, buf);
}

static void hourglass_on_enter(lv_obj_t *parent)
{
    lv_memzero(&s_h, sizeof(s_h));
    s_h.remain_sec = 17 * 60 + 42; /* Concept preview value: 17:42 */

    /* Glowing amber rim progress ring */
    s_h.ring = lv_arc_create(parent);
    lv_obj_remove_style_all(s_h.ring);
    lv_obj_set_size(s_h.ring, 434, 434);
    lv_obj_center(s_h.ring);
    lv_arc_set_rotation(s_h.ring, 270);
    lv_arc_set_bg_angles(s_h.ring, 0, 360);
    lv_arc_set_range(s_h.ring, 0, 1500);
    lv_arc_set_value(s_h.ring, s_h.remain_sec);
    lv_obj_set_style_arc_color(s_h.ring, orb_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_h.ring, 0x1A, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_h.ring, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_h.ring, orb_color_hex(ORB_ACCENT_HOURGLASS_1), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_h.ring, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_h.ring, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_h.ring, true, LV_PART_INDICATOR);
    lv_obj_remove_flag(s_h.ring, LV_OBJ_FLAG_CLICKABLE);

    /* Tracked uppercase label "FOCUS" */
    s_h.tag_lbl = lv_label_create(parent);
    lv_obj_set_width(s_h.tag_lbl, 260);
    lv_obj_set_pos(s_h.tag_lbl, (ORB_SCREEN_W - 260) / 2, 134);
    lv_obj_set_style_text_align(s_h.tag_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_h.tag_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_h.tag_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_opa(s_h.tag_lbl, 0xA0, 0);
    lv_obj_set_style_text_letter_space(s_h.tag_lbl, 4, 0);
    lv_label_set_text(s_h.tag_lbl, "FOCUS");

    /* Giant ExtraLight tabular numerals (76px Outfit ExtraLight) */
    s_h.time_lbl = lv_label_create(parent);
    lv_obj_set_width(s_h.time_lbl, 340);
    lv_obj_set_pos(s_h.time_lbl, (ORB_SCREEN_W - 340) / 2, 174);
    lv_obj_set_style_text_align(s_h.time_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_h.time_lbl, ORB_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(s_h.time_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_letter_space(s_h.time_lbl, 2, 0);
    update_time_text();

    /* Falling golden grains */
    static const int32_t gx[4] = {0, 4, -4, 1};
    for (int i = 0; i < 4; i++) {
        s_h.grains[i] = lv_obj_create(parent);
        orb_theme_style_clean(s_h.grains[i]);
        lv_obj_set_size(s_h.grains[i], 6, 6);
        lv_obj_set_style_radius(s_h.grains[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_h.grains[i], orb_color_hex(ORB_ACCENT_HOURGLASS_2), 0);
        lv_obj_set_style_bg_opa(s_h.grains[i], LV_OPA_COVER, 0);
        lv_obj_set_pos(s_h.grains[i], ORB_SCREEN_CX + gx[i] - 3, 270 + i * 18);
        lv_obj_remove_flag(s_h.grains[i], LV_OBJ_FLAG_CLICKABLE);
    }

    /* Pre-rendered glowing golden sand mound */
    lv_obj_t *sand = lv_image_create(parent);
    lv_image_set_src(sand, orb_art_get_hourglass_sand());
    lv_obj_align(sand, LV_ALIGN_BOTTOM_MID, 0, -56);
    lv_obj_remove_flag(sand, LV_OBJ_FLAG_CLICKABLE);
}

static void hourglass_on_exit(void)
{
    lv_memzero(&s_h, sizeof(s_h));
}

static void hourglass_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    s_h.elapsed_ms += dt_ms;

    if (imu && imu->flipped) {
        s_h.remain_sec = 25 * 60;
        lv_arc_set_value(s_h.ring, s_h.remain_sec);
        update_time_text();
        orb_feedback(ORB_FB_SUCCESS, s_h.time_lbl);
    }

    /* Animate falling sand grains (4 tiny 6x6 rects) */
    for (int i = 0; i < 4; i++) {
        uint32_t t = (s_h.elapsed_ms + (uint32_t)i * 275) % 1100;
        float p = (float)t / 1100.0f;
        int32_t y = 264 + (int32_t)(p * 86.0f);
        lv_obj_set_y(s_h.grains[i], y);
        lv_obj_set_style_bg_opa(s_h.grains[i], (lv_opa_t)(255 - (int32_t)(p * 185.0f)), 0);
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
