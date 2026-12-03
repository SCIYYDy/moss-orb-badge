#include "orb_app.h"
#include "orb_theme.h"
#include "orb_orb_art.h"
#include <stdio.h>

typedef struct {
    lv_obj_t *hint_lbl;
    lv_obj_t *head_dot;
} snake_ctx_t;

static snake_ctx_t s_s;

static void snake_on_enter(lv_obj_t *parent)
{
    lv_memzero(&s_s, sizeof(s_s));

    /* Circular neon arena rim */
    lv_obj_t *arena = lv_obj_create(parent);
    orb_theme_style_clean(arena);
    lv_obj_set_size(arena, 404, 404);
    lv_obj_center(arena);
    lv_obj_set_style_radius(arena, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(arena, orb_color_hex(0x091610), 0);
    lv_obj_set_style_bg_opa(arena, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(arena, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_opa(arena, 0x22, 0);
    lv_obj_set_style_border_width(arena, 2, 0);
    lv_obj_remove_flag(arena, LV_OBJ_FLAG_CLICKABLE);

    /* Score readout at top */
    lv_obj_t *score = lv_label_create(parent);
    lv_obj_set_width(score, 200);
    lv_obj_set_pos(score, (ORB_SCREEN_W - 200) / 2, 46);
    lv_obj_set_style_text_align(score, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(score, ORB_FONT_TITLE, 0);
    lv_obj_set_style_text_color(score, orb_color_hex(0xFFFFFF), 0);
    lv_label_set_text(score, "128");

    lv_obj_t *score_sub = lv_label_create(parent);
    lv_obj_set_width(score_sub, 200);
    lv_obj_set_pos(score_sub, (ORB_SCREEN_W - 200) / 2, 88);
    lv_obj_set_style_text_align(score_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(score_sub, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(score_sub, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_opa(score_sub, 0x70, 0);
    lv_obj_set_style_text_letter_space(score_sub, 3, 0);
    lv_label_set_text(score_sub, "SCORE");

    /* Preview neon snake body using hero art centered cleanly */
    lv_obj_t *preview = lv_image_create(parent);
    lv_image_set_src(preview, orb_art_get_hero(ORB_ART_SNAKE));
    lv_obj_set_pos(preview, (ORB_SCREEN_W - ORB_HERO_CANVAS_SIZE) / 2,
                   (ORB_SCREEN_H - ORB_HERO_CANVAS_SIZE) / 2 + 6);
    lv_obj_remove_flag(preview, LV_OBJ_FLAG_CLICKABLE);

    /* Live tilt feedback dot */
    s_s.head_dot = lv_obj_create(parent);
    orb_theme_style_clean(s_s.head_dot);
    lv_obj_set_size(s_s.head_dot, 12, 12);
    lv_obj_set_style_radius(s_s.head_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_s.head_dot, orb_color_hex(ORB_ACCENT_SNAKE_1), 0);
    lv_obj_set_style_bg_opa(s_s.head_dot, LV_OPA_COVER, 0);
    lv_obj_set_pos(s_s.head_dot, ORB_SCREEN_CX - 6, 360);
    lv_obj_remove_flag(s_s.head_dot, LV_OBJ_FLAG_CLICKABLE);

    s_s.hint_lbl = lv_label_create(parent);
    lv_obj_set_width(s_s.hint_lbl, 280);
    lv_obj_set_pos(s_s.hint_lbl, (ORB_SCREEN_W - 280) / 2, 384);
    lv_obj_set_style_text_align(s_s.hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_s.hint_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_s.hint_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_opa(s_s.hint_lbl, 0x78, 0);
    lv_label_set_text(s_s.hint_lbl, "倾斜转向 · 轻点暂停");
}

static void snake_on_exit(void)
{
    lv_memzero(&s_s, sizeof(s_s));
}

static void snake_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    (void)dt_ms;
    if (imu && imu->raw.valid && s_s.head_dot) {
        int32_t dx = (int32_t)(imu->tilt_x * 42.0f);
        lv_obj_set_x(s_s.head_dot, ORB_SCREEN_CX - 6 + dx);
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
