#include "orb_test.h"
#include "lvgl.h"
#include "orb_platform.h"
#include "orb_power.h"
#include "orb_theme.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- Deterministic LVGL + Platform Spies ---- */

#define TEST_W ORB_SCREEN_W
#define TEST_H ORB_SCREEN_H

/* Stub font symbol referenced by orb_theme.c (not used by orb_power.c) */
lv_font_t orb_font_ui_20;

static uint16_t s_draw_buf[TEST_W * 20];
static lv_display_t *s_disp = NULL;
static lv_indev_t   *s_indev = NULL;

static uint32_t s_now_ms = 1000;
static bool     s_ptr_pressed = false;
static int32_t  s_ptr_x = TEST_W / 2;
static int32_t  s_ptr_y = TEST_H / 2;

static uint8_t  s_hw_brightness = 0;
static int      s_hw_brightness_writes = 0;
static int      s_sleep_cb_count = 0;
static int      s_ops_off_count = 0;
static int      s_ops_on_count = 0;
static int      s_ops_poweroff_count = 0;
static bool     s_last_facedown = false;
static orb_power_activity_t s_last_wake_reason = ORB_POWER_ACT_NONE;

/* Simulated HAL delayed-sleep queue (models firmware 35 ms window + epoch check) */
static uint32_t s_hal_epoch = 0;
static bool     s_hal_pending_sleep = false;
static uint32_t s_hal_pending_req_epoch = 0;
static uint32_t s_hal_pending_ui_epoch = 0;
static bool     s_hal_panel_asleep = false;

/* In-memory KV mock */
typedef struct {
    char    key[32];
    int32_t val;
    bool    used;
} mock_kv_t;
static mock_kv_t s_kv[16];

/* Test clickable app target widget */
static int s_btn_presses = 0;
static int s_btn_clicks = 0;

static void disp_flush_dummy(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    (void)area;
    (void)px_map;
    lv_display_flush_ready(disp);
}

static void ptr_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point.x = s_ptr_x;
    data->point.y = s_ptr_y;
    data->state = s_ptr_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static uint32_t test_tick_cb(void)
{
    return s_now_ms;
}

/* ---- orb_platform.h mocks ---- */

bool orb_platform_imu_read(orb_imu_data_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->az = 1.0f;
    out->valid = true;
    return true;
}

bool orb_platform_btn_poll(orb_btn_event_t *out)
{
    (void)out;
    return false;
}

void orb_platform_play_sound(orb_sound_id_t sound) { (void)sound; }
void orb_platform_play_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    (void)freq_hz;
    (void)duration_ms;
}

uint32_t orb_platform_uptime_ms(void) { return s_now_ms; }

bool orb_platform_wall_time(orb_wall_time_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->valid = false;
    return false;
}

bool orb_platform_kv_get_i32(const char *key, int32_t *out_val)
{
    if (!key || !out_val) return false;
    for (int i = 0; i < 16; i++) {
        if (s_kv[i].used && strcmp(s_kv[i].key, key) == 0) {
            *out_val = s_kv[i].val;
            return true;
        }
    }
    return false;
}

bool orb_platform_kv_set_i32(const char *key, int32_t val)
{
    if (!key) return false;
    for (int i = 0; i < 16; i++) {
        if (s_kv[i].used && strcmp(s_kv[i].key, key) == 0) {
            s_kv[i].val = val;
            return true;
        }
    }
    for (int i = 0; i < 16; i++) {
        if (!s_kv[i].used) {
            snprintf(s_kv[i].key, sizeof(s_kv[i].key), "%s", key);
            s_kv[i].val = val;
            s_kv[i].used = true;
            return true;
        }
    }
    return false;
}

bool orb_platform_kv_get_str(const char *k, char *b, size_t n) { (void)k; (void)b; (void)n; return false; }
bool orb_platform_kv_set_str(const char *k, const char *v) { (void)k; (void)v; return false; }
bool orb_platform_kv_get_blob(const char *k, void *b, size_t *n) { (void)k; (void)b; (void)n; return false; }
bool orb_platform_kv_set_blob(const char *k, const void *d, size_t n) { (void)k; (void)d; (void)n; return false; }
bool orb_platform_kv_erase(const char *k) { (void)k; return false; }

bool orb_platform_power_read(orb_power_status_t *out)
{
    if (!out) return false;
    out->percent = 85;
    out->charging = false;
    out->usb_present = false;
    return true;
}

void orb_platform_set_brightness(uint8_t percent)
{
    s_hw_brightness = percent;
    s_hw_brightness_writes++;
}

/* ---- Platform ops spy ---- */

static void spy_on_screen_off(bool due_to_facedown)
{
    s_ops_off_count++;
    s_last_facedown = due_to_facedown;
    s_hal_epoch++;
    s_hal_pending_sleep = true;
    s_hal_pending_req_epoch = s_hal_epoch;
    s_hal_pending_ui_epoch = orb_power_get_state_epoch();
}

static void spy_on_screen_on(orb_power_activity_t reason)
{
    s_ops_on_count++;
    s_last_wake_reason = reason;
    s_hal_epoch++;
    s_hal_pending_sleep = false;
    s_hal_panel_asleep = false;
}

static void spy_on_power_off(void)
{
    s_ops_poweroff_count++;
    s_hal_epoch++;
    s_hal_pending_sleep = false;
}

static void spy_sleep_cb(void *ctx)
{
    (void)ctx;
    s_sleep_cb_count++;
}

static const orb_power_platform_ops_t s_spy_ops = {
    .on_screen_off = spy_on_screen_off,
    .on_screen_on  = spy_on_screen_on,
    .on_power_off  = spy_on_power_off,
};

/* Mirrors orb_hal_power.c's post-35ms post-pause validation */
static bool hal_try_commit_delayed_sleep(uint32_t captured_req_epoch, uint32_t captured_ui_epoch)
{
    bool stale = (s_hal_epoch != captured_req_epoch);
    bool ui_still_sleeping = (orb_power_get_state() == ORB_POWER_STATE_SLEEP) &&
                             (orb_power_get_state_epoch() == captured_ui_epoch);
    if (stale || !ui_still_sleeping) {
        /* Superseded by wake: abort panel sleep and keep active brightness */
        return false;
    }
    s_hal_panel_asleep = true;
    orb_platform_set_brightness(0);
    return true;
}

static void target_btn_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_btn_presses++;
    } else if (code == LV_EVENT_CLICKED) {
        s_btn_clicks++;
    }
}

static void step_lvgl(uint32_t dt_ms)
{
    uint32_t remain = dt_ms;
    while (remain > 0u) {
        uint32_t step = (remain > 16u) ? 16u : remain;
        s_now_ms += step;
        lv_timer_handler();
        (void)orb_power_on_pointer(lv_indev_get_state(s_indev) == LV_INDEV_STATE_PRESSED,
                                   s_indev, s_now_ms);
        orb_power_tick(s_now_ms);
        remain -= step;
    }
}

static void tap_center(uint32_t hold_ms)
{
    s_ptr_x = TEST_W / 2;
    s_ptr_y = TEST_H / 2;
    s_ptr_pressed = true;
    step_lvgl(hold_ms);
    s_ptr_pressed = false;
    step_lvgl(32u);
}

static void reset_env(void)
{
    s_now_ms = 1000;
    s_ptr_pressed = false;
    s_ptr_x = TEST_W / 2;
    s_ptr_y = TEST_H / 2;
    s_hw_brightness = 0;
    s_hw_brightness_writes = 0;
    s_sleep_cb_count = 0;
    s_ops_off_count = 0;
    s_ops_on_count = 0;
    s_ops_poweroff_count = 0;
    s_last_facedown = false;
    s_last_wake_reason = ORB_POWER_ACT_NONE;
    s_hal_epoch = 0;
    s_hal_pending_sleep = false;
    s_hal_pending_req_epoch = 0;
    s_hal_pending_ui_epoch = 0;
    s_hal_panel_asleep = false;
    s_btn_presses = 0;
    s_btn_clicks = 0;
    memset(s_kv, 0, sizeof(s_kv));

    lv_obj_clean(lv_screen_active());
    lv_obj_clean(lv_layer_top());

    /* Create a full-center clickable app button to verify touch propagation */
    lv_obj_t *btn = lv_obj_create(lv_screen_active());
    lv_obj_set_size(btn, 220, 220);
    lv_obj_center(btn);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, target_btn_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(btn, target_btn_cb, LV_EVENT_CLICKED, NULL);

    orb_power_set_platform_ops(&s_spy_ops);
    orb_power_unregister_sleep_cb(spy_sleep_cb);
    orb_power_register_sleep_cb(spy_sleep_cb, NULL);
    orb_power_init(lv_screen_active());
    step_lvgl(32u);
}

/* ---- Test Cases ---- */

static void test_wake_touch_swallowed_then_two_consecutive_touches_delivered(void)
{
    reset_env();

    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    ORB_TEST_EQ_INT(s_hw_brightness, ORB_POWER_DEFAULT_BRIGHTNESS);

    /* Enter sleep */
    orb_power_sleep_now(false);
    step_lvgl(32u);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_SLEEP);
    ORB_TEST_EQ_INT(s_hw_brightness, 0);

    /* Touch #1: wakes screen only, MUST NOT reach app widget */
    tap_center(64u);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    ORB_TEST_EQ_INT(s_hw_brightness, ORB_POWER_DEFAULT_BRIGHTNESS);
    ORB_TEST_EQ_INT(s_btn_presses, 0);
    ORB_TEST_EQ_INT(s_btn_clicks, 0);

    /* Touch #2: first post-wake interaction -> MUST be delivered to app */
    tap_center(64u);
    ORB_TEST_EQ_INT(s_btn_presses, 1);
    ORB_TEST_EQ_INT(s_btn_clicks, 1);

    /* Touch #3: second consecutive post-wake interaction -> MUST be delivered to app */
    tap_center(64u);
    ORB_TEST_EQ_INT(s_btn_presses, 2);
    ORB_TEST_EQ_INT(s_btn_clicks, 2);
}

static void test_hw_wake_short_tap_already_released_then_two_touches(void)
{
    reset_env();
    orb_power_sleep_now(false);
    step_lvgl(32u);

    /*
     * Firmware light-sleep wake by short tap: user already lifted finger during
     * the 120 ms SLPOUT wait, so pointer is RELEASED when LVGL resumes.
     */
    s_ptr_pressed = false;
    orb_power_wake(ORB_POWER_ACT_TOUCH);
    step_lvgl(32u);

    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    ORB_TEST_EQ_INT(s_btn_clicks, 0);

    /* Next two consecutive touches must both reach the app */
    tap_center(64u);
    ORB_TEST_EQ_INT(s_btn_clicks, 1);
    tap_center(64u);
    ORB_TEST_EQ_INT(s_btn_clicks, 2);
}

static void test_hw_wake_long_hold_swallowed_until_release_then_two_touches(void)
{
    reset_env();
    orb_power_sleep_now(false);
    step_lvgl(32u);

    /*
     * Firmware light-sleep wake by long press: finger is STILL down when
     * orb_power_wake(TOUCH) runs and LVGL resumes.
     */
    s_ptr_x = TEST_W / 2;
    s_ptr_y = TEST_H / 2;
    s_ptr_pressed = true;
    orb_power_wake(ORB_POWER_ACT_TOUCH);
    step_lvgl(96u);
    ORB_TEST_EQ_INT(s_btn_presses, 0);
    ORB_TEST_EQ_INT(s_btn_clicks, 0);

    /* Finger lifts -> wake shield clears without triggering app click */
    s_ptr_pressed = false;
    step_lvgl(32u);
    ORB_TEST_EQ_INT(s_btn_presses, 0);
    ORB_TEST_EQ_INT(s_btn_clicks, 0);

    /* Consecutive app touches now work */
    tap_center(64u);
    ORB_TEST_EQ_INT(s_btn_clicks, 1);
    tap_center(64u);
    ORB_TEST_EQ_INT(s_btn_clicks, 2);
}

static void test_sleep_wake_race_epoch_aborts_stale_sleep_and_forces_brightness(void)
{
    reset_env();

    uint32_t ep0 = orb_power_get_state_epoch();
    orb_power_sleep_now(false);
    uint32_t ep_sleep = orb_power_get_state_epoch();
    ORB_TEST_CHECK(ep_sleep > ep0);
    ORB_TEST_CHECK(s_hal_pending_sleep);

    uint32_t captured_req = s_hal_pending_req_epoch;
    uint32_t captured_ui  = s_hal_pending_ui_epoch;

    /* Before the 35 ms delay expires, user taps to wake */
    tap_center(64u);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    ORB_TEST_CHECK(orb_power_get_state_epoch() > ep_sleep);
    ORB_TEST_CHECK(!s_hal_pending_sleep);
    ORB_TEST_EQ_INT(s_hw_brightness, ORB_POWER_DEFAULT_BRIGHTNESS);

    /* Delayed HAL sleep now wakes from 35 ms delay -> MUST detect stale epoch & abort */
    bool committed = hal_try_commit_delayed_sleep(captured_req, captured_ui);
    ORB_TEST_CHECK(!committed);
    ORB_TEST_CHECK(!s_hal_panel_asleep);
    ORB_TEST_EQ_INT(s_hw_brightness, ORB_POWER_DEFAULT_BRIGHTNESS);

    /*
     * Defensive forced-brightness check: even if hardware brightness was externally
     * zeroed behind UI's applied_brightness cache (80%), orb_power_wake() MUST still
     * force a fresh orb_platform_set_brightness(80) write instead of skipping it.
     */
    s_hw_brightness = 0;
    int writes_before = s_hw_brightness_writes;
    orb_power_wake(ORB_POWER_ACT_TOUCH);
    ORB_TEST_CHECK(s_hw_brightness_writes > writes_before);
    ORB_TEST_EQ_INT(s_hw_brightness, ORB_POWER_DEFAULT_BRIGHTNESS);
}

static void test_pwr_wake_press_plus_short_click_does_not_go_home(void)
{
    reset_env();
    orb_power_sleep_now(false);
    step_lvgl(32u);

    /* Real hardware/button sequence: PRESS wakes, matching SHORT_CLICK MUST also be swallowed */
    orb_btn_event_t press = { .id = ORB_BTN_PWR, .type = ORB_BTN_EVT_PRESS, .timestamp_ms = s_now_ms };
    ORB_TEST_CHECK(!orb_power_on_button(&press, s_now_ms));
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);

    s_now_ms += 120u;
    orb_btn_event_t click = { .id = ORB_BTN_PWR, .type = ORB_BTN_EVT_SHORT_CLICK, .timestamp_ms = s_now_ms };
    ORB_TEST_CHECK(!orb_power_on_button(&click, s_now_ms));

    /* Next intentional PWR click MUST propagate to orb_app.c (go Home) */
    s_now_ms += 200u;
    press.timestamp_ms = s_now_ms;
    ORB_TEST_CHECK(orb_power_on_button(&press, s_now_ms));
    s_now_ms += 80u;
    click.timestamp_ms = s_now_ms;
    ORB_TEST_CHECK(orb_power_on_button(&click, s_now_ms));
}

static void test_pwr_hw_wake_held_button_consumed_until_release(void)
{
    reset_env();
    orb_power_sleep_now(false);
    step_lvgl(32u);

    /* Mirrors firmware WAKE_BIT_PWR when GPIO3 is still held after 120 ms SLPOUT */
    orb_power_wake(ORB_POWER_ACT_BUTTON);
    orb_power_swallow_button_until_release(ORB_BTN_PWR);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);

    /* Release of the waking press emits SHORT_CLICK -> MUST be swallowed */
    s_now_ms += 80u;
    orb_btn_event_t click = { .id = ORB_BTN_PWR, .type = ORB_BTN_EVT_SHORT_CLICK, .timestamp_ms = s_now_ms };
    ORB_TEST_CHECK(!orb_power_on_button(&click, s_now_ms));

    /* Subsequent intentional PWR click -> MUST propagate to go Home */
    s_now_ms += 200u;
    orb_btn_event_t press = { .id = ORB_BTN_PWR, .type = ORB_BTN_EVT_PRESS, .timestamp_ms = s_now_ms };
    ORB_TEST_CHECK(orb_power_on_button(&press, s_now_ms));
    s_now_ms += 80u;
    click.timestamp_ms = s_now_ms;
    ORB_TEST_CHECK(orb_power_on_button(&click, s_now_ms));
}

static void test_pwr_synthetic_short_click_wake_and_next_click_goes_home(void)
{
    reset_env();
    orb_power_sleep_now(false);
    step_lvgl(32u);

    /* Synthetic single SHORT_CLICK (simulator `key H`): wakes & consumed, does NOT lock next click */
    orb_btn_event_t click = { .id = ORB_BTN_PWR, .type = ORB_BTN_EVT_SHORT_CLICK, .timestamp_ms = s_now_ms };
    ORB_TEST_CHECK(!orb_power_on_button(&click, s_now_ms));
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);

    /* Next SHORT_CLICK immediately propagates to go Home */
    s_now_ms += 100u;
    click.timestamp_ms = s_now_ms;
    ORB_TEST_CHECK(orb_power_on_button(&click, s_now_ms));
}

static void test_pwr_wake_held_3s_triggers_power_off(void)
{
    reset_env();
    orb_power_sleep_now(false);
    step_lvgl(32u);

    orb_btn_event_t press = { .id = ORB_BTN_PWR, .type = ORB_BTN_EVT_PRESS, .timestamp_ms = s_now_ms };
    ORB_TEST_CHECK(!orb_power_on_button(&press, s_now_ms));
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);

    s_now_ms += 3000u;
    orb_btn_event_t lp = { .id = ORB_BTN_PWR, .type = ORB_BTN_EVT_LONG_PRESS, .timestamp_ms = s_now_ms };
    ORB_TEST_CHECK(!orb_power_on_button(&lp, s_now_ms));
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_OFF);
    ORB_TEST_EQ_INT(s_ops_poweroff_count, 1);

    s_now_ms += 100u;
    orb_btn_event_t rel = { .id = ORB_BTN_PWR, .type = ORB_BTN_EVT_RELEASE, .timestamp_ms = s_now_ms };
    ORB_TEST_CHECK(!orb_power_on_button(&rel, s_now_ms));
}

static void test_boot_button_wake_consumes_full_gesture(void)
{
    reset_env();
    orb_power_sleep_now(false);
    step_lvgl(32u);

    orb_btn_event_t press = { .id = ORB_BTN_BOOT, .type = ORB_BTN_EVT_PRESS, .timestamp_ms = s_now_ms };
    ORB_TEST_CHECK(!orb_power_on_button(&press, s_now_ms));
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);

    s_now_ms += 80u;
    orb_btn_event_t click = { .id = ORB_BTN_BOOT, .type = ORB_BTN_EVT_SHORT_CLICK, .timestamp_ms = s_now_ms };
    ORB_TEST_CHECK(!orb_power_on_button(&click, s_now_ms));

    /* Next BOOT click propagates to active app */
    s_now_ms += 200u;
    press.timestamp_ms = s_now_ms;
    ORB_TEST_CHECK(orb_power_on_button(&press, s_now_ms));
    s_now_ms += 80u;
    click.timestamp_ms = s_now_ms;
    ORB_TEST_CHECK(orb_power_on_button(&click, s_now_ms));
}

static void test_stale_now_ms_underflow_does_not_sleep_frame_or_idle(void)
{
    /*
     * Exact regression test for real-board Frame black-screen bug:
     * orb_ui_tick() captured `t0 = uptime_ms()`, then `frame_on_enter()` took
     * elapsed time (1 ms .. 6712 ms) and called `orb_power_hold(FRAME, true)`
     * which recorded a fresher `last_activity_ms = t0 + elapsed`. Passing stale
     * `t0` to `orb_power_tick(t0)` previously underflowed `uint32_t idle_ms`
     * to ~4.29e9 ms >= ORB_POWER_FRAME_MAX_ON_MS and immediately put the AMOLED
     * panel to sleep!
     */
    reset_env();

    uint32_t t0 = s_now_ms;
    s_now_ms = t0 + 1u;
    orb_power_hold(ORB_POWER_HOLD_FRAME, true);
    /* Rewind clock to t0 to check orb_power_get_idle_ms() guard, then pass stale t0 to tick */
    uint32_t saved_now = s_now_ms;
    s_now_ms = t0;
    ORB_TEST_EQ_INT(orb_power_get_idle_ms(), 0);
    s_now_ms = saved_now;
    orb_power_tick(t0);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    ORB_TEST_EQ_INT(s_ops_off_count, 0);
    ORB_TEST_EQ_INT(s_hw_brightness, ORB_POWER_DEFAULT_BRIGHTNESS);

    /* Larger entry latency (e.g. 6712 ms as observed before optimization) */
    t0 = s_now_ms;
    s_now_ms = t0 + 6712u;
    orb_power_notify_activity(ORB_POWER_ACT_APP);
    orb_power_tick(t0);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    ORB_TEST_EQ_INT(s_ops_off_count, 0);

    /* Same guard must protect normal screen_off_s when no wake hold is active */
    orb_power_hold(ORB_POWER_HOLD_FRAME, false);
    t0 = s_now_ms;
    s_now_ms = t0 + 120u;
    orb_power_notify_activity(ORB_POWER_ACT_TOUCH);
    orb_power_tick(t0);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    ORB_TEST_EQ_INT(s_ops_off_count, 0);

    /* Genuine 4-hour Frame ceiling must still sleep when time truly advances */
    orb_power_hold(ORB_POWER_HOLD_FRAME, true);
    s_now_ms += ORB_POWER_FRAME_MAX_ON_MS - 1000u;
    orb_power_tick(s_now_ms);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    s_now_ms += 1000u;
    orb_power_tick(s_now_ms);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_SLEEP);
    ORB_TEST_EQ_INT(s_ops_off_count, 1);

    /* Genuine 32-bit uptime wraparound (0xFFFFF000 -> 0x00000500) must compute +5376 ms safely */
    orb_power_hold(ORB_POWER_HOLD_FRAME, false);
    s_now_ms = 0xFFFFF000u;
    orb_power_wake(ORB_POWER_ACT_TOUCH);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    s_now_ms = 0x00000500u;
    ORB_TEST_EQ_INT(orb_power_get_idle_ms(), 0x1500u);
    orb_power_tick(s_now_ms);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
}

int main(void)
{
    lv_init();
    lv_tick_set_cb(test_tick_cb);

    s_disp = lv_display_create(TEST_W, TEST_H);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_disp, s_draw_buf, NULL, sizeof(s_draw_buf),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_disp, disp_flush_dummy);

    s_indev = lv_indev_create();
    lv_indev_set_type(s_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(s_indev, ptr_read_cb);

    ORB_TEST_RUN(test_wake_touch_swallowed_then_two_consecutive_touches_delivered);
    ORB_TEST_RUN(test_hw_wake_short_tap_already_released_then_two_touches);
    ORB_TEST_RUN(test_hw_wake_long_hold_swallowed_until_release_then_two_touches);
    ORB_TEST_RUN(test_sleep_wake_race_epoch_aborts_stale_sleep_and_forces_brightness);
    ORB_TEST_RUN(test_pwr_wake_press_plus_short_click_does_not_go_home);
    ORB_TEST_RUN(test_pwr_hw_wake_held_button_consumed_until_release);
    ORB_TEST_RUN(test_pwr_synthetic_short_click_wake_and_next_click_goes_home);
    ORB_TEST_RUN(test_pwr_wake_held_3s_triggers_power_off);
    ORB_TEST_RUN(test_boot_button_wake_consumes_full_gesture);
    ORB_TEST_RUN(test_stale_now_ms_underflow_does_not_sleep_frame_or_idle);

    ORB_TEST_SUMMARY("test_orb_power");
}
