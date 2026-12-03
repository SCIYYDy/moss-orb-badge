#include "orb_theme.h"
#include <math.h>

int32_t orb_theme_safe_width_at_y(int32_t y)
{
    int32_t dy = y - ORB_SCREEN_CY;
    int32_t r2 = ORB_SAFE_RADIUS * ORB_SAFE_RADIUS;
    int32_t dy2 = dy * dy;
    if (dy2 >= r2) {
        return 0;
    }
    return (int32_t)(2.0f * sqrtf((float)(r2 - dy2)));
}

void orb_theme_style_screen(lv_obj_t *obj)
{
    lv_obj_remove_style_all(obj);
    lv_obj_set_size(obj, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_set_pos(obj, 0, 0);
    lv_obj_set_style_bg_color(obj, orb_color_hex(ORB_COLOR_BG_HEX), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(obj, orb_color_hex(ORB_COLOR_TEXT_HEX), 0);
    lv_obj_set_style_text_font(obj, ORB_FONT_BODY, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

void orb_theme_style_clean(lv_obj_t *obj)
{
    lv_obj_remove_style_all(obj);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

int32_t orb_anim_path_ease_out_cubic(const lv_anim_t *a)
{
    if (a->duration == 0) {
        return a->end_value;
    }
    float t = (float)a->act_time / (float)a->duration;
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    float inv = 1.0f - t;
    float eased = 1.0f - inv * inv * inv;
    return a->start_value + (int32_t)lroundf((float)(a->end_value - a->start_value) * eased);
}

int32_t orb_anim_path_spring(const lv_anim_t *a)
{
    if (a->duration == 0) {
        return a->end_value;
    }
    float t = (float)a->act_time / (float)a->duration;
    if (t <= 0.0f) return a->start_value;
    if (t >= 1.0f) return a->end_value;
    /* Critically-gentle damped spring with ~4% overshoot */
    float s = 1.0f - expf(-6.2f * t) * cosf(4.6f * t);
    /* Normalize endpoint so t=1 hits exact end_value */
    static const float k_end = 1.0f - 0.00202943f * (-0.1121525f);
    float eased = s / k_end;
    return a->start_value + (int32_t)lroundf((float)(a->end_value - a->start_value) * eased);
}
