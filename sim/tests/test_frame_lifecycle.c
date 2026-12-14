#include "orb_test.h"
#include "lvgl.h"
#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_platform.h"
#include "orb_platform_fs.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "apps/frame/orb_frame.h"
#include "apps/frame/orb_frame_jpeg.h"
#include "apps/frame/orb_frame_player.h"
#include "media/orb_media.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern const orb_app_desc_t g_orb_app_frame;

/* ---- Deterministic LVGL + Platform Harness ---- */

#define TEST_W ORB_SCREEN_W
#define TEST_H ORB_SCREEN_H

static uint16_t      s_draw_buf[TEST_W * 20];
static lv_display_t *s_disp          = NULL;
static lv_indev_t   *s_indev         = NULL;
static uint32_t      s_now_ms        = 5000u;
static bool          s_back_enabled  = true;
static int           s_ops_off_count = 0;
static int           s_ops_on_count  = 0;
static uint8_t       s_brightness    = 0;

/* Simulated pointer & flush-area instrumentation for partial dirty-rect verification */
static int32_t       s_ptr_x         = TEST_W / 2;
static int32_t       s_ptr_y         = TEST_H / 2;
static bool          s_ptr_down      = false;
static uint32_t      s_flush_calls   = 0;
static uint64_t      s_flush_px      = 0;
static bool          s_flush_oob     = false;

/* Minimal 16x16 solid warm-orange baseline JPEG (4:2:0, valid JFIF for tjpgd) */
static const uint8_t k_valid_jpeg[] = {
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00, 0x01,
    0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xFF, 0xDB, 0x00, 0x43,
    0x00, 0x08, 0x06, 0x06, 0x07, 0x06, 0x05, 0x08, 0x07, 0x07, 0x07, 0x09,
    0x09, 0x08, 0x0A, 0x0C, 0x14, 0x0D, 0x0C, 0x0B, 0x0B, 0x0C, 0x19, 0x12,
    0x13, 0x0F, 0x14, 0x1D, 0x1A, 0x1F, 0x1E, 0x1D, 0x1A, 0x1C, 0x1C, 0x20,
    0x24, 0x2E, 0x27, 0x20, 0x22, 0x2C, 0x23, 0x1C, 0x1C, 0x28, 0x37, 0x29,
    0x2C, 0x30, 0x31, 0x34, 0x34, 0x34, 0x1F, 0x27, 0x39, 0x3D, 0x38, 0x32,
    0x3C, 0x2E, 0x33, 0x34, 0x32, 0xFF, 0xDB, 0x00, 0x43, 0x01, 0x09, 0x09,
    0x09, 0x0C, 0x0B, 0x0C, 0x18, 0x0D, 0x0D, 0x18, 0x32, 0x21, 0x1C, 0x21,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32, 0x32,
    0x32, 0x32, 0xFF, 0xC0, 0x00, 0x11, 0x08, 0x00, 0x08, 0x00, 0x08, 0x03,
    0x01, 0x11, 0x00, 0x02, 0x11, 0x01, 0x03, 0x11, 0x01, 0xFF, 0xC4, 0x00,
    0x1F, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
    0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xFF, 0xC4, 0x00, 0xB5, 0x10, 0x00,
    0x02, 0x01, 0x03, 0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00,
    0x00, 0x01, 0x7D, 0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21,
    0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81,
    0x91, 0xA1, 0x08, 0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0, 0x24,
    0x33, 0x62, 0x72, 0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25,
    0x26, 0x27, 0x28, 0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A,
    0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56,
    0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A,
    0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 0x85, 0x86,
    0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
    0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3,
    0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6,
    0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9,
    0xDA, 0xE1, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1,
    0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA, 0xFF, 0xC4, 0x00,
    0x1F, 0x01, 0x00, 0x03, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
    0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xFF, 0xC4, 0x00, 0xB5, 0x11, 0x00,
    0x02, 0x01, 0x02, 0x04, 0x04, 0x03, 0x04, 0x07, 0x05, 0x04, 0x04, 0x00,
    0x01, 0x02, 0x77, 0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31,
    0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71, 0x13, 0x22, 0x32, 0x81, 0x08,
    0x14, 0x42, 0x91, 0xA1, 0xB1, 0xC1, 0x09, 0x23, 0x33, 0x52, 0xF0, 0x15,
    0x62, 0x72, 0xD1, 0x0A, 0x16, 0x24, 0x34, 0xE1, 0x25, 0xF1, 0x17, 0x18,
    0x19, 0x1A, 0x26, 0x27, 0x28, 0x29, 0x2A, 0x35, 0x36, 0x37, 0x38, 0x39,
    0x3A, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55,
    0x56, 0x57, 0x58, 0x59, 0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6A, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7A, 0x82, 0x83, 0x84,
    0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
    0x98, 0x99, 0x9A, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA,
    0xB2, 0xB3, 0xB4, 0xB5, 0xB6, 0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4,
    0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7,
    0xD8, 0xD9, 0xDA, 0xE2, 0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA,
    0xF2, 0xF3, 0xF4, 0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA, 0xFF, 0xDA, 0x00,
    0x0C, 0x03, 0x01, 0x00, 0x02, 0x11, 0x03, 0x11, 0x00, 0x3F, 0x00, 0xF5,
    0x4A, 0x28, 0xA2, 0x80, 0x3F, 0xFF, 0xD9,
};

static void disp_flush_dummy(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    (void)px_map;
    if (area) {
        if (area->x1 < 0 || area->y1 < 0 || area->x2 >= TEST_W || area->y2 >= TEST_H) {
            s_flush_oob = true;
        }
        int32_t w = area->x2 - area->x1 + 1;
        int32_t h = area->y2 - area->y1 + 1;
        if (w > 0 && h > 0) {
            s_flush_px += (uint64_t)w * (uint64_t)h;
        }
    }
    s_flush_calls++;
    lv_display_flush_ready(disp);
}

static void reset_flush_counters(void)
{
    s_flush_calls = 0;
    s_flush_px    = 0;
    s_flush_oob   = false;
}

static void ptr_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point.x = s_ptr_x;
    data->point.y = s_ptr_y;
    data->state = s_ptr_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static uint32_t test_tick_cb(void) { return s_now_ms; }

/* ---- Platform / App / Feedback stubs ---- */

bool orb_platform_imu_read(orb_imu_data_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->az = 1.0f;
    out->valid = true;
    return true;
}
bool orb_platform_btn_poll(orb_btn_event_t *out) { (void)out; return false; }
void orb_platform_play_sound(orb_sound_id_t s) { (void)s; }
void orb_platform_play_tone(uint32_t f, uint32_t d) { (void)f; (void)d; }
uint32_t orb_platform_uptime_ms(void) { return s_now_ms; }
bool orb_platform_wall_time(orb_wall_time_t *out)
{
    if (out) memset(out, 0, sizeof(*out));
    return false;
}
bool orb_platform_kv_get_i32(const char *k, int32_t *v) { (void)k; (void)v; return false; }
bool orb_platform_kv_set_i32(const char *k, int32_t v) { (void)k; (void)v; return false; }
bool orb_platform_kv_get_str(const char *k, char *b, size_t n) { (void)k; (void)b; (void)n; return false; }
bool orb_platform_kv_set_str(const char *k, const char *v) { (void)k; (void)v; return false; }
bool orb_platform_kv_get_blob(const char *k, void *b, size_t *n) { (void)k; (void)b; (void)n; return false; }
bool orb_platform_kv_set_blob(const char *k, const void *d, size_t n) { (void)k; (void)d; (void)n; return false; }
bool orb_platform_kv_erase(const char *k) { (void)k; return false; }
bool orb_platform_power_read(orb_power_status_t *out)
{
    if (!out) return false;
    out->percent = 90;
    out->charging = false;
    out->usb_present = true;
    return true;
}
void orb_platform_set_brightness(uint8_t percent) { s_brightness = percent; }
void orb_app_set_back_gesture_enabled(bool enabled) { s_back_enabled = enabled; }
bool orb_app_is_back_gesture_enabled(void) { return s_back_enabled; }
void orb_feedback(orb_feedback_type_t fb, lv_obj_t *target) { (void)fb; (void)target; }

static void spy_on_screen_off(bool due_to_facedown)
{
    (void)due_to_facedown;
    s_ops_off_count++;
}
static void spy_on_screen_on(orb_power_activity_t reason)
{
    (void)reason;
    s_ops_on_count++;
}
static const orb_power_platform_ops_t s_pwr_ops = {
    .on_screen_off = spy_on_screen_off,
    .on_screen_on  = spy_on_screen_on,
    .on_power_off  = NULL,
};

/* ---- Backend spy ---- */

static int s_be_cancel_calls = 0;
static void spy_be_start(void *ud) { (void)ud; }
static void spy_be_stop(void *ud) { (void)ud; }
static void spy_be_gen(const char *t, const char *p, void *ud) { (void)t; (void)p; (void)ud; }
static void spy_be_cancel(void *ud) { (void)ud; s_be_cancel_calls++; }

static const orb_frame_backend_t s_spy_backend = {
    .start_record = spy_be_start,
    .stop_record  = spy_be_stop,
    .generate     = spy_be_gen,
    .cancel       = spy_be_cancel,
    .user_data    = NULL,
};

static char s_media_dir[256] = "";

static void reset_fs_and_ui(void)
{
    if (s_media_dir[0] != '\0') {
        orb_media_wipe_all();
    }
    s_now_ms += 100u;
    s_ops_off_count = 0;
    s_ops_on_count = 0;
    s_be_cancel_calls = 0;
    s_back_enabled = true;
    s_ptr_x = TEST_W / 2;
    s_ptr_y = TEST_H / 2;
    s_ptr_down = false;
    reset_flush_counters();

    lv_obj_clean(lv_screen_active());
    lv_obj_clean(lv_layer_top());
    orb_power_set_platform_ops(&s_pwr_ops);
    orb_power_init(lv_screen_active());
    orb_power_wake(ORB_POWER_ACT_TOUCH);
}

static lv_obj_t *make_app_container(void)
{
    lv_obj_t *cont = lv_obj_create(lv_screen_active());
    lv_obj_set_size(cont, TEST_W, TEST_H);
    lv_obj_set_pos(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 0, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_bg_color(cont, lv_color_black(), 0);
    lv_obj_clear_flag(cont, LV_OBJ_FLAG_SCROLLABLE);
    return cont;
}

static void tick_frame(int frames, float tilt_x, float tilt_y)
{
    orb_imu_state_t imu;
    memset(&imu, 0, sizeof(imu));
    imu.raw.az = 1.0f;
    imu.raw.valid = true;
    imu.tilt_x = tilt_x;
    imu.tilt_y = tilt_y;

    for (int i = 0; i < frames; i++) {
        s_now_ms += 33u;
        g_orb_app_frame.on_tick(33u, &imu);
        orb_power_tick(s_now_ms);
        lv_timer_handler();
    }
}

static void sim_tap(int32_t x, int32_t y)
{
    s_ptr_x = x;
    s_ptr_y = y;
    s_ptr_down = true;
    tick_frame(2, 0.0f, 0.0f);
    s_ptr_down = false;
    tick_frame(2, 0.0f, 0.0f);
}

static void sim_drag(int32_t x0, int32_t y0, int32_t x1, int32_t y1, int steps)
{
    s_ptr_x = x0;
    s_ptr_y = y0;
    s_ptr_down = true;
    tick_frame(1, 0.0f, 0.0f);
    for (int i = 1; i <= steps; i++) {
        s_ptr_x = x0 + ((x1 - x0) * i) / steps;
        s_ptr_y = y0 + ((y1 - y0) * i) / steps;
        tick_frame(1, 0.0f, 0.0f);
    }
    s_ptr_down = false;
    tick_frame(2, 0.0f, 0.0f);
}

/* ---- Test Cases ---- */

static void test_empty_media_fallback_and_stale_tick_safe(void)
{
    reset_fs_and_ui();
    orb_frame_set_backend(&s_spy_backend);

    lv_obj_t *cont = make_app_container();
    uint32_t stale_t0 = s_now_ms;
    s_now_ms += 300u; /* Simulate real-board elapsed time during frame_on_enter */

    g_orb_app_frame.on_enter(cont);

    /* Even if caller passes stale_t0, Frame MUST NOT sleep / go black */
    orb_power_tick(stale_t0);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    ORB_TEST_EQ_INT(s_ops_off_count, 0);
    ORB_TEST_EQ_INT(s_brightness, ORB_POWER_DEFAULT_BRIGHTNESS);

    /* Tick several frames with gentle tilt */
    tick_frame(12, 0.25f, -0.15f);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    ORB_TEST_EQ_INT(s_ops_off_count, 0);

    /* Exit must cancel backend and release FRAME wake hold */
    g_orb_app_frame.on_exit();
    lv_obj_delete(cont);
    ORB_TEST_EQ_INT(s_be_cancel_calls, 1);

    /* After exiting Frame, normal screen-off timeout must work again */
    s_now_ms += 600000u;
    orb_power_tick(s_now_ms);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_SLEEP);
    ORB_TEST_EQ_INT(s_ops_off_count, 1);
}

static void test_corrupt_orbm_and_bad_jpeg_fallback_gracefully(void)
{
    reset_fs_and_ui();
    orb_frame_set_backend(&s_spy_backend);

    /* 1. Completely corrupt / truncated /media/current.orbm */
    orb_fs_file_t *fp = orb_platform_fs_open(ORB_MEDIA_CURRENT_PATH, "wb");
    ORB_TEST_CHECK(fp != NULL);
    const char garbage[] = "NOT_AN_ORBM_FILE_1234567890";
    ORB_TEST_CHECK(orb_platform_fs_write(fp, garbage, sizeof(garbage)) == sizeof(garbage));
    orb_platform_fs_close(fp);

    lv_obj_t *cont = make_app_container();
    g_orb_app_frame.on_enter(cont);
    tick_frame(5, 0.0f, 0.0f);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    g_orb_app_frame.on_exit();
    lv_obj_delete(cont);

    /* 2. Structurally valid ORBM container wrapping corrupt JPEG bytes */
    const uint8_t bad_jpg[64] = { 0xFF, 0xD8, 0x00, 0x11, 0x22, 0x33, 0xFF, 0xD9 };
    orb_media_meta_t meta;
    orb_media_meta_defaults(&meta);
    snprintf(meta.title, sizeof(meta.title), "Corrupt JPEG");
    ORB_TEST_CHECK(orb_media_write_single(ORB_MEDIA_CURRENT_PATH, &meta,
                                          bad_jpg, sizeof(bad_jpg)) == ORB_MEDIA_OK);

    cont = make_app_container();
    g_orb_app_frame.on_enter(cont);
    tick_frame(5, 0.1f, 0.1f);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    g_orb_app_frame.on_exit();
    lv_obj_delete(cont);
}

static void test_legacy_orbm_with_fx_and_ribbons_compat_and_reload(void)
{
    reset_fs_and_ui();
    orb_frame_set_backend(&s_spy_backend);

    /* Legacy ORBM containing FX + hand-drawn ribbon strokes must load cleanly without error */
    orb_media_meta_t meta;
    orb_media_meta_defaults(&meta);
    snprintf(meta.title, sizeof(meta.title), "Legacy Ribbon Compat");
    meta.fx.enabled = true;
    meta.fx.ribbons.on = true;
    meta.fx.ribbons.stroke_count = 1;
    meta.fx.ribbons.strokes[0].count = 3;
    meta.fx.ribbons.strokes[0].pts[0] = (orb_media_pt_t){ 140.0f, 220.0f };
    meta.fx.ribbons.strokes[0].pts[1] = (orb_media_pt_t){ 233.0f, 233.0f };
    meta.fx.ribbons.strokes[0].pts[2] = (orb_media_pt_t){ 320.0f, 240.0f };

    ORB_TEST_CHECK(orb_media_write_single(ORB_MEDIA_CURRENT_PATH, &meta,
                                          k_valid_jpeg, sizeof(k_valid_jpeg)) == ORB_MEDIA_OK);

    lv_obj_t *cont = make_app_container();
    g_orb_app_frame.on_enter(cont);
    tick_frame(10, 0.3f, -0.2f);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);

    /* Rewrite meta in place still works for ORBM backwards compatibility */
    meta.fx.enabled = false;
    ORB_TEST_CHECK(orb_media_update_current_meta(&meta) == ORB_MEDIA_OK);

    /* Live reload while active */
    orb_frame_reload_media();
    tick_frame(6, -0.2f, 0.2f);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);

    /* Upload URL push (empty + valid) */
    orb_frame_push_upload_url(NULL);
    orb_frame_push_upload_url("http://192.168.1.50/?t=testtok");

    /* Preview push (valid JPEG) and exit cleanup */
    orb_frame_push_gen_result(k_valid_jpeg, sizeof(k_valid_jpeg));
    tick_frame(5, 0.1f, -0.1f);
    g_orb_app_frame.on_exit();
    lv_obj_delete(cont);

    /* Reload after exit must be a safe no-op */
    orb_frame_reload_media();
}

static void test_multiframe_orbm_playback_and_burnin_shift(void)
{
    reset_fs_and_ui();
    orb_frame_set_backend(&s_spy_backend);

    orb_media_meta_t meta;
    orb_media_meta_defaults(&meta);
    snprintf(meta.title, sizeof(meta.title), "MultiFrame 3x");
    const orb_media_frame_slice_t frames[3] = {
        { .data = k_valid_jpeg, .size = sizeof(k_valid_jpeg) },
        { .data = k_valid_jpeg, .size = sizeof(k_valid_jpeg) },
        { .data = k_valid_jpeg, .size = sizeof(k_valid_jpeg) },
    };
    ORB_TEST_CHECK(orb_media_write_frames(ORB_MEDIA_CURRENT_PATH, 1000u /* 10 fps */,
                                          &meta, frames, 3u) == ORB_MEDIA_OK);

    orb_frame_player_t *p = orb_frame_player_create();
    ORB_TEST_CHECK(p != NULL);
    ORB_TEST_CHECK(orb_frame_player_load_orbm(p, ORB_MEDIA_CURRENT_PATH));
    ORB_TEST_EQ_INT(orb_frame_player_frame_count(p), 3);
    ORB_TEST_EQ_INT(orb_frame_player_frame_index(p), 0);
    ORB_TEST_CHECK(orb_frame_player_tick(p, 110u));
    ORB_TEST_EQ_INT(orb_frame_player_frame_index(p), 1);
    ORB_TEST_CHECK(orb_frame_player_tick(p, 110u));
    ORB_TEST_EQ_INT(orb_frame_player_frame_index(p), 2);
    orb_frame_player_destroy(p);

    lv_obj_t *cont = make_app_container();
    g_orb_app_frame.on_enter(cont);
    /* Advance enough ticks to step through multiple frames */
    tick_frame(15, 0.0f, 0.0f);
    /* Simulate 5.2 min elapsed for OLED burn-in shift update */
    s_now_ms += 312000u;
    orb_power_tick(s_now_ms);
    tick_frame(5, 0.0f, 0.0f);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);

    /* Multi-frame ORBM must guard against overlaying ribbons (stays out of DRAW_RIBBON) */
    sim_tap(233, 233);
    sim_tap(233, 290);
    ORB_TEST_CHECK(orb_app_is_back_gesture_enabled());

    g_orb_app_frame.on_exit();
    lv_obj_delete(cont);
}

static void test_repeated_enter_exit_10x_no_lvgl_heap_leak(void)
{
    reset_fs_and_ui();
    orb_frame_set_backend(&s_spy_backend);

    /* Warm up once so one-time LVGL caches settle */
    {
        lv_obj_t *cont = make_app_container();
        g_orb_app_frame.on_enter(cont);
        tick_frame(4, 0.1f, 0.0f);
        g_orb_app_frame.on_exit();
        lv_obj_delete(cont);
        lv_timer_handler();
    }

    lv_mem_monitor_t mon_before;
    lv_mem_monitor(&mon_before);

    for (int i = 0; i < 10; i++) {
        lv_obj_t *cont = make_app_container();
        g_orb_app_frame.on_enter(cont);
        tick_frame(6, (float)(i - 5) * 0.1f, 0.05f);
        ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
        g_orb_app_frame.on_exit();
        lv_obj_delete(cont);
        lv_timer_handler();
    }

    lv_mem_monitor_t mon_after;
    lv_mem_monitor(&mon_after);
    ORB_TEST_EQ_INT(s_be_cancel_calls, 11);
    /* Allow tiny allocator fragmentation tolerance (<= 256 B across 10 full Frame cycles) */
    size_t diff = (mon_before.free_size > mon_after.free_size)
                      ? (mon_before.free_size - mon_after.free_size)
                      : (mon_after.free_size - mon_before.free_size);
    ORB_TEST_CHECK(diff <= 256u);
}

static void test_player_fallback_pixels_non_black(void)
{
    reset_fs_and_ui();

    orb_frame_player_t *p = orb_frame_player_create();
    ORB_TEST_CHECK(p != NULL);
    /* Fallback renders built-in sunset cleanly on demand */
    orb_frame_player_load_fallback(p);
    const uint16_t *src = orb_frame_player_get_frame(p);
    ORB_TEST_CHECK(src != NULL);

    uint32_t non_black_src = 0;
    for (uint32_t i = 0; i < 512u * 512u; i++) {
        if (src[i] != 0u) non_black_src++;
    }
    ORB_TEST_CHECK(non_black_src > 200000u);

    /* Center 466x466 crop must also be fully populated */
    uint32_t non_black_crop = 0;
    for (uint32_t y = 23u; y < 23u + 466u; y++) {
        for (uint32_t x = 23u; x < 23u + 466u; x++) {
            if (src[y * 512u + x] != 0u) non_black_crop++;
        }
    }
    ORB_TEST_CHECK(non_black_crop > 200000u);

    orb_frame_player_destroy(p);
}

static void test_error_recovery_and_corrupt_preview_zero_leak(void)
{
    reset_fs_and_ui();
    orb_frame_set_backend(&s_spy_backend);

    lv_obj_t *cont = make_app_container();
    g_orb_app_frame.on_enter(cont);
    tick_frame(4, 0.0f, 0.0f);

    /* Push error from backend -> shows toast, returns cleanly to VIEW, stays awake */
    orb_frame_push_error("内存不足，请稍后重试");
    tick_frame(5, 0.0f, 0.0f);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    ORB_TEST_CHECK(orb_app_is_back_gesture_enabled());

    /* Advance past 3.5s toast auto-hide without crash */
    s_now_ms += 4000u;
    tick_frame(4, 0.0f, 0.0f);

    /* Corrupt JPEG pushed as generation result must cleanly reject & restore VIEW */
    const uint8_t bad_jpg[32] = { 0xFF, 0xD8, 0xFF, 0xC2, 0x00, 0x08, 0xFF, 0xD9 };
    orb_frame_push_gen_result(bad_jpg, sizeof(bad_jpg));
    tick_frame(4, 0.0f, 0.0f);
    ORB_TEST_EQ_INT(orb_power_get_state(), ORB_POWER_STATE_ACTIVE);
    ORB_TEST_CHECK(orb_app_is_back_gesture_enabled());

    /* Valid JPEG preview followed by a second valid JPEG preview replaces buffers cleanly */
    orb_frame_push_gen_result(k_valid_jpeg, sizeof(k_valid_jpeg));
    ORB_TEST_CHECK(!orb_app_is_back_gesture_enabled());
    tick_frame(3, 0.0f, 0.0f);
    orb_frame_push_gen_result(k_valid_jpeg, sizeof(k_valid_jpeg));
    tick_frame(3, 0.0f, 0.0f);

    g_orb_app_frame.on_exit();
    lv_obj_delete(cont);
}

static void test_ribbon_fallback_draw_partial_flush_and_clear_to_static(void)
{
    reset_fs_and_ui();
    orb_frame_set_backend(&s_spy_backend);

    /* 1. Built-in fallback sunset (no /media/current.orbm): idle must flush 0 px */
    lv_obj_t *cont = make_app_container();
    g_orb_app_frame.on_enter(cont);
    tick_frame(3, 0.0f, 0.0f);

    reset_flush_counters();
    tick_frame(6, 0.0f, 0.0f);
    ORB_TEST_EQ_INT((int)s_flush_calls, 0);
    ORB_TEST_EQ_INT((int)s_flush_px, 0);

    /* 2. Open 3-button HUD -> tap center Draw Ribbon button (233, 290) */
    sim_tap(233, 233);
    sim_tap(233, 290);
    ORB_TEST_CHECK(!orb_app_is_back_gesture_enabled());

    /* 3. Draw one horizontal stroke across clouds and tap Done (295, 388) */
    sim_drag(105, 180, 355, 185, 8);
    sim_tap(295, 388);
    ORB_TEST_CHECK(orb_app_is_back_gesture_enabled());

    /* Let first transition settle, then audit steady-state partial dirty flushing */
    tick_frame(2, 0.0f, 0.0f);
    reset_flush_counters();
    tick_frame(5, 0.0f, 0.0f);
    ORB_TEST_CHECK(!s_flush_oob);
    ORB_TEST_CHECK(s_flush_calls > 0u);
    /* Strictly partial refresh: average flushed pixels/tick MUST be far below full screen (217,156 px) */
    uint64_t avg_px_per_tick = s_flush_px / 5u;
    ORB_TEST_CHECK(avg_px_per_tick > 4000u);
    ORB_TEST_CHECK(avg_px_per_tick < (uint64_t)(TEST_W * TEST_H) / 3u);

    /* 4. Re-enter Draw Ribbon -> tap Clear (171, 388) -> tap Done (295, 388) -> back to 0-flush static! */
    sim_tap(233, 233);
    sim_tap(233, 290);
    sim_tap(171, 388);
    sim_tap(295, 388);
    tick_frame(2, 0.0f, 0.0f);

    reset_flush_counters();
    tick_frame(6, 0.0f, 0.0f);
    ORB_TEST_EQ_INT((int)s_flush_calls, 0);
    ORB_TEST_EQ_INT((int)s_flush_px, 0);

    g_orb_app_frame.on_exit();
    lv_obj_delete(cont);
}

static void test_ribbon_orbm_persistence_restore_and_burnin_shift(void)
{
    reset_fs_and_ui();
    orb_frame_set_backend(&s_spy_backend);

    orb_media_meta_t init_meta;
    orb_media_meta_defaults(&init_meta);
    init_meta.fx.enabled = false;
    init_meta.fx.ribbons.on = false;
    init_meta.fx.ribbons.stroke_count = 0;
    snprintf(init_meta.title, sizeof(init_meta.title), "Ribbon Persist Test");
    ORB_TEST_CHECK(orb_media_write_single(ORB_MEDIA_CURRENT_PATH, &init_meta,
                                          k_valid_jpeg, sizeof(k_valid_jpeg)) == ORB_MEDIA_OK);

    /* Session 1: draw 1 ribbon stroke and tap Done -> persisted into /media/current.orbm */
    lv_obj_t *cont = make_app_container();
    g_orb_app_frame.on_enter(cont);
    tick_frame(2, 0.0f, 0.0f);
    sim_tap(233, 233);
    sim_tap(233, 290);
    sim_drag(115, 210, 345, 225, 8);
    sim_tap(295, 388);
    tick_frame(4, 0.0f, 0.0f);
    g_orb_app_frame.on_exit();
    lv_obj_delete(cont);

    /* Verify ORBM file metadata on disk contains the saved stroke */
    orb_media_reader_t rd;
    memset(&rd, 0, sizeof(rd));
    ORB_TEST_CHECK(orb_media_open(&rd, ORB_MEDIA_CURRENT_PATH, true) == ORB_MEDIA_OK);
    ORB_TEST_CHECK(rd.meta.fx.ribbons.on);
    ORB_TEST_EQ_INT((int)rd.meta.fx.ribbons.stroke_count, 1);
    ORB_TEST_CHECK(rd.meta.fx.ribbons.strokes[0].count >= 2u);
    orb_media_close(&rd);

    /* Session 2: re-enter Frame -> ribbons auto-restore & align cleanly across OLED burn-in shift */
    cont = make_app_container();
    g_orb_app_frame.on_enter(cont);
    tick_frame(3, 0.0f, 0.0f);

    /* Advance 5.2 min to trigger burn-in shift (+4, +2) */
    s_now_ms += 312000u;
    orb_power_tick(s_now_ms);
    tick_frame(3, 0.0f, 0.0f);

    reset_flush_counters();
    tick_frame(5, 0.0f, 0.0f);
    ORB_TEST_CHECK(!s_flush_oob);
    ORB_TEST_CHECK(s_flush_calls > 0u);
    ORB_TEST_CHECK(s_flush_px / 5u < (uint64_t)(TEST_W * TEST_H) / 3u);

    g_orb_app_frame.on_exit();
    lv_obj_delete(cont);
}

static void test_repeated_enter_exit_10x_with_active_ribbons_no_leak(void)
{
    reset_fs_and_ui();
    orb_frame_set_backend(&s_spy_backend);

    orb_media_meta_t meta;
    orb_media_meta_defaults(&meta);
    meta.fx.enabled = true;
    meta.fx.ribbons.on = true;
    meta.fx.ribbons.stroke_count = 2;
    meta.fx.ribbons.strokes[0].count = 2;
    meta.fx.ribbons.strokes[0].pts[0] = (orb_media_pt_t){ 110.0f, 175.0f };
    meta.fx.ribbons.strokes[0].pts[1] = (orb_media_pt_t){ 350.0f, 185.0f };
    meta.fx.ribbons.strokes[1].count = 2;
    meta.fx.ribbons.strokes[1].pts[0] = (orb_media_pt_t){ 120.0f, 320.0f };
    meta.fx.ribbons.strokes[1].pts[1] = (orb_media_pt_t){ 340.0f, 310.0f };
    ORB_TEST_CHECK(orb_media_write_single(ORB_MEDIA_CURRENT_PATH, &meta,
                                          k_valid_jpeg, sizeof(k_valid_jpeg)) == ORB_MEDIA_OK);

    /* Warm up once */
    {
        lv_obj_t *cont = make_app_container();
        g_orb_app_frame.on_enter(cont);
        tick_frame(4, 0.0f, 0.0f);
        g_orb_app_frame.on_exit();
        lv_obj_delete(cont);
        lv_timer_handler();
    }

    lv_mem_monitor_t mon_before;
    lv_mem_monitor(&mon_before);

    for (int i = 0; i < 10; i++) {
        lv_obj_t *cont = make_app_container();
        g_orb_app_frame.on_enter(cont);
        tick_frame(5, 0.0f, 0.0f);
        g_orb_app_frame.on_exit();
        lv_obj_delete(cont);
        lv_timer_handler();
    }

    lv_mem_monitor_t mon_after;
    lv_mem_monitor(&mon_after);
    size_t diff = (mon_before.free_size > mon_after.free_size)
                      ? (mon_before.free_size - mon_after.free_size)
                      : (mon_after.free_size - mon_before.free_size);
    ORB_TEST_CHECK(diff <= 256u);
}

int main(void)
{
    char tmpl[] = "/tmp/orb_frame_test_XXXXXX";
    char *dir = mkdtemp(tmpl);
    if (!dir) {
        fprintf(stderr, "mkdtemp failed\n");
        return 1;
    }
    snprintf(s_media_dir, sizeof(s_media_dir), "%s", dir);
    orb_platform_fs_sim_set_root(s_media_dir);
    orb_platform_fs_init();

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

    ORB_TEST_RUN(test_empty_media_fallback_and_stale_tick_safe);
    ORB_TEST_RUN(test_corrupt_orbm_and_bad_jpeg_fallback_gracefully);
    ORB_TEST_RUN(test_legacy_orbm_with_fx_and_ribbons_compat_and_reload);
    ORB_TEST_RUN(test_multiframe_orbm_playback_and_burnin_shift);
    ORB_TEST_RUN(test_repeated_enter_exit_10x_no_lvgl_heap_leak);
    ORB_TEST_RUN(test_player_fallback_pixels_non_black);
    ORB_TEST_RUN(test_error_recovery_and_corrupt_preview_zero_leak);
    ORB_TEST_RUN(test_ribbon_fallback_draw_partial_flush_and_clear_to_static);
    ORB_TEST_RUN(test_ribbon_orbm_persistence_restore_and_burnin_shift);
    ORB_TEST_RUN(test_repeated_enter_exit_10x_with_active_ribbons_no_leak);

    orb_media_wipe_all();
    rmdir(s_media_dir);

    ORB_TEST_SUMMARY("test_frame_lifecycle");
}
