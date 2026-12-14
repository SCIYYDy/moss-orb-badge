#include "orb_ui.h"
#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_imu_cal.h"
#include "orb_imu_filter.h"
#include "orb_launcher.h"
#include "orb_theme.h"
#include "orb_volume.h"
#include "orb_orb_art.h"
#include "orb_platform.h"
#include "orb_power.h"
#include "apps/orb_apps.h"
#include "sys/orb_sys_setup.h"
#include <math.h>
#include <stdlib.h>
#ifdef ESP_PLATFORM
#include "esp_timer.h"
#endif

static volatile bool     s_imu_poll_enabled = true;
static volatile uint32_t s_imu_poll_calls   = 0;
static volatile uint64_t s_imu_poll_sum_us  = 0;
static volatile uint32_t s_imu_poll_max_us  = 0;

void orb_ui_set_imu_poll_enabled(bool enabled)
{
    s_imu_poll_enabled = enabled;
}

void orb_ui_get_imu_poll_stats(bool *enabled, uint32_t *calls, uint32_t *avg_us,
                               uint32_t *max_us, bool reset)
{
    uint32_t c = s_imu_poll_calls;
    uint64_t s = s_imu_poll_sum_us;
    uint32_t m = s_imu_poll_max_us;
    if (enabled) *enabled = s_imu_poll_enabled;
    if (calls)   *calls   = c;
    if (avg_us)  *avg_us  = c ? (uint32_t)(s / c) : 0u;
    if (max_us)  *max_us  = m;
    if (reset) {
        s_imu_poll_calls  = 0;
        s_imu_poll_sum_us = 0;
        s_imu_poll_max_us = 0;
    }
}

typedef enum {
    UI_STATE_HOME = 0,
    UI_STATE_ENTERING,
    UI_STATE_APP,
    UI_STATE_EXITING,
} ui_state_t;

typedef struct {
    const orb_app_desc_t *apps[ORB_MAX_APPS];
    uint32_t              app_count;

    lv_obj_t  *root_scr;
    lv_obj_t  *home_layer;
    lv_obj_t  *app_host;
    lv_obj_t  *back_edge_pill; /* Subtle left-edge glow indicator during right-swipe back */
    lv_timer_t *tick_timer;

    ui_state_t state;
    int32_t    active_idx;
    uint32_t   last_tick_ms;

    /* Global right-swipe back state */
    bool     back_gesture_disabled;
    bool     ptr_was_pressed;
    bool     back_dragging;
    bool     back_from_edge;
    int32_t  back_start_x;
    int32_t  back_start_y;
    int32_t  back_last_x;
    int32_t  back_offset_x;
    uint32_t back_last_ms;
    float    back_vel_x;

    /* IMU gesture tracker (calibrated hysteresis/duration filter) */
    orb_imu_state_t  imu;
    orb_imu_filter_t imu_filter;

    /* Applied burn-in micro-shift on app_host */
    int32_t         app_shift_x;
    int32_t         app_shift_y;
} ui_mgr_t;

static ui_mgr_t s_ui;

/* ---- Registry API ---- */

bool orb_app_register(const orb_app_desc_t *desc)
{
    if (!desc || s_ui.app_count >= ORB_MAX_APPS) {
        return false;
    }
    s_ui.apps[s_ui.app_count++] = desc;
    return true;
}

uint32_t orb_app_count(void)
{
    return s_ui.app_count;
}

const orb_app_desc_t *orb_app_get(uint32_t index)
{
    if (index >= s_ui.app_count) return NULL;
    return s_ui.apps[index];
}

const orb_imu_state_t *orb_app_get_imu_state(void)
{
    return &s_ui.imu;
}

void orb_app_set_back_gesture_enabled(bool enabled)
{
    s_ui.back_gesture_disabled = !enabled;
    if (!enabled && s_ui.back_dragging) {
        s_ui.back_dragging = false;
        s_ui.back_offset_x = 0;
        if (s_ui.app_host) {
            lv_obj_set_x(s_ui.app_host, 0);
        }
        if (s_ui.home_layer && s_ui.state == UI_STATE_APP) {
            lv_obj_add_flag(s_ui.home_layer, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_ui.back_edge_pill) {
            lv_obj_add_flag(s_ui.back_edge_pill, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

bool orb_app_is_back_gesture_enabled(void)
{
    return !s_ui.back_gesture_disabled;
}

/* ---- IMU Gesture Filtering ---- */

static void update_imu(uint32_t now_ms)
{
    if (!s_imu_poll_enabled) {
        orb_imu_filter_step(&s_ui.imu_filter, NULL, now_ms, &s_ui.imu);
        return;
    }
#ifdef ESP_PLATFORM
    int64_t t0 = esp_timer_get_time();
#endif
    orb_imu_data_t sample;
    bool ok = orb_platform_imu_read(&sample) && sample.valid;
#ifdef ESP_PLATFORM
    uint32_t dur = (uint32_t)(esp_timer_get_time() - t0);
    s_imu_poll_calls++;
    s_imu_poll_sum_us += dur;
    if (dur > s_imu_poll_max_us) s_imu_poll_max_us = dur;
#endif
    if (!ok) {
        orb_imu_filter_step(&s_ui.imu_filter, NULL, now_ms, &s_ui.imu);
        return;
    }
    orb_imu_cal_apply(&sample);
    orb_imu_filter_step(&s_ui.imu_filter, &sample, now_ms, &s_ui.imu);
}

/* ---- Transition Helpers ---- */

static void apply_app_slide_x(int32_t x)
{
    if (x < 0) x = 0;
    if (x > ORB_SCREEN_W) x = ORB_SCREEN_W;
    s_ui.back_offset_x = x;

    lv_obj_set_x(s_ui.app_host, x);

    float p = (float)x / (float)ORB_SCREEN_W;
    /* Reveal Home subtly underneath as app slides right */
    lv_obj_remove_flag(s_ui.home_layer, LV_OBJ_FLAG_HIDDEN);
    int32_t home_opa = (int32_t)lroundf((0.25f + 0.75f * p) * 255.0f);
    orb_launcher_set_backdrop_progress(home_opa);

    /* Subtle edge back glow indicator while dragging right */
    if (x > 8 && x < ORB_SCREEN_W - 24) {
        lv_obj_remove_flag(s_ui.back_edge_pill, LV_OBJ_FLAG_HIDDEN);
        int32_t pill_w = 8 + (int32_t)(p * 18.0f);
        if (pill_w > 22) pill_w = 22;
        int32_t pill_h = 64 + (int32_t)(p * 48.0f);
        lv_obj_set_size(s_ui.back_edge_pill, pill_w, pill_h);
        lv_obj_set_pos(s_ui.back_edge_pill, 10, (ORB_SCREEN_H - pill_h) / 2);
        lv_opa_t pill_opa = (lv_opa_t)lroundf((1.0f - p * 0.7f) * 190.0f);
        lv_obj_set_style_bg_opa(s_ui.back_edge_pill, pill_opa, 0);
    } else {
        lv_obj_add_flag(s_ui.back_edge_pill, LV_OBJ_FLAG_HIDDEN);
    }
}

static void finish_exit_to_home(void)
{
    if (s_ui.active_idx >= 0 && (uint32_t)s_ui.active_idx < s_ui.app_count) {
        const orb_app_desc_t *app = s_ui.apps[s_ui.active_idx];
        if (app && app->on_exit) {
            app->on_exit();
        }
    }
    lv_obj_clean(s_ui.app_host);
    lv_obj_add_flag(s_ui.app_host, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_ui.back_edge_pill, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_pos(s_ui.app_host, 0, 0);
    s_ui.app_shift_x = 0;
    s_ui.app_shift_y = 0;
    lv_obj_set_style_opa(s_ui.app_host, LV_OPA_COVER, 0);

    lv_obj_remove_flag(s_ui.home_layer, LV_OBJ_FLAG_HIDDEN);
    orb_launcher_set_backdrop_progress(255);

    s_ui.active_idx = -1;
    s_ui.state = UI_STATE_HOME;
    s_ui.back_gesture_disabled = false;
    s_ui.back_dragging = false;
    s_ui.back_offset_x = 0;
}

static void app_slide_anim_cb(void *var, int32_t v)
{
    (void)var;
    apply_app_slide_x(v);
}

static void app_exit_ready_cb(lv_anim_t *a)
{
    (void)a;
    finish_exit_to_home();
}

static void app_cancel_back_ready_cb(lv_anim_t *a)
{
    (void)a;
    s_ui.back_offset_x = 0;
    lv_obj_set_x(s_ui.app_host, 0);
    lv_obj_add_flag(s_ui.home_layer, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_ui.back_edge_pill, LV_OBJ_FLAG_HIDDEN);
    s_ui.state = UI_STATE_APP;
}

static void app_enter_anim_cb(void *var, int32_t v)
{
    (void)var;
    /* v goes 0 -> 255: app fades in & slides subtly up from +18px -> 0 */
    lv_obj_set_style_opa(s_ui.app_host, (lv_opa_t)v, 0);
    int32_t y = (int32_t)lroundf((1.0f - (float)v / 255.0f) * 18.0f);
    lv_obj_set_y(s_ui.app_host, y);
    orb_launcher_set_backdrop_progress(255 - v);
}

static void app_enter_ready_cb(lv_anim_t *a)
{
    (void)a;
    lv_obj_set_pos(s_ui.app_host, 0, 0);
    s_ui.app_shift_x = 0;
    s_ui.app_shift_y = 0;
    lv_obj_set_style_opa(s_ui.app_host, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_ui.home_layer, LV_OBJ_FLAG_HIDDEN);
    s_ui.state = UI_STATE_APP;
}

static void app_home_fade_cb(void *var, int32_t v)
{
    (void)var;
    /* v goes 255 -> 0 */
    lv_obj_set_style_opa(s_ui.app_host, (lv_opa_t)v, 0);
    orb_launcher_set_backdrop_progress(255 - v);
}

/* ---- Public Navigation ---- */

bool orb_ui_enter_app(uint32_t index, bool animated)
{
    if (index >= s_ui.app_count) return false;

    /* Clean up any currently active app first */
    if (s_ui.state != UI_STATE_HOME) {
        lv_anim_delete(&s_ui, app_slide_anim_cb);
        lv_anim_delete(&s_ui, app_enter_anim_cb);
        lv_anim_delete(&s_ui, app_home_fade_cb);
        finish_exit_to_home();
    }

    const orb_app_desc_t *app = s_ui.apps[index];
    s_ui.active_idx = (int32_t)index;
    s_ui.back_gesture_disabled = false;
    if (!animated) {
        lv_obj_add_flag(s_ui.home_layer, LV_OBJ_FLAG_HIDDEN);
    }
    orb_launcher_set_index(index, false);

    lv_obj_clean(s_ui.app_host);
    orb_theme_style_screen(s_ui.app_host);
    lv_obj_remove_flag(s_ui.app_host, LV_OBJ_FLAG_HIDDEN);

    if (app->on_enter) {
        app->on_enter(s_ui.app_host);
    }

    if (!animated) {
        lv_obj_add_flag(s_ui.home_layer, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_pos(s_ui.app_host, 0, 0);
        lv_obj_set_style_opa(s_ui.app_host, LV_OPA_COVER, 0);
        s_ui.state = UI_STATE_APP;
        return true;
    }

    s_ui.state = UI_STATE_ENTERING;
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &s_ui);
    lv_anim_set_exec_cb(&a, app_enter_anim_cb);
    lv_anim_set_values(&a, 0, 255);
    lv_anim_set_duration(&a, ORB_ANIM_ENTER_MS);
    lv_anim_set_path_cb(&a, orb_anim_path_ease_out_cubic);
    lv_anim_set_completed_cb(&a, app_enter_ready_cb);
    lv_anim_start(&a);
    return true;
}

void orb_ui_go_home(bool animated)
{
    if (s_ui.state == UI_STATE_HOME) {
        return;
    }

    lv_anim_delete(&s_ui, app_slide_anim_cb);
    lv_anim_delete(&s_ui, app_enter_anim_cb);
    lv_anim_delete(&s_ui, app_home_fade_cb);

    if (!orb_feedback_is_muted()) {
        orb_platform_play_sound(ORB_SOUND_BACK);
    }

    if (!animated) {
        finish_exit_to_home();
        return;
    }

    s_ui.state = UI_STATE_EXITING;
    lv_obj_remove_flag(s_ui.home_layer, LV_OBJ_FLAG_HIDDEN);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &s_ui);
    lv_anim_set_exec_cb(&a, app_home_fade_cb);
    lv_anim_set_values(&a, 255, 0);
    lv_anim_set_duration(&a, ORB_ANIM_EXIT_MS);
    lv_anim_set_path_cb(&a, orb_anim_path_ease_out_cubic);
    lv_anim_set_completed_cb(&a, app_exit_ready_cb);
    lv_anim_start(&a);
}

int32_t orb_ui_active_app_index(void)
{
    return (s_ui.state == UI_STATE_HOME) ? -1 : s_ui.active_idx;
}

uint32_t orb_ui_focused_index(void)
{
    return orb_launcher_get_index();
}

static void on_launcher_select(uint32_t index)
{
    orb_ui_enter_app(index, true);
}

/* ---- Global Pointer Handling (Home Carousel + App Right-Swipe Back) ---- */

static lv_indev_t *find_pointer_indev(void)
{
    lv_indev_t *indev = lv_indev_get_next(NULL);
    while (indev) {
        if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
            return indev;
        }
        indev = lv_indev_get_next(indev);
    }
    return NULL;
}

static void process_pointer(uint32_t now_ms)
{
    lv_indev_t *indev = find_pointer_indev();
    if (!indev) return;

    bool pressed = (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED);
    if (!orb_power_on_pointer(pressed, indev, now_ms)) {
        s_ui.ptr_was_pressed = false;
        s_ui.back_dragging = false;
        return;
    }
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (s_ui.state == UI_STATE_HOME) {
        s_ui.ptr_was_pressed = false;
        s_ui.back_dragging = false;
        orb_launcher_handle_pointer(pressed, pt.x, pt.y, now_ms);
        return;
    }

    if (s_ui.state != UI_STATE_APP) {
        s_ui.ptr_was_pressed = pressed;
        return;
    }

    if (s_ui.back_gesture_disabled) {
        s_ui.ptr_was_pressed = pressed;
        s_ui.back_dragging = false;
        return;
    }

    /* Inside an active app: watch for global right-swipe back gesture */
    if (pressed && !s_ui.ptr_was_pressed) {
        s_ui.ptr_was_pressed = true;
        s_ui.back_dragging = false;
        s_ui.back_from_edge = (pt.x <= ORB_GESTURE_BACK_EDGE_X);
        s_ui.back_start_x = pt.x;
        s_ui.back_start_y = pt.y;
        s_ui.back_last_x = pt.x;
        s_ui.back_last_ms = now_ms;
        s_ui.back_vel_x = 0.0f;
    } else if (pressed && s_ui.ptr_was_pressed) {
        int32_t dx = pt.x - s_ui.back_start_x;
        int32_t dy = pt.y - s_ui.back_start_y;
        uint32_t dt = now_ms - s_ui.back_last_ms;
        if (dt > 0 && pt.x != s_ui.back_last_x) {
            float v = (float)(pt.x - s_ui.back_last_x) * 1000.0f / (float)dt;
            s_ui.back_vel_x = s_ui.back_vel_x * 0.5f + v * 0.5f;
            s_ui.back_last_x = pt.x;
            s_ui.back_last_ms = now_ms;
        }

        if (!s_ui.back_dragging && dx > 0) {
            bool engage_edge = s_ui.back_from_edge &&
                               (dx >= ORB_GESTURE_BACK_EDGE_ENGAGE) &&
                               (dx * 10 >= abs(dy) * 12);
            bool engage_mid  = (!s_ui.back_from_edge) &&
                               (dx >= ORB_GESTURE_BACK_MID_ENGAGE) &&
                               (dx * 10 >= abs(dy) * 16);
            if (engage_edge || engage_mid) {
                s_ui.back_dragging = true;
                /* Cancel any child widget press inside the app */
                lv_indev_reset(indev, NULL);
            }
        }

        if (s_ui.back_dragging) {
            int32_t slide_x = dx > 0 ? dx : 0;
            apply_app_slide_x(slide_x);
        }
    } else if (!pressed && s_ui.ptr_was_pressed) {
        s_ui.ptr_was_pressed = false;
        if (s_ui.back_dragging) {
            s_ui.back_dragging = false;
            int32_t commit_thresh = s_ui.back_from_edge
                                    ? ORB_GESTURE_BACK_EDGE_COMMIT
                                    : ORB_GESTURE_BACK_MID_COMMIT;
            bool should_back = (s_ui.back_offset_x >= commit_thresh) ||
                               (s_ui.back_vel_x >= (float)ORB_GESTURE_BACK_FLICK_PX_S && s_ui.back_offset_x >= 48);

            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, &s_ui);
            lv_anim_set_exec_cb(&a, app_slide_anim_cb);
            if (should_back) {
                s_ui.state = UI_STATE_EXITING;
                if (!orb_feedback_is_muted()) {
                    orb_platform_play_sound(ORB_SOUND_BACK);
                }
                lv_anim_set_values(&a, s_ui.back_offset_x, ORB_SCREEN_W);
                lv_anim_set_duration(&a, ORB_ANIM_EXIT_MS);
                lv_anim_set_path_cb(&a, orb_anim_path_ease_out_cubic);
                lv_anim_set_completed_cb(&a, app_exit_ready_cb);
            } else {
                lv_anim_set_values(&a, s_ui.back_offset_x, 0);
                lv_anim_set_duration(&a, ORB_ANIM_FAST_MS);
                lv_anim_set_path_cb(&a, orb_anim_path_spring);
                lv_anim_set_completed_cb(&a, app_cancel_back_ready_cb);
            }
            lv_anim_start(&a);
        }
    }
}

/* ---- Main UI Tick ---- */

static void ui_timer_cb(lv_timer_t *t)
{
    (void)t;
    orb_ui_tick();
}

void orb_ui_tick(void)
{
    uint32_t now_ms = orb_platform_uptime_ms();
    int32_t raw_dt = (s_ui.last_tick_ms == 0) ? 16 : (int32_t)(now_ms - s_ui.last_tick_ms);
    uint32_t dt_ms = (raw_dt > 0) ? (uint32_t)raw_dt : 0u;
    if (dt_ms > 200) dt_ms = 200;
    s_ui.last_tick_ms = now_ms;

    /* 1. Poll physical buttons (power manager handles wake & PWR 3s power-off) */
    orb_btn_event_t evt;
    while (orb_platform_btn_poll(&evt)) {
        if (!orb_power_on_button(&evt, now_ms)) {
            continue;
        }
        if (evt.id == ORB_BTN_PWR && evt.type == ORB_BTN_EVT_SHORT_CLICK) {
            if (s_ui.state != UI_STATE_HOME && !orb_sys_is_home_blocked()) {
                orb_ui_go_home(true);
            }
        } else if (s_ui.state == UI_STATE_APP && s_ui.active_idx >= 0) {
            const orb_app_desc_t *app = s_ui.apps[s_ui.active_idx];
            if (app && app->on_button) {
                app->on_button(&evt);
            }
        }
    }

    /* 1b. Tick onboarding / OTA overlay coordinator */
    orb_sys_tick(now_ms);

    /* 2. Sample IMU & detect tilt/shake/flip */
    update_imu(now_ms);

    /* 3. Process pointer gestures (wakes on tap, swallows first wake touch).
     *    While the system overlay covers lv_layer_top, only feed the power
     *    manager so touches still wake the screen and reset the idle timer. */
    if (!orb_sys_is_overlay_active()) {
        process_pointer(now_ms);
    } else {
        lv_indev_t *ov_indev = find_pointer_indev();
        if (ov_indev) {
            (void)orb_power_on_pointer(lv_indev_get_state(ov_indev) == LV_INDEV_STATE_PRESSED,
                                       ov_indev, now_ms);
        }
    }

    /* 4. If already asleep, only check IMU wake and skip UI animations */
    if (orb_power_is_sleeping()) {
        orb_power_on_imu(&s_ui.imu, now_ms);
        orb_power_tick(now_ms);
        return;
    }

    /* 5. Tick Home or active app */
    if (s_ui.state == UI_STATE_HOME) {
        orb_launcher_tick(now_ms);
    } else if (s_ui.state == UI_STATE_APP && s_ui.active_idx >= 0 && !s_ui.back_dragging) {
        const orb_app_desc_t *app = s_ui.apps[s_ui.active_idx];
        if (app && app->on_tick) {
            app->on_tick(dt_ms, &s_ui.imu);
        }
    }

    /* 6. Update power state machine (face-down sleep, idle dim/sleep, burn-in shift).
     *    Sample fresh uptime AFTER app enter/tick callbacks so holds or activity stamps
     *    recorded during this tick can never be ahead of the timestamp passed to power. */
    uint32_t pwr_now_ms = orb_platform_uptime_ms();
    orb_power_on_imu(&s_ui.imu, pwr_now_ms);
    orb_power_tick(pwr_now_ms);

    /* 7. Apply subtle burn-in micro-shift (+/-2 px) to static app containers (except Frame) */
    if (!orb_power_is_sleeping() && s_ui.state == UI_STATE_APP && !s_ui.back_dragging) {
        int32_t sx = 0, sy = 0;
        if ((orb_power_get_holds() & ORB_POWER_HOLD_FRAME) == 0u) {
            orb_power_get_ui_shift(&sx, &sy);
        }
        if (sx != s_ui.app_shift_x || sy != s_ui.app_shift_y) {
            s_ui.app_shift_x = sx;
            s_ui.app_shift_y = sy;
            lv_obj_set_pos(s_ui.app_host, sx, sy);
        }
    }
}

bool orb_ui_init(void)
{
    lv_memzero(&s_ui, sizeof(s_ui));
    s_ui.active_idx = -1;
    s_ui.state = UI_STATE_HOME;

#if LV_USE_TJPGD
    /* JPEGs are decoded directly via tjpgd's jd_prepare()/jd_decomp() in orb_frame_jpeg.c;
     * no LVGL widget passes JPEG files to lv_image_set_src(). Unregister LVGL's lv_tjpgd
     * decoder wrapper because its decoder_info() reserves TJPGD_WORKBUFF_SIZE (4 KB) on the
     * LVGL task stack in its prologue on every lv_image_set_src() call, even for in-memory
     * RGB565 descriptors. */
    lv_tjpgd_deinit();
#endif

    if (!orb_art_init()) {
        return false;
    }

    orb_feedback_init();
    orb_volume_init();
    orb_imu_cal_init();
    orb_apps_register_all();

    s_ui.root_scr = lv_screen_active();
    orb_theme_style_screen(s_ui.root_scr);

    /* Layer 1: Home Launcher */
    s_ui.home_layer = lv_obj_create(s_ui.root_scr);
    orb_launcher_create(s_ui.home_layer, on_launcher_select);

    /* Layer 2: Active App Host (hidden until entered) */
    s_ui.app_host = lv_obj_create(s_ui.root_scr);
    orb_theme_style_screen(s_ui.app_host);
    lv_obj_add_flag(s_ui.app_host, LV_OBJ_FLAG_HIDDEN);

    /* Layer 3: Subtle glowing left-edge indicator pill during right-swipe back */
    s_ui.back_edge_pill = lv_obj_create(s_ui.root_scr);
    orb_theme_style_clean(s_ui.back_edge_pill);
    lv_obj_set_style_radius(s_ui.back_edge_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_ui.back_edge_pill, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_ui.back_edge_pill, LV_OPA_60, 0);
    lv_obj_remove_flag(s_ui.back_edge_pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_ui.back_edge_pill, LV_OBJ_FLAG_HIDDEN);

    orb_power_init(s_ui.root_scr);

    s_ui.last_tick_ms = orb_platform_uptime_ms();
    s_ui.tick_timer = lv_timer_create(ui_timer_cb, 16, NULL);
    return true;
}
