#include "orb_sys_setup.h"
#include "orb_sys_prov.h"
#include "orb_ota_ext.h"
#include "apps/settings/orb_settings.h"
#include "orb_feedback.h"
#include "orb_platform.h"
#include "orb_platform_net.h"
#include "orb_platform_ota.h"
#include "orb_theme.h"
#include "orb_ui.h"

#include "lvgl.h"

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#else
#include <errno.h>
#include <pthread.h>
#include <time.h>
#endif

#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SYS_ACCENT_HEX   0x38BDF8
#define SYS_SUCCESS_HEX  0x34D399
#define SYS_WARN_HEX     0xFB7185
#define SETUP_OK_HOLD_MS 1500u

typedef struct {
    /* Global OTA modal on lv_layer_top() */
    lv_obj_t *ota_root;
    lv_obj_t *ota_arc;
    lv_obj_t *ota_pct_lbl;
    lv_obj_t *ota_stage_lbl;
    lv_obj_t *ota_sub_lbl;
    bool      ota_active;
    bool      ota_dismissible;
    bool      ota_ready_reboot;

    /* Right-swipe dismiss for dismissible OTA error modal */
    bool    swiping;
    int32_t swipe_x0;
    int32_t swipe_y0;

    /* Shared setup URL + onboarding timers */
    char     setup_url[192];
    uint32_t onboard_finish_ms;
    uint32_t last_poll_ms;
} sys_setup_ctx_t;

static sys_setup_ctx_t s_sys;

/* ============================================================================
 * Factory-Reset Mutation Freeze & Generation Epoch Coordinator
 * ============================================================================ */

#ifdef ESP_PLATFORM
static StaticSemaphore_t s_reset_mu_buf;
static SemaphoreHandle_t s_reset_mu = NULL;
#else
static pthread_mutex_t   s_reset_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    s_reset_cv = PTHREAD_COND_INITIALIZER;
#endif
static bool              s_reset_freeze         = false;
static uint32_t          s_reset_epoch          = 1u;
static int               s_reset_active_writers = 0;

static void reset_lock(void)
{
#ifdef ESP_PLATFORM
    if (!s_reset_mu) {
        s_reset_mu = xSemaphoreCreateMutexStatic(&s_reset_mu_buf);
    }
    if (s_reset_mu) xSemaphoreTake(s_reset_mu, portMAX_DELAY);
#else
    pthread_mutex_lock(&s_reset_mu);
#endif
}

static void reset_unlock(void)
{
#ifdef ESP_PLATFORM
    if (s_reset_mu) xSemaphoreGive(s_reset_mu);
#else
    pthread_mutex_unlock(&s_reset_mu);
#endif
}

uint32_t orb_reset_barrier_begin(void)
{
    reset_lock();
    s_reset_freeze = true;
    s_reset_epoch++;
    if (s_reset_epoch == 0u) s_reset_epoch = 1u;
    uint32_t ep = s_reset_epoch;
    reset_unlock();
    return ep;
}

void orb_reset_barrier_end(void)
{
    reset_lock();
    s_reset_freeze = false;
    reset_unlock();
}

bool orb_reset_barrier_active(void)
{
    reset_lock();
    bool active = s_reset_freeze;
    reset_unlock();
    return active;
}

uint32_t orb_reset_barrier_epoch(void)
{
    reset_lock();
    uint32_t ep = s_reset_epoch;
    reset_unlock();
    return ep;
}

bool orb_reset_writer_try_enter(uint32_t expected_epoch)
{
    reset_lock();
    bool ok = (!s_reset_freeze && s_reset_epoch == expected_epoch);
    if (ok) {
        s_reset_active_writers++;
    }
    reset_unlock();
    return ok;
}

void orb_reset_writer_leave(void)
{
    reset_lock();
    if (s_reset_active_writers > 0) {
        s_reset_active_writers--;
    }
#ifndef ESP_PLATFORM
    if (s_reset_active_writers == 0) {
        pthread_cond_broadcast(&s_reset_cv);
    }
#endif
    reset_unlock();
}

bool orb_reset_barrier_wait_quiesce(uint32_t timeout_ms)
{
#ifdef ESP_PLATFORM
    uint32_t waited = 0;
    while (true) {
        reset_lock();
        bool done = (s_reset_active_writers == 0);
        reset_unlock();
        if (done) return true;
        if (waited >= timeout_ms) return false;
        uint32_t step = (timeout_ms - waited > 10u) ? 10u : (timeout_ms - waited);
        vTaskDelay(pdMS_TO_TICKS(step));
        waited += step;
    }
#else
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec  += (time_t)(timeout_ms / 1000u);
    dl.tv_nsec += (long)((timeout_ms % 1000u) * 1000000L);
    if (dl.tv_nsec >= 1000000000L) {
        dl.tv_sec += 1;
        dl.tv_nsec -= 1000000000L;
    }
    reset_lock();
    while (s_reset_active_writers > 0) {
        int rc = pthread_cond_timedwait(&s_reset_cv, &s_reset_mu, &dl);
        if (rc == ETIMEDOUT) break;
    }
    bool done = (s_reset_active_writers == 0);
    reset_unlock();
    return done;
#endif
}

/* ============================================================================
 * Shared MOSS API Key Masking & Non-Billing Validation (GET /v1/models)
 * ============================================================================ */

void orb_setup_mask_api_key(const char *api_key, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!api_key || api_key[0] == '\0') return;

    while (*api_key && isspace((unsigned char)*api_key)) api_key++;
    size_t len = strlen(api_key);
    while (len > 0 && isspace((unsigned char)api_key[len - 1])) len--;
    if (len == 0) return;

    if (len <= 4) {
        snprintf(out, out_sz, "****");
    } else {
        snprintf(out, out_sz, "****%.4s", api_key + len - 4);
    }
}

static int count_json_model_ids(const char *body, size_t len)
{
    if (!body || len == 0) return 0;
    int count = 0;
    const char *p = body;
    const char *end = body + len;
    while (p < end) {
        const char *hit = strstr(p, "\"id\"");
        if (!hit || hit >= end) break;
        count++;
        p = hit + 4;
    }
    return count;
}

int orb_setup_validate_api_key(const char *api_key,
                               int *out_http_status,
                               int *out_models_count,
                               char *err_buf,
                               size_t err_sz)
{
    if (out_http_status) *out_http_status = 0;
    if (out_models_count) *out_models_count = 0;
    if (err_buf && err_sz > 0) err_buf[0] = '\0';

    if (!api_key) {
        if (err_buf && err_sz > 0) snprintf(err_buf, err_sz, "API Key 为空");
        return ORB_NET_ERR_INVALID;
    }
    while (*api_key && isspace((unsigned char)*api_key)) api_key++;
    size_t klen = strlen(api_key);
    while (klen > 0 && isspace((unsigned char)api_key[klen - 1])) klen--;
    if (klen < 8 || klen > 240) {
        if (err_buf && err_sz > 0) snprintf(err_buf, err_sz, "API Key 格式错误");
        return ORB_NET_ERR_INVALID;
    }

    char auth[272];
    snprintf(auth, sizeof(auth), "Bearer %.*s", (int)klen, api_key);

    char url[192] = "https://api.mosi.cn/v1/models";
#ifndef ESP_PLATFORM
    const char *base = getenv("ORB_MOSS_API_BASE");
    if (base && base[0] != '\0') {
        snprintf(url, sizeof(url), "%s/v1/models", base);
    }
#endif

    orb_http_header_t hdrs[2] = {
        { "Authorization", auth },
        { "Accept", "application/json" },
    };
    orb_http_response_t resp;
    memset(&resp, 0, sizeof(resp));
    int rc = orb_http_get_to_mem(url, hdrs, 2, 10000, 15000, 65536, &resp);

    /* Clear Bearer secret on stack immediately */
    volatile uint8_t *ap = (volatile uint8_t *)auth;
    for (size_t i = 0; i < sizeof(auth); i++) ap[i] = 0;

    if (out_http_status) *out_http_status = resp.status_code;

    if (rc != ORB_NET_OK) {
        orb_http_response_free(&resp);
        if (err_buf && err_sz > 0) {
            snprintf(err_buf, err_sz, "连接 api.mosi.cn 失败，请检查网络");
        }
        return rc;
    }

    if (resp.status_code == 200) {
        int mcnt = count_json_model_ids((const char *)resp.body, resp.body_len);
        bool valid_json = (resp.body && resp.body_len >= 2 &&
                           (strstr((const char *)resp.body, "\"data\"") != NULL || mcnt > 0));
        orb_http_response_free(&resp);
        if (!valid_json) {
            if (err_buf && err_sz > 0) snprintf(err_buf, err_sz, "云端返回格式错误");
            return ORB_NET_ERR_IO;
        }
        if (out_models_count) *out_models_count = mcnt;
        return ORB_NET_OK;
    }

    int st = resp.status_code;
    orb_http_response_free(&resp);
    if (err_buf && err_sz > 0) {
        if (st == 401) {
            snprintf(err_buf, err_sz, "API Key 无效，请重试 (HTTP 401)");
        } else if (st == 403) {
            snprintf(err_buf, err_sz, "API Key 未通过认证 (HTTP 403)");
        } else if (st == 429) {
            snprintf(err_buf, err_sz, "限流中，请稍后重试 (HTTP 429)");
        } else {
            snprintf(err_buf, err_sz, "校验失败 (HTTP %d)", st);
        }
    }
    return ORB_NET_ERR_IO;
}

/* ============================================================================
 * Global OTA Progress Overlay on lv_layer_top()
 * ============================================================================ */

static void ota_overlay_touch_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (s_sys.ota_ready_reboot && !s_sys.ota_dismissible) {
        if (code == LV_EVENT_SHORT_CLICKED && orb_ota_can_reboot()) {
            orb_feedback(ORB_FB_TICK, s_sys.ota_arc);
            if (orb_ota_commit_reboot(400)) {
                s_sys.ota_ready_reboot = false;
                if (s_sys.ota_stage_lbl) {
                    lv_label_set_text(s_sys.ota_stage_lbl, "正在重启...");
                }
            } else {
                orb_feedback(ORB_FB_WARN, s_sys.ota_arc);
            }
        }
        return;
    }
    if (!s_sys.ota_dismissible) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (code == LV_EVENT_PRESSED) {
        s_sys.swiping  = true;
        s_sys.swipe_x0 = pt.x;
        s_sys.swipe_y0 = pt.y;
    } else if (code == LV_EVENT_PRESSING && s_sys.swiping && s_sys.ota_root) {
        int32_t dx = pt.x - s_sys.swipe_x0;
        int32_t dy = pt.y - s_sys.swipe_y0;
        if (dx > 20 && dx * 10 >= abs(dy) * 14) {
            lv_obj_set_x(s_sys.ota_root, dx);
        }
    } else if ((code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) && s_sys.swiping) {
        s_sys.swiping = false;
        int32_t dx = pt.x - s_sys.swipe_x0;
        if (dx >= ORB_GESTURE_BACK_EDGE_COMMIT) {
            orb_feedback(ORB_FB_TICK, NULL);
            orb_sys_setup_hide(true);
        } else if (s_sys.ota_root) {
            lv_obj_set_x(s_sys.ota_root, 0);
        }
    }
}

static void ensure_ota_root_created(void)
{
    if (s_sys.ota_root) return;
    lv_obj_t *top = lv_layer_top();
    lv_obj_remove_flag(top, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_scroll_to(top, 0, 0, LV_ANIM_OFF);

    s_sys.ota_root = lv_obj_create(top);
    orb_theme_style_screen(s_sys.ota_root);
    lv_obj_remove_flag(s_sys.ota_root, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_add_flag(s_sys.ota_root, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_sys.ota_root, ota_overlay_touch_cb, LV_EVENT_ALL, NULL);

    s_sys.ota_arc = lv_arc_create(s_sys.ota_root);
    orb_theme_style_clean(s_sys.ota_arc);
    lv_obj_set_size(s_sys.ota_arc, 232, 232);
    lv_obj_set_pos(s_sys.ota_arc, (ORB_SCREEN_W - 232) / 2, 74);
    lv_arc_set_rotation(s_sys.ota_arc, 270);
    lv_arc_set_bg_angles(s_sys.ota_arc, 0, 360);
    lv_arc_set_range(s_sys.ota_arc, 0, 100);
    lv_arc_set_value(s_sys.ota_arc, 0);
    lv_obj_remove_style(s_sys.ota_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_sys.ota_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_sys.ota_arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_sys.ota_arc, orb_color_hex(ORB_COLOR_SURFACE2_HEX), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_sys.ota_arc, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_sys.ota_arc, orb_color_hex(SYS_ACCENT_HEX), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_sys.ota_arc, true, LV_PART_INDICATOR);

    s_sys.ota_pct_lbl = lv_label_create(s_sys.ota_root);
    lv_label_set_text(s_sys.ota_pct_lbl, "0%");
    lv_obj_set_style_text_font(s_sys.ota_pct_lbl, ORB_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(s_sys.ota_pct_lbl, orb_color_hex(ORB_COLOR_TEXT_HEX), 0);
    lv_obj_set_width(s_sys.ota_pct_lbl, 210);
    lv_obj_set_style_text_align(s_sys.ota_pct_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_sys.ota_pct_lbl, (ORB_SCREEN_W - 210) / 2, 150);

    s_sys.ota_stage_lbl = lv_label_create(s_sys.ota_root);
    lv_label_set_text(s_sys.ota_stage_lbl, "正在写入固件");
    lv_obj_set_style_text_font(s_sys.ota_stage_lbl, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(s_sys.ota_stage_lbl, orb_color_hex(ORB_COLOR_TEXT_HEX), 0);
    lv_obj_set_width(s_sys.ota_stage_lbl, 320);
    lv_obj_set_style_text_align(s_sys.ota_stage_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_sys.ota_stage_lbl, (ORB_SCREEN_W - 320) / 2, 326);

    s_sys.ota_sub_lbl = lv_label_create(s_sys.ota_root);
    lv_label_set_text(s_sys.ota_sub_lbl, "OTA");
    lv_label_set_long_mode(s_sys.ota_sub_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_sys.ota_sub_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_sys.ota_sub_lbl, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    lv_obj_set_width(s_sys.ota_sub_lbl, 290);
    lv_obj_set_style_text_align(s_sys.ota_sub_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_sys.ota_sub_lbl, (ORB_SCREEN_W - 290) / 2, 366);
}

/* ============================================================================
 * Public Coordinator API
 * ============================================================================ */

void orb_sys_set_setup_url(const char *url)
{
    snprintf(s_sys.setup_url, sizeof(s_sys.setup_url), "%s", url ? url : "");
    orb_settings_on_setup_url_changed(s_sys.setup_url);
}

void orb_sys_get_setup_url(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    if (s_sys.setup_url[0] != '\0') {
        snprintf(out, out_sz, "%s", s_sys.setup_url);
        return;
    }
    orb_net_status_t st;
    orb_net_get_status(&st);
    if (st.state == ORB_WIFI_CONNECTED && st.ip[0] != '\0') {
        snprintf(out, out_sz, "http://%s/setup", st.ip);
        return;
    }
    out[0] = '\0';
}

void orb_sys_boot_evaluate(void)
{
    orb_net_status_t st;
    orb_net_get_status(&st);

    bool has_wifi = (st.ssid[0] != '\0') ||
                    (st.state == ORB_WIFI_CONNECTING) ||
                    (st.state == ORB_WIFI_CONNECTED);

    s_sys.onboard_finish_ms = 0;

    if (!has_wifi) {
        orb_settings_enter_for_onboarding(true);
        return;
    }

    if (!st.has_api_key) {
        orb_settings_enter_for_onboarding(false);
        return;
    }

    /* Wi-Fi + API Key ready -> stay on Home */
    orb_sys_prov_hide();
    orb_sys_setup_hide(true);
    if (orb_settings_is_onboarding()) {
        orb_settings_finish_onboarding();
    }
}

void orb_sys_setup_notify_key_saved(const char *masked_key)
{
    const char *m = (masked_key && masked_key[0]) ? masked_key : "****";
    orb_settings_on_key_result(true, m);

    if (orb_settings_is_onboarding()) {
        s_sys.onboard_finish_ms = orb_platform_uptime_ms() + SETUP_OK_HOLD_MS;
    }
}

void orb_sys_setup_notify_key_failed(const char *reason)
{
    const char *msg = (reason && reason[0]) ? reason : "校验失败";
    orb_settings_on_key_result(false, msg);
}

void orb_sys_setup_show_ota(const orb_ota_status_t *status)
{
    if (!status) return;
    if (status->state == ORB_OTA_STATE_IDLE) {
        if (s_sys.ota_active) {
            orb_sys_setup_hide(true);
        }
        return;
    }

    orb_sys_prov_hide();
    ensure_ota_root_created();
    lv_obj_set_x(s_sys.ota_root, 0);
    s_sys.ota_active       = true;
    s_sys.ota_dismissible  = (status->state == ORB_OTA_STATE_ERROR);
    s_sys.ota_ready_reboot = (status->state == ORB_OTA_STATE_READY_REBOOT);

    lv_arc_set_value(s_sys.ota_arc, status->progress_pct);
    char pbuf[16];
    snprintf(pbuf, sizeof(pbuf), "%u%%", (unsigned)status->progress_pct);
    lv_label_set_text(s_sys.ota_pct_lbl, pbuf);

    uint32_t col = SYS_ACCENT_HEX;
    if (status->state == ORB_OTA_STATE_READY_REBOOT) {
        col = SYS_SUCCESS_HEX;
        orb_feedback(ORB_FB_SUCCESS, s_sys.ota_arc);
    } else if (status->state == ORB_OTA_STATE_ERROR) {
        col = SYS_WARN_HEX;
        orb_feedback(ORB_FB_WARN, s_sys.ota_arc);
    }
    lv_obj_set_style_arc_color(s_sys.ota_arc, orb_color_hex(col), LV_PART_INDICATOR);

    lv_label_set_text(s_sys.ota_stage_lbl,
                      status->stage[0] ? status->stage : "正在写入固件");

    if (status->state == ORB_OTA_STATE_ERROR) {
        lv_label_set_text(s_sys.ota_sub_lbl,
                          status->error[0] ? status->error : "右滑返回");
        lv_obj_set_style_text_color(s_sys.ota_sub_lbl, orb_color_hex(SYS_WARN_HEX), 0);
    } else if (status->state == ORB_OTA_STATE_READY_REBOOT) {
        char vline[64];
        snprintf(vline, sizeof(vline), "校验通过 · %s",
                 status->target_version[0] ? status->target_version : status->running_version);
        lv_label_set_text(s_sys.ota_sub_lbl, vline);
        lv_obj_set_style_text_color(s_sys.ota_sub_lbl, orb_color_hex(SYS_SUCCESS_HEX), 0);
    } else {
        char sub[64];
        if (status->target_version[0]) {
            snprintf(sub, sizeof(sub), "目标版本 %s", status->target_version);
        } else {
            snprintf(sub, sizeof(sub), "%s",
                     status->target == ORB_OTA_TARGET_ASSETS ? "字库 assets" : "固件 OTA");
        }
        lv_label_set_text(s_sys.ota_sub_lbl, sub);
        lv_obj_set_style_text_color(s_sys.ota_sub_lbl, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    }
}

void orb_sys_setup_hide(bool force)
{
    if (!force && s_sys.ota_active && !s_sys.ota_dismissible) {
        return;
    }
    if (s_sys.ota_root) {
        lv_obj_t *old = s_sys.ota_root;
        s_sys.ota_root = NULL;
        lv_obj_add_flag(old, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(old, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_delete_async(old);
    }
    s_sys.ota_arc         = NULL;
    s_sys.ota_pct_lbl     = NULL;
    s_sys.ota_stage_lbl   = NULL;
    s_sys.ota_sub_lbl     = NULL;
    s_sys.ota_active       = false;
    s_sys.ota_dismissible  = false;
    s_sys.ota_ready_reboot = false;
    s_sys.swiping          = false;
}

bool orb_sys_is_overlay_active(void)
{
    return (s_sys.ota_root != NULL) || orb_sys_prov_is_visible();
}

bool orb_sys_is_home_blocked(void)
{
    if (s_sys.ota_active && !s_sys.ota_dismissible) {
        return true;
    }
    if (orb_settings_is_onboarding()) {
        return true;
    }
    return false;
}

void orb_sys_tick(uint32_t now_ms)
{
    /* 1. Auto-return to Home 1.5s after first-use API Key saved */
    if (s_sys.onboard_finish_ms != 0 && (int32_t)(now_ms - s_sys.onboard_finish_ms) >= 0) {
        s_sys.onboard_finish_ms = 0;
        if (orb_settings_is_onboarding()) {
            orb_settings_finish_onboarding();
        }
    }

    /* 2. Periodic onboarding state machine check (~300ms) */
    if (now_ms - s_sys.last_poll_ms < 300) return;
    s_sys.last_poll_ms = now_ms;

    if (!orb_settings_is_onboarding() || s_sys.ota_active) return;

    orb_net_status_t st;
    orb_net_get_status(&st);

    if (orb_sys_prov_is_visible()) {
        if (st.state == ORB_WIFI_CONNECTED && st.ip[0] != '\0') {
            orb_sys_prov_hide();
            if (st.has_api_key) {
                orb_settings_finish_onboarding();
            } else {
                orb_settings_open_page(ORB_SETTINGS_PAGE_API_KEY_QR);
            }
        }
        return;
    }

    /* If onboarding completed out-of-band (e.g. legacy BLE key endpoint), return Home */
    if (st.state == ORB_WIFI_CONNECTED && st.has_api_key && s_sys.onboard_finish_ms == 0) {
        orb_settings_finish_onboarding();
    }
}
