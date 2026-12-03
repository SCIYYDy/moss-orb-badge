#include "orb_app.h"
#include "orb_theme.h"
#include <math.h>

typedef struct {
    lv_obj_t *rec_dot;
    uint32_t  elapsed_ms;
} meeting_ctx_t;

static meeting_ctx_t s_mt;

static void add_caption_row(lv_obj_t *parent, int32_t y, const char *spk,
                            uint32_t badge_bg, uint32_t badge_fg,
                            const char *text, lv_opa_t row_opa)
{
    lv_obj_t *row = lv_obj_create(parent);
    orb_theme_style_clean(row);
    lv_obj_set_size(row, 344, LV_SIZE_CONTENT);
    lv_obj_set_pos(row, (ORB_SCREEN_W - 344) / 2, y);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_column(row, 10, 0);
    lv_obj_set_style_opa(row, row_opa, 0);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *badge = lv_obj_create(row);
    orb_theme_style_clean(badge);
    lv_obj_set_size(badge, 42, 26);
    lv_obj_set_style_radius(badge, 10, 0);
    lv_obj_set_style_bg_color(badge, orb_color_hex(badge_bg), 0);
    lv_obj_set_style_bg_opa(badge, 0x55, 0);
    lv_obj_remove_flag(badge, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *blbl = lv_label_create(badge);
    lv_obj_set_style_text_font(blbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(blbl, orb_color_hex(badge_fg), 0);
    lv_label_set_text(blbl, spk);
    lv_obj_center(blbl);

    lv_obj_t *txt = lv_label_create(row);
    lv_obj_set_width(txt, 288);
    lv_label_set_long_mode(txt, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(txt, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(txt, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_line_space(txt, 4, 0);
    lv_label_set_text(txt, text);
}

static void meeting_on_enter(lv_obj_t *parent)
{
    lv_memzero(&s_mt, sizeof(s_mt));

    /* Top recording status indicator */
    s_mt.rec_dot = lv_obj_create(parent);
    orb_theme_style_clean(s_mt.rec_dot);
    lv_obj_set_size(s_mt.rec_dot, 14, 14);
    lv_obj_set_style_radius(s_mt.rec_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mt.rec_dot, orb_color_hex(ORB_ACCENT_MEETING_1), 0);
    lv_obj_set_style_bg_opa(s_mt.rec_dot, LV_OPA_COVER, 0);
    lv_obj_set_pos(s_mt.rec_dot, ORB_SCREEN_CX - 54, 54);
    lv_obj_remove_flag(s_mt.rec_dot, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *timer = lv_label_create(parent);
    lv_obj_set_style_text_font(timer, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(timer, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_pos(timer, ORB_SCREEN_CX - 28, 46);
    lv_label_set_text(timer, "23:08");

    /* Live transcript preview lines (matching concept) */
    add_caption_row(parent, 126, "S1", ORB_ACCENT_MEETING_2, 0xC4B5FD,
                    "首轮演示我们放到下周三", 0x90);
    add_caption_row(parent, 198, "S2", ORB_ACCENT_MEETING_3, 0x5EEAD4,
                    "可以，接口这周先冻结", 0xCC);
    add_caption_row(parent, 266, "S1", ORB_ACCENT_MEETING_2, 0xC4B5FD,
                    "硬件那边还需要再打一版样", LV_OPA_COVER);

    /* Minimal circular stop button (app control only — no back button!) */
    lv_obj_t *stop_ring = lv_obj_create(parent);
    orb_theme_style_clean(stop_ring);
    lv_obj_set_size(stop_ring, 52, 52);
    lv_obj_set_style_radius(stop_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_color(stop_ring, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_opa(stop_ring, 0x60, 0);
    lv_obj_set_style_border_width(stop_ring, 3, 0);
    lv_obj_align(stop_ring, LV_ALIGN_BOTTOM_MID, 0, -28);
    lv_obj_remove_flag(stop_ring, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *stop_sq = lv_obj_create(stop_ring);
    orb_theme_style_clean(stop_sq);
    lv_obj_set_size(stop_sq, 18, 18);
    lv_obj_set_style_radius(stop_sq, 4, 0);
    lv_obj_set_style_bg_color(stop_sq, orb_color_hex(ORB_ACCENT_MEETING_1), 0);
    lv_obj_set_style_bg_opa(stop_sq, LV_OPA_COVER, 0);
    lv_obj_center(stop_sq);
    lv_obj_remove_flag(stop_sq, LV_OBJ_FLAG_CLICKABLE);
}

static void meeting_on_exit(void)
{
    lv_memzero(&s_mt, sizeof(s_mt));
}

static void meeting_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    (void)imu;
    s_mt.elapsed_ms += dt_ms;
    if (s_mt.rec_dot) {
        float phase = (float)(s_mt.elapsed_ms % 1400) / 1400.0f;
        lv_opa_t opa = (lv_opa_t)(90 + (int32_t)(165.0f * (0.5f + 0.5f * cosf(phase * 6.2831853f))));
        lv_obj_set_style_bg_opa(s_mt.rec_dot, opa, 0);
    }
}

const orb_app_desc_t g_orb_app_meeting = {
    .id               = "meeting",
    .name             = "会议纪要",
    .hint             = "轻点进入 · 左右滑切换",
    .art_id           = ORB_ART_MEETING,
    .accent_primary   = ORB_ACCENT_MEETING_1,
    .accent_secondary = ORB_ACCENT_MEETING_2,
    .show_moss_eyes   = false,
    .on_enter         = meeting_on_enter,
    .on_exit          = meeting_on_exit,
    .on_tick          = meeting_on_tick,
    .on_button        = NULL,
};
