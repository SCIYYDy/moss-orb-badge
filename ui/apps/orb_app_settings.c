#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_imu_cal.h"
#include "orb_platform.h"
#include "orb_platform_fs.h"
#include "orb_platform_net.h"
#include "orb_platform_ota.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "orb_ui.h"
#include "orb_volume.h"

#include "apps/frame/orb_frame.h"
#include "apps/frame/orb_frame_live.h"
#include "apps/meeting/orb_meeting_live.h"
#include "apps/moss/orb_moss_live.h"
#include "apps/orb_live_async.h"
#include "apps/settings/orb_settings.h"
#include "media/orb_media.h"
#include "sys/orb_notes_policy.h"
#include "sys/orb_ota_ext.h"
#include "sys/orb_sys_prov.h"
#include "sys/orb_sys_setup.h"

#include "lvgl.h"

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#else
#include <pthread.h>
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Visual Design Tokens (Cool Silver / Platinum OLED Restraint) ---- */
#define SET_SILVER_HEX      0xCBD5E1
#define SET_SLATE_HEX       0x64748B
#define SET_CYAN_HEX        0x38BDF8
#define SET_VIOLET_HEX      0xA78BFA
#define SET_AMBER_HEX       0xFFB84D
#define SET_SUCCESS_HEX     0x34D399
#define SET_WARN_HEX        0xFB7185
#define SET_CARD_BG_HEX     0x111319
#define SET_CARD_BD_HEX     0x232734
#define SET_CARD_SEL_BG_HEX 0x162230

#define ROW_COUNT             9
#define HOLD_ERASE_KEY_MS     1500u
#define HOLD_FACTORY_MS       2000u
#define KEY_OK_RETURN_MS      1500u
#define IMU_CAL_COUNTDOWN_MS  3000u
#define IMU_CAL_SAMPLE_MS     2000u

typedef enum {
    IMU_CAL_UI_IDLE = 0,
    IMU_CAL_UI_COUNTDOWN,
    IMU_CAL_UI_SAMPLING,
    IMU_CAL_UI_DONE,
    IMU_CAL_UI_ERROR,
} imu_cal_ui_state_t;

typedef struct {
    lv_obj_t *parent;
    bool      active;
    bool      onboarding;
    orb_settings_page_t page;
    orb_settings_page_t pending_enter_page;
    bool                has_pending_enter_page;
    bool                pending_start_ble_prov;

    /* Main vertical scrollable list */
    lv_obj_t *list_cont;
    lv_obj_t *row_val_lbl[ROW_COUNT];
    lv_obj_t *row_wifi_ssid_lbl;

    /* Active subpage host (rebuilt cleanly per subpage) */
    lv_obj_t *sub_root;

    /* Dynamic widgets inside current subpage */
    lv_obj_t *wifi_status_lbl;
    lv_obj_t *wifi_ssid_lbl;
    lv_obj_t *wifi_ip_lbl;
    lv_obj_t *wifi_hint_lbl;

    lv_obj_t *key_state_lbl;
    lv_obj_t *key_val_lbl;
    lv_obj_t *key_erase_btn;

    lv_obj_t *qr_card;
    lv_obj_t *qr_obj;
    lv_obj_t *qr_wait_arc;
    lv_obj_t *qr_url_lbl;
    lv_obj_t *qr_status_lbl;
    char      last_qr_url[192];
    uint32_t  key_ok_back_ms;

    lv_obj_t *hold_arc;
    lv_obj_t *hold_btn;
    lv_obj_t *hold_pct_lbl;
    lv_obj_t *hold_hint_lbl;
    bool      hold_active;
    bool      hold_done;
    uint32_t  hold_start_ms;
    uint32_t  hold_duration_ms;

    lv_obj_t *timeout_rows[4];
    lv_obj_t *timeout_dots[4];

    lv_obj_t *bright_arc;
    lv_obj_t *bright_val_lbl;
    bool      arc_dragging;

    lv_obj_t *vol_arc;
    lv_obj_t *vol_val_lbl;
    lv_obj_t *vol_sub_lbl;
    lv_obj_t *vol_minus_btn;
    lv_obj_t *vol_plus_btn;
    uint8_t   vol_drag_step;
    uint32_t  vol_last_tick_ms;

    lv_obj_t *sound_rows[2];
    lv_obj_t *sound_dots[2];

    lv_obj_t               *imu_cal_arc;
    lv_obj_t               *imu_cal_center_lbl;
    lv_obj_t               *imu_cal_guide_lbl;
    lv_obj_t               *imu_cal_status_lbl;
    lv_obj_t               *imu_cal_start_btn;
    lv_obj_t               *imu_cal_start_lbl;
    lv_obj_t               *imu_cal_reset_btn;
    lv_obj_t               *imu_cal_hint_lbl;
    imu_cal_ui_state_t      imu_cal_state;
    uint32_t                imu_cal_phase_start_ms;
    orb_imu_cal_err_t       imu_cal_last_err;
    orb_imu_cal_collector_t imu_cal_col;

    lv_obj_t *ota_ver_lbl;
    lv_obj_t *ota_slot_lbl;

    lv_obj_t *ota_chk_status_lbl;
    lv_obj_t *ota_chk_detail_lbl;
    lv_obj_t *ota_chk_action_btn;
    lv_obj_t *ota_chk_action_lbl;
    bool      ota_check_busy;
    bool      ota_update_avail;
    char      ota_avail_ver[32];

    /* Subpage right-swipe back tracker */
    bool     sw_was_pressed;
    bool     sw_dragging;
    bool     sw_from_edge;
    int32_t  sw_x0;
    int32_t  sw_y0;
    int32_t  sw_offset_x;

    /* Periodic UI refresh throttle */
    uint32_t last_refresh_ms;
} settings_ctx_t;

static settings_ctx_t s_st;

/* Forward declarations */
static void show_page(orb_settings_page_t page);
static void refresh_list_values(void);
static void refresh_subpage_dynamic(void);

/* ============================================================================
 * Helpers: App Index, Key Formatting, Cloud Disconnect & Factory Reset
 * ============================================================================ */

static int32_t find_settings_app_index(void)
{
    uint32_t n = orb_app_count();
    for (uint32_t i = 0; i < n; i++) {
        const orb_app_desc_t *d = orb_app_get(i);
        if (d && d->id && strcmp(d->id, "settings") == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

static void get_masked_key_display(char *out, size_t out_sz, bool *out_has_key)
{
    char raw[256] = "";
    bool has = orb_net_get_api_key(raw, sizeof(raw));
    char masked[24] = "";
    if (has) {
        orb_setup_mask_api_key(raw, masked, sizeof(masked));
    }
    volatile uint8_t *p = (volatile uint8_t *)raw;
    for (size_t i = 0; i < sizeof(raw); i++) p[i] = 0;

    if (out_has_key) *out_has_key = has;
    if (!out || out_sz == 0) return;

    if (has && masked[0] != '\0') {
        /* Use clean bullet prefix matching spec: 已设置 ••••末4位 */
        const char *tail = masked;
        while (*tail == '*') tail++;
        snprintf(out, out_sz, "••••%s", tail);
    } else {
        out[0] = '\0';
    }
}

static void format_screen_off_label(uint32_t sec, char *out, size_t out_sz)
{
    if (sec == 0) {
        snprintf(out, out_sz, "永不");
    } else if (sec < 60) {
        snprintf(out, out_sz, "%u 秒", (unsigned)sec);
    } else {
        snprintf(out, out_sz, "%u 分钟", (unsigned)(sec / 60u));
    }
}

static void disconnect_active_key_services(void)
{
    orb_moss_live_shutdown();
    orb_meeting_live_shutdown();
    orb_frame_live_shutdown();
}

static bool kv_erase_i32_checked(const char *key)
{
    orb_kv_err_t er = orb_platform_kv_erase_ex(key);
    if (er != ORB_KV_OK && er != ORB_KV_NOT_FOUND) {
        return false;
    }
    int32_t dummy = 0;
    return orb_platform_kv_get_i32_ex(key, &dummy) == ORB_KV_NOT_FOUND;
}

static bool kv_verify_str_absent(const char *key)
{
    char tmp[8];
    orb_kv_err_t gr = orb_platform_kv_get_str_ex(key, tmp, sizeof(tmp));
    memset(tmp, 0, sizeof(tmp));
    return gr == ORB_KV_NOT_FOUND;
}

bool orb_settings_execute_factory_reset(orb_factory_reset_result_t *out_result)
{
    orb_factory_reset_result_t res;
    memset(&res, 0, sizeof(res));

    /* 1. Freeze ALL mutating entrypoints & bump generation epochs BEFORE erasing so:
     *    - New Web/OTA/media writes are rejected immediately (503 / BUSY / IO)
     *    - Already-validated in-flight Web requests (e.g. /api/setup/key awaiting /v1/models)
     *      fail their commit epoch check instead of recreating NVS keys
     *    - Meeting summary writers cannot recreate notes/KV in the pre-reboot window */
    (void)orb_reset_barrier_begin();
    (void)orb_meeting_persist_barrier_begin();
    orb_media_write_barrier_begin();

    /* 2. Disconnect any active cloud sessions using API Key */
    disconnect_active_key_services();

    /* 3. Stop/quiesce active OTA worker, Web writers, and /media writers BEFORE wiping */
    bool ota_quiesced   = orb_ota_quiesce_for_reset(5000);
    bool web_quiesced   = orb_reset_barrier_wait_quiesce(5000);
    bool media_quiesced = orb_media_write_barrier_wait_quiesce(5000);

    /* 4. Erase API Key (idempotent, already readback-verifies NOT_FOUND) & Wi-Fi credentials */
    bool key_cleared = orb_net_clear_api_key();
    res.api_key_ok = web_quiesced && key_cleared && !orb_net_has_api_key();

    res.wifi_ok = web_quiesced && orb_net_clear_wifi();

    /* 5. Wipe Frame media, Meeting notes (verify mtg_last_* NOT_FOUND without double-erase), and OTA state */
    res.media_ok = media_quiesced && web_quiesced && orb_media_wipe_all();
    orb_frame_reload_media();

    bool notes_wiped = orb_meeting_notes_wipe_all();
    static const char *const kMtgKvKeys[] = {
        "mtg_last_t", "mtg_last_tm", "mtg_last_url",
        "mtg_last_b0", "mtg_last_b1", "mtg_last_b2",
    };
    bool mtg_kv_gone = true;
    for (size_t i = 0; i < sizeof(kMtgKvKeys) / sizeof(kMtgKvKeys[0]); i++) {
        mtg_kv_gone &= kv_verify_str_absent(kMtgKvKeys[i]);
    }
    res.notes_ok = notes_wiped && mtg_kv_gone;

    res.ota_ok = ota_quiesced && web_quiesced && orb_ota_factory_reset();

    /* 6. Reset runtime defaults & erase all remaining app/system KV keys, explicitly
     *    distinguishing ORB_KV_NOT_FOUND from ORB_KV_ERR_IO. */
    orb_feedback_set_muted(false);
    orb_platform_set_brightness(ORB_POWER_BRIGHTNESS_DEFAULT);

    bool kv_ok = true;
    kv_ok &= orb_volume_reset();
    kv_ok &= orb_imu_cal_reset();
    kv_ok &= kv_erase_i32_checked(ORB_POWER_KV_SCREEN_OFF_S);
    kv_ok &= kv_erase_i32_checked(ORB_POWER_KV_BRIGHTNESS);
    kv_ok &= kv_erase_i32_checked("fb_mute");
    kv_ok &= kv_erase_i32_checked("hg_min");
    kv_ok &= kv_erase_i32_checked("snake_best");
    kv_ok &= kv_erase_i32_checked("moss_duplex_tip");
    res.kv_ok = kv_ok;

    /* 7. Aggregate verification results */
    uint32_t mask = 0;
    if (!res.api_key_ok) mask |= (1u << 0);
    if (!res.wifi_ok)    mask |= (1u << 1);
    if (!res.media_ok)   mask |= (1u << 2);
    if (!res.notes_ok)   mask |= (1u << 3);
    if (!res.ota_ok)     mask |= (1u << 4);
    if (!res.kv_ok)      mask |= (1u << 5);
    res.failed_mask = mask;
    res.ok = (mask == 0);

    if (!res.ok) {
        size_t pos = (size_t)snprintf(res.error_summary, sizeof(res.error_summary), "重置失败:");
        static const char *kTags[6] = { "Key", "Wi-Fi", "Media", "Notes", "OTA", "KV" };
        bool first = true;
        for (int i = 0; i < 6; i++) {
            if ((mask & (1u << i)) && pos + 8 < sizeof(res.error_summary)) {
                int w = snprintf(res.error_summary + pos, sizeof(res.error_summary) - pos,
                                 "%s%s", first ? " " : "/", kTags[i]);
                if (w > 0) pos += (size_t)w;
                first = false;
            }
        }
        /* Release freeze flags on failure so user can retry; bumped epochs stay incremented. */
        orb_media_write_barrier_end();
        orb_meeting_persist_barrier_end();
        orb_reset_barrier_end();
    }

    if (out_result) {
        *out_result = res;
    }
    return res.ok;
}

static void perform_factory_reset(void)
{
    orb_factory_reset_result_t res;
    if (!orb_settings_execute_factory_reset(&res)) {
        s_st.hold_done   = false;
        s_st.hold_active = false;
        if (s_st.hold_arc) lv_arc_set_value(s_st.hold_arc, 0);
        if (s_st.hold_pct_lbl) lv_label_set_text(s_st.hold_pct_lbl, "长按 2 秒");
        if (s_st.hold_hint_lbl) {
            lv_label_set_text(s_st.hold_hint_lbl,
                              res.error_summary[0] ? res.error_summary : "重置失败，请重试");
            lv_obj_set_style_text_color(s_st.hold_hint_lbl, orb_color_hex(SET_WARN_HEX), 0);
        }
        orb_feedback(ORB_FB_WARN, s_st.hold_arc);
        return;
    }

    /* All erase steps verified -> display status & schedule reboot (barrier stays active) */
    if (s_st.hold_hint_lbl) {
        lv_label_set_text(s_st.hold_hint_lbl, "已重置，正在重启...");
        lv_obj_set_style_text_color(s_st.hold_hint_lbl, orb_color_hex(SET_SUCCESS_HEX), 0);
    }
    (void)orb_ota_request_reboot(800);

#ifndef ESP_PLATFORM
    /* In simulator, simulated reboot does not exit the process: release barriers after reboot
     * request (epochs remain bumped) and re-evaluate boot state to enter onboarding. */
    orb_media_write_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_reset_barrier_end();
    orb_sys_boot_evaluate();
#endif
}

/* ============================================================================
 * Minimalist Geometric Row Icons (LVGL primitives only — zero missing glyphs)
 * ============================================================================ */

static lv_obj_t *create_icon_badge(lv_obj_t *parent, int32_t x, int32_t y, uint32_t bg_hex)
{
    lv_obj_t *b = lv_obj_create(parent);
    orb_theme_style_clean(b);
    lv_obj_set_size(b, 38, 38);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(b, orb_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_remove_flag(b, LV_OBJ_FLAG_CLICKABLE);
    return b;
}

static void add_icon_dot(lv_obj_t *badge, int32_t x, int32_t y, int32_t sz, uint32_t hex)
{
    lv_obj_t *d = lv_obj_create(badge);
    orb_theme_style_clean(d);
    lv_obj_set_size(d, sz, sz);
    lv_obj_set_pos(d, x, y);
    lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(d, orb_color_hex(hex), 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_remove_flag(d, LV_OBJ_FLAG_CLICKABLE);
}

static void add_icon_arc(lv_obj_t *badge, int32_t sz, int32_t x, int32_t y,
                         int32_t a_start, int32_t a_end, int32_t width, uint32_t hex)
{
    lv_obj_t *a = lv_arc_create(badge);
    orb_theme_style_clean(a);
    lv_obj_set_size(a, sz, sz);
    lv_obj_set_pos(a, x, y);
    lv_arc_set_bg_angles(a, a_start, a_end);
    lv_arc_set_value(a, 0);
    lv_obj_remove_style(a, NULL, LV_PART_KNOB);
    lv_obj_remove_style(a, NULL, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(a, width, LV_PART_MAIN);
    lv_obj_set_style_arc_color(a, orb_color_hex(hex), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_MAIN);
    lv_obj_remove_flag(a, LV_OBJ_FLAG_CLICKABLE);
}

static void draw_row_icon(lv_obj_t *row, int idx)
{
    static const uint32_t kBg[ROW_COUNT] = {
        0x0D2234, /* Wi-Fi */
        0x1B1633, /* API Key */
        0x261E0F, /* Screen off */
        0x1E242E, /* Brightness */
        0x0D2430, /* Volume */
        0x0F2622, /* Sound */
        0x132234, /* IMU Calibration */
        0x0E222E, /* OTA */
        0x2A1218, /* Factory reset */
    };
    lv_obj_t *b = create_icon_badge(row, 14, 18, kBg[idx]);

    switch (idx) {
        case 0: /* Wi-Fi: 2 arcs + dot */
            add_icon_arc(b, 24, 7, 10, 225, 315, 2, SET_CYAN_HEX);
            add_icon_arc(b, 14, 12, 15, 225, 315, 2, SET_CYAN_HEX);
            add_icon_dot(b, 17, 23, 4, SET_CYAN_HEX);
            break;
        case 1: /* API Key: head ring + stem */
            add_icon_arc(b, 14, 7, 12, 0, 360, 2, SET_VIOLET_HEX);
            {
                static const lv_point_precise_t pts[3] = {{19, 19}, {30, 19}, {30, 23}};
                lv_obj_t *l = lv_line_create(b);
                lv_line_set_points(l, pts, 3);
                lv_obj_set_style_line_color(l, orb_color_hex(SET_VIOLET_HEX), 0);
                lv_obj_set_style_line_width(l, 2, 0);
                lv_obj_set_style_line_rounded(l, true, 0);
                lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
            }
            break;
        case 2: /* Screen timeout: clock ring + hands */
            add_icon_arc(b, 20, 9, 9, 0, 360, 2, SET_AMBER_HEX);
            {
                static const lv_point_precise_t pts[3] = {{19, 14}, {19, 19}, {24, 21}};
                lv_obj_t *l = lv_line_create(b);
                lv_line_set_points(l, pts, 3);
                lv_obj_set_style_line_color(l, orb_color_hex(SET_AMBER_HEX), 0);
                lv_obj_set_style_line_width(l, 2, 0);
                lv_obj_set_style_line_rounded(l, true, 0);
                lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
            }
            break;
        case 3: /* Brightness: radiant sun ring + center core */
            add_icon_arc(b, 20, 9, 9, 0, 360, 2, SET_SILVER_HEX);
            add_icon_dot(b, 15, 15, 8, 0xFFFFFF);
            break;
        case 4: /* Volume: cyan speaker core + dual waves */
            add_icon_dot(b, 10, 15, 8, SET_CYAN_HEX);
            add_icon_arc(b, 16, 12, 11, 315, 45, 2, SET_CYAN_HEX);
            add_icon_arc(b, 24, 8, 7, 320, 40, 2, SET_CYAN_HEX);
            break;
        case 5: /* Sound: emerald chime dot + outer ring */
            add_icon_arc(b, 18, 10, 10, 210, 330, 2, SET_SUCCESS_HEX);
            add_icon_dot(b, 16, 22, 6, SET_SUCCESS_HEX);
            break;
        case 6: /* IMU Calibration: concentric gyro ring + centered level dot */
            add_icon_arc(b, 22, 8, 8, 0, 360, 2, SET_CYAN_HEX);
            add_icon_dot(b, 16, 16, 6, SET_SUCCESS_HEX);
            break;
        case 7: /* Firmware OTA: upward chevron + bar */
            {
                static const lv_point_precise_t arr[3] = {{13, 19}, {19, 12}, {25, 19}};
                lv_obj_t *l1 = lv_line_create(b);
                lv_line_set_points(l1, arr, 3);
                lv_obj_set_style_line_color(l1, orb_color_hex(SET_CYAN_HEX), 0);
                lv_obj_set_style_line_width(l1, 2, 0);
                lv_obj_set_style_line_rounded(l1, true, 0);
                lv_obj_remove_flag(l1, LV_OBJ_FLAG_CLICKABLE);

                static const lv_point_precise_t stem[2] = {{19, 13}, {19, 26}};
                lv_obj_t *l2 = lv_line_create(b);
                lv_line_set_points(l2, stem, 2);
                lv_obj_set_style_line_color(l2, orb_color_hex(SET_CYAN_HEX), 0);
                lv_obj_set_style_line_width(l2, 2, 0);
                lv_obj_set_style_line_rounded(l2, true, 0);
                lv_obj_remove_flag(l2, LV_OBJ_FLAG_CLICKABLE);
            }
            break;
        case 8: /* Factory reset: circular reset arc + dot */
            add_icon_arc(b, 20, 9, 9, 45, 315, 2, SET_WARN_HEX);
            add_icon_dot(b, 24, 11, 5, SET_WARN_HEX);
            break;
        default:
            break;
    }
}

static void draw_row_chevron(lv_obj_t *row, int32_t x, int32_t y)
{
    static const lv_point_precise_t chev[3] = {{0, 0}, {6, 6}, {0, 12}};
    lv_obj_t *l = lv_line_create(row);
    lv_line_set_points(l, chev, 3);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_style_line_color(l, orb_color_hex(0x475569), 0);
    lv_obj_set_style_line_width(l, 2, 0);
    lv_obj_set_style_line_rounded(l, true, 0);
    lv_obj_remove_flag(l, LV_OBJ_FLAG_CLICKABLE);
}

/* ============================================================================
 * Common Subpage Chrome (Top Pill + Bottom Hint + Action Pill Button)
 * ============================================================================ */

static lv_obj_t *create_top_pill(lv_obj_t *parent, const char *title, uint32_t accent_hex, int32_t w)
{
    lv_obj_t *pill = lv_obj_create(parent);
    orb_theme_style_clean(pill);
    lv_obj_set_size(pill, w, 34);
    lv_obj_set_pos(pill, (ORB_SCREEN_W - w) / 2, 34);
    lv_obj_set_style_bg_color(pill, orb_color_hex(ORB_COLOR_SURFACE_HEX), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(pill, ORB_RADIUS_PILL, 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_border_color(pill, orb_color_hex(accent_hex), 0);
    lv_obj_set_style_border_opa(pill, LV_OPA_40, 0);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *dot = lv_obj_create(pill);
    orb_theme_style_clean(dot);
    lv_obj_set_size(dot, 8, 8);
    lv_obj_set_pos(dot, 16, 13);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, orb_color_hex(accent_hex), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
    lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lbl = lv_label_create(pill);
    lv_label_set_text(lbl, title);
    lv_obj_set_style_text_font(lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_width(lbl, w - 36);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(lbl, 24, 5);
    return pill;
}

static lv_obj_t *create_action_btn(lv_obj_t *parent, int32_t y, int32_t w, int32_t h,
                                   const char *label_txt, uint32_t bg_hex, uint32_t border_hex,
                                   uint32_t text_hex, lv_event_cb_t cb, void *ud,
                                   lv_obj_t **out_lbl)
{
    lv_obj_t *btn = lv_obj_create(parent);
    orb_theme_style_clean(btn);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_pos(btn, (ORB_SCREEN_W - w) / 2, y);
    lv_obj_set_style_radius(btn, ORB_RADIUS_PILL, 0);
    lv_obj_set_style_bg_color(btn, orb_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, orb_color_hex(border_hex), 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_70, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    if (cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_SHORT_CLICKED, ud);
    }

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, label_txt);
    lv_obj_set_style_text_font(lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(lbl, orb_color_hex(text_hex), 0);
    lv_obj_center(lbl);
    if (out_lbl) *out_lbl = lbl;
    return btn;
}

static void create_bottom_hint(lv_obj_t *parent, const char *text)
{
    lv_obj_t *h = lv_label_create(parent);
    lv_label_set_text(h, text);
    lv_obj_set_style_text_font(h, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(h, orb_color_hex(SET_SLATE_HEX), 0);
    lv_obj_set_width(h, 240);
    lv_obj_set_style_text_align(h, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(h, (ORB_SCREEN_W - 240) / 2, 404);
}

/* ============================================================================
 * Async Online OTA Check Worker (keeps LVGL thread responsive)
 * ============================================================================ */

typedef struct {
    int                rc;
    bool               has_update;
    orb_ota_manifest_t manifest;
    char               err[128];
} ota_check_result_t;

static void ota_check_done_lvgl(void *arg)
{
    ota_check_result_t *res = (ota_check_result_t *)arg;
    if (!res) return;
    s_st.ota_check_busy = false;

    if (s_st.active && s_st.page == ORB_SETTINGS_PAGE_OTA_ONLINE && s_st.ota_chk_status_lbl) {
        if (res->rc != ORB_OTA_OK) {
            s_st.ota_update_avail = false;
            lv_label_set_text(s_st.ota_chk_status_lbl, "检查失败");
            lv_obj_set_style_text_color(s_st.ota_chk_status_lbl, orb_color_hex(SET_WARN_HEX), 0);
            lv_label_set_text(s_st.ota_chk_detail_lbl, res->err[0] ? res->err : "请检查网络");
            if (s_st.ota_chk_action_lbl) lv_label_set_text(s_st.ota_chk_action_lbl, "重新检查");
            if (s_st.ota_chk_action_btn) lv_obj_remove_flag(s_st.ota_chk_action_btn, LV_OBJ_FLAG_HIDDEN);
            orb_feedback(ORB_FB_WARN, s_st.ota_chk_status_lbl);
        } else if (res->has_update) {
            s_st.ota_update_avail = true;
            snprintf(s_st.ota_avail_ver, sizeof(s_st.ota_avail_ver), "%s", res->manifest.version);
            char head[64];
            snprintf(head, sizeof(head), "发现新版本 %s", res->manifest.version);
            lv_label_set_text(s_st.ota_chk_status_lbl, head);
            lv_obj_set_style_text_color(s_st.ota_chk_status_lbl, orb_color_hex(SET_CYAN_HEX), 0);
            lv_label_set_text(s_st.ota_chk_detail_lbl,
                              res->manifest.notes[0] ? res->manifest.notes : "已校验清单，可立即升级");
            if (s_st.ota_chk_action_lbl) lv_label_set_text(s_st.ota_chk_action_lbl, "立即升级");
            if (s_st.ota_chk_action_btn) lv_obj_remove_flag(s_st.ota_chk_action_btn, LV_OBJ_FLAG_HIDDEN);
            orb_feedback(ORB_FB_SUCCESS, s_st.ota_chk_status_lbl);
        } else {
            s_st.ota_update_avail = false;
            char ver[32] = "";
            orb_ota_get_version(ver, sizeof(ver));
            lv_label_set_text(s_st.ota_chk_status_lbl, "已是最新版本");
            lv_obj_set_style_text_color(s_st.ota_chk_status_lbl, orb_color_hex(SET_SUCCESS_HEX), 0);
            char det[64];
            snprintf(det, sizeof(det), "当前版本 %s", ver[0] ? ver : "dev");
            lv_label_set_text(s_st.ota_chk_detail_lbl, det);
            if (s_st.ota_chk_action_lbl) lv_label_set_text(s_st.ota_chk_action_lbl, "重新检查");
            if (s_st.ota_chk_action_btn) lv_obj_remove_flag(s_st.ota_chk_action_btn, LV_OBJ_FLAG_HIDDEN);
            orb_feedback(ORB_FB_TICK, s_st.ota_chk_status_lbl);
        }
    }
    free(res);
}

static void run_ota_check_worker_body(void)
{
    ota_check_result_t *res = (ota_check_result_t *)calloc(1, sizeof(*res));
    if (!res) {
        s_st.ota_check_busy = false;
        return;
    }
    res->rc = orb_ota_check_manifest(NULL, &res->manifest, res->err, sizeof(res->err));
    res->has_update = (res->rc == ORB_OTA_OK && res->manifest.update_available);
    if (!orb_live_async_call(ota_check_done_lvgl, res)) {
        free(res);
        s_st.ota_check_busy = false;
    }
}

#ifdef ESP_PLATFORM
static void ota_check_task_fn(void *arg)
{
    (void)arg;
    run_ota_check_worker_body();
    vTaskDelete(NULL);
}
#else
static void *ota_check_thread_fn(void *arg)
{
    (void)arg;
    run_ota_check_worker_body();
    return NULL;
}
#endif

static void trigger_ota_online_check(void)
{
    if (s_st.ota_check_busy) return;
    s_st.ota_check_busy = true;
    s_st.ota_update_avail = false;

    if (s_st.ota_chk_status_lbl) {
        lv_label_set_text(s_st.ota_chk_status_lbl, "正在检查更新...");
        lv_obj_set_style_text_color(s_st.ota_chk_status_lbl, orb_color_hex(SET_SILVER_HEX), 0);
    }
    if (s_st.ota_chk_detail_lbl) {
        lv_label_set_text(s_st.ota_chk_detail_lbl, "正在读取版本清单");
    }
    if (s_st.ota_chk_action_btn) {
        lv_obj_add_flag(s_st.ota_chk_action_btn, LV_OBJ_FLAG_HIDDEN);
    }

#ifdef ESP_PLATFORM
    /* Uses internal SRAM stack because orb_ota_get_manifest_url() reads NVS */
    if (xTaskCreatePinnedToCore(ota_check_task_fn, "orb_ota_chk", 6144, NULL, 3, NULL, 0) != pdPASS) {
        s_st.ota_check_busy = false;
    }
#else
    pthread_t th;
    if (pthread_create(&th, NULL, ota_check_thread_fn, NULL) == 0) {
        pthread_detach(th);
    } else {
        s_st.ota_check_busy = false;
    }
#endif
}

/* ============================================================================
 * Button & Control Callbacks
 * ============================================================================ */

static void row_click_cb(lv_event_t *e)
{
    if (s_st.sw_dragging) return;
    if (s_st.list_cont && lv_obj_is_scrolling(s_st.list_cont)) return;

    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    orb_feedback(ORB_FB_TICK, (lv_obj_t *)lv_event_get_target(e));

    static const orb_settings_page_t kPages[ROW_COUNT] = {
        ORB_SETTINGS_PAGE_WIFI,
        ORB_SETTINGS_PAGE_API_KEY,
        ORB_SETTINGS_PAGE_SCREEN_OFF,
        ORB_SETTINGS_PAGE_BRIGHTNESS,
        ORB_SETTINGS_PAGE_VOLUME,
        ORB_SETTINGS_PAGE_SOUND,
        ORB_SETTINGS_PAGE_IMU_CAL,
        ORB_SETTINGS_PAGE_OTA,
        ORB_SETTINGS_PAGE_FACTORY_RESET,
    };
    if (idx >= 0 && idx < ROW_COUNT) {
        show_page(kPages[idx]);
    }
}

static void wifi_reprov_cb(lv_event_t *e)
{
    orb_feedback(ORB_FB_TICK, (lv_obj_t *)lv_event_get_target(e));
    int rc = orb_net_start_provisioning(true);
    if (rc == ORB_NET_ERR_UNSUPPORTED) {
        /* ESP32-S3: BLE controller memory was released earlier -> credentials cleared, reboot cleanly */
        if (s_st.wifi_hint_lbl) {
            lv_label_set_text(s_st.wifi_hint_lbl, "已清除网络，重启进入配网...");
            lv_obj_set_style_text_color(s_st.wifi_hint_lbl, orb_color_hex(SET_AMBER_HEX), 0);
        }
        (void)orb_ota_request_reboot(1200);
        return;
    }
    orb_sys_prov_show(false);
}

static void key_scan_cb(lv_event_t *e)
{
    orb_feedback(ORB_FB_TICK, (lv_obj_t *)lv_event_get_target(e));
    show_page(ORB_SETTINGS_PAGE_API_KEY_QR);
}

static void key_erase_open_cb(lv_event_t *e)
{
    if (!orb_net_has_api_key()) return;
    orb_feedback(ORB_FB_TICK, (lv_obj_t *)lv_event_get_target(e));
    show_page(ORB_SETTINGS_PAGE_API_KEY_ERASE);
}

static void hold_btn_event_cb(lv_event_t *e)
{
    if (s_st.hold_done) return;
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_st.hold_active   = true;
        s_st.hold_start_ms = orb_platform_uptime_ms();
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (s_st.hold_active && !s_st.hold_done) {
            s_st.hold_active = false;
            if (s_st.hold_arc) lv_arc_set_value(s_st.hold_arc, 0);
            if (s_st.hold_pct_lbl) {
                lv_label_set_text(s_st.hold_pct_lbl,
                                  s_st.page == ORB_SETTINGS_PAGE_API_KEY_ERASE ? "长按 1.5 秒" : "长按 2 秒");
            }
        }
    }
}

static void timeout_select_cb(lv_event_t *e)
{
    uint32_t sec = (uint32_t)(uintptr_t)lv_event_get_user_data(e);
    orb_power_set_screen_off_s(sec);
    orb_feedback(ORB_FB_TICK, (lv_obj_t *)lv_event_get_target(e));
    refresh_subpage_dynamic();
    refresh_list_values();
}

static void brightness_arc_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_st.arc_dragging = true;
        return;
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_st.arc_dragging = false;
        if (s_st.bright_arc) {
            int32_t val = lv_arc_get_value(s_st.bright_arc);
            orb_power_set_brightness((uint8_t)val);
            refresh_list_values();
        }
        return;
    }
    if (code == LV_EVENT_VALUE_CHANGED && s_st.bright_arc) {
        int32_t val = lv_arc_get_value(s_st.bright_arc);
        if (val < (int32_t)ORB_POWER_BRIGHTNESS_MIN) val = ORB_POWER_BRIGHTNESS_MIN;
        if (val > (int32_t)ORB_POWER_BRIGHTNESS_MAX) val = ORB_POWER_BRIGHTNESS_MAX;
        if (s_st.bright_val_lbl) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%d%%", (int)val);
            lv_label_set_text(s_st.bright_val_lbl, buf);
        }
        orb_power_set_brightness((uint8_t)val);
    }
}

#define ORB_VOL_PREVIEW_THROTTLE_MS 120u

static void play_volume_preview_tick(bool throttled)
{
    uint32_t now = orb_platform_uptime_ms();
    if (throttled && s_st.vol_last_tick_ms != 0u &&
        (now - s_st.vol_last_tick_ms) < ORB_VOL_PREVIEW_THROTTLE_MS) {
        return;
    }
    s_st.vol_last_tick_ms = now;
    /*
     * Always play a short preview tick on volume changes (when volume > 0), even if the
     * ambient UI click toggle ("提示音") is off, so the user hears the actual speaker loudness.
     */
    orb_platform_play_sound(ORB_SOUND_TICK);
}

static void apply_volume_from_ui(uint8_t new_vol, bool play_preview, bool throttled_preview, bool persist)
{
    uint8_t applied = persist ? orb_volume_set(new_vol) : orb_volume_set_live(new_vol);
    if (s_st.vol_arc && !s_st.arc_dragging) {
        lv_arc_set_value(s_st.vol_arc, (int32_t)(applied / ORB_VOLUME_STEP));
    }
    refresh_subpage_dynamic();
    refresh_list_values();

    if (play_preview && applied > 0u) {
        play_volume_preview_tick(throttled_preview);
    }
}

static void volume_step_btn_cb(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    uint8_t prev = orb_volume_get();
    uint8_t next = orb_volume_step(delta);
    s_st.vol_drag_step = next;
    apply_volume_from_ui(next, (next > 0u) || (next != prev), false, true);
}

static void volume_arc_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        s_st.arc_dragging  = true;
        s_st.vol_drag_step = orb_volume_get();
        return;
    }
    if (code == LV_EVENT_VALUE_CHANGED && s_st.vol_arc) {
        int32_t step = lv_arc_get_value(s_st.vol_arc);
        if (step < 0) step = 0;
        if (step > (int32_t)(ORB_VOLUME_MAX / ORB_VOLUME_STEP)) {
            step = (int32_t)(ORB_VOLUME_MAX / ORB_VOLUME_STEP);
        }
        uint8_t snapped = (uint8_t)(step * (int32_t)ORB_VOLUME_STEP);
        if (snapped != s_st.vol_drag_step) {
            s_st.vol_drag_step = snapped;
            /* Live audio + UI update only during drag; defer NVS write until release */
            apply_volume_from_ui(snapped, true, true, false);
        }
        return;
    }
    if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        s_st.arc_dragging = false;
        if (s_st.vol_arc) {
            int32_t step = lv_arc_get_value(s_st.vol_arc);
            if (step < 0) step = 0;
            if (step > (int32_t)(ORB_VOLUME_MAX / ORB_VOLUME_STEP)) {
                step = (int32_t)(ORB_VOLUME_MAX / ORB_VOLUME_STEP);
            }
            uint8_t snapped = (uint8_t)(step * (int32_t)ORB_VOLUME_STEP);
            bool changed = (snapped != s_st.vol_drag_step);
            s_st.vol_drag_step = snapped;
            apply_volume_from_ui(snapped, changed, true, true);
        }
        return;
    }
}

static void imu_cal_cancel_active(void)
{
    if (s_st.imu_cal_state == IMU_CAL_UI_COUNTDOWN ||
        s_st.imu_cal_state == IMU_CAL_UI_SAMPLING) {
        orb_power_hold(ORB_POWER_HOLD_IMU_CAL, false);
        s_st.imu_cal_state = IMU_CAL_UI_IDLE;
    }
}

static void imu_cal_start_cb(lv_event_t *e)
{
    if (s_st.imu_cal_state == IMU_CAL_UI_COUNTDOWN ||
        s_st.imu_cal_state == IMU_CAL_UI_SAMPLING) {
        return;
    }
    orb_feedback(ORB_FB_TICK, (lv_obj_t *)lv_event_get_target(e));
    orb_power_hold(ORB_POWER_HOLD_IMU_CAL, true);
    orb_power_notify_activity(ORB_POWER_ACT_APP);
    s_st.imu_cal_state          = IMU_CAL_UI_COUNTDOWN;
    s_st.imu_cal_phase_start_ms = orb_platform_uptime_ms();
    s_st.imu_cal_last_err       = ORB_IMU_CAL_OK;
    orb_imu_cal_collect_begin(&s_st.imu_cal_col);
    refresh_subpage_dynamic();
}

static void imu_cal_reset_cb(lv_event_t *e)
{
    if (s_st.imu_cal_state == IMU_CAL_UI_COUNTDOWN ||
        s_st.imu_cal_state == IMU_CAL_UI_SAMPLING) {
        return;
    }
    if (!orb_imu_cal_is_calibrated()) return;
    orb_feedback(ORB_FB_TICK, (lv_obj_t *)lv_event_get_target(e));
    (void)orb_imu_cal_reset();
    s_st.imu_cal_state = IMU_CAL_UI_IDLE;
    refresh_subpage_dynamic();
    refresh_list_values();
}

static void sound_select_cb(lv_event_t *e)
{
    bool muted = ((intptr_t)lv_event_get_user_data(e) != 0);
    orb_feedback_set_muted(muted);
    orb_feedback(ORB_FB_TICK, (lv_obj_t *)lv_event_get_target(e));
    refresh_subpage_dynamic();
    refresh_list_values();
}

static void ota_open_online_cb(lv_event_t *e)
{
    orb_feedback(ORB_FB_TICK, (lv_obj_t *)lv_event_get_target(e));
    show_page(ORB_SETTINGS_PAGE_OTA_ONLINE);
    trigger_ota_online_check();
}

static void ota_open_upload_cb(lv_event_t *e)
{
    orb_feedback(ORB_FB_TICK, (lv_obj_t *)lv_event_get_target(e));
    show_page(ORB_SETTINGS_PAGE_OTA_UPLOAD_QR);
}

static void ota_online_action_cb(lv_event_t *e)
{
    orb_feedback(ORB_FB_TICK, (lv_obj_t *)lv_event_get_target(e));
    if (s_st.ota_update_avail) {
        char err[96] = "";
        int rc = orb_ota_start_online_update(NULL, err, sizeof(err));
        if (rc != ORB_OTA_OK && s_st.ota_chk_detail_lbl) {
            lv_label_set_text(s_st.ota_chk_detail_lbl, err[0] ? err : "启动升级失败");
            orb_feedback(ORB_FB_WARN, s_st.ota_chk_detail_lbl);
        }
    } else {
        trigger_ota_online_check();
    }
}

/* ============================================================================
 * Main Settings List Builder
 * ============================================================================ */

static void build_list_view(lv_obj_t *parent)
{
    s_st.list_cont = lv_obj_create(parent);
    orb_theme_style_clean(s_st.list_cont);
    lv_obj_set_size(s_st.list_cont, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_set_pos(s_st.list_cont, 0, 0);
    lv_obj_add_flag(s_st.list_cont, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(s_st.list_cont, LV_OBJ_FLAG_SCROLL_MOMENTUM);
    lv_obj_set_scroll_dir(s_st.list_cont, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_st.list_cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_layout(s_st.list_cont, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(s_st.list_cont, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_st.list_cont, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(s_st.list_cont, 32, 0);
    lv_obj_set_style_pad_bottom(s_st.list_cont, 96, 0);
    lv_obj_set_style_pad_row(s_st.list_cont, 10, 0);

    lv_obj_t *hdr = lv_label_create(s_st.list_cont);
    lv_label_set_text(hdr, "设置");
    lv_obj_set_style_text_font(hdr, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(hdr, orb_color_hex(0xE2E8F0), 0);
    lv_obj_set_style_pad_bottom(hdr, 6, 0);

    static const char *kTitles[ROW_COUNT] = {
        "Wi-Fi",
        "API Key",
        "亮屏时间",
        "亮度",
        "音量",
        "提示音",
        "陀螺仪校准",
        "固件升级",
        "恢复出厂",
    };

    for (int i = 0; i < ROW_COUNT; i++) {
        bool is_danger = (i == ROW_COUNT - 1);
        lv_obj_t *row = lv_obj_create(s_st.list_cont);
        orb_theme_style_clean(row);
        lv_obj_set_size(row, 312, 74);
        lv_obj_set_style_radius(row, 22, 0);
        lv_obj_set_style_bg_color(row, orb_color_hex(SET_CARD_BG_HEX), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, orb_color_hex(is_danger ? 0x3A1B24 : SET_CARD_BD_HEX), 0);
        lv_obj_set_style_border_opa(row, LV_OPA_COVER, 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, row_click_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);

        draw_row_icon(row, i);

        lv_obj_t *title = lv_label_create(row);
        lv_label_set_text(title, kTitles[i]);
        lv_obj_set_style_text_font(title, ORB_FONT_BODY, 0);
        lv_obj_set_style_text_color(title, orb_color_hex(is_danger ? SET_WARN_HEX : 0xFFFFFF), 0);
        lv_obj_set_pos(title, 64, 12);

        if (i == 0) {
            lv_obj_t *ssid_lbl = lv_label_create(row);
            lv_label_set_text(ssid_lbl, "");
            lv_label_set_long_mode(ssid_lbl, LV_LABEL_LONG_DOT);
            lv_obj_set_size(ssid_lbl, 152, 24);
            lv_obj_set_style_text_align(ssid_lbl, LV_TEXT_ALIGN_RIGHT, 0);
            lv_obj_set_style_text_font(ssid_lbl, ORB_FONT_BODY, 0);
            lv_obj_set_style_text_color(ssid_lbl, orb_color_hex(SET_SILVER_HEX), 0);
            lv_obj_set_pos(ssid_lbl, 126, 12);
            s_st.row_wifi_ssid_lbl = ssid_lbl;
        }

        lv_obj_t *val = lv_label_create(row);
        lv_label_set_text(val, "--");
        lv_label_set_long_mode(val, LV_LABEL_LONG_DOT);
        lv_obj_set_size(val, 214, 24);
        lv_obj_set_style_text_font(val, ORB_FONT_BODY, 0);
        lv_obj_set_style_text_color(val, orb_color_hex(SET_SLATE_HEX), 0);
        lv_obj_set_pos(val, 64, 40);
        s_st.row_val_lbl[i] = val;

        draw_row_chevron(row, 290, 31);
    }

    refresh_list_values();
}

static void refresh_list_values(void)
{
    if (!s_st.list_cont) return;

    orb_net_status_t net;
    orb_net_get_status(&net);

    /* 0: Wi-Fi (line 1 right: SSID, line 2: IP or connection state) */
    if (s_st.row_val_lbl[0]) {
        char buf[64];
        if (net.state == ORB_WIFI_CONNECTED && net.ssid[0]) {
            if (s_st.row_wifi_ssid_lbl) lv_label_set_text(s_st.row_wifi_ssid_lbl, net.ssid);
            snprintf(buf, sizeof(buf), "%s", net.ip[0] ? net.ip : "已连接");
            lv_obj_set_style_text_color(s_st.row_val_lbl[0], orb_color_hex(SET_CYAN_HEX), 0);
        } else if (net.state == ORB_WIFI_CONNECTING && net.ssid[0]) {
            if (s_st.row_wifi_ssid_lbl) lv_label_set_text(s_st.row_wifi_ssid_lbl, net.ssid);
            snprintf(buf, sizeof(buf), "正在连接...");
            lv_obj_set_style_text_color(s_st.row_val_lbl[0], orb_color_hex(SET_AMBER_HEX), 0);
        } else {
            if (s_st.row_wifi_ssid_lbl) lv_label_set_text(s_st.row_wifi_ssid_lbl, "");
            snprintf(buf, sizeof(buf), "未连接");
            lv_obj_set_style_text_color(s_st.row_val_lbl[0], orb_color_hex(SET_AMBER_HEX), 0);
        }
        lv_label_set_text(s_st.row_val_lbl[0], buf);
    }

    /* 1: API Key */
    if (s_st.row_val_lbl[1]) {
        char masked[24] = "";
        bool has_key = false;
        get_masked_key_display(masked, sizeof(masked), &has_key);
        if (has_key) {
            char buf[48];
            snprintf(buf, sizeof(buf), "已设置 %s", masked);
            lv_label_set_text(s_st.row_val_lbl[1], buf);
            lv_obj_set_style_text_color(s_st.row_val_lbl[1], orb_color_hex(SET_SUCCESS_HEX), 0);
        } else {
            lv_label_set_text(s_st.row_val_lbl[1], "未设置");
            lv_obj_set_style_text_color(s_st.row_val_lbl[1], orb_color_hex(SET_AMBER_HEX), 0);
        }
    }

    /* 2: Screen-off timeout */
    if (s_st.row_val_lbl[2]) {
        char buf[32];
        format_screen_off_label(orb_power_get_screen_off_s(), buf, sizeof(buf));
        lv_label_set_text(s_st.row_val_lbl[2], buf);
        lv_obj_set_style_text_color(s_st.row_val_lbl[2], orb_color_hex(SET_SILVER_HEX), 0);
    }

    /* 3: Brightness */
    if (s_st.row_val_lbl[3]) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%u%%", (unsigned)orb_power_get_brightness());
        lv_label_set_text(s_st.row_val_lbl[3], buf);
        lv_obj_set_style_text_color(s_st.row_val_lbl[3], orb_color_hex(SET_SILVER_HEX), 0);
    }

    /* 4: Volume */
    if (s_st.row_val_lbl[4]) {
        uint8_t vol = orb_volume_get();
        if (vol == 0u) {
            lv_label_set_text(s_st.row_val_lbl[4], "静音");
            lv_obj_set_style_text_color(s_st.row_val_lbl[4], orb_color_hex(SET_SLATE_HEX), 0);
        } else {
            char buf[16];
            snprintf(buf, sizeof(buf), "%u%%", (unsigned)vol);
            lv_label_set_text(s_st.row_val_lbl[4], buf);
            lv_obj_set_style_text_color(s_st.row_val_lbl[4], orb_color_hex(SET_CYAN_HEX), 0);
        }
    }

    /* 5: Sound */
    if (s_st.row_val_lbl[5]) {
        bool muted = orb_feedback_is_muted();
        lv_label_set_text(s_st.row_val_lbl[5], muted ? "关" : "开");
        lv_obj_set_style_text_color(s_st.row_val_lbl[5],
                                    orb_color_hex(muted ? SET_SLATE_HEX : SET_SUCCESS_HEX), 0);
    }

    /* 6: IMU Calibration */
    if (s_st.row_val_lbl[6]) {
        bool cal = orb_imu_cal_is_calibrated();
        lv_label_set_text(s_st.row_val_lbl[6], cal ? "已校准" : "默认");
        lv_obj_set_style_text_color(s_st.row_val_lbl[6],
                                    orb_color_hex(cal ? SET_SUCCESS_HEX : SET_SLATE_HEX), 0);
    }

    /* 7: Firmware OTA */
    if (s_st.row_val_lbl[7]) {
        char ver[32] = "";
        orb_ota_get_version(ver, sizeof(ver));
        lv_label_set_text(s_st.row_val_lbl[7], ver[0] ? ver : "dev");
        lv_obj_set_style_text_color(s_st.row_val_lbl[7], orb_color_hex(SET_SILVER_HEX), 0);
    }

    /* 8: Factory Reset */
    if (s_st.row_val_lbl[8]) {
        lv_label_set_text(s_st.row_val_lbl[8], "清除 Key、Wi-Fi 与数据");
        lv_obj_set_style_text_color(s_st.row_val_lbl[8], orb_color_hex(0x9F5868), 0);
    }
}

/* ============================================================================
 * Subpage Builders (7 Second-Level + Tertiary Pages)
 * ============================================================================ */

static void clear_subpage_pointers(void)
{
    s_st.wifi_status_lbl    = NULL;
    s_st.wifi_ssid_lbl      = NULL;
    s_st.wifi_ip_lbl        = NULL;
    s_st.wifi_hint_lbl      = NULL;
    s_st.key_state_lbl      = NULL;
    s_st.key_val_lbl        = NULL;
    s_st.key_erase_btn      = NULL;
    s_st.qr_card            = NULL;
    s_st.qr_obj             = NULL;
    s_st.qr_wait_arc        = NULL;
    s_st.qr_url_lbl         = NULL;
    s_st.qr_status_lbl      = NULL;
    s_st.last_qr_url[0]     = '\0';
    s_st.hold_arc           = NULL;
    s_st.hold_btn           = NULL;
    s_st.hold_pct_lbl       = NULL;
    s_st.hold_hint_lbl      = NULL;
    s_st.hold_active        = false;
    s_st.hold_done          = false;
    s_st.arc_dragging       = false;
    s_st.bright_arc         = NULL;
    s_st.bright_val_lbl     = NULL;
    s_st.vol_arc            = NULL;
    s_st.vol_val_lbl        = NULL;
    s_st.vol_sub_lbl        = NULL;
    s_st.vol_minus_btn      = NULL;
    s_st.vol_plus_btn       = NULL;
    s_st.imu_cal_arc        = NULL;
    s_st.imu_cal_center_lbl = NULL;
    s_st.imu_cal_guide_lbl  = NULL;
    s_st.imu_cal_status_lbl = NULL;
    s_st.imu_cal_start_btn  = NULL;
    s_st.imu_cal_start_lbl  = NULL;
    s_st.imu_cal_reset_btn  = NULL;
    s_st.imu_cal_hint_lbl   = NULL;
    s_st.imu_cal_state      = IMU_CAL_UI_IDLE;
    s_st.ota_ver_lbl        = NULL;
    s_st.ota_slot_lbl       = NULL;
    s_st.ota_chk_status_lbl = NULL;
    s_st.ota_chk_detail_lbl = NULL;
    s_st.ota_chk_action_btn = NULL;
    s_st.ota_chk_action_lbl = NULL;
    memset(s_st.timeout_rows, 0, sizeof(s_st.timeout_rows));
    memset(s_st.timeout_dots, 0, sizeof(s_st.timeout_dots));
    memset(s_st.sound_rows, 0, sizeof(s_st.sound_rows));
    memset(s_st.sound_dots, 0, sizeof(s_st.sound_dots));
}

static void build_sub_wifi(lv_obj_t *root)
{
    create_top_pill(root, "Wi-Fi", SET_CYAN_HEX, 118);

    lv_obj_t *card = lv_obj_create(root);
    orb_theme_style_clean(card);
    lv_obj_set_size(card, 304, 142);
    lv_obj_set_pos(card, (ORB_SCREEN_W - 304) / 2, 96);
    lv_obj_set_style_radius(card, 22, 0);
    lv_obj_set_style_bg_color(card, orb_color_hex(SET_CARD_BG_HEX), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, orb_color_hex(SET_CARD_BD_HEX), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);

    const char *keys[3] = {"状态", "网络", "IP"};
    lv_obj_t **vals[3]  = {&s_st.wifi_status_lbl, &s_st.wifi_ssid_lbl, &s_st.wifi_ip_lbl};
    for (int i = 0; i < 3; i++) {
        int32_t ry = 14 + i * 44;
        lv_obj_t *k = lv_label_create(card);
        lv_label_set_text(k, keys[i]);
        lv_obj_set_style_text_font(k, ORB_FONT_BODY, 0);
        lv_obj_set_style_text_color(k, orb_color_hex(SET_SLATE_HEX), 0);
        lv_obj_set_pos(k, 18, ry);

        lv_obj_t *v = lv_label_create(card);
        lv_label_set_text(v, "--");
        lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
        lv_obj_set_width(v, 204);
        lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_style_text_font(v, ORB_FONT_BODY, 0);
        lv_obj_set_style_text_color(v, orb_color_hex(0xFFFFFF), 0);
        lv_obj_set_pos(v, 82, ry);
        *vals[i] = v;

        if (i < 2) {
            lv_obj_t *div = lv_obj_create(card);
            orb_theme_style_clean(div);
            lv_obj_set_size(div, 268, 1);
            lv_obj_set_pos(div, 18, ry + 33);
            lv_obj_set_style_bg_color(div, orb_color_hex(ORB_COLOR_DIVIDER_HEX), 0);
            lv_obj_set_style_bg_opa(div, LV_OPA_COVER, 0);
        }
    }

    create_action_btn(root, 266, 256, 56, "重新配网",
                      0x0E2436, SET_CYAN_HEX, SET_CYAN_HEX,
                      wifi_reprov_cb, NULL, NULL);

    s_st.wifi_hint_lbl = lv_label_create(root);
    lv_label_set_text(s_st.wifi_hint_lbl, "进入 BLE 配网 · 右滑返回");
    lv_obj_set_style_text_font(s_st.wifi_hint_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.wifi_hint_lbl, orb_color_hex(SET_SLATE_HEX), 0);
    lv_obj_set_width(s_st.wifi_hint_lbl, 300);
    lv_obj_set_style_text_align(s_st.wifi_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_st.wifi_hint_lbl, (ORB_SCREEN_W - 300) / 2, 344);
}

static void build_sub_api_key(lv_obj_t *root)
{
    create_top_pill(root, "API Key", SET_VIOLET_HEX, 136);

    lv_obj_t *card = lv_obj_create(root);
    orb_theme_style_clean(card);
    lv_obj_set_size(card, 296, 86);
    lv_obj_set_pos(card, (ORB_SCREEN_W - 296) / 2, 92);
    lv_obj_set_style_radius(card, 22, 0);
    lv_obj_set_style_bg_color(card, orb_color_hex(SET_CARD_BG_HEX), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, orb_color_hex(SET_CARD_BD_HEX), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);

    s_st.key_state_lbl = lv_label_create(card);
    lv_label_set_text(s_st.key_state_lbl, "未设置");
    lv_obj_set_style_text_font(s_st.key_state_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.key_state_lbl, orb_color_hex(SET_AMBER_HEX), 0);
    lv_obj_set_width(s_st.key_state_lbl, 260);
    lv_obj_set_style_text_align(s_st.key_state_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_st.key_state_lbl, 18, 15);

    s_st.key_val_lbl = lv_label_create(card);
    lv_label_set_text(s_st.key_val_lbl, "请扫码填写 MOSS API Key");
    lv_obj_set_style_text_font(s_st.key_val_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.key_val_lbl, orb_color_hex(SET_SLATE_HEX), 0);
    lv_obj_set_width(s_st.key_val_lbl, 260);
    lv_obj_set_style_text_align(s_st.key_val_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_st.key_val_lbl, 18, 46);

    create_action_btn(root, 204, 272, 58, "扫码设置",
                      0x0E2436, SET_CYAN_HEX, SET_CYAN_HEX,
                      key_scan_cb, NULL, NULL);

    s_st.key_erase_btn = create_action_btn(root, 278, 272, 58, "擦除 Key",
                                           0x271219, SET_WARN_HEX, SET_WARN_HEX,
                                           key_erase_open_cb, NULL, NULL);

    create_bottom_hint(root, "右滑返回");
}

static void build_sub_qr_page(lv_obj_t *root, bool is_ota_upload)
{
    const char *pill_txt = is_ota_upload ? "网页上传" : (s_st.onboarding ? "首次配置" : "扫码设置");
    create_top_pill(root, pill_txt, SET_CYAN_HEX, 138);

    s_st.qr_card = lv_obj_create(root);
    orb_theme_style_clean(s_st.qr_card);
    lv_obj_set_size(s_st.qr_card, 188, 188);
    lv_obj_set_pos(s_st.qr_card, (ORB_SCREEN_W - 188) / 2, 84);
    lv_obj_set_style_bg_color(s_st.qr_card, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_st.qr_card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_st.qr_card, 20, 0);
    lv_obj_set_style_border_width(s_st.qr_card, 3, 0);
    lv_obj_set_style_border_color(s_st.qr_card, orb_color_hex(SET_CYAN_HEX), 0);
    lv_obj_set_style_border_opa(s_st.qr_card, LV_OPA_70, 0);
    lv_obj_remove_flag(s_st.qr_card, LV_OBJ_FLAG_CLICKABLE);

#if LV_USE_QRCODE
    s_st.qr_obj = lv_qrcode_create(s_st.qr_card);
    lv_qrcode_set_size(s_st.qr_obj, 158);
    lv_qrcode_set_dark_color(s_st.qr_obj, orb_color_hex(0x0A0A0E));
    lv_qrcode_set_light_color(s_st.qr_obj, orb_color_hex(0xFFFFFF));
    lv_obj_center(s_st.qr_obj);
#endif

    s_st.qr_wait_arc = lv_arc_create(root);
    orb_theme_style_clean(s_st.qr_wait_arc);
    lv_obj_set_size(s_st.qr_wait_arc, 96, 96);
    lv_obj_set_pos(s_st.qr_wait_arc, (ORB_SCREEN_W - 96) / 2, 130);
    lv_arc_set_bg_angles(s_st.qr_wait_arc, 0, 360);
    lv_arc_set_angles(s_st.qr_wait_arc, 270, 420);
    lv_obj_remove_style(s_st.qr_wait_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_st.qr_wait_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_st.qr_wait_arc, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_st.qr_wait_arc, orb_color_hex(ORB_COLOR_SURFACE2_HEX), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_st.qr_wait_arc, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_st.qr_wait_arc, orb_color_hex(SET_CYAN_HEX), LV_PART_INDICATOR);
    lv_obj_add_flag(s_st.qr_wait_arc, LV_OBJ_FLAG_HIDDEN);

    s_st.qr_url_lbl = lv_label_create(root);
    lv_label_set_text(s_st.qr_url_lbl, "http://--/setup");
    lv_label_set_long_mode(s_st.qr_url_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_st.qr_url_lbl, 310);
    lv_obj_set_style_text_align(s_st.qr_url_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_st.qr_url_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.qr_url_lbl, orb_color_hex(SET_CYAN_HEX), 0);
    lv_obj_set_pos(s_st.qr_url_lbl, (ORB_SCREEN_W - 310) / 2, 290);

    s_st.qr_status_lbl = lv_label_create(root);
    lv_label_set_text(s_st.qr_status_lbl,
                      is_ota_upload ? "扫码选择固件或字库上传" : "手机扫码填写 MOSS API Key");
    lv_label_set_long_mode(s_st.qr_status_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_st.qr_status_lbl, 316);
    lv_obj_set_style_text_align(s_st.qr_status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_st.qr_status_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.qr_status_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_pos(s_st.qr_status_lbl, (ORB_SCREEN_W - 316) / 2, 326);

    if (!s_st.onboarding) {
        create_bottom_hint(root, "右滑返回");
    } else {
        create_bottom_hint(root, "配置完成后自动进入主页");
    }
}

static void build_sub_hold_confirm(lv_obj_t *root, bool is_factory)
{
    s_st.hold_duration_ms = is_factory ? HOLD_FACTORY_MS : HOLD_ERASE_KEY_MS;
    s_st.hold_active      = false;
    s_st.hold_done        = false;

    create_top_pill(root, is_factory ? "恢复出厂" : "擦除 Key", SET_WARN_HEX, 146);

    lv_obj_t *desc = lv_label_create(root);
    lv_label_set_text(desc, is_factory ? "清除 Key、Wi-Fi、挂画与设置"
                                       : "清除本地 Key 并断开云连接");
    lv_obj_set_style_text_font(desc, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(desc, orb_color_hex(SET_SILVER_HEX), 0);
    lv_obj_set_width(desc, 320);
    lv_obj_set_style_text_align(desc, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(desc, (ORB_SCREEN_W - 320) / 2, 84);

    s_st.hold_arc = lv_arc_create(root);
    orb_theme_style_clean(s_st.hold_arc);
    lv_obj_set_size(s_st.hold_arc, 198, 198);
    lv_obj_set_pos(s_st.hold_arc, (ORB_SCREEN_W - 198) / 2, 134);
    lv_arc_set_rotation(s_st.hold_arc, 270);
    lv_arc_set_bg_angles(s_st.hold_arc, 0, 360);
    lv_arc_set_range(s_st.hold_arc, 0, 100);
    lv_arc_set_value(s_st.hold_arc, 0);
    lv_obj_remove_style(s_st.hold_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_st.hold_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_st.hold_arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_st.hold_arc, orb_color_hex(0x2B141B), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_st.hold_arc, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_st.hold_arc, orb_color_hex(SET_WARN_HEX), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_st.hold_arc, true, LV_PART_INDICATOR);

    s_st.hold_btn = lv_obj_create(root);
    orb_theme_style_clean(s_st.hold_btn);
    lv_obj_set_size(s_st.hold_btn, 160, 160);
    lv_obj_set_pos(s_st.hold_btn, (ORB_SCREEN_W - 160) / 2, 153);
    lv_obj_set_style_radius(s_st.hold_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_st.hold_btn, orb_color_hex(0x241016), 0);
    lv_obj_set_style_bg_opa(s_st.hold_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_st.hold_btn, 1, 0);
    lv_obj_set_style_border_color(s_st.hold_btn, orb_color_hex(SET_WARN_HEX), 0);
    lv_obj_set_style_border_opa(s_st.hold_btn, LV_OPA_50, 0);
    lv_obj_add_flag(s_st.hold_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_st.hold_btn, hold_btn_event_cb, LV_EVENT_ALL, NULL);

    s_st.hold_pct_lbl = lv_label_create(s_st.hold_btn);
    lv_label_set_text(s_st.hold_pct_lbl, is_factory ? "长按 2 秒" : "长按 1.5 秒");
    lv_obj_set_style_text_font(s_st.hold_pct_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.hold_pct_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_center(s_st.hold_pct_lbl);

    s_st.hold_hint_lbl = lv_label_create(root);
    lv_label_set_text(s_st.hold_hint_lbl,
                      is_factory ? "确认后自动重启 · 右滑返回" : "松手取消 · 右滑返回");
    lv_obj_set_style_text_font(s_st.hold_hint_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.hold_hint_lbl, orb_color_hex(SET_SLATE_HEX), 0);
    lv_obj_set_width(s_st.hold_hint_lbl, 300);
    lv_obj_set_style_text_align(s_st.hold_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_st.hold_hint_lbl, (ORB_SCREEN_W - 300) / 2, 360);
}

static void build_sub_screen_off(lv_obj_t *root)
{
    create_top_pill(root, "亮屏时间", SET_AMBER_HEX, 146);

    static const uint32_t kOpts[4] = {30, 60, 300, 0};
    static const char *kLabels[4]  = {"30 秒", "1 分钟", "5 分钟", "永不"};

    for (int i = 0; i < 4; i++) {
        lv_obj_t *row = lv_obj_create(root);
        orb_theme_style_clean(row);
        lv_obj_set_size(row, 286, 58);
        lv_obj_set_pos(row, (ORB_SCREEN_W - 286) / 2, 88 + i * 68);
        lv_obj_set_style_radius(row, 20, 0);
        lv_obj_set_style_bg_color(row, orb_color_hex(SET_CARD_BG_HEX), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, orb_color_hex(SET_CARD_BD_HEX), 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, timeout_select_cb, LV_EVENT_SHORT_CLICKED, (void *)(uintptr_t)kOpts[i]);
        s_st.timeout_rows[i] = row;

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text(lbl, kLabels[i]);
        lv_obj_set_style_text_font(lbl, ORB_FONT_BODY, 0);
        lv_obj_set_style_text_color(lbl, orb_color_hex(0xFFFFFF), 0);
        lv_obj_set_pos(lbl, 22, 16);

        lv_obj_t *dot = lv_obj_create(row);
        orb_theme_style_clean(dot);
        lv_obj_set_size(dot, 18, 18);
        lv_obj_set_pos(dot, 246, 20);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(dot, 2, 0);
        lv_obj_set_style_border_color(dot, orb_color_hex(SET_SLATE_HEX), 0);
        lv_obj_set_style_bg_color(dot, orb_color_hex(SET_CYAN_HEX), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_TRANSP, 0);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        s_st.timeout_dots[i] = dot;
    }

    create_bottom_hint(root, "右滑返回");
}

static void build_sub_brightness(lv_obj_t *root)
{
    create_top_pill(root, "亮度", SET_SILVER_HEX, 114);

    uint8_t cur = orb_power_get_brightness();

    s_st.bright_arc = lv_arc_create(root);
    orb_theme_style_clean(s_st.bright_arc);
    lv_obj_set_size(s_st.bright_arc, 276, 276);
    lv_obj_set_pos(s_st.bright_arc, (ORB_SCREEN_W - 276) / 2, 92);
    lv_arc_set_bg_angles(s_st.bright_arc, 135, 45);
    lv_arc_set_range(s_st.bright_arc, ORB_POWER_BRIGHTNESS_MIN, ORB_POWER_BRIGHTNESS_MAX);
    lv_arc_set_value(s_st.bright_arc, cur);
    lv_obj_set_style_arc_width(s_st.bright_arc, 18, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_st.bright_arc, orb_color_hex(0x1D222C), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(s_st.bright_arc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_st.bright_arc, 18, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_st.bright_arc, orb_color_hex(SET_SILVER_HEX), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_st.bright_arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_st.bright_arc, orb_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_st.bright_arc, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(s_st.bright_arc, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_st.bright_arc, 4, LV_PART_KNOB);
    lv_obj_add_event_cb(s_st.bright_arc, brightness_arc_event_cb, LV_EVENT_ALL, NULL);

    s_st.bright_val_lbl = lv_label_create(root);
    char buf[16];
    snprintf(buf, sizeof(buf), "%u%%", (unsigned)cur);
    lv_label_set_text(s_st.bright_val_lbl, buf);
    lv_obj_set_style_text_font(s_st.bright_val_lbl, ORB_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(s_st.bright_val_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_width(s_st.bright_val_lbl, 210);
    lv_obj_set_style_text_align(s_st.bright_val_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_st.bright_val_lbl, (ORB_SCREEN_W - 210) / 2, 186);

    lv_obj_t *sub = lv_label_create(root);
    lv_label_set_text(sub, "20% - 100%");
    lv_obj_set_style_text_font(sub, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(sub, orb_color_hex(SET_SLATE_HEX), 0);
    lv_obj_set_width(sub, 160);
    lv_obj_set_style_text_align(sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(sub, (ORB_SCREEN_W - 160) / 2, 276);

    create_bottom_hint(root, "拖动圆弧 · 右滑返回");
}

static lv_obj_t *create_round_step_btn(lv_obj_t *parent, int32_t x, int32_t y,
                                       bool is_plus, int delta)
{
    lv_obj_t *btn = lv_obj_create(parent);
    orb_theme_style_clean(btn);
    lv_obj_set_size(btn, 68, 68);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, orb_color_hex(0x13202D), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, orb_color_hex(SET_CYAN_HEX), 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_60, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, volume_step_btn_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)delta);

    /* Crisp geometric bars so minus and plus have identical stroke weight and arm span */
    lv_obj_t *hbar = lv_obj_create(btn);
    orb_theme_style_clean(hbar);
    lv_obj_set_size(hbar, 22, 4);
    lv_obj_set_style_radius(hbar, 2, 0);
    lv_obj_set_style_bg_color(hbar, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(hbar, LV_OPA_COVER, 0);
    lv_obj_remove_flag(hbar, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_center(hbar);

    if (is_plus) {
        lv_obj_t *vbar = lv_obj_create(btn);
        orb_theme_style_clean(vbar);
        lv_obj_set_size(vbar, 4, 22);
        lv_obj_set_style_radius(vbar, 2, 0);
        lv_obj_set_style_bg_color(vbar, orb_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(vbar, LV_OPA_COVER, 0);
        lv_obj_remove_flag(vbar, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_center(vbar);
    }
    return btn;
}

static void build_sub_volume(lv_obj_t *root)
{
    create_top_pill(root, "音量", SET_CYAN_HEX, 114);

    uint8_t cur = orb_volume_get();
    s_st.vol_drag_step = cur;

    s_st.vol_arc = lv_arc_create(root);
    orb_theme_style_clean(s_st.vol_arc);
    lv_obj_set_size(s_st.vol_arc, 252, 252);
    lv_obj_set_pos(s_st.vol_arc, (ORB_SCREEN_W - 252) / 2, 82);
    lv_arc_set_bg_angles(s_st.vol_arc, 150, 30);
    /* 0..10 native steps = 0%..100% in 10% increments, so dragging snaps cleanly per notch */
    lv_arc_set_range(s_st.vol_arc, 0, (int32_t)(ORB_VOLUME_MAX / ORB_VOLUME_STEP));
    lv_arc_set_change_rate(s_st.vol_arc, 3600);
    lv_arc_set_value(s_st.vol_arc, (int32_t)(cur / ORB_VOLUME_STEP));
    lv_obj_set_ext_click_area(s_st.vol_arc, 16);
    lv_obj_set_style_arc_width(s_st.vol_arc, 18, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_st.vol_arc, orb_color_hex(0x1D222C), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(s_st.vol_arc, true, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_st.vol_arc, 18, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_st.vol_arc, orb_color_hex(SET_CYAN_HEX), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_st.vol_arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_st.vol_arc, orb_color_hex(0xFFFFFF), LV_PART_KNOB);
    lv_obj_set_style_bg_opa(s_st.vol_arc, LV_OPA_COVER, LV_PART_KNOB);
    lv_obj_set_style_radius(s_st.vol_arc, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_st.vol_arc, 4, LV_PART_KNOB);
    lv_obj_add_event_cb(s_st.vol_arc, volume_arc_event_cb, LV_EVENT_ALL, NULL);

    s_st.vol_val_lbl = lv_label_create(root);
    lv_label_set_text(s_st.vol_val_lbl, "70%");
    lv_obj_set_style_text_font(s_st.vol_val_lbl, ORB_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(s_st.vol_val_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_width(s_st.vol_val_lbl, 200);
    lv_obj_set_style_text_align(s_st.vol_val_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_st.vol_val_lbl, (ORB_SCREEN_W - 200) / 2, 166);

    s_st.vol_sub_lbl = lv_label_create(root);
    lv_label_set_text(s_st.vol_sub_lbl, "0% 为静音");
    lv_obj_set_style_text_font(s_st.vol_sub_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.vol_sub_lbl, orb_color_hex(SET_SLATE_HEX), 0);
    lv_obj_set_width(s_st.vol_sub_lbl, 180);
    lv_obj_set_style_text_align(s_st.vol_sub_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_st.vol_sub_lbl, (ORB_SCREEN_W - 180) / 2, 248);

    s_st.vol_minus_btn = create_round_step_btn(root, 126, 312, false, -(int)ORB_VOLUME_STEP);
    s_st.vol_plus_btn  = create_round_step_btn(root, 272, 312, true,   (int)ORB_VOLUME_STEP);

    create_bottom_hint(root, "拖动圆弧或 -/+ · 右滑返回");
}

static void build_sub_sound(lv_obj_t *root)
{
    create_top_pill(root, "提示音", SET_SUCCESS_HEX, 130);

    static const char *kTitles[2] = {"开启", "关闭"};
    static const char *kDescs[2]  = {"按键与状态微提示音", "仅保留视觉微动效"};

    for (int i = 0; i < 2; i++) {
        lv_obj_t *row = lv_obj_create(root);
        orb_theme_style_clean(row);
        lv_obj_set_size(row, 290, 82);
        lv_obj_set_pos(row, (ORB_SCREEN_W - 290) / 2, 134 + i * 98);
        lv_obj_set_style_radius(row, 22, 0);
        lv_obj_set_style_bg_color(row, orb_color_hex(SET_CARD_BG_HEX), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_border_color(row, orb_color_hex(SET_CARD_BD_HEX), 0);
        lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(row, sound_select_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);
        s_st.sound_rows[i] = row;

        lv_obj_t *t = lv_label_create(row);
        lv_label_set_text(t, kTitles[i]);
        lv_obj_set_style_text_font(t, ORB_FONT_BODY, 0);
        lv_obj_set_style_text_color(t, orb_color_hex(0xFFFFFF), 0);
        lv_obj_set_pos(t, 22, 15);

        lv_obj_t *d = lv_label_create(row);
        lv_label_set_text(d, kDescs[i]);
        lv_obj_set_style_text_font(d, ORB_FONT_BODY, 0);
        lv_obj_set_style_text_color(d, orb_color_hex(SET_SLATE_HEX), 0);
        lv_obj_set_pos(d, 22, 44);

        lv_obj_t *dot = lv_obj_create(row);
        orb_theme_style_clean(dot);
        lv_obj_set_size(dot, 18, 18);
        lv_obj_set_pos(dot, 250, 32);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(dot, 2, 0);
        lv_obj_set_style_border_color(dot, orb_color_hex(SET_SLATE_HEX), 0);
        lv_obj_set_style_bg_color(dot, orb_color_hex(SET_SUCCESS_HEX), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_TRANSP, 0);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        s_st.sound_dots[i] = dot;
    }

    create_bottom_hint(root, "右滑返回");
}

static lv_obj_t *create_inline_pill_btn(lv_obj_t *parent, int32_t x, int32_t y, int32_t w, int32_t h,
                                        const char *txt, uint32_t bg_hex, uint32_t bd_hex, uint32_t txt_hex,
                                        lv_event_cb_t cb, lv_obj_t **out_lbl)
{
    lv_obj_t *btn = lv_obj_create(parent);
    orb_theme_style_clean(btn);
    lv_obj_set_size(btn, w, h);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_style_radius(btn, ORB_RADIUS_PILL, 0);
    lv_obj_set_style_bg_color(btn, orb_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_border_color(btn, orb_color_hex(bd_hex), 0);
    lv_obj_set_style_border_opa(btn, LV_OPA_70, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    if (cb) {
        lv_obj_add_event_cb(btn, cb, LV_EVENT_SHORT_CLICKED, NULL);
    }

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, txt);
    lv_obj_set_style_text_font(lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(lbl, orb_color_hex(txt_hex), 0);
    lv_obj_center(lbl);
    if (out_lbl) *out_lbl = lbl;
    return btn;
}

static void build_sub_imu_cal(lv_obj_t *root)
{
    create_top_pill(root, "陀螺仪校准", SET_CYAN_HEX, 166);

    s_st.imu_cal_arc = lv_arc_create(root);
    orb_theme_style_clean(s_st.imu_cal_arc);
    lv_obj_set_size(s_st.imu_cal_arc, 178, 178);
    lv_obj_set_pos(s_st.imu_cal_arc, (ORB_SCREEN_W - 178) / 2, 82);
    lv_arc_set_rotation(s_st.imu_cal_arc, 270);
    lv_arc_set_bg_angles(s_st.imu_cal_arc, 0, 360);
    lv_arc_set_range(s_st.imu_cal_arc, 0, 100);
    lv_arc_set_value(s_st.imu_cal_arc, 0);
    lv_obj_remove_style(s_st.imu_cal_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_st.imu_cal_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_st.imu_cal_arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_st.imu_cal_arc, orb_color_hex(0x1B2230), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_st.imu_cal_arc, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_st.imu_cal_arc, orb_color_hex(SET_CYAN_HEX), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_st.imu_cal_arc, true, LV_PART_INDICATOR);

    s_st.imu_cal_center_lbl = lv_label_create(s_st.imu_cal_arc);
    lv_label_set_text(s_st.imu_cal_center_lbl, "平放");
    lv_obj_set_style_text_font(s_st.imu_cal_center_lbl, ORB_FONT_TITLE, 0);
    lv_obj_set_style_text_color(s_st.imu_cal_center_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_center(s_st.imu_cal_center_lbl);

    s_st.imu_cal_guide_lbl = lv_label_create(root);
    lv_label_set_text(s_st.imu_cal_guide_lbl, "面朝上平放在桌面，保持不动");
    lv_obj_set_style_text_font(s_st.imu_cal_guide_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.imu_cal_guide_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_width(s_st.imu_cal_guide_lbl, 336);
    lv_obj_set_style_text_align(s_st.imu_cal_guide_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_st.imu_cal_guide_lbl, (ORB_SCREEN_W - 336) / 2, 272);

    s_st.imu_cal_status_lbl = lv_label_create(root);
    lv_label_set_text(s_st.imu_cal_status_lbl, "当前: 默认");
    lv_obj_set_style_text_font(s_st.imu_cal_status_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.imu_cal_status_lbl, orb_color_hex(SET_SLATE_HEX), 0);
    lv_obj_set_width(s_st.imu_cal_status_lbl, 310);
    lv_obj_set_style_text_align(s_st.imu_cal_status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_st.imu_cal_status_lbl, (ORB_SCREEN_W - 310) / 2, 302);

    s_st.imu_cal_start_btn = create_inline_pill_btn(
        root, 81, 338, 146, 48, "开始校准",
        0x0E2436, SET_CYAN_HEX, SET_CYAN_HEX,
        imu_cal_start_cb, &s_st.imu_cal_start_lbl);

    s_st.imu_cal_reset_btn = create_inline_pill_btn(
        root, 239, 338, 146, 48, "恢复默认",
        SET_CARD_BG_HEX, SET_CARD_BD_HEX, SET_SILVER_HEX,
        imu_cal_reset_cb, NULL);

    s_st.imu_cal_hint_lbl = lv_label_create(root);
    lv_label_set_text(s_st.imu_cal_hint_lbl, "右滑返回");
    lv_obj_set_style_text_font(s_st.imu_cal_hint_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.imu_cal_hint_lbl, orb_color_hex(SET_SLATE_HEX), 0);
    lv_obj_set_width(s_st.imu_cal_hint_lbl, 240);
    lv_obj_set_style_text_align(s_st.imu_cal_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_st.imu_cal_hint_lbl, (ORB_SCREEN_W - 240) / 2, 404);
}

static void build_sub_ota(lv_obj_t *root)
{
    create_top_pill(root, "固件升级", SET_CYAN_HEX, 146);

    lv_obj_t *card = lv_obj_create(root);
    orb_theme_style_clean(card);
    lv_obj_set_size(card, 296, 86);
    lv_obj_set_pos(card, (ORB_SCREEN_W - 296) / 2, 92);
    lv_obj_set_style_radius(card, 22, 0);
    lv_obj_set_style_bg_color(card, orb_color_hex(SET_CARD_BG_HEX), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, orb_color_hex(SET_CARD_BD_HEX), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);

    s_st.ota_ver_lbl = lv_label_create(card);
    lv_label_set_text(s_st.ota_ver_lbl, "当前版本 --");
    lv_label_set_long_mode(s_st.ota_ver_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_st.ota_ver_lbl, 260);
    lv_obj_set_style_text_align(s_st.ota_ver_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_st.ota_ver_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.ota_ver_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_pos(s_st.ota_ver_lbl, 18, 15);

    s_st.ota_slot_lbl = lv_label_create(card);
    lv_label_set_text(s_st.ota_slot_lbl, "运行分区 --");
    lv_obj_set_width(s_st.ota_slot_lbl, 260);
    lv_obj_set_style_text_align(s_st.ota_slot_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_st.ota_slot_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.ota_slot_lbl, orb_color_hex(SET_SLATE_HEX), 0);
    lv_obj_set_pos(s_st.ota_slot_lbl, 18, 46);

    create_action_btn(root, 204, 272, 58, "检查更新",
                      0x0E2436, SET_CYAN_HEX, SET_CYAN_HEX,
                      ota_open_online_cb, NULL, NULL);

    create_action_btn(root, 278, 272, 58, "网页上传固件",
                      SET_CARD_BG_HEX, SET_SILVER_HEX, 0xFFFFFF,
                      ota_open_upload_cb, NULL, NULL);

    create_bottom_hint(root, "右滑返回");
}

static void build_sub_ota_online(lv_obj_t *root)
{
    create_top_pill(root, "检查更新", SET_CYAN_HEX, 146);

    lv_obj_t *card = lv_obj_create(root);
    orb_theme_style_clean(card);
    lv_obj_set_size(card, 304, 132);
    lv_obj_set_pos(card, (ORB_SCREEN_W - 304) / 2, 114);
    lv_obj_set_style_radius(card, 22, 0);
    lv_obj_set_style_bg_color(card, orb_color_hex(SET_CARD_BG_HEX), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, orb_color_hex(SET_CARD_BD_HEX), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);

    s_st.ota_chk_status_lbl = lv_label_create(card);
    lv_label_set_text(s_st.ota_chk_status_lbl, "正在检查更新...");
    lv_obj_set_width(s_st.ota_chk_status_lbl, 268);
    lv_obj_set_style_text_align(s_st.ota_chk_status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_st.ota_chk_status_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.ota_chk_status_lbl, orb_color_hex(SET_SILVER_HEX), 0);
    lv_obj_set_pos(s_st.ota_chk_status_lbl, 18, 24);

    s_st.ota_chk_detail_lbl = lv_label_create(card);
    lv_label_set_text(s_st.ota_chk_detail_lbl, "正在读取版本清单");
    lv_label_set_long_mode(s_st.ota_chk_detail_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_st.ota_chk_detail_lbl, 268);
    lv_obj_set_style_text_align(s_st.ota_chk_detail_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_st.ota_chk_detail_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_st.ota_chk_detail_lbl, orb_color_hex(SET_SLATE_HEX), 0);
    lv_obj_set_pos(s_st.ota_chk_detail_lbl, 18, 62);

    s_st.ota_chk_action_btn = create_action_btn(root, 276, 256, 56, "重新检查",
                                                0x0E2436, SET_CYAN_HEX, SET_CYAN_HEX,
                                                ota_online_action_cb, NULL,
                                                &s_st.ota_chk_action_lbl);
    lv_obj_add_flag(s_st.ota_chk_action_btn, LV_OBJ_FLAG_HIDDEN);

    create_bottom_hint(root, "右滑返回");
}

/* ============================================================================
 * Dynamic Refresh & Page Routing
 * ============================================================================ */

static void refresh_subpage_dynamic(void)
{
    if (!s_st.active || s_st.page == ORB_SETTINGS_PAGE_LIST) return;

    orb_net_status_t net;
    orb_net_get_status(&net);

    if (s_st.page == ORB_SETTINGS_PAGE_WIFI) {
        if (s_st.wifi_status_lbl) {
            if (net.state == ORB_WIFI_CONNECTED) {
                lv_label_set_text(s_st.wifi_status_lbl, "已连接");
                lv_obj_set_style_text_color(s_st.wifi_status_lbl, orb_color_hex(SET_SUCCESS_HEX), 0);
            } else if (net.state == ORB_WIFI_CONNECTING) {
                lv_label_set_text(s_st.wifi_status_lbl, "连接中");
                lv_obj_set_style_text_color(s_st.wifi_status_lbl, orb_color_hex(SET_CYAN_HEX), 0);
            } else {
                lv_label_set_text(s_st.wifi_status_lbl, "未连接");
                lv_obj_set_style_text_color(s_st.wifi_status_lbl, orb_color_hex(SET_AMBER_HEX), 0);
            }
        }
        if (s_st.wifi_ssid_lbl) lv_label_set_text(s_st.wifi_ssid_lbl, net.ssid[0] ? net.ssid : "--");
        if (s_st.wifi_ip_lbl) {
            lv_label_set_text(s_st.wifi_ip_lbl, net.ip[0] ? net.ip : "--");
            lv_obj_set_style_text_color(s_st.wifi_ip_lbl, orb_color_hex(SET_CYAN_HEX), 0);
        }
    } else if (s_st.page == ORB_SETTINGS_PAGE_API_KEY) {
        char masked[24] = "";
        bool has_key = false;
        get_masked_key_display(masked, sizeof(masked), &has_key);
        if (s_st.key_state_lbl) {
            lv_label_set_text(s_st.key_state_lbl, has_key ? "已设置" : "未设置");
            lv_obj_set_style_text_color(s_st.key_state_lbl,
                                        orb_color_hex(has_key ? SET_SUCCESS_HEX : SET_AMBER_HEX), 0);
        }
        if (s_st.key_val_lbl) {
            if (has_key) {
                char buf[48];
                snprintf(buf, sizeof(buf), "MOSS Key %s", masked);
                lv_label_set_text(s_st.key_val_lbl, buf);
                lv_obj_set_style_text_color(s_st.key_val_lbl, orb_color_hex(0xFFFFFF), 0);
            } else {
                lv_label_set_text(s_st.key_val_lbl, "请扫码填写 MOSS API Key");
                lv_obj_set_style_text_color(s_st.key_val_lbl, orb_color_hex(SET_SLATE_HEX), 0);
            }
        }
        if (s_st.key_erase_btn) {
            lv_obj_set_style_opa(s_st.key_erase_btn, has_key ? LV_OPA_COVER : LV_OPA_30, 0);
            if (has_key) lv_obj_add_flag(s_st.key_erase_btn, LV_OBJ_FLAG_CLICKABLE);
            else         lv_obj_remove_flag(s_st.key_erase_btn, LV_OBJ_FLAG_CLICKABLE);
        }
    } else if (s_st.page == ORB_SETTINGS_PAGE_API_KEY_QR ||
               s_st.page == ORB_SETTINGS_PAGE_OTA_UPLOAD_QR) {
        char url[192] = "";
        orb_sys_get_setup_url(url, sizeof(url));
        bool ready = (url[0] != '\0');
        if (s_st.qr_card) {
            if (ready) lv_obj_remove_flag(s_st.qr_card, LV_OBJ_FLAG_HIDDEN);
            else       lv_obj_add_flag(s_st.qr_card, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_st.qr_wait_arc) {
            if (ready) lv_obj_add_flag(s_st.qr_wait_arc, LV_OBJ_FLAG_HIDDEN);
            else       lv_obj_remove_flag(s_st.qr_wait_arc, LV_OBJ_FLAG_HIDDEN);
        }
        if (ready) {
            if (strcmp(s_st.last_qr_url, url) != 0) {
#if LV_USE_QRCODE
                if (s_st.qr_obj) {
                    lv_qrcode_update(s_st.qr_obj, url, (uint32_t)strlen(url));
                }
#endif
                snprintf(s_st.last_qr_url, sizeof(s_st.last_qr_url), "%s", url);
            }
            if (s_st.qr_url_lbl) {
                char short_url[96];
                if (net.ip[0]) snprintf(short_url, sizeof(short_url), "http://%s/setup", net.ip);
                else           snprintf(short_url, sizeof(short_url), "%.56s", url);
                lv_label_set_text(s_st.qr_url_lbl, short_url);
            }
        } else {
            if (s_st.qr_url_lbl) {
                lv_label_set_text(s_st.qr_url_lbl,
                                  net.state == ORB_WIFI_CONNECTING ? "正在连接 Wi-Fi..." : "未连接 Wi-Fi");
            }
        }
    } else if (s_st.page == ORB_SETTINGS_PAGE_SCREEN_OFF) {
        static const uint32_t kOpts[4] = {30, 60, 300, 0};
        uint32_t cur = orb_power_get_screen_off_s();
        for (int i = 0; i < 4; i++) {
            bool sel = (cur == kOpts[i]);
            if (s_st.timeout_rows[i]) {
                lv_obj_set_style_bg_color(s_st.timeout_rows[i],
                                          orb_color_hex(sel ? SET_CARD_SEL_BG_HEX : SET_CARD_BG_HEX), 0);
                lv_obj_set_style_border_color(s_st.timeout_rows[i],
                                              orb_color_hex(sel ? SET_CYAN_HEX : SET_CARD_BD_HEX), 0);
            }
            if (s_st.timeout_dots[i]) {
                lv_obj_set_style_bg_opa(s_st.timeout_dots[i], sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
                lv_obj_set_style_border_color(s_st.timeout_dots[i],
                                              orb_color_hex(sel ? SET_CYAN_HEX : SET_SLATE_HEX), 0);
            }
        }
    } else if (s_st.page == ORB_SETTINGS_PAGE_VOLUME) {
        uint8_t cur = orb_volume_get();
        if (s_st.vol_arc && !s_st.arc_dragging) {
            lv_arc_set_value(s_st.vol_arc, (int32_t)(cur / ORB_VOLUME_STEP));
        }
        if (s_st.vol_val_lbl) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%u%%", (unsigned)cur);
            lv_label_set_text(s_st.vol_val_lbl, buf);
            lv_obj_set_style_text_color(s_st.vol_val_lbl,
                                        orb_color_hex(cur == 0u ? SET_SLATE_HEX : 0xFFFFFF), 0);
        }
        if (s_st.vol_sub_lbl) {
            lv_label_set_text(s_st.vol_sub_lbl, cur == 0u ? "已静音" : "0% 为静音");
            lv_obj_set_style_text_color(s_st.vol_sub_lbl,
                                        orb_color_hex(cur == 0u ? SET_AMBER_HEX : SET_SLATE_HEX), 0);
        }
        if (s_st.vol_minus_btn) {
            lv_obj_set_style_opa(s_st.vol_minus_btn, cur > ORB_VOLUME_MIN ? LV_OPA_COVER : LV_OPA_30, 0);
        }
        if (s_st.vol_plus_btn) {
            lv_obj_set_style_opa(s_st.vol_plus_btn, cur < ORB_VOLUME_MAX ? LV_OPA_COVER : LV_OPA_30, 0);
        }
    } else if (s_st.page == ORB_SETTINGS_PAGE_SOUND) {
        bool muted = orb_feedback_is_muted();
        for (int i = 0; i < 2; i++) {
            bool sel = (i == 0 ? !muted : muted);
            if (s_st.sound_rows[i]) {
                lv_obj_set_style_bg_color(s_st.sound_rows[i],
                                          orb_color_hex(sel ? 0x102421 : SET_CARD_BG_HEX), 0);
                lv_obj_set_style_border_color(s_st.sound_rows[i],
                                              orb_color_hex(sel ? SET_SUCCESS_HEX : SET_CARD_BD_HEX), 0);
            }
            if (s_st.sound_dots[i]) {
                lv_obj_set_style_bg_opa(s_st.sound_dots[i], sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
                lv_obj_set_style_border_color(s_st.sound_dots[i],
                                              orb_color_hex(sel ? SET_SUCCESS_HEX : SET_SLATE_HEX), 0);
            }
        }
    } else if (s_st.page == ORB_SETTINGS_PAGE_IMU_CAL) {
        orb_imu_cal_data_t cal;
        orb_imu_cal_get(&cal);
        bool running = (s_st.imu_cal_state == IMU_CAL_UI_COUNTDOWN ||
                        s_st.imu_cal_state == IMU_CAL_UI_SAMPLING);

        if (s_st.imu_cal_start_btn) {
            if (running) lv_obj_add_flag(s_st.imu_cal_start_btn, LV_OBJ_FLAG_HIDDEN);
            else         lv_obj_remove_flag(s_st.imu_cal_start_btn, LV_OBJ_FLAG_HIDDEN);
        }
        if (s_st.imu_cal_reset_btn) {
            if (running) {
                lv_obj_add_flag(s_st.imu_cal_reset_btn, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_remove_flag(s_st.imu_cal_reset_btn, LV_OBJ_FLAG_HIDDEN);
                lv_obj_set_style_opa(s_st.imu_cal_reset_btn, cal.calibrated ? LV_OPA_COVER : LV_OPA_30, 0);
                if (cal.calibrated) lv_obj_add_flag(s_st.imu_cal_reset_btn, LV_OBJ_FLAG_CLICKABLE);
                else                lv_obj_remove_flag(s_st.imu_cal_reset_btn, LV_OBJ_FLAG_CLICKABLE);
            }
        }
        if (s_st.imu_cal_start_lbl) {
            lv_label_set_text(s_st.imu_cal_start_lbl,
                              (s_st.imu_cal_state == IMU_CAL_UI_DONE || s_st.imu_cal_state == IMU_CAL_UI_ERROR || cal.calibrated)
                              ? "重新校准" : "开始校准");
        }
        if (s_st.imu_cal_hint_lbl) {
            lv_label_set_text(s_st.imu_cal_hint_lbl, running ? "校准中，请勿移动" : "右滑返回");
        }

        if (s_st.imu_cal_state == IMU_CAL_UI_IDLE) {
            if (s_st.imu_cal_arc) {
                lv_arc_set_value(s_st.imu_cal_arc, cal.calibrated ? 100 : 0);
                lv_obj_set_style_arc_color(s_st.imu_cal_arc,
                                           orb_color_hex(cal.calibrated ? SET_SUCCESS_HEX : SET_CYAN_HEX),
                                           LV_PART_INDICATOR);
            }
            if (s_st.imu_cal_center_lbl) {
                lv_obj_set_style_text_font(s_st.imu_cal_center_lbl, ORB_FONT_TITLE, 0);
                lv_label_set_text(s_st.imu_cal_center_lbl, cal.calibrated ? "已校准" : "平放");
                lv_obj_set_style_text_color(s_st.imu_cal_center_lbl,
                                            orb_color_hex(cal.calibrated ? SET_SUCCESS_HEX : 0xFFFFFF), 0);
            }
            if (s_st.imu_cal_guide_lbl) {
                lv_label_set_text(s_st.imu_cal_guide_lbl, "面朝上平放在桌面，保持不动");
                lv_obj_set_style_text_color(s_st.imu_cal_guide_lbl, orb_color_hex(0xFFFFFF), 0);
            }
            if (s_st.imu_cal_status_lbl) {
                if (cal.calibrated) {
                    char sbuf[64];
                    snprintf(sbuf, sizeof(sbuf), "零偏 Z %+.3fg · G %+.1f/%+.1f",
                             cal.az_off, cal.gx_off, cal.gy_off);
                    lv_label_set_text(s_st.imu_cal_status_lbl, sbuf);
                    lv_obj_set_style_text_color(s_st.imu_cal_status_lbl, orb_color_hex(SET_SUCCESS_HEX), 0);
                } else {
                    lv_label_set_text(s_st.imu_cal_status_lbl, "当前: 默认");
                    lv_obj_set_style_text_color(s_st.imu_cal_status_lbl, orb_color_hex(SET_SLATE_HEX), 0);
                }
            }
        } else if (s_st.imu_cal_state == IMU_CAL_UI_DONE) {
            if (s_st.imu_cal_arc) {
                lv_arc_set_value(s_st.imu_cal_arc, 100);
                lv_obj_set_style_arc_color(s_st.imu_cal_arc, orb_color_hex(SET_SUCCESS_HEX), LV_PART_INDICATOR);
            }
            if (s_st.imu_cal_center_lbl) {
                lv_obj_set_style_text_font(s_st.imu_cal_center_lbl, ORB_FONT_TITLE, 0);
                lv_label_set_text(s_st.imu_cal_center_lbl, "完成");
                lv_obj_set_style_text_color(s_st.imu_cal_center_lbl, orb_color_hex(SET_SUCCESS_HEX), 0);
            }
            if (s_st.imu_cal_guide_lbl) {
                lv_label_set_text(s_st.imu_cal_guide_lbl, "校准成功，已保存偏移");
                lv_obj_set_style_text_color(s_st.imu_cal_guide_lbl, orb_color_hex(SET_SUCCESS_HEX), 0);
            }
            if (s_st.imu_cal_status_lbl) {
                char sbuf[64];
                snprintf(sbuf, sizeof(sbuf), "零偏 Z %+.3fg · G %+.1f/%+.1f",
                         cal.az_off, cal.gx_off, cal.gy_off);
                lv_label_set_text(s_st.imu_cal_status_lbl, sbuf);
                lv_obj_set_style_text_color(s_st.imu_cal_status_lbl, orb_color_hex(SET_SILVER_HEX), 0);
            }
        } else if (s_st.imu_cal_state == IMU_CAL_UI_ERROR) {
            if (s_st.imu_cal_arc) {
                lv_arc_set_value(s_st.imu_cal_arc, 100);
                lv_obj_set_style_arc_color(s_st.imu_cal_arc, orb_color_hex(SET_WARN_HEX), LV_PART_INDICATOR);
            }
            if (s_st.imu_cal_center_lbl) {
                lv_obj_set_style_text_font(s_st.imu_cal_center_lbl, ORB_FONT_TITLE, 0);
                lv_label_set_text(s_st.imu_cal_center_lbl, "重试");
                lv_obj_set_style_text_color(s_st.imu_cal_center_lbl, orb_color_hex(SET_WARN_HEX), 0);
            }
            if (s_st.imu_cal_guide_lbl) {
                lv_label_set_text(s_st.imu_cal_guide_lbl, orb_imu_cal_err_text(s_st.imu_cal_last_err));
                lv_obj_set_style_text_color(s_st.imu_cal_guide_lbl, orb_color_hex(SET_WARN_HEX), 0);
            }
            if (s_st.imu_cal_status_lbl) {
                lv_label_set_text(s_st.imu_cal_status_lbl, "面朝上平放在桌面，保持不动");
                lv_obj_set_style_text_color(s_st.imu_cal_status_lbl, orb_color_hex(SET_SLATE_HEX), 0);
            }
        }
    } else if (s_st.page == ORB_SETTINGS_PAGE_OTA) {
        orb_ota_status_t ost;
        orb_ota_get_status(&ost);
        if (s_st.ota_ver_lbl) {
            char vbuf[64];
            snprintf(vbuf, sizeof(vbuf), "版本 %s", ost.running_version[0] ? ost.running_version : "dev");
            lv_label_set_text(s_st.ota_ver_lbl, vbuf);
        }
        if (s_st.ota_slot_lbl) {
            char sbuf[64];
            snprintf(sbuf, sizeof(sbuf), "槽位 %s · 字库 v%u",
                     ost.running_slot[0] ? ost.running_slot : "ota_0",
                     (unsigned)ost.assets_version);
            lv_label_set_text(s_st.ota_slot_lbl, sbuf);
        }
    }
}

static orb_settings_page_t parent_page_of(orb_settings_page_t p)
{
    switch (p) {
        case ORB_SETTINGS_PAGE_API_KEY_QR:
        case ORB_SETTINGS_PAGE_API_KEY_ERASE:
            return ORB_SETTINGS_PAGE_API_KEY;
        case ORB_SETTINGS_PAGE_OTA_ONLINE:
        case ORB_SETTINGS_PAGE_OTA_UPLOAD_QR:
            return ORB_SETTINGS_PAGE_OTA;
        default:
            return ORB_SETTINGS_PAGE_LIST;
    }
}

static void show_page(orb_settings_page_t page)
{
    if (!s_st.active || !s_st.parent) return;

    imu_cal_cancel_active();
    orb_volume_commit();

    s_st.page           = page;
    s_st.sw_dragging    = false;
    s_st.sw_offset_x    = 0;
    s_st.key_ok_back_ms = 0;

    if (s_st.sub_root) {
        lv_obj_t *old = s_st.sub_root;
        s_st.sub_root = NULL;
        lv_obj_add_flag(old, LV_OBJ_FLAG_HIDDEN);
        lv_obj_delete_async(old);
    }
    clear_subpage_pointers();

    if (page == ORB_SETTINGS_PAGE_LIST) {
        if (s_st.list_cont) lv_obj_remove_flag(s_st.list_cont, LV_OBJ_FLAG_HIDDEN);
        orb_app_set_back_gesture_enabled(!s_st.onboarding);
        refresh_list_values();
        return;
    }

    if (s_st.list_cont) lv_obj_add_flag(s_st.list_cont, LV_OBJ_FLAG_HIDDEN);
    orb_app_set_back_gesture_enabled(false);

    s_st.sub_root = lv_obj_create(s_st.parent);
    orb_theme_style_screen(s_st.sub_root);
    lv_obj_remove_flag(s_st.sub_root, LV_OBJ_FLAG_SCROLL_CHAIN);

    switch (page) {
        case ORB_SETTINGS_PAGE_WIFI:          build_sub_wifi(s_st.sub_root); break;
        case ORB_SETTINGS_PAGE_API_KEY:       build_sub_api_key(s_st.sub_root); break;
        case ORB_SETTINGS_PAGE_API_KEY_QR:    build_sub_qr_page(s_st.sub_root, false); break;
        case ORB_SETTINGS_PAGE_API_KEY_ERASE: build_sub_hold_confirm(s_st.sub_root, false); break;
        case ORB_SETTINGS_PAGE_SCREEN_OFF:    build_sub_screen_off(s_st.sub_root); break;
        case ORB_SETTINGS_PAGE_BRIGHTNESS:    build_sub_brightness(s_st.sub_root); break;
        case ORB_SETTINGS_PAGE_VOLUME:        build_sub_volume(s_st.sub_root); break;
        case ORB_SETTINGS_PAGE_SOUND:         build_sub_sound(s_st.sub_root); break;
        case ORB_SETTINGS_PAGE_IMU_CAL:       build_sub_imu_cal(s_st.sub_root); break;
        case ORB_SETTINGS_PAGE_OTA:           build_sub_ota(s_st.sub_root); break;
        case ORB_SETTINGS_PAGE_OTA_ONLINE:    build_sub_ota_online(s_st.sub_root); break;
        case ORB_SETTINGS_PAGE_OTA_UPLOAD_QR: build_sub_qr_page(s_st.sub_root, true); break;
        case ORB_SETTINGS_PAGE_FACTORY_RESET: build_sub_hold_confirm(s_st.sub_root, true); break;
        default: break;
    }

    refresh_subpage_dynamic();
}

/* ============================================================================
 * Subpage Right-Swipe Back & Hold-to-Confirm Tick
 * ============================================================================ */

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

static void tick_subpage_swipe_back(void)
{
    if (s_st.page == ORB_SETTINGS_PAGE_LIST || !s_st.sub_root) {
        s_st.sw_was_pressed = false;
        s_st.sw_dragging    = false;
        return;
    }
    if (s_st.onboarding) {
        /* During first-use onboarding, stay on the required setup step */
        return;
    }
    if (s_st.hold_active || s_st.arc_dragging ||
        s_st.imu_cal_state == IMU_CAL_UI_COUNTDOWN ||
        s_st.imu_cal_state == IMU_CAL_UI_SAMPLING) {
        s_st.sw_dragging = false;
        return;
    }

    lv_indev_t *indev = find_pointer_indev();
    if (!indev) return;

    bool pressed = (lv_indev_get_state(indev) == LV_INDEV_STATE_PRESSED);
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (pressed && !s_st.sw_was_pressed) {
        s_st.sw_was_pressed = true;
        s_st.sw_dragging    = false;
        s_st.sw_from_edge   = (pt.x <= ORB_GESTURE_BACK_EDGE_X);
        s_st.sw_x0          = pt.x;
        s_st.sw_y0          = pt.y;
        s_st.sw_offset_x    = 0;
    } else if (pressed && s_st.sw_was_pressed) {
        int32_t dx = pt.x - s_st.sw_x0;
        int32_t dy = pt.y - s_st.sw_y0;

        /* On Brightness & Volume arc pages, require left-edge start so circular drag never conflicts */
        bool allow_mid = (s_st.page != ORB_SETTINGS_PAGE_BRIGHTNESS &&
                          s_st.page != ORB_SETTINGS_PAGE_VOLUME);
        if (!s_st.sw_dragging && dx > 0) {
            bool engage_edge = s_st.sw_from_edge &&
                               dx >= ORB_GESTURE_BACK_EDGE_ENGAGE &&
                               dx * 10 >= abs(dy) * 12;
            bool engage_mid  = allow_mid && !s_st.sw_from_edge &&
                               dx >= ORB_GESTURE_BACK_MID_ENGAGE &&
                               dx * 10 >= abs(dy) * 16;
            if (engage_edge || engage_mid) {
                s_st.sw_dragging = true;
                lv_indev_reset(indev, NULL);
            }
        }
        if (s_st.sw_dragging) {
            s_st.sw_offset_x = dx > 0 ? dx : 0;
            lv_obj_set_x(s_st.sub_root, s_st.sw_offset_x);
        }
    } else if (!pressed && s_st.sw_was_pressed) {
        s_st.sw_was_pressed = false;
        if (s_st.sw_dragging) {
            s_st.sw_dragging = false;
            int32_t thresh = s_st.sw_from_edge
                             ? ORB_GESTURE_BACK_EDGE_COMMIT
                             : ORB_GESTURE_BACK_MID_COMMIT;
            if (s_st.sw_offset_x >= thresh) {
                if (!orb_feedback_is_muted()) {
                    orb_platform_play_sound(ORB_SOUND_BACK);
                }
                show_page(parent_page_of(s_st.page));
            } else {
                lv_obj_set_x(s_st.sub_root, 0);
            }
            s_st.sw_offset_x = 0;
        }
    }
}

static void tick_hold_confirm(uint32_t now_ms)
{
    if (!s_st.hold_active || s_st.hold_done || s_st.hold_duration_ms == 0) return;

    uint32_t elapsed = now_ms - s_st.hold_start_ms;
    uint32_t pct = (elapsed * 100u) / s_st.hold_duration_ms;
    if (pct > 100u) pct = 100u;

    if (s_st.hold_arc) {
        lv_arc_set_value(s_st.hold_arc, (int32_t)pct);
    }
    if (s_st.hold_pct_lbl) {
        char buf[24];
        snprintf(buf, sizeof(buf), "%u%%", (unsigned)pct);
        lv_label_set_text(s_st.hold_pct_lbl, buf);
    }

    if (elapsed >= s_st.hold_duration_ms) {
        s_st.hold_active = false;
        s_st.hold_done   = true;
        orb_feedback(ORB_FB_WARN, s_st.hold_arc);

        if (s_st.page == ORB_SETTINGS_PAGE_API_KEY_ERASE) {
            disconnect_active_key_services();
            if (!orb_net_clear_api_key()) {
                s_st.hold_done   = false;
                s_st.hold_active = false;
                if (s_st.hold_arc) lv_arc_set_value(s_st.hold_arc, 0);
                if (s_st.hold_pct_lbl) lv_label_set_text(s_st.hold_pct_lbl, "长按 2 秒");
                if (s_st.hold_hint_lbl) {
                    lv_label_set_text(s_st.hold_hint_lbl, "清除失败，请重试");
                    lv_obj_set_style_text_color(s_st.hold_hint_lbl, orb_color_hex(SET_WARN_HEX), 0);
                }
                orb_feedback(ORB_FB_WARN, s_st.hold_arc);
                return;
            }
            orb_feedback(ORB_FB_SUCCESS, NULL);
            show_page(ORB_SETTINGS_PAGE_API_KEY);
            refresh_list_values();
        } else if (s_st.page == ORB_SETTINGS_PAGE_FACTORY_RESET) {
            perform_factory_reset();
        }
    }
}

/* ============================================================================
 * App Lifecycle Callbacks (`orb_app_desc_t`)
 * ============================================================================ */

static void settings_on_enter(lv_obj_t *parent)
{
    s_st.parent          = parent;
    s_st.active          = true;
    s_st.list_cont         = NULL;
    s_st.row_wifi_ssid_lbl = NULL;
    s_st.sub_root        = NULL;
    s_st.sw_was_pressed  = false;
    s_st.sw_dragging     = false;
    s_st.last_refresh_ms = 0;
    s_st.key_ok_back_ms  = 0;
    clear_subpage_pointers();

    build_list_view(parent);

    if (s_st.has_pending_enter_page) {
        orb_settings_page_t target = s_st.pending_enter_page;
        bool start_prov = s_st.pending_start_ble_prov;
        s_st.has_pending_enter_page = false;
        s_st.pending_start_ble_prov = false;
        show_page(target);
        if (start_prov) {
            orb_sys_prov_show(true);
        }
    } else {
        show_page(ORB_SETTINGS_PAGE_LIST);
    }
}

static void tick_imu_cal(uint32_t now_ms)
{
    if (s_st.page != ORB_SETTINGS_PAGE_IMU_CAL) return;

    if (s_st.imu_cal_state == IMU_CAL_UI_COUNTDOWN) {
        uint32_t elapsed = now_ms - s_st.imu_cal_phase_start_ms;
        if (elapsed >= IMU_CAL_COUNTDOWN_MS) {
            s_st.imu_cal_state          = IMU_CAL_UI_SAMPLING;
            s_st.imu_cal_phase_start_ms = now_ms;
            orb_imu_cal_collect_begin(&s_st.imu_cal_col);
            if (s_st.imu_cal_arc) {
                lv_arc_set_value(s_st.imu_cal_arc, 0);
                lv_obj_set_style_arc_color(s_st.imu_cal_arc, orb_color_hex(SET_SUCCESS_HEX), LV_PART_INDICATOR);
            }
            if (s_st.imu_cal_guide_lbl) {
                lv_label_set_text(s_st.imu_cal_guide_lbl, "正在采集，请保持静止");
                lv_obj_set_style_text_color(s_st.imu_cal_guide_lbl, orb_color_hex(SET_CYAN_HEX), 0);
            }
            if (s_st.imu_cal_status_lbl) {
                lv_label_set_text(s_st.imu_cal_status_lbl, "请勿触碰或移动设备");
                lv_obj_set_style_text_color(s_st.imu_cal_status_lbl, orb_color_hex(SET_SLATE_HEX), 0);
            }
            return;
        }
        uint32_t pct = (elapsed * 100u) / IMU_CAL_COUNTDOWN_MS;
        uint32_t remain_s = ((IMU_CAL_COUNTDOWN_MS - elapsed) + 999u) / 1000u;
        if (remain_s < 1u) remain_s = 1u;
        if (s_st.imu_cal_arc) {
            lv_arc_set_value(s_st.imu_cal_arc, (int32_t)pct);
            lv_obj_set_style_arc_color(s_st.imu_cal_arc, orb_color_hex(SET_AMBER_HEX), LV_PART_INDICATOR);
        }
        if (s_st.imu_cal_center_lbl) {
            char buf[8];
            snprintf(buf, sizeof(buf), "%u", (unsigned)remain_s);
            lv_obj_set_style_text_font(s_st.imu_cal_center_lbl, ORB_FONT_DISPLAY, 0);
            lv_label_set_text(s_st.imu_cal_center_lbl, buf);
            lv_obj_set_style_text_color(s_st.imu_cal_center_lbl, orb_color_hex(SET_AMBER_HEX), 0);
        }
        if (s_st.imu_cal_guide_lbl) {
            lv_label_set_text(s_st.imu_cal_guide_lbl, "面朝上平放在桌面，保持不动");
            lv_obj_set_style_text_color(s_st.imu_cal_guide_lbl, orb_color_hex(0xFFFFFF), 0);
        }
        if (s_st.imu_cal_status_lbl) {
            lv_label_set_text(s_st.imu_cal_status_lbl, "准备中 · 即将开始采集");
            lv_obj_set_style_text_color(s_st.imu_cal_status_lbl, orb_color_hex(SET_AMBER_HEX), 0);
        }
    } else if (s_st.imu_cal_state == IMU_CAL_UI_SAMPLING) {
        /* Read uncalibrated body-frame sample directly from HAL/platform */
        orb_imu_data_t raw;
        if (orb_platform_imu_read(&raw) && raw.valid) {
            orb_imu_cal_collect_add(&s_st.imu_cal_col, &raw);
        }

        uint32_t elapsed = now_ms - s_st.imu_cal_phase_start_ms;
        uint32_t pct = (elapsed * 100u) / IMU_CAL_SAMPLE_MS;
        if (pct > 100u) pct = 100u;

        if (s_st.imu_cal_arc) {
            lv_arc_set_value(s_st.imu_cal_arc, (int32_t)pct);
        }
        if (s_st.imu_cal_center_lbl) {
            char buf[16];
            snprintf(buf, sizeof(buf), "%u%%", (unsigned)pct);
            lv_obj_set_style_text_font(s_st.imu_cal_center_lbl, ORB_FONT_TITLE, 0);
            lv_label_set_text(s_st.imu_cal_center_lbl, buf);
            lv_obj_set_style_text_color(s_st.imu_cal_center_lbl, orb_color_hex(SET_SUCCESS_HEX), 0);
        }

        if (elapsed >= IMU_CAL_SAMPLE_MS) {
            orb_power_hold(ORB_POWER_HOLD_IMU_CAL, false);
            orb_imu_cal_data_t saved;
            orb_imu_cal_err_t err = orb_imu_cal_finish_and_save(&s_st.imu_cal_col, &saved);
            s_st.imu_cal_last_err = err;
            if (err == ORB_IMU_CAL_OK) {
                s_st.imu_cal_state = IMU_CAL_UI_DONE;
                orb_feedback(ORB_FB_SUCCESS, s_st.imu_cal_arc);
            } else {
                s_st.imu_cal_state = IMU_CAL_UI_ERROR;
                orb_feedback(ORB_FB_WARN, s_st.imu_cal_arc);
            }
            refresh_subpage_dynamic();
            refresh_list_values();
        }
    }
}

static void settings_on_exit(void)
{
    imu_cal_cancel_active();
    orb_volume_commit();
    s_st.active         = false;
    s_st.parent         = NULL;
    s_st.list_cont         = NULL;
    s_st.row_wifi_ssid_lbl = NULL;
    s_st.sub_root          = NULL;
    s_st.sw_was_pressed = false;
    s_st.sw_dragging    = false;
    clear_subpage_pointers();
}

static void settings_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    (void)dt_ms;
    (void)imu;
    if (!s_st.active) return;

    uint32_t now_ms = orb_platform_uptime_ms();

    /* Hold-to-confirm progress ring & IMU calibration countdown/sampling */
    tick_hold_confirm(now_ms);
    tick_imu_cal(now_ms);

    /* Subpage right-swipe back */
    if (!orb_sys_is_overlay_active()) {
        tick_subpage_swipe_back();
    }

    /* Non-onboarding auto-return to API Key subpage 1.5s after QR key save success */
    if (s_st.key_ok_back_ms != 0 && (int32_t)(now_ms - s_st.key_ok_back_ms) >= 0) {
        s_st.key_ok_back_ms = 0;
        if (!s_st.onboarding && s_st.page == ORB_SETTINGS_PAGE_API_KEY_QR) {
            show_page(ORB_SETTINGS_PAGE_API_KEY);
        }
    }

    /* Periodic network/status refresh (~350ms) */
    if (now_ms - s_st.last_refresh_ms >= 350) {
        s_st.last_refresh_ms = now_ms;
        if (s_st.page == ORB_SETTINGS_PAGE_LIST) {
            refresh_list_values();
        } else {
            refresh_subpage_dynamic();
        }
    }
}

/* ============================================================================
 * Coordination API (`ui/apps/settings/orb_settings.h`)
 * ============================================================================ */

void orb_settings_enter_for_onboarding(bool need_wifi)
{
    s_st.onboarding             = true;
    s_st.has_pending_enter_page = true;
    s_st.pending_enter_page     = need_wifi ? ORB_SETTINGS_PAGE_WIFI : ORB_SETTINGS_PAGE_API_KEY_QR;
    s_st.pending_start_ble_prov = need_wifi;

    int32_t idx = find_settings_app_index();
    if (idx < 0) return;

    if (orb_ui_active_app_index() == idx && s_st.active) {
        orb_settings_page_t target = s_st.pending_enter_page;
        bool start_prov = s_st.pending_start_ble_prov;
        s_st.has_pending_enter_page = false;
        s_st.pending_start_ble_prov = false;
        show_page(target);
        if (start_prov) {
            orb_sys_prov_show(true);
        }
    } else {
        (void)orb_ui_enter_app((uint32_t)idx, false);
    }
}

bool orb_settings_is_onboarding(void)
{
    return s_st.onboarding;
}

void orb_settings_finish_onboarding(void)
{
    s_st.onboarding = false;
    orb_sys_prov_hide();
    orb_app_set_back_gesture_enabled(true);
    orb_ui_go_home(true);
}

void orb_settings_open_page(orb_settings_page_t page)
{
    if (!s_st.active) {
        int32_t idx = find_settings_app_index();
        if (idx < 0) return;
        s_st.has_pending_enter_page = true;
        s_st.pending_enter_page     = page;
        s_st.pending_start_ble_prov = false;
        (void)orb_ui_enter_app((uint32_t)idx, false);
        return;
    }
    show_page(page);
}

void orb_settings_scroll_list_to(int32_t y_px)
{
    if (!s_st.active || !s_st.list_cont) return;
    lv_obj_scroll_to_y(s_st.list_cont, y_px, LV_ANIM_OFF);
}

void orb_settings_on_setup_url_changed(const char *url)
{
    (void)url;
    if (!s_st.active) return;
    refresh_subpage_dynamic();
}

void orb_settings_on_key_result(bool ok, const char *detail)
{
    if (!s_st.active) return;
    refresh_list_values();

    if (s_st.page == ORB_SETTINGS_PAGE_API_KEY_QR && s_st.qr_status_lbl) {
        if (ok) {
            char msg[64];
            const char *tail = detail ? detail : "";
            while (*tail == '*') tail++;
            if (tail[0]) snprintf(msg, sizeof(msg), "配置成功 ••••%s", tail);
            else         snprintf(msg, sizeof(msg), "配置成功");
            lv_label_set_text(s_st.qr_status_lbl, msg);
            lv_obj_set_style_text_color(s_st.qr_status_lbl, orb_color_hex(SET_SUCCESS_HEX), 0);
            if (s_st.qr_card) {
                lv_obj_set_style_border_color(s_st.qr_card, orb_color_hex(SET_SUCCESS_HEX), 0);
            }
            orb_feedback(ORB_FB_SUCCESS, s_st.qr_card);
            if (!s_st.onboarding) {
                s_st.key_ok_back_ms = orb_platform_uptime_ms() + KEY_OK_RETURN_MS;
            }
        } else {
            lv_label_set_text(s_st.qr_status_lbl, (detail && detail[0]) ? detail : "校验失败");
            lv_obj_set_style_text_color(s_st.qr_status_lbl, orb_color_hex(SET_WARN_HEX), 0);
            if (s_st.qr_card) {
                lv_obj_set_style_border_color(s_st.qr_card, orb_color_hex(SET_WARN_HEX), 0);
            }
            orb_feedback(ORB_FB_WARN, s_st.qr_card);
        }
    } else if (s_st.page == ORB_SETTINGS_PAGE_API_KEY) {
        refresh_subpage_dynamic();
        if (ok) orb_feedback(ORB_FB_SUCCESS, NULL);
    }
}

orb_settings_page_t orb_settings_current_page(void)
{
    return s_st.active ? s_st.page : ORB_SETTINGS_PAGE_LIST;
}

/* ---- Public App Descriptor ---- */

const orb_app_desc_t g_orb_app_settings = {
    .id               = "settings",
    .name             = "设置",
    .hint             = "网络 · Key · 显示 · 升级",
    .art_id           = ORB_ART_SETTINGS,
    .accent_primary   = SET_SILVER_HEX,
    .accent_secondary = SET_SLATE_HEX,
    .show_moss_eyes   = false,
    .on_enter         = settings_on_enter,
    .on_exit          = settings_on_exit,
    .on_tick          = settings_on_tick,
    .on_button        = NULL,
};
