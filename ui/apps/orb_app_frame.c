#include "orb_app.h"
#include "orb_theme.h"
#include "orb_orb_art.h"

typedef struct {
    lv_obj_t *pill;
    bool      pill_visible;
    uint32_t  hide_at_ms;
    uint32_t  elapsed_ms;
} frame_ctx_t;

static frame_ctx_t s_f;

static void frame_tap_cb(lv_event_t *e)
{
    (void)e;
    s_f.pill_visible = !s_f.pill_visible;
    if (s_f.pill_visible) {
        lv_obj_remove_flag(s_f.pill, LV_OBJ_FLAG_HIDDEN);
        s_f.hide_at_ms = s_f.elapsed_ms + 3000;
    } else {
        lv_obj_add_flag(s_f.pill, LV_OBJ_FLAG_HIDDEN);
    }
}

static void frame_on_enter(lv_obj_t *parent)
{
    lv_memzero(&s_f, sizeof(s_f));

    /* Full-circle pre-rendered sunset mountain artwork (RGB565 fast blit) */
    lv_obj_t *art = lv_image_create(parent);
    lv_image_set_src(art, orb_art_get_frame_sunset());
    lv_obj_set_pos(art, 0, 0);
    lv_obj_add_flag(art, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(art, frame_tap_cb, LV_EVENT_CLICKED, NULL);

    /* Minimal floating dark glass pill at bottom (no back button!) */
    s_f.pill = lv_obj_create(parent);
    orb_theme_style_clean(s_f.pill);
    lv_obj_set_size(s_f.pill, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(s_f.pill, 22, 0);
    lv_obj_set_style_pad_ver(s_f.pill, 10, 0);
    lv_obj_set_style_radius(s_f.pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_f.pill, orb_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_f.pill, 0x99, 0);
    lv_obj_align(s_f.pill, LV_ALIGN_BOTTOM_MID, 0, -52);
    lv_obj_remove_flag(s_f.pill, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lbl = lv_label_create(s_f.pill);
    lv_obj_set_style_text_font(lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_opa(lbl, 0xE5, 0);
    lv_label_set_text(lbl, "电子挂画 · 等待接收画面");

    s_f.pill_visible = true;
    s_f.hide_at_ms = 5000;
}

static void frame_on_exit(void)
{
    lv_memzero(&s_f, sizeof(s_f));
}

static void frame_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    (void)imu;
    s_f.elapsed_ms += dt_ms;
    if (s_f.pill_visible && s_f.hide_at_ms > 0 && s_f.elapsed_ms >= s_f.hide_at_ms) {
        s_f.pill_visible = false;
        lv_obj_add_flag(s_f.pill, LV_OBJ_FLAG_HIDDEN);
    }
}

const orb_app_desc_t g_orb_app_frame = {
    .id               = "frame",
    .name             = "电子挂画",
    .hint             = "轻点进入 · 左右滑切换",
    .art_id           = ORB_ART_FRAME,
    .accent_primary   = ORB_ACCENT_FRAME_1,
    .accent_secondary = ORB_ACCENT_FRAME_2,
    .show_moss_eyes   = false,
    .on_enter         = frame_on_enter,
    .on_exit          = frame_on_exit,
    .on_tick          = frame_on_tick,
    .on_button        = NULL,
};
