#include "orb_test.h"
#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_platform.h"
#include "orb_power.h"
#include "fonts/orb_fonts.h"
#include "apps/moss/orb_moss.h"
#include "apps/moss/orb_moss_align.h"
#include "apps/moss/orb_moss_face.h"
#include "apps/moss/orb_moss_fake.h"
#include "apps/moss/orb_moss_subtitle.h"
#include "apps/moss/orb_moss_ticker.h"

#include "lvgl.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const orb_app_desc_t g_orb_app_moss;

/* ---- Minimal Stubs for Non-Subtitle MOSS App Dependencies ---- */

struct moss_face_ctx {
    lv_obj_t *obj;
};

static struct moss_face_ctx s_dummy_face;

moss_face_ctx_t *orb_moss_face_create(lv_obj_t *parent)
{
    s_dummy_face.obj = lv_obj_create(parent);
    lv_obj_set_size(s_dummy_face.obj, 10, 10);
    return &s_dummy_face;
}

void orb_moss_face_destroy(moss_face_ctx_t *ctx)
{
    if (ctx) ctx->obj = NULL;
}

lv_obj_t *orb_moss_face_get_obj(moss_face_ctx_t *ctx)
{
    return ctx ? ctx->obj : NULL;
}

void orb_moss_face_set_expression(moss_face_ctx_t *ctx, moss_expr_t expr, float intensity,
                                  uint32_t duration_ms)
{
    (void)ctx; (void)expr; (void)intensity; (void)duration_ms;
}

void orb_moss_face_set_state(moss_face_ctx_t *ctx, orb_moss_state_t state)
{
    (void)ctx; (void)state;
}

void orb_moss_face_set_levels(moss_face_ctx_t *ctx, float mic_level, float spk_level)
{
    (void)ctx; (void)mic_level; (void)spk_level;
}

void orb_moss_face_set_user_speaking(moss_face_ctx_t *ctx, bool active)
{
    (void)ctx; (void)active;
}

void orb_moss_face_set_tilt(moss_face_ctx_t *ctx, float tilt_x, float tilt_y)
{
    (void)ctx; (void)tilt_x; (void)tilt_y;
}

void orb_moss_face_tick(moss_face_ctx_t *ctx, uint32_t dt_ms)
{
    (void)ctx; (void)dt_ms;
}

static int s_be_stop_count = 0;
static void noop_be_stop(void *ctx) { (void)ctx; s_be_stop_count++; }

static const orb_moss_backend_t s_noop_backend = {
    .start         = NULL,
    .stop          = noop_be_stop,
    .interrupt     = NULL,
    .set_mic_muted = NULL,
    .ctx           = NULL,
};

static orb_power_sleep_cb_t s_registered_sleep_cb = NULL;
static void                *s_registered_sleep_ctx = NULL;

const orb_moss_backend_t *orb_moss_fake_backend(void) { return &s_noop_backend; }
void orb_moss_fake_reset(void) {}
void orb_feedback(orb_feedback_type_t type, lv_obj_t *target) { (void)type; (void)target; }
void orb_power_hold(orb_power_hold_reason_t reason, bool hold) { (void)reason; (void)hold; }
bool orb_power_register_sleep_cb(orb_power_sleep_cb_t cb, void *user_ctx)
{
    s_registered_sleep_cb  = cb;
    s_registered_sleep_ctx = user_ctx;
    return true;
}
void orb_power_unregister_sleep_cb(orb_power_sleep_cb_t cb)
{
    if (s_registered_sleep_cb == cb) {
        s_registered_sleep_cb  = NULL;
        s_registered_sleep_ctx = NULL;
    }
}
bool orb_platform_kv_get_i32(const char *key, int32_t *out_val)
{
    (void)key;
    if (out_val) *out_val = 1; /* skip first-time guide */
    return true;
}
bool orb_platform_kv_set_i32(const char *key, int32_t val)
{
    (void)key; (void)val;
    return true;
}

/* ---- Headless LVGL & Real UI-20 Font Harness ---- */

static uint8_t *s_font_ui20_buf = NULL;
static uint8_t  s_lv_draw_buf[466 * 16 * 4];
static lv_obj_t *s_host = NULL;

static void dummy_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    (void)area; (void)px_map;
    lv_display_flush_ready(disp);
}

static void init_lvgl_and_font(void)
{
    lv_init();
    lv_display_t *disp = lv_display_create(466, 466);
    lv_display_set_flush_cb(disp, dummy_flush_cb);
    lv_display_set_buffers(disp, s_lv_draw_buf, NULL, sizeof(s_lv_draw_buf),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);

    char path[512];
    if (orb_test_find_repo_file("assets/fonts/orb_font_ui_20.bin", path, sizeof(path))) {
        FILE *fp = fopen(path, "rb");
        if (fp) {
            if (fseek(fp, 0, SEEK_END) == 0) {
                long sz = ftell(fp);
                if (sz > 0 && fseek(fp, 0, SEEK_SET) == 0) {
                    s_font_ui20_buf = (uint8_t *)malloc((size_t)sz);
                    if (s_font_ui20_buf && fread(s_font_ui20_buf, 1, (size_t)sz, fp) == (size_t)sz) {
                        (void)orb_fonts_load_buffer(ORB_FONT_ID_UI_20, s_font_ui20_buf, (size_t)sz);
                    }
                }
            }
            fclose(fp);
        }
    }
}

static void enter_fresh_moss_app(void)
{
    if (s_host) {
        g_orb_app_moss.on_exit();
        lv_obj_delete(s_host);
        s_host = NULL;
    }
    s_host = lv_obj_create(lv_screen_active());
    lv_obj_set_size(s_host, 466, 466);
    orb_moss_set_backend(&s_noop_backend);
    g_orb_app_moss.on_enter(s_host);
}

static void tick_ui_ms(uint32_t total_ms, uint32_t step_ms)
{
    orb_imu_state_t imu;
    memset(&imu, 0, sizeof(imu));
    uint32_t elapsed = 0;
    while (elapsed < total_ms) {
        uint32_t dt = (total_ms - elapsed < step_ms) ? (total_ms - elapsed) : step_ms;
        g_orb_app_moss.on_tick(dt, &imu);
        elapsed += dt;
    }
}

/* ---- Regression Tests (B1-UI, B3, B4, Ticker Scroll/Fade) ---- */

static void test_b1_ui_rejects_stale_run_progress_and_post_freeze_progress(void)
{
    enter_fresh_moss_app();
    orb_moss_subtitle_info_t info;

    /* Run A starts and reveals all 3 chars */
    orb_moss_push_bot_start(1, "A", true);
    orb_moss_push_bot_run_text(1, "第一轮", true);
    orb_moss_push_bot_progress(1, 3);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.run_seq, 1);
    ORB_TEST_EQ_STR(info.run_id, "A");
    ORB_TEST_EQ_INT((int)info.visible_chars, 3);
    ORB_TEST_EQ_STR(info.visible_text, "第一轮");

    /* Run B starts and sets partial text (still 0 spoken) */
    orb_moss_push_bot_start(2, "B", true);
    orb_moss_push_bot_run_text(2, "第二轮还没说", false);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.run_seq, 2);
    ORB_TEST_EQ_STR(info.run_id, "B");
    ORB_TEST_EQ_INT((int)info.visible_chars, 0);
    ORB_TEST_EQ_INT((int)info.total_chars, 6);

    /* Stale Run A events arriving AFTER Run B started MUST be rejected */
    orb_moss_push_bot_progress(1, 2);
    orb_moss_push_bot_run_text(1, "旧文覆盖", true);
    orb_moss_push_bot_start(1, "A", true);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.run_seq, 2);
    ORB_TEST_EQ_STR(info.run_id, "B");
    ORB_TEST_EQ_INT((int)info.visible_chars, 0);
    ORB_TEST_EQ_INT((int)info.total_chars, 6);

    /* Run B reveals 2 chars, then FREEZE locks it at 2 */
    orb_moss_push_bot_progress(2, 2);
    orb_moss_push_bot_freeze(2, 2);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_CHECK(info.frozen);
    ORB_TEST_EQ_INT((int)info.visible_chars, 2);
    ORB_TEST_EQ_STR(info.visible_text, "第二");

    /* Post-freeze normal PROGRESS and TEXT MUST be rejected */
    orb_moss_push_bot_progress(2, 6);
    orb_moss_push_bot_run_text(2, "冻结后不应替换", true);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_CHECK(info.frozen);
    ORB_TEST_EQ_INT((int)info.visible_chars, 2);
    ORB_TEST_EQ_STR(info.visible_text, "第二");

    /* Subsequent FREEZE can ONLY clamp down (never expand back up) */
    orb_moss_push_bot_freeze(2, 1);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 1);
    ORB_TEST_EQ_STR(info.visible_text, "第");

    orb_moss_push_bot_freeze(2, 5);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 1);
    ORB_TEST_EQ_STR(info.visible_text, "第");
}

static void test_b3_emoji_only_snapshot_preserves_run_and_progress_cap(void)
{
    enter_fresh_moss_app();
    orb_moss_subtitle_info_t info;

    /* Exact reviewer repro: Run A reveals 1 of 4 chars -> emoji-only snapshot -> same text again */
    orb_moss_push_bot_start(1, "A", true);
    orb_moss_push_bot_run_text(1, "甲乙丙丁", false);
    orb_moss_push_bot_progress(1, 1);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 1);
    ORB_TEST_EQ_STR(info.visible_text, "甲");

    /* Emoji-only snapshot sanitizes to empty: clears text ONLY, preserves run identity & cap */
    orb_moss_push_bot_run_text(1, "😀", false);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 0);
    ORB_TEST_EQ_INT((int)info.total_chars, 0);
    ORB_TEST_EQ_INT((int)info.run_seq, 1);
    ORB_TEST_EQ_STR(info.run_id, "A");
    ORB_TEST_CHECK(info.progress_active);

    /* Next non-empty snapshot on the SAME run MUST stay capped at spoken_chars == 1 */
    orb_moss_push_bot_run_text(1, "甲乙丙丁", true);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 1);
    ORB_TEST_EQ_STR(info.visible_text, "甲");

    /* Advancing progress reveals all 4 chars */
    orb_moss_push_bot_progress(1, 4);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 4);
    ORB_TEST_EQ_STR(info.visible_text, "甲乙丙丁");

    /* Explicit orb_moss_push_bot_clear resets BOTH text AND run identity */
    orb_moss_push_bot_clear();
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 0);
    ORB_TEST_EQ_INT((int)info.total_chars, 0);
    ORB_TEST_EQ_STR(info.run_id, "");
    ORB_TEST_CHECK(!info.progress_active);
}

static void test_b4_ui_align_snapshot_parity_beyond_256_chars(void)
{
    enter_fresh_moss_app();
    orb_moss_subtitle_info_t info;
    orb_moss_align_t align;
    orb_moss_align_reset(&align);

    /* 1. 260 ASCII chars (previously clipped at 256 in align, leaving 4 tail chars forever hidden) */
    char ascii260[261];
    for (size_t i = 0; i < 260; i++) ascii260[i] = (char)('a' + (i % 26));
    ascii260[260] = '\0';

    char clean[ORB_MOSS_TICKER_TEXT_CAP];
    size_t clen = orb_moss_sanitize_subtitle(ascii260, clean, sizeof(clean));
    ORB_TEST_EQ_INT((int)clen, 260);

    orb_moss_align_start_run(&align, "EN260");
    orb_moss_align_on_text(&align, "EN260", clean, true);
    orb_moss_align_on_audio_chunk(&align, "EN260", 12000);
    orb_moss_align_on_audio_done(&align, "EN260");

    orb_moss_push_bot_start(1, "EN260", true);
    orb_moss_push_bot_run_text(1, clean, true);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)align.char_count, 260);
    ORB_TEST_EQ_INT((int)info.total_chars, 260);

    size_t spoken = 0;
    for (uint32_t t = 50; t <= 12000; t += 50) {
        spoken = orb_moss_align_update(&align, t, 50);
    }
    ORB_TEST_EQ_INT((int)spoken, 260);
    orb_moss_push_bot_progress(1, spoken);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 260);
    ORB_TEST_EQ_STR(info.visible_text, clean);

    /* 2. 511 ASCII chars (exact max codepoint capacity of ticker's 512 B buffer) */
    char ascii511[512];
    for (size_t i = 0; i < 511; i++) ascii511[i] = (char)('A' + (i % 26));
    ascii511[511] = '\0';
    clen = orb_moss_sanitize_subtitle(ascii511, clean, sizeof(clean));
    ORB_TEST_EQ_INT((int)clen, 511);

    orb_moss_align_start_run(&align, "EN511");
    orb_moss_align_on_text(&align, "EN511", clean, true);
    orb_moss_align_on_audio_chunk(&align, "EN511", 30000);
    orb_moss_align_on_audio_done(&align, "EN511");

    orb_moss_push_bot_start(2, "EN511", true);
    orb_moss_push_bot_run_text(2, clean, true);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)align.char_count, 511);
    ORB_TEST_EQ_INT((int)info.total_chars, 511);

    for (uint32_t t = 50; t <= 30000; t += 50) {
        spoken = orb_moss_align_update(&align, t, 50);
    }
    ORB_TEST_EQ_INT((int)spoken, 511);
    orb_moss_push_bot_progress(2, spoken);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 511);

    /* 3. >511 B mixed CJK + ASCII + emoji + newlines: exact UTF-8-boundary parity.
     *    169 * 3 B ('中') = 507 B + "\n😀x" -> 507 + 1(' ') + 1('x') = 509 B (2 B left).
     *    Next char '中' needs 3 B (509 + 3 = 512 > 511) -> MUST stop at 509 B and NOT skip
     *    '中' to append trailing 'A'. */
    char mixed[900];
    size_t pos = 0;
    for (int i = 0; i < 169 && pos + 6 < sizeof(mixed); i++) {
        memcpy(mixed + pos, "中", 3);
        pos += 3;
    }
    const char *tail = "\n😀x中ABCD";
    size_t tail_len = strlen(tail);
    memcpy(mixed + pos, tail, tail_len + 1U);

    clen = orb_moss_sanitize_subtitle(mixed, clean, sizeof(clean));
    ORB_TEST_EQ_INT((int)clen, 509);
    /* Must truncate at UTF-8 boundary and NOT skip '中' to append trailing 'A' */
    ORB_TEST_CHECK(strchr(clean, 'A') == NULL);

    orb_moss_align_start_run(&align, "MIX");
    orb_moss_align_on_text(&align, "MIX", clean, true);
    orb_moss_push_bot_start(3, "MIX", true);
    orb_moss_push_bot_run_text(3, clean, true);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)align.char_count, (int)info.total_chars);
    ORB_TEST_CHECK(info.total_chars > 160);
}

static void test_ui_ticker_scroll_offset_and_left_fade(void)
{
    enter_fresh_moss_app();
    orb_moss_subtitle_info_t info;

    /* Short user line: centered (drawn_x > 0), no left fade */
    orb_moss_push_user_text("你好小圆", true);
    tick_ui_ms(260, 33);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(false, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 4);
    ORB_TEST_CHECK(info.drawn_x > 0);
    ORB_TEST_EQ_INT((int)info.fade_opa, 0);
    ORB_TEST_CHECK(info.opa > 0);

    /* Long overflowing user line: scrolls left (drawn_x < 0) and shows left fade */
    orb_moss_push_user_text("今天天气真不错，我想听听关于火星基地和空间站补给任务的完整介绍", true);
    tick_ui_ms(600, 33);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(false, &info));
    ORB_TEST_CHECK(info.visible_chars > 16);
    ORB_TEST_CHECK(info.drawn_x < 0);
    ORB_TEST_CHECK(info.fade_opa > 0);

    /* Bot progressive line: short centered -> grows & overflows -> shifts further left */
    orb_moss_push_state(ORB_MOSS_STATE_SPEAKING);
    orb_moss_push_bot_start(1, "SCROLL", true);
    orb_moss_push_bot_run_text(1, "好的，现在为你展开一段比较长的火星空间站介绍，文字会随着语速平滑向左滚动。", true);
    orb_moss_push_bot_progress(1, 3);
    tick_ui_ms(260, 33);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 3);
    ORB_TEST_CHECK(info.drawn_x > 0);
    ORB_TEST_EQ_INT((int)info.fade_opa, 0);

    orb_moss_push_bot_progress(1, 20);
    tick_ui_ms(600, 33);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 20);
    ORB_TEST_CHECK(info.drawn_x < 0);
    ORB_TEST_CHECK(info.fade_opa > 0);
    int32_t x_at_20 = info.drawn_x;

    orb_moss_push_bot_progress(1, 35);
    tick_ui_ms(600, 33);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 35);
    ORB_TEST_CHECK(info.drawn_x < x_at_20);
    ORB_TEST_CHECK(info.fade_opa > 0);
}

static void test_r2_2_ui_rejects_same_run_backward_progress_allows_rev_and_freeze_clamp(void)
{
    enter_fresh_moss_app();
    orb_moss_subtitle_info_t info;

    /* Same run reveals 4 chars, then stale/out-of-order progress=1 arrives -> MUST stay 4 */
    orb_moss_push_bot_start(1, "R22", true);
    orb_moss_push_bot_run_text(1, "一二三四五六", false);
    orb_moss_push_bot_progress(1, 4);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 4);

    orb_moss_push_bot_progress(1, 1);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 4);
    ORB_TEST_EQ_STR(info.visible_text, "一二三四");

    /* Legitimate shorter text revision MUST still clamp visible & spoken chars down */
    orb_moss_push_bot_run_text(1, "一二", false);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 2);
    ORB_TEST_EQ_STR(info.visible_text, "一二");

    /* Expanding text again after shorter revision stays capped at 2 (doesn't jump back to 4) */
    orb_moss_push_bot_run_text(1, "一二三四五", true);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 2);
    ORB_TEST_EQ_STR(info.visible_text, "一二");

    /* Advancing forward to 3 works, then freeze clamp-down to 1 MUST still work */
    orb_moss_push_bot_progress(1, 3);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_EQ_INT((int)info.visible_chars, 3);

    orb_moss_push_bot_freeze(1, 1);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &info));
    ORB_TEST_CHECK(info.frozen);
    ORB_TEST_EQ_INT((int)info.visible_chars, 1);
    ORB_TEST_EQ_STR(info.visible_text, "一");
}

static void test_r2_4_ui_sleep_idle_stop_wake_and_reenter_clear_subtitles(void)
{
    enter_fresh_moss_app();
    s_be_stop_count = 0;
    orb_moss_subtitle_info_t uinfo, binfo;

    /* 1. Power sleep stop while staying on MOSS page MUST immediately clear BOTH lines
     *    (including non-final partial bot/user text) and stay clean across 15s + wake. */
    orb_moss_push_state(ORB_MOSS_STATE_SPEAKING);
    orb_moss_push_user_text("休眠前未结束用户字幕", false);
    orb_moss_push_bot_start(1, "SLEEP-1", true);
    orb_moss_push_bot_run_text(1, "未结束的旧字幕", false);
    orb_moss_push_bot_progress(1, 3);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(false, &uinfo));
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &binfo));
    ORB_TEST_EQ_INT((int)binfo.visible_chars, 3);
    ORB_TEST_CHECK(uinfo.visible_chars > 0);

    ORB_TEST_CHECK(s_registered_sleep_cb != NULL);
    s_registered_sleep_cb(s_registered_sleep_ctx);
    orb_moss_push_state(ORB_MOSS_STATE_IDLE);
    ORB_TEST_EQ_INT(s_be_stop_count, 1);

    tick_ui_ms(15000, 100);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(false, &uinfo));
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &binfo));
    ORB_TEST_CHECK(!uinfo.has_text);
    ORB_TEST_EQ_INT((int)uinfo.visible_chars, 0);
    ORB_TEST_CHECK(!binfo.has_text);
    ORB_TEST_CHECK(!binfo.has_run);
    ORB_TEST_EQ_INT((int)binfo.visible_chars, 0);

    /* Wake + new session reply on same page MUST display normally */
    orb_moss_push_state(ORB_MOSS_STATE_SPEAKING);
    orb_moss_push_bot_start(2, "WAKE-1", true);
    orb_moss_push_bot_run_text(2, "唤醒后的新回复", true);
    orb_moss_push_bot_progress(2, 4);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &binfo));
    ORB_TEST_EQ_INT((int)binfo.run_seq, 2);
    ORB_TEST_EQ_INT((int)binfo.visible_chars, 4);
    ORB_TEST_EQ_STR(binfo.visible_text, "唤醒后的");

    /* 2. 60s inactivity auto-disconnect while staying on MOSS page MUST clear BOTH lines */
    orb_moss_push_user_text("空闲断线前用户字", false);
    orb_moss_push_bot_start(3, "IDLE-1", true);
    orb_moss_push_bot_run_text(3, "空闲断线前旧字", false);
    orb_moss_push_bot_progress(3, 3);
    int stops_before_idle = s_be_stop_count;
    tick_ui_ms(60500, 500);
    ORB_TEST_EQ_INT(s_be_stop_count, stops_before_idle + 1);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(false, &uinfo));
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &binfo));
    ORB_TEST_CHECK(!uinfo.has_text);
    ORB_TEST_EQ_INT((int)uinfo.visible_chars, 0);
    ORB_TEST_CHECK(!binfo.has_text);
    ORB_TEST_CHECK(!binfo.has_run);
    ORB_TEST_EQ_INT((int)binfo.visible_chars, 0);

    /* 3. Exit + re-enter MOSS page: fresh clean state and new connection first reply works */
    orb_moss_push_state(ORB_MOSS_STATE_SPEAKING);
    orb_moss_push_user_text("退出前用户", false);
    orb_moss_push_bot_start(4, "EXIT-1", true);
    orb_moss_push_bot_run_text(4, "退出前字幕", false);
    orb_moss_push_bot_progress(4, 2);
    enter_fresh_moss_app();
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(false, &uinfo));
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &binfo));
    ORB_TEST_CHECK(!uinfo.has_text);
    ORB_TEST_CHECK(!binfo.has_text);
    ORB_TEST_CHECK(!binfo.has_run);

    orb_moss_push_state(ORB_MOSS_STATE_SPEAKING);
    orb_moss_push_bot_start(5, "REENTER-1", true);
    orb_moss_push_bot_run_text(5, "重进页面首次回复", true);
    orb_moss_push_bot_progress(5, 8);
    ORB_TEST_CHECK(orb_moss_get_subtitle_info(true, &binfo));
    ORB_TEST_EQ_INT((int)binfo.run_seq, 5);
    ORB_TEST_EQ_INT((int)binfo.visible_chars, 8);
    ORB_TEST_EQ_STR(binfo.visible_text, "重进页面首次回复");
}

int main(void)
{
    init_lvgl_and_font();
    ORB_TEST_RUN(test_b1_ui_rejects_stale_run_progress_and_post_freeze_progress);
    ORB_TEST_RUN(test_b3_emoji_only_snapshot_preserves_run_and_progress_cap);
    ORB_TEST_RUN(test_b4_ui_align_snapshot_parity_beyond_256_chars);
    ORB_TEST_RUN(test_ui_ticker_scroll_offset_and_left_fade);
    ORB_TEST_RUN(test_r2_2_ui_rejects_same_run_backward_progress_allows_rev_and_freeze_clamp);
    ORB_TEST_RUN(test_r2_4_ui_sleep_idle_stop_wake_and_reenter_clear_subtitles);
    if (s_host) {
        g_orb_app_moss.on_exit();
        lv_obj_delete(s_host);
        s_host = NULL;
    }
    free(s_font_ui20_buf);
    ORB_TEST_SUMMARY("test_moss_subtitle_ui");
}
