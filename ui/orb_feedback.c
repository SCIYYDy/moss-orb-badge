#include "orb_feedback.h"
#include "orb_platform.h"
#include "orb_theme.h"
#include <math.h>

#define ORB_FB_KV_MUTE_KEY "fb_mute"

static bool s_muted = false;
static bool s_inited = false;

static void fb_translate_y_cb(void *obj, int32_t v)
{
    lv_obj_set_style_translate_y((lv_obj_t *)obj, v, 0);
}

static void fb_translate_x_cb(void *obj, int32_t v)
{
    lv_obj_set_style_translate_x((lv_obj_t *)obj, v, 0);
}

/* Smooth single-cycle pulse 0 -> peak -> 0 using sin(pi * t) */
static int32_t anim_path_pulse(const lv_anim_t *a)
{
    if (a->duration == 0) return a->start_value;
    float t = (float)a->act_time / (float)a->duration;
    if (t <= 0.0f || t >= 1.0f) return a->start_value;
    float s = sinf(t * 3.1415926f);
    return a->start_value + (int32_t)lroundf((float)(a->end_value - a->start_value) * s);
}

/* Damped 2-cycle horizontal micro-shake returning cleanly to 0 */
static int32_t anim_path_shake(const lv_anim_t *a)
{
    if (a->duration == 0) return 0;
    float t = (float)a->act_time / (float)a->duration;
    if (t <= 0.0f || t >= 1.0f) return 0;
    float amp = (float)a->end_value;
    float decay = 1.0f - t;
    return (int32_t)lroundf(amp * decay * sinf(t * 12.5663706f));
}

void orb_feedback_init(void)
{
    if (s_inited) return;
    int32_t saved = 0;
    if (orb_platform_kv_get_i32(ORB_FB_KV_MUTE_KEY, &saved)) {
        s_muted = (saved != 0);
    } else {
        s_muted = false;
    }
    s_inited = true;
}

bool orb_feedback_is_muted(void)
{
    if (!s_inited) orb_feedback_init();
    return s_muted;
}

void orb_feedback_set_muted(bool muted)
{
    s_muted = muted;
    s_inited = true;
    orb_platform_kv_set_i32(ORB_FB_KV_MUTE_KEY, muted ? 1 : 0);
}

void orb_feedback(orb_feedback_type_t type, lv_obj_t *target)
{
    if (!s_inited) orb_feedback_init();

    /* 1. Acoustic cue (respects global KV mute switch) */
    if (!s_muted) {
        switch (type) {
            case ORB_FB_TICK:
                orb_platform_play_sound(ORB_SOUND_TICK);
                break;
            case ORB_FB_SUCCESS:
                orb_platform_play_sound(ORB_SOUND_SUCCESS);
                break;
            case ORB_FB_WARN:
                orb_platform_play_sound(ORB_SOUND_WARN);
                break;
            default:
                break;
        }
    }

    /* 2. Lightweight non-destructive visual micro-motion on target (120-200ms) */
    if (!target) return;

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, target);

    switch (type) {
        case ORB_FB_TICK:
            /* 140ms crisp upward micro-bounce (-5px -> 0) via style translate_y */
            lv_anim_delete(target, fb_translate_y_cb);
            lv_anim_set_exec_cb(&a, fb_translate_y_cb);
            lv_anim_set_values(&a, 0, -5);
            lv_anim_set_duration(&a, 140);
            lv_anim_set_path_cb(&a, anim_path_pulse);
            lv_anim_start(&a);
            break;

        case ORB_FB_SUCCESS:
            /* 180ms gentle celebratory lift pulse (-8px -> 0) */
            lv_anim_delete(target, fb_translate_y_cb);
            lv_anim_set_exec_cb(&a, fb_translate_y_cb);
            lv_anim_set_values(&a, 0, -8);
            lv_anim_set_duration(&a, 180);
            lv_anim_set_path_cb(&a, anim_path_pulse);
            lv_anim_start(&a);
            break;

        case ORB_FB_WARN:
            /* 160ms damped horizontal micro-shake (+/-8px -> 0) */
            lv_anim_delete(target, fb_translate_x_cb);
            lv_anim_set_exec_cb(&a, fb_translate_x_cb);
            lv_anim_set_values(&a, 0, 8);
            lv_anim_set_duration(&a, 160);
            lv_anim_set_path_cb(&a, anim_path_shake);
            lv_anim_start(&a);
            break;

        default:
            break;
    }
}
