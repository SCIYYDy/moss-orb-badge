#include "orb_test.h"
#include "lvgl.h"
#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_platform.h"
#include "orb_platform_net.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "apps/meeting/orb_meeting.h"
#include "svc_llm.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const orb_app_desc_t g_orb_app_meeting;

/* ---- Deterministic LVGL + Platform + KV + HTTP Stream Harness ---- */

#define TEST_W ORB_SCREEN_W
#define TEST_H ORB_SCREEN_H

static uint16_t      s_draw_buf[TEST_W * 24];
static lv_display_t *s_disp          = NULL;
static uint32_t      s_now_ms        = 10000u;
static bool          s_back_enabled  = true;
static uint64_t      s_nonblack_px   = 0;

/* In-memory KV store for meeting persistence tests */
typedef struct {
    char key[32];
    char val[256];
    bool used;
} test_kv_entry_t;

static test_kv_entry_t s_kv[32];

static void kv_clear_all(void)
{
    memset(s_kv, 0, sizeof(s_kv));
}

bool orb_platform_kv_get_str(const char *key, char *buf, size_t buf_sz)
{
    if (!key || !buf || buf_sz == 0) return false;
    for (size_t i = 0; i < sizeof(s_kv) / sizeof(s_kv[0]); i++) {
        if (s_kv[i].used && strcmp(s_kv[i].key, key) == 0) {
            snprintf(buf, buf_sz, "%s", s_kv[i].val);
            return true;
        }
    }
    return false;
}

bool orb_platform_kv_set_str(const char *key, const char *val)
{
    if (!key) return false;
    if (!val) val = "";
    for (size_t i = 0; i < sizeof(s_kv) / sizeof(s_kv[0]); i++) {
        if (s_kv[i].used && strcmp(s_kv[i].key, key) == 0) {
            snprintf(s_kv[i].val, sizeof(s_kv[i].val), "%s", val);
            return true;
        }
    }
    for (size_t i = 0; i < sizeof(s_kv) / sizeof(s_kv[0]); i++) {
        if (!s_kv[i].used) {
            s_kv[i].used = true;
            snprintf(s_kv[i].key, sizeof(s_kv[i].key), "%s", key);
            snprintf(s_kv[i].val, sizeof(s_kv[i].val), "%s", val);
            return true;
        }
    }
    return false;
}

bool orb_platform_kv_get_i32(const char *key, int32_t *out_val)
{
    (void)key; (void)out_val;
    return false;
}

bool orb_platform_kv_set_i32(const char *key, int32_t val)
{
    (void)key; (void)val;
    return true;
}

bool orb_platform_kv_erase(const char *key)
{
    if (!key) return false;
    for (size_t i = 0; i < sizeof(s_kv) / sizeof(s_kv[0]); i++) {
        if (s_kv[i].used && strcmp(s_kv[i].key, key) == 0) {
            s_kv[i].used = false;
            return true;
        }
    }
    return true;
}

uint32_t orb_platform_uptime_ms(void) { return s_now_ms; }

bool orb_platform_wall_time(orb_wall_time_t *out)
{
    if (!out) return false;
    out->valid  = true;
    out->year   = 2026;
    out->month  = 12;
    out->day    = 16;
    out->hour   = 11;
    out->minute = 30;
    out->second = 0;
    return true;
}

bool orb_platform_power_read(orb_power_status_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->percent = 85;
    out->charging = false;
    out->usb_present = true;
    return true;
}

void orb_platform_set_brightness(uint8_t percent) { (void)percent; }
void orb_app_set_back_gesture_enabled(bool enabled) { s_back_enabled = enabled; }
bool orb_app_is_back_gesture_enabled(void) { return s_back_enabled; }
void orb_feedback(orb_feedback_type_t fb, lv_obj_t *target) { (void)fb; (void)target; }

static void spy_on_screen_off(bool due_to_facedown) { (void)due_to_facedown; }
static void spy_on_screen_on(orb_power_activity_t reason) { (void)reason; }
static const orb_power_platform_ops_t s_pwr_ops = {
    .on_screen_off = spy_on_screen_off,
    .on_screen_on  = spy_on_screen_on,
    .on_power_off  = NULL,
};

/* ---- Net / LLM Stream Mock ---- */

static bool        s_net_has_key = true;
static const char *s_http_stream_payload = NULL;
static size_t      s_http_stream_len = 0;
static size_t      s_http_chunk_size = 64;
static int         s_http_status_code = 200;
static int         s_http_return_rc = ORB_NET_OK;

uint64_t orb_net_now_ms(void) { return (uint64_t)s_now_ms; }
void    *orb_net_malloc(size_t size) { return malloc(size); }
void    *orb_net_calloc(size_t nmemb, size_t size) { return calloc(nmemb, size); }
void    *orb_net_realloc(void *ptr, size_t size) { return realloc(ptr, size); }
void     orb_net_free(void *ptr) { free(ptr); }

bool orb_net_get_api_key(char *buf, size_t buf_size)
{
    if (!s_net_has_key || !buf || buf_size == 0) return false;
    snprintf(buf, buf_size, "offline-unit-test-key");
    return true;
}

int orb_http_post_json_stream(
    const char              *url,
    const orb_http_header_t *headers,
    size_t                   header_count,
    const char              *json_body,
    size_t                   json_len,
    uint32_t                 connect_timeout_ms,
    uint32_t                 chunk_timeout_ms,
    uint32_t                 total_timeout_ms,
    orb_http_stream_cb_t     on_chunk,
    void                    *user_data,
    int                     *out_status)
{
    (void)url; (void)headers; (void)header_count;
    (void)json_body; (void)json_len;
    (void)connect_timeout_ms; (void)chunk_timeout_ms; (void)total_timeout_ms;
    if (out_status) *out_status = s_http_status_code;
    if (s_http_return_rc != ORB_NET_OK) return s_http_return_rc;
    if (on_chunk && s_http_stream_payload && s_http_stream_len > 0) {
        size_t off = 0;
        while (off < s_http_stream_len) {
            size_t n = s_http_stream_len - off;
            if (n > s_http_chunk_size) n = s_http_chunk_size;
            s_now_ms += 5u;
            if (!on_chunk((const uint8_t *)(s_http_stream_payload + off), n, user_data)) {
                return ORB_NET_ERR_ABORTED;
            }
            off += n;
        }
    }
    return ORB_NET_OK;
}

/* ---- LVGL Display Harness ---- */

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    int32_t w = area->x2 - area->x1 + 1;
    int32_t h = area->y2 - area->y1 + 1;
    const uint16_t *p = (const uint16_t *)px_map;
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0) s_nonblack_px++;
    }
    lv_display_flush_ready(disp);
}

static uint32_t tick_get_cb(void) { return s_now_ms; }

static void init_lvgl_once(void)
{
    if (s_disp) return;
    lv_init();
    lv_tick_set_cb(tick_get_cb);
    s_disp = lv_display_create(TEST_W, TEST_H);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(s_disp, s_draw_buf, NULL, sizeof(s_draw_buf),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_disp, flush_cb);
}

static void pump_frames(int count, uint32_t dt_ms)
{
    for (int i = 0; i < count; i++) {
        s_now_ms += dt_ms;
        if (g_orb_app_meeting.on_tick) {
            g_orb_app_meeting.on_tick(dt_ms, NULL);
        }
        lv_timer_handler();
    }
}

/* ---- Widget Tree Inspection Helpers ---- */

static lv_obj_t *find_visible_label_with_text(lv_obj_t *obj, const char *needle)
{
    if (!obj || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return NULL;
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const char *t = lv_label_get_text(obj);
        if (t && strstr(t, needle) != NULL) return obj;
    }
    uint32_t cnt = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < cnt; i++) {
        lv_obj_t *found = find_visible_label_with_text(lv_obj_get_child(obj, i), needle);
        if (found) return found;
    }
    return NULL;
}

static lv_obj_t *find_clickable_by_size(lv_obj_t *obj, int32_t w, int32_t h)
{
    if (!obj || lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) return NULL;
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_CLICKABLE) &&
        lv_obj_get_width(obj) == w && lv_obj_get_height(obj) == h) {
        return obj;
    }
    uint32_t cnt = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < cnt; i++) {
        lv_obj_t *found = find_clickable_by_size(lv_obj_get_child(obj, i), w, h);
        if (found) return found;
    }
    return NULL;
}

/* ---- Spy Backend ---- */

static int  s_be_start_calls = 0;
static int  s_be_stop_calls  = 0;
static int  s_be_abort_calls = 0;
static bool s_be_stop_pushes_generating = false;

static void spy_be_start(void *ctx)
{
    (void)ctx;
    s_be_start_calls++;
    orb_meeting_push_state(ORB_MEETING_STATE_RECORDING);
}

static void spy_be_stop(void *ctx)
{
    (void)ctx;
    s_be_stop_calls++;
    if (s_be_stop_pushes_generating) {
        orb_meeting_push_state(ORB_MEETING_STATE_GENERATING);
    }
}

static void spy_be_abort(void *ctx)
{
    (void)ctx;
    s_be_abort_calls++;
}

static const orb_meeting_backend_t s_spy_be = {
    .start = spy_be_start,
    .stop  = spy_be_stop,
    .abort = spy_be_abort,
    .ctx   = NULL,
};

static lv_obj_t *reset_ui_root(void)
{
    s_be_start_calls = 0;
    s_be_stop_calls = 0;
    s_be_abort_calls = 0;
    s_be_stop_pushes_generating = false;
    s_nonblack_px = 0;
    s_back_enabled = true;

    lv_obj_clean(lv_screen_active());
    lv_obj_clean(lv_layer_top());
    orb_power_set_platform_ops(&s_pwr_ops);
    orb_power_init(lv_screen_active());
    orb_power_wake(ORB_POWER_ACT_TOUCH);
    orb_meeting_set_backend(&s_spy_be);

    lv_obj_t *host = lv_obj_create(lv_screen_active());
    orb_theme_style_screen(host);
    lv_obj_set_style_opa(host, LV_OPA_COVER, 0);
    return host;
}

/* ---- Test 1: 10x repeated enter/exit lifecycle with zero LVGL heap leak ---- */
static void test_meeting_ui_10x_enter_exit_zero_leak(void)
{
    init_lvgl_once();
    kv_clear_all();

    lv_obj_t *host = reset_ui_root();

    /* Warmup 1 cycle to settle any one-time font/LVGL internal caches */
    g_orb_app_meeting.on_enter(host);
    pump_frames(4, 16);
    g_orb_app_meeting.on_exit();
    lv_obj_clean(host);
    lv_timer_handler();

    lv_mem_monitor_t mon_before;
    lv_mem_monitor(&mon_before);
    size_t used_before = mon_before.total_size - mon_before.free_size;

    for (int i = 0; i < 10; i++) {
        s_nonblack_px = 0;
        g_orb_app_meeting.on_enter(host);
        pump_frames(4, 16);
        ORB_TEST_CHECK(s_nonblack_px > 5000);
        g_orb_app_meeting.on_exit();
        lv_obj_clean(host);
        lv_timer_handler();
    }

    lv_mem_monitor_t mon_after;
    lv_mem_monitor(&mon_after);
    size_t used_after = mon_after.total_size - mon_after.free_size;
    ORB_TEST_EQ_INT(used_after, used_before);
}

/* ---- Test 2: Exiting while RECORDING releases ORB_POWER_HOLD_MEETING even when stop() pushes GENERATING ---- */
static void test_meeting_ui_exit_during_recording_releases_power_hold(void)
{
    init_lvgl_once();
    kv_clear_all();

    lv_obj_t *host = reset_ui_root();
    s_be_stop_pushes_generating = true;

    g_orb_app_meeting.on_enter(host);
    pump_frames(2, 16);
    ORB_TEST_EQ_INT(orb_power_get_holds() & ORB_POWER_HOLD_MEETING, 0);

    lv_obj_t *rec_btn = find_clickable_by_size(host, 122, 122);
    ORB_TEST_CHECK(rec_btn != NULL);
    lv_obj_send_event(rec_btn, LV_EVENT_CLICKED, NULL);
    pump_frames(2, 16);

    ORB_TEST_EQ_INT(s_be_start_calls, 1);
    ORB_TEST_CHECK((orb_power_get_holds() & ORB_POWER_HOLD_MEETING) != 0);

    /* Exit app mid-recording: be->stop() synchronously pushes GENERATING,
     * yet meeting_on_exit() MUST NOT leak ORB_POWER_HOLD_MEETING. */
    g_orb_app_meeting.on_exit();
    lv_obj_clean(host);
    lv_timer_handler();

    ORB_TEST_EQ_INT(s_be_stop_calls, 1);
    ORB_TEST_EQ_INT(orb_power_get_holds() & ORB_POWER_HOLD_MEETING, 0);
}

/* ---- Test 3: Contextual Chinese error messages, KV preservation on 0-segment error & abort ---- */
static void test_meeting_ui_error_display_and_kv_preservation(void)
{
    init_lvgl_once();
    kv_clear_all();

    lv_obj_t *host = reset_ui_root();
    g_orb_app_meeting.on_enter(host);
    pump_frames(2, 16);

    /* Persist a real meeting summary to KV */
    const char *bullets[3] = { "完成栈审计", "修复白屏闪退", "全链路压测通过" };
    orb_meeting_push_summary("周例会复盘", bullets, 3, "http://10.0.0.9/notes/20261216");
    pump_frames(2, 16);

    /* Re-enter Meeting: KV history must appear on IDLE */
    g_orb_app_meeting.on_exit();
    lv_obj_clean(host);
    g_orb_app_meeting.on_enter(host);
    pump_frames(2, 16);
    ORB_TEST_CHECK(find_visible_label_with_text(host, "周例会复盘") != NULL);

    /* Subcase A: Non-recoverable error with 0 segments shows real Chinese message & "返回",
     * and clicking it calls be->abort() WITHOUT overwriting KV history! */
    orb_meeting_push_error("未配置 API Key", false);
    pump_frames(2, 16);
    ORB_TEST_CHECK(find_visible_label_with_text(host, "未配置 API Key") != NULL);
    lv_obj_t *ret_lbl = find_visible_label_with_text(host, "返回");
    ORB_TEST_CHECK(ret_lbl != NULL);
    lv_obj_t *err_btn = lv_obj_get_parent(ret_lbl);
    ORB_TEST_CHECK(err_btn != NULL);

    lv_obj_send_event(err_btn, LV_EVENT_CLICKED, NULL);
    pump_frames(2, 16);
    ORB_TEST_EQ_INT(s_be_abort_calls, 1);

    char kv_title[128] = {0};
    ORB_TEST_CHECK(orb_platform_kv_get_str("mtg_last_t", kv_title, sizeof(kv_title)));
    ORB_TEST_EQ_STR(kv_title, "周例会复盘");
    ORB_TEST_CHECK(find_visible_label_with_text(host, "周例会复盘") != NULL);

    /* Subcase B: Non-recoverable error with >=1 live segment shows "保存已有内容" and saves draft */
    orb_meeting_push_state(ORB_MEETING_STATE_RECORDING);
    orb_meeting_push_segment("seg_1", "已记录的关键讨论内容", "S01", true, 0.0f, 1.5f);
    orb_meeting_push_error("网络中断", false);
    pump_frames(2, 16);
    ORB_TEST_CHECK(find_visible_label_with_text(host, "网络中断") != NULL);
    lv_obj_t *save_lbl = find_visible_label_with_text(host, "保存已有内容");
    ORB_TEST_CHECK(save_lbl != NULL);
    lv_obj_send_event(lv_obj_get_parent(save_lbl), LV_EVENT_CLICKED, NULL);
    pump_frames(2, 16);

    ORB_TEST_EQ_INT(s_be_abort_calls, 2);
    ORB_TEST_CHECK(orb_platform_kv_get_str("mtg_last_t", kv_title, sizeof(kv_title)));
    ORB_TEST_EQ_STR(kv_title, "未完成会议录音（已保存）");

    g_orb_app_meeting.on_exit();
    lv_obj_clean(host);
    lv_timer_handler();
}

/* ---- Test 4: Fade-in pass-through click guard & KV reload after wipe ---- */
static void test_meeting_ui_fade_in_guard_and_kv_reload_after_wipe(void)
{
    init_lvgl_once();
    kv_clear_all();

    lv_obj_t *host = reset_ui_root();
    orb_platform_kv_set_str("mtg_last_t", "旧会议纪要");
    orb_platform_kv_set_str("mtg_last_tm", "昨天 18:00");

    /* Simulate mid-fade-in (opa = 96 < 200): accidental clicks must be ignored */
    lv_obj_set_style_opa(host, 96, 0);
    g_orb_app_meeting.on_enter(host);
    pump_frames(2, 16);

    lv_obj_t *rec_btn = find_clickable_by_size(host, 122, 122);
    ORB_TEST_CHECK(rec_btn != NULL);
    lv_obj_send_event(rec_btn, LV_EVENT_CLICKED, NULL);
    ORB_TEST_EQ_INT(s_be_start_calls, 0);

    /* Once fade-in finishes (opa = 255), clicking record starts normally */
    lv_obj_set_style_opa(host, LV_OPA_COVER, 0);
    lv_obj_send_event(rec_btn, LV_EVENT_CLICKED, NULL);
    ORB_TEST_EQ_INT(s_be_start_calls, 1);

    g_orb_app_meeting.on_exit();
    lv_obj_clean(host);

    /* Wipe KV externally and re-enter: stale "旧会议纪要" must NOT remain visible */
    kv_clear_all();
    g_orb_app_meeting.on_enter(host);
    pump_frames(2, 16);
    ORB_TEST_CHECK(find_visible_label_with_text(host, "旧会议纪要") == NULL);

    g_orb_app_meeting.on_exit();
    lv_obj_clean(host);
    lv_timer_handler();
}

/* ---- Test 5: svc_llm_chat_stream heap scratch, out_stats == NULL safety & SSE 128 KiB line cap ---- */
typedef struct {
    char content[512];
    size_t content_len;
} llm_acc_t;

static bool test_llm_content_cb(const char *text, size_t len, void *ud)
{
    llm_acc_t *a = (llm_acc_t *)ud;
    if (a && a->content_len + len < sizeof(a->content)) {
        memcpy(a->content + a->content_len, text, len);
        a->content_len += len;
        a->content[a->content_len] = '\0';
    }
    return true;
}

static void test_svc_llm_stream_parse_null_stats_and_sse_cap(void)
{
    static const char k_sse[] =
        "data: {\"model\":\"nex-n2.6-test\",\"choices\":[{\"delta\":{\"reasoning_content\":\"思考中\"}}]}\n\n"
        "data: {\"model\":\"nex-n2.6-test\",\"choices\":[{\"delta\":{\"content\":\"# 会议纪要\\n\"}}]}\n\n"
        "data: {\"model\":\"nex-n2.6-test\",\"choices\":[{\"delta\":{\"content\":\"- 第一项要点\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":20,\"total_tokens\":30}}\n\n"
        "data: [DONE]\n\n";

    svc_llm_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));

    /* Subcase A: Missing API key returns ORB_NET_ERR_INVALID cleanly */
    s_net_has_key = false;
    svc_llm_stats_t st;
    int rc = svc_llm_chat_stream(&cfg, "你是会议纪要助手", "请总结", test_llm_content_cb, NULL, &st);
    ORB_TEST_EQ_INT(rc, ORB_NET_ERR_INVALID);

    /* Subcase B: Happy path with out_stats != NULL (split across tiny 17-byte chunks) */
    s_net_has_key = true;
    s_http_stream_payload = k_sse;
    s_http_stream_len = strlen(k_sse);
    s_http_chunk_size = 17;
    s_http_status_code = 200;
    s_http_return_rc = ORB_NET_OK;

    llm_acc_t acc;
    memset(&acc, 0, sizeof(acc));
    rc = svc_llm_chat_stream(&cfg, "你是会议纪要助手", "请总结", test_llm_content_cb, &acc, &st);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_INT(st.http_status, 200);
    ORB_TEST_EQ_INT(st.total_tokens, 30);
    ORB_TEST_CHECK(st.reasoning_chars > 0);
    ORB_TEST_EQ_STR(st.model_used, "nex-n2.6-test");
    ORB_TEST_EQ_STR(st.finish_reason, "stop");
    ORB_TEST_EQ_STR(acc.content, "# 会议纪要\n- 第一项要点");

    /* Subcase C: out_stats == NULL must not touch freed scratch memory (ASan regression guard) */
    memset(&acc, 0, sizeof(acc));
    rc = svc_llm_chat_stream(&cfg, "你是会议纪要助手", "请总结", test_llm_content_cb, &acc, NULL);
    ORB_TEST_EQ_INT(rc, ORB_NET_OK);
    ORB_TEST_EQ_STR(acc.content, "# 会议纪要\n- 第一项要点");

    /* Subcase D: Oversized SSE line (> 128 KiB without newline) aborts cleanly without OOM */
    size_t big_len = 140u * 1024u;
    char *big_line = (char *)malloc(big_len);
    ORB_TEST_CHECK(big_line != NULL);
    memset(big_line, 'A', big_len);
    memcpy(big_line, "data: ", 6);
    s_http_stream_payload = big_line;
    s_http_stream_len = big_len;
    s_http_chunk_size = 4096;
    rc = svc_llm_chat_stream(&cfg, "你是会议纪要助手", "请总结", test_llm_content_cb, &acc, &st);
    ORB_TEST_CHECK(rc != ORB_NET_OK);
    free(big_line);
}

int main(void)
{
    ORB_TEST_RUN(test_meeting_ui_10x_enter_exit_zero_leak);
    ORB_TEST_RUN(test_meeting_ui_exit_during_recording_releases_power_hold);
    ORB_TEST_RUN(test_meeting_ui_error_display_and_kv_preservation);
    ORB_TEST_RUN(test_meeting_ui_fade_in_guard_and_kv_reload_after_wipe);
    ORB_TEST_RUN(test_svc_llm_stream_parse_null_stats_and_sse_cap);
    ORB_TEST_SUMMARY("test_meeting_ui");
}
