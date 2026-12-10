#include "orb_test.h"
#include "apps/moss/orb_moss.h"
#include "apps/moss/orb_moss_live.h"
#include "apps/orb_live_async.h"
#include "orb_platform_audio.h"
#include "orb_platform_net.h"
#include "svc_live.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Test hooks compiled into orb_moss_live.c when ORB_MOSS_LIVE_TESTING is defined */
void orb_moss_live_test_reset(void);
void orb_moss_live_test_set_live(svc_live_t *live_handle);
void orb_moss_live_test_inject_state(svc_live_state_t st);
void orb_moss_live_test_inject_audio_started(const char *run_id, const char *turn_id,
                                             const char *kind);
void orb_moss_live_test_inject_audio_chunk(const char *run_id, const char *turn_id,
                                           const char *chunk_id, const int16_t *pcm,
                                           size_t samples);
void orb_moss_live_test_inject_input_speech(bool started);
void orb_moss_live_test_inject_input_completed(const char *turn_id, const char *outcome,
                                               const char *run_id);
void orb_moss_live_test_inject_transcript(svc_live_role_t role, const char *text,
                                          bool is_final);
void orb_moss_live_test_inject_transcript_ex(svc_live_role_t role, const char *text,
                                             const char *turn_id, bool is_final,
                                             bool rejected);
void orb_moss_live_test_inject_output_transcript(const char *run_id, const char *turn_id,
                                                 const char *text, bool is_final);
void orb_moss_live_test_inject_response_ended(const char *run_id, const char *turn_id,
                                              const char *status);
void orb_moss_live_test_inject_audio_done(const char *run_id, const char *turn_id);
void orb_moss_live_test_tick_align(uint64_t now_ms);
size_t orb_moss_live_test_align_char_count(void);
bool orb_moss_live_test_align_active(void);
bool orb_moss_live_test_staged_valid(void);
float orb_moss_live_test_align_rate_wps(void);
uint32_t orb_moss_live_test_align_recv_ms(void);
bool orb_moss_live_test_align_audio_dropped(void);
void orb_moss_live_test_inject_transcript_revised(const char *text, const char *turn_id);
void orb_moss_live_test_inject_audio_stop(const char *run_id, const char *turn_id);
int32_t orb_moss_live_test_inject_audio_stop_rc(const char *run_id, const char *turn_id);
void orb_moss_live_test_user_tap_interrupt(void);
void orb_moss_live_test_drain_playback_and_acks(void);
void orb_moss_live_test_inject_interrupted(const char *run_id, const char *turn_id,
                                           const char *partial_text);
void orb_moss_live_test_inject_mic_frame(const int16_t *pcm, size_t samples, bool vad_speech);
void orb_moss_live_test_inject_mic_frame_ex(const int16_t *pcm, size_t samples,
                                            bool vad_speech, float rms, bool aec_active);
void orb_moss_live_test_tick_duck(uint64_t now_ms);
void orb_moss_live_test_drain_uplink(void);
void orb_moss_live_test_get_stats(orb_moss_live_stats_t *out);
bool orb_moss_live_test_barge_in_flushed(void);
size_t orb_moss_live_test_stage_bytes(void);
uint32_t orb_moss_live_test_pending_acks(void);
const char *orb_moss_live_test_pending_user_text(void);
uint32_t orb_moss_live_test_conn_gen(void);
uint64_t orb_moss_live_test_sub_pub_ver(void);
uint64_t orb_moss_live_test_sub_applied_ver(void);
void orb_moss_live_test_inject_stale_sub_snapshot(uint64_t stale_pub_ver, size_t stale_spoken_chars);
void orb_moss_live_test_set_disconnect_window_hook(void (*cb)(void));
void orb_moss_live_test_flush_subtitles(void);
void orb_moss_live_test_explicit_stop(void);
void orb_moss_live_test_start_new_session_gen(void);

/* ---- Platform & UI Spies ---- */

typedef struct {
    bool     is_stopped; /* false = chunk.completed, true = playback.stopped */
    char     run_id[80];
    char     turn_id[32];
    char     chunk_id[32];
    uint32_t played_ms;
} spy_ack_t;

typedef struct {
    lv_async_cb_t cb;
    void         *user_data;
} test_async_item_t;

typedef enum {
    BOT_EV_START = 1,
    BOT_EV_TEXT,
    BOT_EV_PROGRESS,
    BOT_EV_FREEZE,
    BOT_EV_CLEAR,
} bot_ev_type_t;

typedef struct {
    bot_ev_type_t type;
    uint32_t      run_seq;
    bool          flag; /* progressive for START, is_final for TEXT */
    size_t        chars;
    char          run_id[80];
    char          text[192];
} bot_ev_t;

#define TEST_ASYNC_Q_CAP 256
#define TEST_BOT_EV_CAP  256

static test_async_item_t s_async_q[TEST_ASYNC_Q_CAP];
static size_t            s_async_q_head = 0;
static size_t            s_async_q_tail = 0;
static size_t            s_async_q_count = 0;
static bool              s_use_real_lv_async = false;
static bool              s_interleave_worker_tick_on_async = false;
static bool              s_signal_disconnect_on_live_disconnect = false;
static int               s_async_reject_count = 0;
static int               s_async_enqueued_total = 0;
static int               s_async_drained_total = 0;
static int               s_async_rejected_total = 0;

static uint64_t          s_now_ms = 1000;
static int               s_flush_count = 0;
static bool              s_ducked = false;
static int               s_duck_on_count = 0;
static int               s_duck_off_count = 0;
static uint64_t          s_played_samples = 1600;
static svc_live_state_t  s_spy_live_state = SVC_LIVE_STATE_SPEAKING;
static orb_moss_state_t  s_last_ui_state = ORB_MOSS_STATE_IDLE;
static int               s_user_speaking_on_count = 0;
static int               s_user_speaking_off_count = 0;
static bool              s_last_user_speaking = false;
static char              s_last_user_text[192];
static int               s_user_text_pushes = 0;
static char              s_last_bot_text[192];
static int               s_bot_text_pushes = 0;
static int               s_bot_start_count = 0;
static int               s_bot_progress_count = 0;
static int               s_bot_freeze_count = 0;
static int               s_bot_clear_count = 0;
static uint32_t          s_last_bot_run_seq = 0;
static bool              s_last_bot_progressive = false;
static char              s_last_bot_run_id[80];
static size_t            s_last_bot_spoken_chars = 0;
static size_t            s_last_bot_frozen_chars = 0;
static bot_ev_t          s_bot_evs[TEST_BOT_EV_CAP];
static size_t            s_bot_ev_count = 0;
static spy_ack_t         s_ack_log[32];
static int               s_ack_log_count = 0;
static int               s_chunk_fail_count = 0;
static int               s_chunk_fail_rc = ORB_NET_ERR_QUEUE_FULL;
static int               s_stop_fail_count = 0;
static int               s_stop_fail_rc = ORB_NET_ERR_QUEUE_FULL;
static int               s_pcm_tx_count = 0;
static size_t            s_last_pcm_tx_len = 0;

static void drain_real_lvgl_tick(void)
{
    lv_tick_inc(16);
    lv_timer_handler();
}

static bool drain_async_one(void)
{
    if (s_async_q_count == 0) return false;
    test_async_item_t it = s_async_q[s_async_q_head];
    s_async_q_head = (s_async_q_head + 1U) % TEST_ASYNC_Q_CAP;
    s_async_q_count--;
    s_async_drained_total++;
    if (it.cb) it.cb(it.user_data);
    return true;
}

static size_t drain_async_all(void)
{
    size_t n = 0;
    while (drain_async_one()) {
        n++;
    }
    return n;
}

static void async_q_move_to_tail(size_t rel_idx)
{
    if (rel_idx >= s_async_q_count || s_async_q_count <= 1) return;
    size_t pos = (s_async_q_head + rel_idx) % TEST_ASYNC_Q_CAP;
    test_async_item_t saved = s_async_q[pos];
    for (size_t i = rel_idx; i + 1U < s_async_q_count; i++) {
        size_t dst = (s_async_q_head + i) % TEST_ASYNC_Q_CAP;
        size_t src = (s_async_q_head + i + 1U) % TEST_ASYNC_Q_CAP;
        s_async_q[dst] = s_async_q[src];
    }
    size_t last = (s_async_q_head + s_async_q_count - 1U) % TEST_ASYNC_Q_CAP;
    s_async_q[last] = saved;
}

static void record_bot_ev(bot_ev_type_t type, uint32_t run_seq, const char *run_id,
                          const char *text, bool flag, size_t chars)
{
    if (s_bot_ev_count >= TEST_BOT_EV_CAP) return;
    bot_ev_t *ev = &s_bot_evs[s_bot_ev_count++];
    memset(ev, 0, sizeof(*ev));
    ev->type    = type;
    ev->run_seq = run_seq;
    ev->flag    = flag;
    ev->chars   = chars;
    if (run_id) snprintf(ev->run_id, sizeof(ev->run_id), "%s", run_id);
    if (text)   snprintf(ev->text, sizeof(ev->text), "%s", text);
}

static void reset_spies(void)
{
    /* Drain any leftover queued async payloads first so allocated messages are freed */
    while (s_async_q_count > 0) {
        test_async_item_t it = s_async_q[s_async_q_head];
        s_async_q_head = (s_async_q_head + 1U) % TEST_ASYNC_Q_CAP;
        s_async_q_count--;
        free(it.user_data);
    }
    s_async_q_head = 0;
    s_async_q_tail = 0;
    s_async_q_count = 0;
    s_interleave_worker_tick_on_async = false;
    s_signal_disconnect_on_live_disconnect = false;
    orb_moss_live_test_set_disconnect_window_hook(NULL);
    s_async_reject_count = 0;
    s_async_enqueued_total = 0;
    s_async_drained_total = 0;
    s_async_rejected_total = 0;

    s_now_ms = 1000;
    s_flush_count = 0;
    s_ducked = false;
    s_duck_on_count = 0;
    s_duck_off_count = 0;
    s_played_samples = 1600;
    s_spy_live_state = SVC_LIVE_STATE_SPEAKING;
    s_last_ui_state = ORB_MOSS_STATE_IDLE;
    s_user_speaking_on_count = 0;
    s_user_speaking_off_count = 0;
    s_last_user_speaking = false;
    s_last_user_text[0] = '\0';
    s_user_text_pushes = 0;
    s_last_bot_text[0] = '\0';
    s_bot_text_pushes = 0;
    s_bot_start_count = 0;
    s_bot_progress_count = 0;
    s_bot_freeze_count = 0;
    s_bot_clear_count = 0;
    s_last_bot_run_seq = 0;
    s_last_bot_progressive = false;
    s_last_bot_run_id[0] = '\0';
    s_last_bot_spoken_chars = 0;
    s_last_bot_frozen_chars = 0;
    memset(s_bot_evs, 0, sizeof(s_bot_evs));
    s_bot_ev_count = 0;
    memset(s_ack_log, 0, sizeof(s_ack_log));
    s_ack_log_count = 0;
    s_chunk_fail_count = 0;
    s_chunk_fail_rc = ORB_NET_ERR_QUEUE_FULL;
    s_stop_fail_count = 0;
    s_stop_fail_rc = ORB_NET_ERR_QUEUE_FULL;
    s_pcm_tx_count = 0;
    s_last_pcm_tx_len = 0;
}

static void set_state_both(svc_live_state_t st)
{
    s_spy_live_state = st;
    orb_moss_live_test_inject_state(st);
}

orb_moss_emotion_t orb_moss_emotion_from_str(const char *name)
{
    if (!name) return ORB_MOSS_EMO_NEUTRAL;
    if (strcmp(name, "happy") == 0) return ORB_MOSS_EMO_HAPPY;
    return ORB_MOSS_EMO_NEUTRAL;
}

const char *orb_moss_emotion_to_str(orb_moss_emotion_t emotion)
{
    return (emotion == ORB_MOSS_EMO_HAPPY) ? "happy" : "neutral";
}

void orb_moss_push_state(orb_moss_state_t state)
{
    s_last_ui_state = state;
}

void orb_moss_push_emotion(orb_moss_emotion_t emotion, float intensity)
{
    (void)emotion;
    (void)intensity;
}

void orb_moss_push_user_text(const char *text, bool is_final)
{
    (void)is_final;
    s_user_text_pushes++;
    snprintf(s_last_user_text, sizeof(s_last_user_text), "%s", text ? text : "");
}

void orb_moss_push_bot_text(const char *text, bool is_final)
{
    (void)is_final;
    s_bot_text_pushes++;
    snprintf(s_last_bot_text, sizeof(s_last_bot_text), "%s", text ? text : "");
}

void orb_moss_push_bot_start(uint32_t run_seq, const char *run_id, bool progressive)
{
    s_bot_start_count++;
    s_last_bot_run_seq = run_seq;
    s_last_bot_progressive = progressive;
    snprintf(s_last_bot_run_id, sizeof(s_last_bot_run_id), "%s", run_id ? run_id : "");
    s_last_bot_text[0] = '\0';
    record_bot_ev(BOT_EV_START, run_seq, run_id, NULL, progressive, 0);
}

void orb_moss_push_bot_run_text(uint32_t run_seq, const char *text, bool is_final)
{
    s_bot_text_pushes++;
    s_last_bot_run_seq = run_seq;
    snprintf(s_last_bot_text, sizeof(s_last_bot_text), "%s", text ? text : "");
    record_bot_ev(BOT_EV_TEXT, run_seq, NULL, text, is_final, 0);
}

void orb_moss_push_bot_progress(uint32_t run_seq, size_t spoken_chars)
{
    s_bot_progress_count++;
    s_last_bot_run_seq = run_seq;
    s_last_bot_spoken_chars = spoken_chars;
    record_bot_ev(BOT_EV_PROGRESS, run_seq, NULL, NULL, false, spoken_chars);
}

void orb_moss_push_bot_freeze(uint32_t run_seq, size_t frozen_chars)
{
    s_bot_freeze_count++;
    s_last_bot_run_seq = run_seq;
    s_last_bot_frozen_chars = frozen_chars;
    record_bot_ev(BOT_EV_FREEZE, run_seq, NULL, NULL, false, frozen_chars);
}

void orb_moss_push_bot_clear(void)
{
    s_bot_clear_count++;
    s_last_bot_text[0] = '\0';
    record_bot_ev(BOT_EV_CLEAR, 0, NULL, NULL, false, 0);
}

void orb_moss_push_level(float mic, float speaker)
{
    (void)mic;
    (void)speaker;
}

void orb_moss_push_user_speaking(bool active)
{
    s_last_user_speaking = active;
    if (active) s_user_speaking_on_count++;
    else s_user_speaking_off_count++;
}

bool orb_live_async_call(lv_async_cb_t cb, void *user_data)
{
    if (s_interleave_worker_tick_on_async && user_data == NULL) {
        s_interleave_worker_tick_on_async = false;
        s_now_ms += 500;
        s_played_samples += 8000;
        orb_moss_live_test_tick_align(s_now_ms);
    }
    if (s_async_reject_count > 0) {
        s_async_reject_count--;
        s_async_rejected_total++;
        return false;
    }
    if (s_use_real_lv_async) {
        if (lv_async_call(cb, user_data) != LV_RESULT_OK) {
            s_async_rejected_total++;
            return false;
        }
        s_async_enqueued_total++;
        return true;
    }
    if (s_async_q_count >= TEST_ASYNC_Q_CAP) {
        s_async_rejected_total++;
        return false;
    }
    s_async_q[s_async_q_tail].cb        = cb;
    s_async_q[s_async_q_tail].user_data = user_data;
    s_async_q_tail = (s_async_q_tail + 1U) % TEST_ASYNC_Q_CAP;
    s_async_q_count++;
    s_async_enqueued_total++;
    return true;
}

float orb_live_rms_to_level(float rms) { return rms; }

uint64_t orb_net_now_ms(void) { return s_now_ms; }
void *orb_net_malloc(size_t size) { return malloc(size ? size : 1); }
void *orb_net_calloc(size_t n, size_t size) { return calloc(n ? n : 1, size ? size : 1); }
void orb_net_free(void *ptr) { free(ptr); }
bool orb_net_get_api_key(char *out, size_t out_cap)
{
    if (out && out_cap) out[0] = '\0';
    return false;
}

bool orb_audio_mic_start(const orb_audio_mic_cfg_t *cfg, orb_audio_mic_cb_t cb, void *ud)
{
    (void)cfg; (void)cb; (void)ud;
    return false;
}
void orb_audio_mic_stop(void) {}
float orb_audio_mic_get_rms(void) { return 0.25f; }
size_t orb_audio_play_write(const int16_t *pcm, size_t samples, uint32_t timeout_ms)
{
    (void)pcm; (void)timeout_ms;
    return samples;
}
uint64_t orb_audio_play_flush(void)
{
    s_flush_count++;
    s_ducked = false;
    return s_played_samples;
}
uint64_t orb_audio_play_get_played_samples(void) { return s_played_samples; }
size_t orb_audio_play_get_buffered_samples(void) { return 0; }
float orb_audio_play_get_rms(void) { return 0.2f; }
void orb_audio_play_set_stream_active(bool active)
{
    if (!active) s_ducked = false;
}
void orb_audio_play_set_duck(bool duck)
{
    s_ducked = duck;
    if (duck) s_duck_on_count++;
    else s_duck_off_count++;
}
bool orb_audio_play_is_ducked(void) { return s_ducked; }
void orb_audio_play_get_stats(orb_audio_play_stats_t *out, bool reset)
{
    (void)reset;
    if (out) memset(out, 0, sizeof(*out));
}
void orb_audio_mic_get_stats(orb_audio_mic_stats_t *out, bool reset)
{
    (void)reset;
    if (out) memset(out, 0, sizeof(*out));
}
void orb_net_set_realtime_ps(bool enable) { (void)enable; }
bool orb_net_is_realtime_ps_active(void) { return false; }

bool svc_live_has_api_key_override(void) { return false; }
bool svc_live_resolve_api_key(char *buf, size_t buf_size, const char **out_source)
{
    if (out_source) *out_source = "nvs";
    return orb_net_get_api_key(buf, buf_size);
}
svc_live_t *svc_live_create(const svc_live_config_t *cfg) { (void)cfg; return NULL; }
int svc_live_connect(svc_live_t *live) { (void)live; return -1; }
void svc_live_disconnect(svc_live_t *live)
{
    (void)live;
    if (s_signal_disconnect_on_live_disconnect) {
        s_spy_live_state = SVC_LIVE_STATE_DISCONNECTED;
        orb_moss_live_test_inject_state(SVC_LIVE_STATE_DISCONNECTED);
    }
}
void svc_live_destroy(svc_live_t *live) { (void)live; }
void svc_live_poll(svc_live_t *live) { (void)live; }
int svc_live_send_pcm(svc_live_t *live, const uint8_t *pcm, size_t len)
{
    (void)live; (void)pcm;
    s_pcm_tx_count++;
    s_last_pcm_tx_len = len;
    return 0;
}
int svc_live_set_mic(svc_live_t *live, bool enabled) { (void)live; (void)enabled; return 0; }
int svc_live_chunk_played(svc_live_t *live, const char *r, const char *t, const char *c)
{
    (void)live;
    if (s_chunk_fail_count > 0) {
        s_chunk_fail_count--;
        return s_chunk_fail_rc;
    }
    if (s_ack_log_count < 32) {
        spy_ack_t *a = &s_ack_log[s_ack_log_count++];
        memset(a, 0, sizeof(*a));
        a->is_stopped = false;
        snprintf(a->run_id, sizeof(a->run_id), "%s", r ? r : "");
        snprintf(a->turn_id, sizeof(a->turn_id), "%s", t ? t : "");
        snprintf(a->chunk_id, sizeof(a->chunk_id), "%s", c ? c : "");
    }
    return 0;
}
int svc_live_playback_stopped(svc_live_t *live, const char *r, const char *t, uint32_t ms)
{
    (void)live;
    if (s_stop_fail_count > 0) {
        s_stop_fail_count--;
        return s_stop_fail_rc;
    }
    if (s_ack_log_count < 32) {
        spy_ack_t *a = &s_ack_log[s_ack_log_count++];
        memset(a, 0, sizeof(*a));
        a->is_stopped = true;
        snprintf(a->run_id, sizeof(a->run_id), "%s", r ? r : "");
        snprintf(a->turn_id, sizeof(a->turn_id), "%s", t ? t : "");
        a->played_ms = ms;
    }
    return 0;
}
svc_live_state_t svc_live_get_state(const svc_live_t *live)
{
    (void)live;
    return s_spy_live_state;
}
bool svc_live_get_ws_stats(const svc_live_t *live, orb_ws_tx_stats_t *out)
{
    (void)live;
    if (out) memset(out, 0, sizeof(*out));
    return false;
}
svc_live_emotion_t svc_live_parse_emotion(const char *str)
{
    return (svc_live_emotion_t)orb_moss_emotion_from_str(str);
}

/* ---- State Machine Tests ---- */

static void test_server_only_stop_and_rejection(void)
{
    reset_spies();
    orb_moss_live_test_reset();

    /* Enter READY -> SPEAKING */
    orb_moss_live_test_inject_state(SVC_LIVE_STATE_READY);
    ORB_TEST_CHECK(s_async_q_count > 0);
    ORB_TEST_CHECK(drain_async_all() > 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);

    orb_moss_live_test_inject_state(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-1", "1", "speech");
    drain_async_all();
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_CHECK(!orb_moss_live_test_barge_in_flushed());

    /* 1. Local loud VAD mic frames MUST NOT stop playback locally */
    int16_t loud[320];
    for (int i = 0; i < 320; i++) loud[i] = 12000;
    for (int f = 0; f < 10; f++) {
        orb_moss_live_test_inject_mic_frame(loud, 320, true);
    }
    drain_async_all();
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);
    ORB_TEST_CHECK(!orb_moss_live_test_barge_in_flushed());

    /* 2. Server input.speech.started during SPEAKING lights up duplex halo,
     *    updates revised user caption, and NEVER stops playback */
    orb_moss_live_test_inject_input_speech(true);
    drain_async_all();
    ORB_TEST_EQ_INT(s_user_speaking_on_count, 1);
    ORB_TEST_CHECK(s_last_user_speaking);
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);

    orb_moss_live_test_inject_transcript_revised("嗯", "2");
    drain_async_all();
    ORB_TEST_EQ_INT(s_user_text_pushes, 1);
    ORB_TEST_EQ_STR(s_last_user_text, "嗯");
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);

    /* 3. speech.stopped during SPEAKING MUST keep listening halo active and NOT reject yet;
     *    only input.completed(outcome="no_response") confirms rejection and fades halo out. */
    orb_moss_live_test_inject_input_speech(false);
    drain_async_all();
    ORB_TEST_EQ_INT(s_user_speaking_off_count, 0);
    ORB_TEST_CHECK(s_last_user_speaking); /* Stays "listening" while server decides */
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);

    orb_moss_live_stats_t st;
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.barge_in_rejections, 0);

    orb_moss_live_test_inject_input_completed("2", "no_response", "");
    drain_async_all();
    ORB_TEST_EQ_INT(s_user_speaking_off_count, 1);
    ORB_TEST_CHECK(!s_last_user_speaking);
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);
    ORB_TEST_CHECK(!orb_moss_live_test_barge_in_flushed());

    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.input_speech_started, 1);
    ORB_TEST_EQ_INT(st.input_speech_stopped, 1);
    ORB_TEST_EQ_INT(st.transcript_revised, 1);
    ORB_TEST_EQ_INT(st.barge_in_rejections, 1);
    ORB_TEST_EQ_INT(st.barge_in_stops, 0);

    /* 4. Real server barge-in where speech.stopped + transcript.done arrive BEFORE response.audio.stop:
     *    halo stays active after speech.stopped, transcript is NOT rejected, and response.audio.stop
     *    flushes playback, promotes user text, and switches UI to LISTENING. */
    orb_moss_live_test_inject_input_speech(true);
    drain_async_all();
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);
    ORB_TEST_CHECK(s_last_user_speaking);

    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "赶紧救我！", "3", true, false);
    drain_async_all();
    ORB_TEST_CHECK(s_last_user_speaking); /* Still listening until audio.stop arrives */
    ORB_TEST_EQ_STR(s_last_user_text, "赶紧救我！");
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.barge_in_rejections, 1); /* Unchanged — NOT falsely rejected */

    orb_moss_live_test_inject_audio_stop("run-1", "1");
    drain_async_all();
    ORB_TEST_EQ_INT(s_flush_count, 1);
    ORB_TEST_CHECK(orb_moss_live_test_barge_in_flushed());
    ORB_TEST_CHECK(!s_last_user_speaking);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "赶紧救我！");

    orb_moss_live_test_inject_interrupted("run-1", "1", "好呀");
    orb_moss_live_test_inject_input_completed("3", "response", "run-2");
    drain_async_all();
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.barge_in_stops, 1);
    ORB_TEST_EQ_INT(st.interrupted_events, 1);
    ORB_TEST_EQ_INT(st.barge_in_rejections, 1);
}

static void test_bounded_ack_queue_for_server_stop_and_tap_interrupt(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    int16_t pcm[1600]; /* 100 ms @ 16 kHz */
    memset(pcm, 0x10, sizeof(pcm));

    /* 1. Server response.audio.stop path: callback returns -1 (no direct WS TX on RX stack),
     *    queues pre-stop completed chunk ACK + playback.stopped, worker drains in strict order. */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-ack-1", "1", "speech");
    orb_moss_live_test_inject_audio_chunk("run-ack-1", "1", "1", pcm, 1600);
    orb_moss_live_test_inject_audio_chunk("run-ack-1", "1", "2", pcm, 1600);
    orb_moss_live_test_inject_audio_chunk("run-ack-1", "1", "3", pcm, 1600);
    ORB_TEST_CHECK(orb_moss_live_test_stage_bytes() > 0);

    /* Simulate 150 ms played (chunk 1 complete [0..1600], chunk 2 partial 800 samples = 50 ms) */
    s_played_samples = 2400;
    int32_t rc = orb_moss_live_test_inject_audio_stop_rc("run-ack-1", "1");
    ORB_TEST_EQ_INT(rc, -1);
    ORB_TEST_EQ_INT(s_flush_count, 1);
    ORB_TEST_EQ_INT(s_ack_log_count, 0); /* Zero direct sends inside WS RX callback */
    ORB_TEST_EQ_INT(orb_moss_live_test_stage_bytes(), 0);
    ORB_TEST_EQ_INT(orb_moss_live_test_pending_acks(), 2);

    /* Worker drains bounded ACK queue in READY state (after svc_live transitions to READY) */
    s_spy_live_state = SVC_LIVE_STATE_READY;
    orb_moss_live_test_drain_playback_and_acks();
    ORB_TEST_EQ_INT(orb_moss_live_test_pending_acks(), 0);
    ORB_TEST_EQ_INT(s_ack_log_count, 2);
    ORB_TEST_CHECK(!s_ack_log[0].is_stopped);
    ORB_TEST_EQ_STR(s_ack_log[0].run_id, "run-ack-1");
    ORB_TEST_EQ_STR(s_ack_log[0].turn_id, "1");
    ORB_TEST_EQ_STR(s_ack_log[0].chunk_id, "1");
    ORB_TEST_CHECK(s_ack_log[1].is_stopped);
    ORB_TEST_EQ_STR(s_ack_log[1].run_id, "run-ack-1");
    ORB_TEST_EQ_STR(s_ack_log[1].turn_id, "1");
    ORB_TEST_EQ_INT(s_ack_log[1].played_ms, 50);

    /* 2. User tap-on-face interrupt path: immediate local flush + same bounded ACK order */
    s_ack_log_count = 0;
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 4000; /* Audio driver continuous sample counter */
    orb_moss_live_test_inject_audio_started("run-ack-2", "2", "speech");
    orb_moss_live_test_inject_audio_chunk("run-ack-2", "2", "1", pcm, 1600);
    orb_moss_live_test_inject_audio_chunk("run-ack-2", "2", "2", pcm, 1600);
    orb_moss_live_test_inject_audio_chunk("run-ack-2", "2", "3", pcm, 1600);

    /* 1600 samples of chunk 1 played + 800 samples (50 ms) of chunk 2 */
    s_played_samples = 4000 + 2400;
    orb_moss_live_test_user_tap_interrupt();
    drain_async_all();
    ORB_TEST_EQ_INT(s_flush_count, 2);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);
    ORB_TEST_EQ_INT(orb_moss_live_test_pending_acks(), 0);
    ORB_TEST_EQ_INT(s_ack_log_count, 2);
    ORB_TEST_CHECK(!s_ack_log[0].is_stopped);
    ORB_TEST_EQ_STR(s_ack_log[0].run_id, "run-ack-2");
    ORB_TEST_EQ_STR(s_ack_log[0].chunk_id, "1");
    ORB_TEST_CHECK(s_ack_log[1].is_stopped);
    ORB_TEST_EQ_STR(s_ack_log[1].run_id, "run-ack-2");
    ORB_TEST_EQ_INT(s_ack_log[1].played_ms, 50);
}

static void test_disconnect_conn_gen_cleans_playback_acks_and_subtitles(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    int16_t pcm[1600];
    memset(pcm, 0x20, sizeof(pcm));

    set_state_both(SVC_LIVE_STATE_READY);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "你好小圆", "1", true, false);
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-dc-1", "1", "speech");
    orb_moss_live_test_inject_output_transcript("run-dc-1", "1", "我在听呢", false);
    orb_moss_live_test_inject_audio_chunk("run-dc-1", "1", "1", pcm, 1600);
    orb_moss_live_test_inject_audio_chunk("run-dc-1", "1", "2", pcm, 1600);
    orb_moss_live_test_inject_input_speech(true);
    drain_async_all();
    ORB_TEST_CHECK(s_last_user_speaking);
    ORB_TEST_CHECK(orb_moss_live_test_stage_bytes() > 0);

    /* Queue ACKs via audio_stop without draining, then start a second run so BOTH
     * pending_acks > 0 AND stage_bytes > 0 are populated simultaneously at disconnect. */
    s_played_samples = 1600;
    (void)orb_moss_live_test_inject_audio_stop_rc("run-dc-1", "1");
    ORB_TEST_CHECK(orb_moss_live_test_pending_acks() > 0);
    orb_moss_live_test_inject_audio_started("run-dc-2", "2", "speech");
    orb_moss_live_test_inject_audio_chunk("run-dc-2", "2", "1", pcm, 1600);
    orb_moss_live_test_inject_input_speech(true);
    drain_async_all();
    ORB_TEST_CHECK(s_last_user_speaking);
    ORB_TEST_CHECK(orb_moss_live_test_stage_bytes() > 0);

    uint32_t g0 = orb_moss_live_test_conn_gen();
    int flushes_before = s_flush_count;

    /* Disconnect -> RECONNECT_WAIT must flush playback, stage, ack_q, halo, subtitles */
    set_state_both(SVC_LIVE_STATE_RECONNECT_WAIT);
    drain_async_all();
    ORB_TEST_EQ_INT(orb_moss_live_test_conn_gen(), g0 + 1);
    ORB_TEST_EQ_INT(s_flush_count, flushes_before + 1);
    ORB_TEST_EQ_INT(orb_moss_live_test_stage_bytes(), 0);
    ORB_TEST_EQ_INT(orb_moss_live_test_pending_acks(), 0);
    ORB_TEST_CHECK(!s_last_user_speaking);
    ORB_TEST_EQ_STR(s_last_user_text, "");
    ORB_TEST_EQ_STR(s_last_bot_text, "");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_CONNECTING);

    /* Worker poll during RECONNECT_WAIT MUST NOT drain or send any stale ACKs */
    s_ack_log_count = 0;
    orb_moss_live_test_drain_playback_and_acks();
    ORB_TEST_EQ_INT(s_ack_log_count, 0);
}

static void test_rejected_tail_across_speaking_to_ready_boundary(void)
{
    reset_spies();
    orb_moss_live_test_reset();

    /* User asks a real question in READY */
    set_state_both(SVC_LIVE_STATE_READY);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "我好难过", "1", true, false);
    drain_async_all();
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");
    ORB_TEST_EQ_STR(s_last_user_text, "我好难过");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_THINKING);

    /* MOSS starts speaking */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-rj-1", "1", "speech");

    /* Concurrent interference during SPEAKING (named turn="2") */
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_transcript_revised("哎呀", "2");
    drain_async_all();
    /* Concurrent revised must NOT overwrite pending_user_text */
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");

    /* Server rejects via input.completed(outcome="no_response") while still SPEAKING */
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_test_inject_input_completed("2", "no_response", "");
    drain_async_all();
    orb_moss_live_stats_t st;
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.barge_in_rejections, 1);

    /* Playback finishes -> state transitions to READY BEFORE trailing transcript.done arrives */
    set_state_both(SVC_LIVE_STATE_READY);
    drain_async_all();
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);
    int pushes_before = s_user_text_pushes;

    /* Trailing input.transcript.done for turn="2" arrives in READY:
     * MUST NOT overwrite user subtitle, pending_user_text, last_user_text, or enter THINKING! */
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "哎呀，我水杯放哪儿去了",
                                            "2", true, false);
    drain_async_all();
    ORB_TEST_EQ_INT(s_user_text_pushes, pushes_before);
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_STR(st.last_user_text, "我好难过");

    /* Anonymous rejection (no revised before input.completed(no_response)) crossing SPEAKING -> READY */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-rj-2", "2", "speech");
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_test_inject_input_completed("", "no_response", "");
    set_state_both(SVC_LIVE_STATE_READY);
    drain_async_all();
    pushes_before = s_user_text_pushes;
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "嗯嗯", "3", true, false);
    drain_async_all();
    ORB_TEST_EQ_INT(s_user_text_pushes, pushes_before);
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);

    /* Genuine new utterance in READY MUST work normally */
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "明天天气怎么样", "4", true, false);
    drain_async_all();
    ORB_TEST_EQ_INT(s_user_text_pushes, pushes_before + 1);
    ORB_TEST_EQ_STR(s_last_user_text, "明天天气怎么样");
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "明天天气怎么样");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_THINKING);
}

static void test_rejected_speech_stopped_after_playback_end_no_thinking(void)
{
    reset_spies();
    orb_moss_live_test_reset();

    /* Establish prior accepted user context */
    set_state_both(SVC_LIVE_STATE_READY);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "我好难过", "1", true, false);
    drain_async_all();
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_THINKING);

    /* MOSS starts speaking */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-pb-1", "1", "speech");

    /* Overlapping user speech begins during SPEAKING (named turn="2") */
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_transcript_revised("哎呀", "2");
    drain_async_all();
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");

    /* Playback finishes -> state returns to READY BEFORE speech.stopped arrives (NO audio.stop!) */
    set_state_both(SVC_LIVE_STATE_READY);
    drain_async_all();
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);

    /* Now input.speech.stopped + input.completed(no_response) arrive in READY -> attributed as rejected */
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_test_inject_input_completed("2", "no_response", "");
    drain_async_all();
    orb_moss_live_stats_t st;
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.barge_in_rejections, 1);

    /* Trailing input.transcript.done for turn="2" arrives in READY:
     * UI MUST stay LISTENING (never THINKING), pending_user_text & last_user_text untouched. */
    int pushes_before = s_user_text_pushes;
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "哎呀，我水杯放哪儿去了",
                                            "2", true, false);
    drain_async_all();
    ORB_TEST_EQ_INT(s_user_text_pushes, pushes_before);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_STR(st.last_user_text, "我好难过");

    /* Accepted overlapping speech when playback finishes naturally before speech.stopped:
     * transcript.done arrives -> input.completed(outcome="response") promotes it to THINKING! */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-pb-2", "2", "speech");
    orb_moss_live_test_inject_input_speech(true);
    set_state_both(SVC_LIVE_STATE_READY);
    drain_async_all();
    pushes_before = s_user_text_pushes;
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "今天天气怎么样啊？", "3", true, false);
    orb_moss_live_test_inject_input_completed("3", "response", "run-pb-3");
    drain_async_all();
    ORB_TEST_EQ_INT(s_user_text_pushes, pushes_before + 1);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_THINKING);
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "今天天气怎么样啊？");
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.barge_in_rejections, 1);

    /* Non-overlapping READY utterance that receives input.completed(no_response) exits THINKING */
    set_state_both(SVC_LIVE_STATE_READY);
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "咳", "4", true, false);
    drain_async_all();
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_THINKING);
    orb_moss_live_test_inject_input_completed("4", "no_response", "");
    drain_async_all();
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);

    /* Subsequent genuine utterance in READY MUST enter THINKING normally */
    pushes_before = s_user_text_pushes;
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "明天天气怎么样", "5", true, false);
    drain_async_all();
    ORB_TEST_EQ_INT(s_user_text_pushes, pushes_before + 1);
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "明天天气怎么样");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_THINKING);
}

static void test_ack_queue_requeues_and_retries_on_ws_backpressure(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    int16_t pcm[1600];
    memset(pcm, 0x12, sizeof(pcm));

    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-bp-ack", "1", "speech");
    orb_moss_live_test_inject_audio_chunk("run-bp-ack", "1", "1", pcm, 1600);
    orb_moss_live_test_inject_audio_chunk("run-bp-ack", "1", "2", pcm, 1600);
    s_played_samples = 2400; /* chunk 1 complete + 50 ms of chunk 2 */

    ORB_TEST_EQ_INT(orb_moss_live_test_inject_audio_stop_rc("run-bp-ack", "1"), -1);
    ORB_TEST_EQ_INT(orb_moss_live_test_pending_acks(), 2);

    /* Inject WS queue-full on first chunk ACK and first two playback.stopped attempts */
    s_spy_live_state = SVC_LIVE_STATE_READY;
    s_chunk_fail_count = 1;
    s_chunk_fail_rc = ORB_NET_ERR_QUEUE_FULL;
    s_stop_fail_count = 2;
    s_stop_fail_rc = ORB_NET_ERR_QUEUE_FULL;

    /* Pass 1: chunk 1 fails -> MUST be requeued at head, stats unchanged */
    orb_moss_live_test_drain_playback_and_acks();
    ORB_TEST_EQ_INT(orb_moss_live_test_pending_acks(), 2);
    ORB_TEST_EQ_INT(s_ack_log_count, 0);
    orb_moss_live_stats_t st;
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.chunks_acked, 0);

    /* Pass 2: chunk 1 succeeds, playback.stopped fails (1/2) -> playback.stopped MUST stay queued */
    orb_moss_live_test_drain_playback_and_acks();
    ORB_TEST_EQ_INT(orb_moss_live_test_pending_acks(), 1);
    ORB_TEST_EQ_INT(s_ack_log_count, 1);
    ORB_TEST_CHECK(!s_ack_log[0].is_stopped);
    ORB_TEST_EQ_STR(s_ack_log[0].chunk_id, "1");
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.chunks_acked, 1);

    /* Pass 3: playback.stopped fails (2/2) -> STILL queued */
    orb_moss_live_test_drain_playback_and_acks();
    ORB_TEST_EQ_INT(orb_moss_live_test_pending_acks(), 1);
    ORB_TEST_EQ_INT(s_ack_log_count, 1);

    /* Pass 4: playback.stopped succeeds -> delivered in strict order after chunk 1 */
    orb_moss_live_test_drain_playback_and_acks();
    ORB_TEST_EQ_INT(orb_moss_live_test_pending_acks(), 0);
    ORB_TEST_EQ_INT(s_ack_log_count, 2);
    ORB_TEST_CHECK(s_ack_log[1].is_stopped);
    ORB_TEST_EQ_STR(s_ack_log[1].run_id, "run-bp-ack");
    ORB_TEST_EQ_INT(s_ack_log[1].played_ms, 50);

    /* User tap interrupt under backpressure: playback.stopped MUST survive and send on retry */
    s_ack_log_count = 0;
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 4000;
    orb_moss_live_test_inject_audio_started("run-bp-tap", "2", "speech");
    orb_moss_live_test_inject_audio_chunk("run-bp-tap", "2", "1", pcm, 1600);
    s_played_samples = 4800; /* 50 ms */
    s_stop_fail_count = 1;
    orb_moss_live_test_user_tap_interrupt();
    ORB_TEST_EQ_INT(s_ack_log_count, 0);
    ORB_TEST_EQ_INT(orb_moss_live_test_pending_acks(), 1);

    s_spy_live_state = SVC_LIVE_STATE_READY;
    orb_moss_live_test_drain_playback_and_acks();
    ORB_TEST_EQ_INT(orb_moss_live_test_pending_acks(), 0);
    ORB_TEST_EQ_INT(s_ack_log_count, 1);
    ORB_TEST_CHECK(s_ack_log[0].is_stopped);
    ORB_TEST_EQ_STR(s_ack_log[0].run_id, "run-bp-tap");
    ORB_TEST_EQ_INT(s_ack_log[0].played_ms, 50);
}

static void step_playback_ms(uint32_t total_ms, uint32_t step_ms, bool drain_each)
{
    uint32_t elapsed = 0;
    while (elapsed < total_ms) {
        uint32_t dt = (total_ms - elapsed < step_ms) ? (total_ms - elapsed) : step_ms;
        s_played_samples += (uint64_t)dt * 16ULL; /* 16 samples/ms @ 16 kHz */
        s_now_ms += dt;
        orb_moss_live_test_tick_align(s_now_ms);
        if (drain_each) {
            drain_async_all();
        }
        elapsed += dt;
    }
}

/* ---- P3 Subtitle Regression Tests (B1, B2, I1, I2, I3, I4) ---- */

static void test_b1_stale_run_progress_and_disconnect_gen_race(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    int16_t pcm[3200]; /* 200 ms @ 16 kHz */
    memset(pcm, 0x08, sizeof(pcm));

    /* 1. Run A queues PROGRESS; Run B starts + posts TEXT before A:PROGRESS is consumed.
     *    Move A:PROGRESS after B:START/B:TEXT (reproducing worker-vs-RX enqueue race). */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-b1-a", "1", "speech");
    orb_moss_live_test_inject_output_transcript("run-b1-a", "1", "第一轮一二三四五六", true);
    for (int i = 0; i < 10; i++) {
        orb_moss_live_test_inject_audio_chunk("run-b1-a", "1", "1", pcm, 3200);
    }
    drain_async_all();
    uint32_t seq_a = s_last_bot_run_seq;
    ORB_TEST_CHECK(seq_a >= 1);

    /* Tick align for Run A -> queues PROGRESS(seq_a) without draining yet */
    s_played_samples = 16000; /* 1000 ms */
    s_now_ms += 100;
    orb_moss_live_test_tick_align(s_now_ms);
    ORB_TEST_EQ_INT((int)s_async_q_count, 1);

    /* Run B starts and delivers text before A's progress reaches LVGL;
     * single-channel coalescing keeps 1 pending subtitle callback + 1 state callback. */
    s_played_samples = 16000;
    orb_moss_live_test_inject_audio_started("run-b1-b", "2", "speech");
    orb_moss_live_test_inject_output_transcript("run-b1-b", "2", "第二轮测试", false);
    ORB_TEST_EQ_INT((int)s_async_q_count, 2);

    /* Reorder A:PROGRESS (index 0) behind B:START + B:TEXT */
    async_q_move_to_tail(0);
    size_t ev_before = s_bot_ev_count;
    int prog_before = s_bot_progress_count;
    drain_async_all();

    /* B:START and B:TEXT must apply; stale A:PROGRESS MUST be dropped by LVGL consumer */
    bool saw_b_start = false;
    bool saw_b_text  = false;
    bool saw_stale_prog = false;
    uint32_t seq_b = 0;
    for (size_t i = ev_before; i < s_bot_ev_count; i++) {
        if (s_bot_evs[i].type == BOT_EV_START && strcmp(s_bot_evs[i].run_id, "run-b1-b") == 0) {
            saw_b_start = true;
            seq_b = s_bot_evs[i].run_seq;
        } else if (s_bot_evs[i].type == BOT_EV_TEXT && s_bot_evs[i].run_seq == seq_b) {
            saw_b_text = true;
        } else if (s_bot_evs[i].type == BOT_EV_PROGRESS) {
            saw_stale_prog = true;
        }
    }
    ORB_TEST_CHECK(saw_b_start);
    ORB_TEST_CHECK(saw_b_text);
    ORB_TEST_CHECK(seq_b > seq_a);
    ORB_TEST_CHECK(!saw_stale_prog);
    ORB_TEST_EQ_INT(s_bot_progress_count, prog_before);

    /* 2. Run B queues PROGRESS(seq_b), then FREEZE(seq_b) overtakes it -> delayed PROGRESS dropped */
    /* Run A had 32000 samples enqueued without flush, so Run B starts at sample 32000. */
    for (int i = 0; i < 10; i++) {
        orb_moss_live_test_inject_audio_chunk("run-b1-b", "2", "1", pcm, 3200);
    }
    s_played_samples = 32000 + 12800; /* 800 ms into Run B */
    s_now_ms += 100;
    orb_moss_live_test_tick_align(s_now_ms);
    ORB_TEST_EQ_INT((int)s_async_q_count, 1); /* queued B:PROGRESS */

    s_played_samples = 32000 + 3200; /* stop flushed earlier at 200 ms */
    orb_moss_live_test_inject_audio_stop("run-b1-b", "2");
    async_q_move_to_tail(0); /* delayed B:PROGRESS arrives AFTER B:FREEZE */

    int freeze_before = s_bot_freeze_count;
    prog_before = s_bot_progress_count;
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_freeze_count, freeze_before + 1);
    ORB_TEST_EQ_INT(s_bot_progress_count, prog_before); /* post-freeze PROGRESS dropped */

    /* 3. Disconnect conn_gen race: Run C queues PROGRESS(conn_gen=1), then disconnect bumps conn_gen=2 */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 35200;
    orb_moss_live_test_inject_audio_started("run-b1-c", "3", "speech");
    orb_moss_live_test_inject_output_transcript("run-b1-c", "3", "断线前的一句话", true);
    for (int i = 0; i < 10; i++) {
        orb_moss_live_test_inject_audio_chunk("run-b1-c", "3", "1", pcm, 3200);
    }
    drain_async_all();

    s_played_samples = 35200 + 16000;
    s_now_ms += 100;
    orb_moss_live_test_tick_align(s_now_ms);
    ORB_TEST_EQ_INT((int)s_async_q_count, 1); /* C:PROGRESS(conn_gen=1) queued */

    int clear_before = s_bot_clear_count;
    prog_before = s_bot_progress_count;
    set_state_both(SVC_LIVE_STATE_RECONNECT_WAIT);
    drain_async_all();

    ORB_TEST_EQ_INT(s_bot_progress_count, prog_before); /* stale conn_gen=1 progress dropped */
    ORB_TEST_EQ_INT(s_bot_clear_count, clear_before + 1);
}

static void test_b2_early_text_before_audio_and_text_only_after_stop(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    int16_t pcm[3200]; /* 200 ms */
    memset(pcm, 0x05, sizeof(pcm));

    /* 1. Text arrives BEFORE audio.started for the same run_id -> staged & adopted cleanly */
    set_state_both(SVC_LIVE_STATE_READY);
    drain_async_all();
    s_bot_ev_count = 0;

    orb_moss_live_test_inject_output_transcript("run-b2-early", "1", "早到的", false);
    orb_moss_live_test_inject_output_transcript("run-b2-early", "1", "早到的一整句话", true);
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_start_count, 0); /* still staged awaiting audio.started or response.ended */

    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-b2-early", "1", "speech");
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_start_count, 1);
    ORB_TEST_CHECK(s_last_bot_progressive);
    ORB_TEST_EQ_STR(s_last_bot_run_id, "run-b2-early");
    ORB_TEST_EQ_STR(s_last_bot_text, "早到的一整句话");
    ORB_TEST_EQ_INT((int)orb_moss_live_test_align_char_count(), 7);

    /* Feed audio + play to completion in realistic 50 ms ticks -> all 7 chars revealed */
    for (int i = 0; i < 10; i++) {
        orb_moss_live_test_inject_audio_chunk("run-b2-early", "1", "1", pcm, 3200);
    }
    orb_moss_live_test_inject_audio_done("run-b2-early", "1");
    step_playback_ms(2000, 50, true);
    ORB_TEST_EQ_INT((int)s_last_bot_spoken_chars, 7);

    /* 2. Interrupt Run A, then verify:
     *    - late text for stopped Run A is dropped;
     *    - next text-only backchannel Run B ("嗯") with response.ended is NOT swallowed! */
    orb_moss_live_test_inject_audio_started("run-b2-stop", "2", "speech");
    orb_moss_live_test_inject_output_transcript("run-b2-stop", "2", "第一轮被打断的话", false);
    orb_moss_live_test_inject_audio_chunk("run-b2-stop", "2", "1", pcm, 3200);
    drain_async_all();

    s_played_samples += 1600;
    orb_moss_live_test_inject_audio_stop("run-b2-stop", "2");
    orb_moss_live_test_inject_interrupted("run-b2-stop", "2", "第一轮");
    drain_async_all();

    int text_pushes_after_stop = s_bot_text_pushes;
    /* Late trailing text for the stopped run MUST be dropped */
    orb_moss_live_test_inject_output_transcript("run-b2-stop", "2", "第一轮被打断的话尾巴", true);
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_text_pushes, text_pushes_after_stop);

    /* Next turn: text-only reply ("嗯") with no audio.started, confirmed by response.ended */
    orb_moss_live_test_inject_output_transcript("run-b2-bc", "3", "嗯", true);
    orb_moss_live_test_inject_response_ended("run-b2-bc", "3", "completed");
    drain_async_all();
    ORB_TEST_EQ_STR(s_last_bot_run_id, "run-b2-bc");
    ORB_TEST_CHECK(!s_last_bot_progressive);
    ORB_TEST_EQ_STR(s_last_bot_text, "嗯");
    ORB_TEST_EQ_INT(s_bot_text_pushes, text_pushes_after_stop + 1);

    /* 3. response.ended arriving BEFORE trailing output.transcript.done still promotes directly */
    int starts_before_oob = s_bot_start_count;
    s_now_ms += 100;
    orb_moss_live_test_inject_response_ended("run-b2-oob", "4", "completed");
    orb_moss_live_test_inject_output_transcript("run-b2-oob", "4", "好的", true);
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_start_count, starts_before_oob + 1);
    ORB_TEST_EQ_STR(s_last_bot_run_id, "run-b2-oob");
    ORB_TEST_CHECK(!s_last_bot_progressive);
    ORB_TEST_EQ_STR(s_last_bot_text, "好的");
}

static void test_i1_subtitle_delivery_failure_retries_until_acked(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    int16_t pcm[3200]; /* 200 ms */
    memset(pcm, 0x06, sizeof(pcm));

    /* 1. Reject START & TEXT async delivery initially, then recover on next tick */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    drain_async_all();

    s_played_samples = 0;
    s_async_reject_count = 3;
    orb_moss_live_test_inject_audio_started("run-i1", "1", "speech");
    orb_moss_live_test_inject_output_transcript("run-i1", "1", "重试测试文字", true);
    drain_async_all();
    ORB_TEST_CHECK(s_async_rejected_total >= 2);
    ORB_TEST_EQ_INT(s_bot_start_count, 0);
    ORB_TEST_EQ_INT(s_bot_text_pushes, 0);

    s_async_reject_count = 0;
    s_now_ms += 100;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_start_count, 1);
    ORB_TEST_EQ_INT(s_bot_text_pushes, 1);
    ORB_TEST_EQ_STR(s_last_bot_text, "重试测试文字");

    /* 2. Play partway, then let final PROGRESS fail delivery -> even with zero subsequent
     *    spoken_chars change, next tick MUST retry and deliver; once acked, no duplicates. */
    for (int i = 0; i < 10; i++) {
        orb_moss_live_test_inject_audio_chunk("run-i1", "1", "1", pcm, 3200);
    }
    orb_moss_live_test_inject_audio_done("run-i1", "1");
    step_playback_ms(1600, 50, true);
    ORB_TEST_CHECK(s_last_bot_spoken_chars < 6);
    int prog_before_final = s_bot_progress_count;

    /* Advance to full 2000 ms so spoken_chars reaches 6, but reject that final PROGRESS */
    s_async_reject_count = 10;
    step_playback_ms(400, 50, true);
    ORB_TEST_EQ_INT(s_bot_progress_count, prog_before_final);

    /* Next tick with identical s_played_samples (spoken stays 6, zero new change) MUST retry! */
    s_async_reject_count = 0;
    s_now_ms += 100;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_progress_count, prog_before_final + 1);
    ORB_TEST_EQ_INT((int)s_last_bot_spoken_chars, 6);

    /* Once acked, identical tick MUST NOT spam duplicate PROGRESS */
    s_now_ms += 100;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_progress_count, prog_before_final + 1);

    /* 3. FREEZE fails delivery -> recovers on retry */
    orb_moss_live_test_inject_audio_started("run-i1-f", "2", "speech");
    orb_moss_live_test_inject_output_transcript("run-i1-f", "2", "冻结重试测试", true);
    orb_moss_live_test_inject_audio_chunk("run-i1-f", "2", "1", pcm, 3200);
    drain_async_all();

    s_async_reject_count = 4; /* reject FREEZE + user_speaking + level + state */
    s_played_samples += 1600;
    orb_moss_live_test_inject_audio_stop("run-i1-f", "2");
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_freeze_count, 0);

    s_async_reject_count = 0;
    s_now_ms += 100;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_freeze_count, 1);

    /* 4. CLEAR fails delivery on disconnect -> recovers on retry */
    int clears_before = s_bot_clear_count;
    s_async_reject_count = 5;
    set_state_both(SVC_LIVE_STATE_RECONNECT_WAIT);
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_clear_count, clears_before);

    s_async_reject_count = 0;
    s_now_ms += 100;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_clear_count, clears_before + 1);
    ORB_TEST_EQ_STR(s_last_user_text, "");
}

static void test_i2_live_ema_not_learned_before_playback_or_after_stop(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    int16_t pcm[3200]; /* 200 ms */
    memset(pcm, 0x07, sizeof(pcm));

    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-i2-stop", "1", "speech");
    orb_moss_live_test_inject_output_transcript("run-i2-stop", "1", "一二三四", true);
    for (int i = 0; i < 10; i++) {
        orb_moss_live_test_inject_audio_chunk("run-i2-stop", "1", "1", pcm, 3200);
    }
    /* Server sends audio.done immediately while local playback is still at 0 ms */
    orb_moss_live_test_inject_audio_done("run-i2-stop", "1");
    drain_async_all();

    float init_rate = orb_moss_live_test_align_rate_wps();
    ORB_TEST_CHECK(fabsf(init_rate - 5.15f) < 0.001f);

    /* User interrupts at 1000 ms -> interrupted run MUST NOT update EMA */
    s_played_samples = 16000;
    orb_moss_live_test_inject_audio_stop("run-i2-stop", "1");
    drain_async_all();
    ORB_TEST_CHECK(fabsf(orb_moss_live_test_align_rate_wps() - 5.15f) < 0.001f);

    /* Next run: 14 chars in 2000 ms (7.0 wps, within [3.0, 7.5]) played to natural end -> EMA updates */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 16000;
    orb_moss_live_test_inject_audio_started("run-i2-ok", "2", "speech");
    orb_moss_live_test_inject_output_transcript("run-i2-ok", "2",
                                                "一二三四五六七八九十甲乙丙丁", true);
    for (int i = 0; i < 10; i++) {
        orb_moss_live_test_inject_audio_chunk("run-i2-ok", "2", "1", pcm, 3200);
    }
    orb_moss_live_test_inject_audio_done("run-i2-ok", "2");
    /* Mid-playback (1000 ms played of 2000 ms): still must NOT have learned yet */
    step_playback_ms(1000, 50, true);
    ORB_TEST_CHECK(fabsf(orb_moss_live_test_align_rate_wps() - 5.15f) < 0.001f);

    /* Natural playback completion (2000 ms played): NOW EMA learns 0.65*5.15 + 0.35*7.0 = 5.7975 */
    step_playback_ms(1000, 50, true);
    float learned = orb_moss_live_test_align_rate_wps();
    ORB_TEST_CHECK(fabsf(learned - 5.7975f) < 0.01f);
}

static void test_i3_interrupted_missing_text_preserves_frozen_chars(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    int16_t pcm[3200]; /* 200 ms */
    memset(pcm, 0x09, sizeof(pcm));

    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-i3", "1", "speech");
    orb_moss_live_test_inject_output_transcript("run-i3", "1", "一二三四五六七八九十", true);
    for (int i = 0; i < 10; i++) {
        orb_moss_live_test_inject_audio_chunk("run-i3", "1", "1", pcm, 3200);
    }
    step_playback_ms(1000, 50, true);

    orb_moss_live_test_inject_audio_stop("run-i3", "1");
    drain_async_all();
    size_t frozen0 = s_last_bot_frozen_chars;
    ORB_TEST_CHECK(frozen0 >= 3);

    /* 1. Missing text (NULL) -> MUST preserve frozen_chars (NOT clamp to 0) */
    orb_moss_live_test_inject_interrupted("run-i3", "1", NULL);
    drain_async_all();
    ORB_TEST_EQ_INT((int)s_last_bot_frozen_chars, (int)frozen0);

    /* 2. Empty text ("") -> MUST preserve frozen_chars */
    orb_moss_live_test_inject_interrupted("run-i3", "1", "");
    drain_async_all();
    ORB_TEST_EQ_INT((int)s_last_bot_frozen_chars, (int)frozen0);

    /* 3. Emoji-only text (sanitizes to empty) -> MUST preserve frozen_chars */
    orb_moss_live_test_inject_interrupted("run-i3", "1", "😀");
    drain_async_all();
    ORB_TEST_EQ_INT((int)s_last_bot_frozen_chars, (int)frozen0);

    /* 4. Valid shorter calibration prefix ("一二") -> clamps down to 2 */
    orb_moss_live_test_inject_interrupted("run-i3", "1", "一二");
    drain_async_all();
    ORB_TEST_EQ_INT((int)s_last_bot_frozen_chars, 2);
}

static void test_i4_stage_overflow_excludes_dropped_duration_and_ema(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    /* Downlink staging ring is 512 KB (524288 bytes = 262144 samples = 16384 ms @ 16 kHz) */
    int16_t chunk8k[8192]; /* 16384 B = 512 ms */
    memset(chunk8k, 0x04, sizeof(chunk8k));
    int16_t chunk1600[1600]; /* 3200 B = 100 ms */
    memset(chunk1600, 0x04, sizeof(chunk1600));

    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-i4", "1", "speech");
    orb_moss_live_test_inject_output_transcript("run-i4", "1", "一二三四五六七八九十", true);
    float rate_before = orb_moss_live_test_align_rate_wps();

    /* Fill 31 * 16384 B = 507904 B (15872 ms) + 4 * 3200 B = 12800 B (400 ms) + 1984 B (992 samples = 62 ms)
     * -> 522688 B buffered, leaving exactly 1600 B (800 samples = 50 ms) free. */
    for (int i = 0; i < 31; i++) {
        orb_moss_live_test_inject_audio_chunk("run-i4", "1", "1", chunk8k, 8192);
    }
    for (int i = 0; i < 4; i++) {
        orb_moss_live_test_inject_audio_chunk("run-i4", "1", "2", chunk1600, 1600);
    }
    orb_moss_live_test_inject_audio_chunk("run-i4", "1", "3", chunk1600, 992);
    ORB_TEST_EQ_INT((int)orb_moss_live_test_stage_bytes(), 522688);
    ORB_TEST_EQ_INT((int)orb_moss_live_test_align_recv_ms(), 16334);
    ORB_TEST_CHECK(!orb_moss_live_test_align_audio_dropped());

    /* 1. Partial accept: inject 3200 B (100 ms) when only 1600 B (50 ms) is free.
     *    recv_audio_ms MUST increase by ONLY 50 ms (to 16384 ms), NOT 100 ms! */
    orb_moss_live_test_inject_audio_chunk("run-i4", "1", "4", chunk1600, 1600);
    ORB_TEST_EQ_INT((int)orb_moss_live_test_stage_bytes(), 524288);
    ORB_TEST_EQ_INT((int)orb_moss_live_test_align_recv_ms(), 16384);
    ORB_TEST_CHECK(orb_moss_live_test_align_audio_dropped());

    /* 2. Full reject: staging ring is 100% full (0 B free); inject another 3200 B (100 ms).
     *    recv_audio_ms MUST stay 16384 ms (NOT 16484 ms)! */
    orb_moss_live_test_inject_audio_chunk("run-i4", "1", "5", chunk1600, 1600);
    ORB_TEST_EQ_INT((int)orb_moss_live_test_stage_bytes(), 524288);
    ORB_TEST_EQ_INT((int)orb_moss_live_test_align_recv_ms(), 16384);
    ORB_TEST_CHECK(orb_moss_live_test_align_audio_dropped());

    /* 3. Playback finishes buffered 16384 ms: all 10 chars reveal cleanly, EMA stays untouched */
    orb_moss_live_test_inject_audio_done("run-i4", "1");
    step_playback_ms(16400, 100, true);
    ORB_TEST_EQ_INT((int)s_last_bot_spoken_chars, 10);
    ORB_TEST_CHECK(fabsf(orb_moss_live_test_align_rate_wps() - rate_before) < 0.001f);
}

static void test_r2_1_real_lvgl_async_early_text_text_only_freeze_and_clear_same_frame(void)
{
    lv_init();
    s_use_real_lv_async = true;

    /* 1. Early text adopted with audio.started in a single real LVGL timer cycle */
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    orb_moss_live_test_inject_output_transcript("run-r21-early", "1", "文本抢先", true);
    orb_moss_live_test_inject_audio_started("run-r21-early", "1", "speech");
    drain_real_lvgl_tick();
    ORB_TEST_EQ_INT(s_bot_start_count, 1);
    ORB_TEST_EQ_INT(s_bot_text_pushes, 1);
    ORB_TEST_CHECK(s_last_bot_progressive);
    ORB_TEST_EQ_STR(s_last_bot_run_id, "run-r21-early");
    ORB_TEST_EQ_STR(s_last_bot_text, "文本抢先");
    ORB_TEST_EQ_INT((int)orb_moss_live_test_align_char_count(), 4);

    /* 2. Pure text reply (transcript.done + response.ended) in a single real LVGL cycle */
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    orb_moss_live_test_inject_output_transcript("run-r21-textonly", "2", "嗯", true);
    orb_moss_live_test_inject_response_ended("run-r21-textonly", "2", "completed");
    drain_real_lvgl_tick();
    ORB_TEST_EQ_INT(s_bot_start_count, 1);
    ORB_TEST_EQ_INT(s_bot_text_pushes, 1);
    ORB_TEST_CHECK(!s_last_bot_progressive);
    ORB_TEST_EQ_STR(s_last_bot_run_id, "run-r21-textonly");
    ORB_TEST_EQ_STR(s_last_bot_text, "嗯");

    /* 3. TEXT + FREEZE arriving in the same real LVGL frame (TEXT must apply before FREEZE) */
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-r21-freeze", "3", "speech");
    drain_real_lvgl_tick();

    orb_moss_live_test_inject_output_transcript("run-r21-freeze", "3", "同帧到达且立即打断", false);
    s_played_samples = 4800; /* 300 ms */
    orb_moss_live_test_inject_audio_stop("run-r21-freeze", "3");
    drain_real_lvgl_tick();
    ORB_TEST_EQ_INT(s_bot_text_pushes, 1);
    ORB_TEST_EQ_STR(s_last_bot_text, "同帧到达且立即打断");
    ORB_TEST_EQ_INT(s_bot_freeze_count, 1);
    ORB_TEST_CHECK(s_last_bot_frozen_chars >= 1);
    int text_idx = -1, freeze_idx = -1;
    for (size_t i = 0; i < s_bot_ev_count; i++) {
        if (s_bot_evs[i].type == BOT_EV_TEXT) text_idx = (int)i;
        if (s_bot_evs[i].type == BOT_EV_FREEZE) freeze_idx = (int)i;
    }
    ORB_TEST_CHECK(text_idx >= 0 && freeze_idx > text_idx);

    /* 4. TEXT + CLEAR arriving in the same real LVGL frame (both lines must end cleared) */
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-r21-clear", "4", "speech");
    orb_moss_live_test_inject_output_transcript("run-r21-clear", "4", "旧字幕", false);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "旧用户字", "4", false, false);
    drain_real_lvgl_tick();
    ORB_TEST_EQ_STR(s_last_bot_text, "旧字幕");
    ORB_TEST_EQ_STR(s_last_user_text, "旧用户字");

    orb_moss_live_test_inject_output_transcript("run-r21-clear", "4", "同帧待清的新字", false);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "同帧待清用户字", "4", false, false);
    set_state_both(SVC_LIVE_STATE_RECONNECT_WAIT);
    drain_real_lvgl_tick();
    ORB_TEST_CHECK(s_bot_clear_count >= 1);
    ORB_TEST_EQ_STR(s_last_bot_text, "");
    ORB_TEST_EQ_STR(s_last_user_text, "");
    ORB_TEST_CHECK(s_bot_ev_count > 0 && s_bot_evs[s_bot_ev_count - 1U].type == BOT_EV_CLEAR);

    /* 5. Apply-after-ack under real LVGL: rejected async enqueue keeps pub_ver unacked until applied */
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    drain_real_lvgl_tick();
    s_async_reject_count = 3;
    orb_moss_live_test_inject_audio_started("run-r21-ack", "5", "speech");
    orb_moss_live_test_inject_output_transcript("run-r21-ack", "5", "应用后才确认", true);
    drain_real_lvgl_tick();
    ORB_TEST_EQ_INT(s_bot_start_count, 0);
    ORB_TEST_EQ_INT(s_bot_text_pushes, 0);

    s_async_reject_count = 0;
    s_now_ms += 100;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_real_lvgl_tick();
    ORB_TEST_EQ_INT(s_bot_start_count, 1);
    ORB_TEST_EQ_INT(s_bot_text_pushes, 1);
    ORB_TEST_EQ_STR(s_last_bot_text, "应用后才确认");

    /* Once applied by LVGL, subsequent idle ticks must NOT re-push duplicate START/TEXT */
    s_now_ms += 100;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_real_lvgl_tick();
    ORB_TEST_EQ_INT(s_bot_start_count, 1);
    ORB_TEST_EQ_INT(s_bot_text_pushes, 1);

    s_use_real_lv_async = false;
    lv_deinit();
}

static void test_r2_2_same_run_rx_retry_worker_tick_interleave_never_regresses(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-r22", "1", "speech");
    orb_moss_live_test_inject_output_transcript("run-r22", "1", "一二三四五六七八九十", false);
    drain_async_all();

    /* 1. Reject a 1-char progress publish; then during RX transcript retry, interleave a worker
     *    tick that advances spoken_chars to 4 before RX finishes enqueueing.
     *    Delivered progress MUST stay monotonic (4, never 4 -> 1). */
    s_async_reject_count = 1;
    s_now_ms += 50;
    s_played_samples += 1600; /* 100 ms -> 1 char */
    orb_moss_live_test_tick_align(s_now_ms);
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_progress_count, 0);

    s_interleave_worker_tick_on_async = true;
    orb_moss_live_test_inject_output_transcript("run-r22", "1", "一二三四五六七八九十一", false);
    drain_async_all();

    size_t prev_chars = 0;
    int prog_seen = 0;
    for (size_t i = 0; i < s_bot_ev_count; i++) {
        if (s_bot_evs[i].type == BOT_EV_PROGRESS) {
            ORB_TEST_CHECK(s_bot_evs[i].chars >= prev_chars);
            prev_chars = s_bot_evs[i].chars;
            prog_seen++;
        }
    }
    ORB_TEST_CHECK(prog_seen >= 1);
    ORB_TEST_CHECK(s_last_bot_spoken_chars >= 4);
    uint64_t applied_now = orb_moss_live_test_sub_applied_ver();
    ORB_TEST_EQ_INT((int)applied_now, (int)orb_moss_live_test_sub_pub_ver());

    /* 2. Direct stale pub_ver snapshot MUST be rejected by LVGL consumer (never overwrites newer) */
    int prog_before_stale = s_bot_progress_count;
    size_t chars_before_stale = s_last_bot_spoken_chars;
    orb_moss_live_test_inject_stale_sub_snapshot(applied_now - 1U, 1);
    ORB_TEST_EQ_INT(s_bot_progress_count, prog_before_stale);
    ORB_TEST_EQ_INT((int)s_last_bot_spoken_chars, (int)chars_before_stale);

    /* 3. Legitimate shorter text revision MUST still clamp visible progress down */
    orb_moss_live_test_inject_output_transcript("run-r22", "1", "一二", false);
    drain_async_all();
    ORB_TEST_EQ_STR(s_last_bot_text, "一二");
    ORB_TEST_EQ_INT((int)s_last_bot_spoken_chars, 2);

    /* 4. Legitimate freeze clamp-down MUST still reduce frozen chars */
    orb_moss_live_test_inject_audio_stop("run-r22", "1");
    orb_moss_live_test_inject_interrupted("run-r22", "1", "一");
    drain_async_all();
    ORB_TEST_EQ_INT((int)s_last_bot_frozen_chars, 1);
}

static void test_r2_3_late_audio_after_400ms_restores_alignment_and_interrupt_truncates(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    int16_t pcm[3200]; /* 200 ms */
    memset(pcm, 0x05, sizeof(pcm));

    /* 1. Final transcript arrives early; >350ms (400ms) passes with no audio and no response.ended.
     *    Conservative staging MUST NOT prematurely promote to direct text-only display. */
    set_state_both(SVC_LIVE_STATE_READY);
    drain_async_all();
    s_played_samples = 0;

    orb_moss_live_test_inject_output_transcript("run-r23-late", "1", "早到的完整文本", true);
    s_now_ms += 400;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_start_count, 0);
    ORB_TEST_EQ_INT(s_bot_text_pushes, 0);

    /* 2. Same-run audio.started arrives after +400ms -> MUST enter progressive alignment mode */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-r23-late", "1", "speech");
    for (int i = 0; i < 10; i++) {
        orb_moss_live_test_inject_audio_chunk("run-r23-late", "1", "1", pcm, 3200);
    }
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_start_count, 1);
    ORB_TEST_CHECK(s_last_bot_progressive);
    ORB_TEST_CHECK(orb_moss_live_test_align_active());
    ORB_TEST_EQ_INT(s_bot_text_pushes, 1);
    ORB_TEST_EQ_STR(s_last_bot_text, "早到的完整文本");
    ORB_TEST_EQ_INT((int)orb_moss_live_test_align_char_count(), 7);

    /* 3. Playback advances 200ms -> progressive reveal constrained strictly by playback (< 7) */
    step_playback_ms(200, 50, true);
    ORB_TEST_CHECK(s_bot_progress_count >= 1);
    ORB_TEST_CHECK(s_last_bot_spoken_chars >= 1 && s_last_bot_spoken_chars < 7);

    /* 4. Mid-sentence barge-in interrupt MUST freeze & clamp to spoken prefix */
    orb_moss_live_test_inject_audio_stop("run-r23-late", "1");
    orb_moss_live_test_inject_interrupted("run-r23-late", "1", "早");
    drain_async_all();
    ORB_TEST_CHECK(s_bot_freeze_count >= 1);
    ORB_TEST_EQ_INT((int)s_last_bot_frozen_chars, 1);

    /* 5. Explicit no-audio terminal state (response.ended status=completed) displays text-only */
    int starts_before = s_bot_start_count;
    orb_moss_live_test_inject_output_transcript("run-r23-text", "2", "好的", true);
    orb_moss_live_test_inject_response_ended("run-r23-text", "2", "completed");
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_start_count, starts_before + 1);
    ORB_TEST_CHECK(!s_last_bot_progressive);
    ORB_TEST_EQ_STR(s_last_bot_text, "好的");

    /* 6. Cancelled response.ended MUST discard staged text instead of showing it */
    starts_before = s_bot_start_count;
    orb_moss_live_test_inject_output_transcript("run-r23-cancel", "3", "不该显示的取消文本", true);
    orb_moss_live_test_inject_response_ended("run-r23-cancel", "3", "cancelled");
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_start_count, starts_before);

    /* 7. Defensive recovery: even if audio.started arrives after direct display on the same run,
     *    alignment MUST reactivate, switch to progressive reveal, and respect subsequent barge-in. */
    starts_before = s_bot_start_count;
    orb_moss_live_test_inject_output_transcript("run-r23-recover", "4", "延迟到达的同轮语音", true);
    orb_moss_live_test_inject_response_ended("run-r23-recover", "4", "completed");
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_start_count, starts_before + 1);
    ORB_TEST_CHECK(!s_last_bot_progressive);
    ORB_TEST_CHECK(!orb_moss_live_test_align_active());

    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-r23-recover", "4", "speech");
    for (int i = 0; i < 10; i++) {
        orb_moss_live_test_inject_audio_chunk("run-r23-recover", "4", "1", pcm, 3200);
    }
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_start_count, starts_before + 2);
    ORB_TEST_CHECK(s_last_bot_progressive);
    ORB_TEST_CHECK(orb_moss_live_test_align_active());
    ORB_TEST_EQ_STR(s_last_bot_text, "延迟到达的同轮语音");
    ORB_TEST_EQ_INT((int)orb_moss_live_test_align_char_count(), 9);

    int prog_before = s_bot_progress_count;
    step_playback_ms(200, 50, true);
    ORB_TEST_CHECK(s_bot_progress_count > prog_before);
    ORB_TEST_CHECK(s_last_bot_spoken_chars >= 1 && s_last_bot_spoken_chars < 9);
    orb_moss_live_test_inject_audio_stop("run-r23-recover", "4");
    orb_moss_live_test_inject_interrupted("run-r23-recover", "4", "延迟");
    drain_async_all();
    ORB_TEST_EQ_INT((int)s_last_bot_frozen_chars, 2);
}

static void test_staged_nonfinal_and_orphan_snapshot_expires_after_ttl(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    set_state_both(SVC_LIVE_STATE_READY);
    drain_async_all();

    /* 1. Lone non-final staged partial stays alive while actively updated (< 5s),
     *    then expires and is discarded after 5s of inactivity (NOT promoted to direct text). */
    orb_moss_live_test_inject_output_transcript("run-ttl-1", "1", "过期的中间", false);
    ORB_TEST_CHECK(orb_moss_live_test_staged_valid());

    s_now_ms += 3000;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_async_all();
    ORB_TEST_CHECK(orb_moss_live_test_staged_valid());
    ORB_TEST_EQ_INT(s_bot_start_count, 0);

    /* Refreshing staged partial resets the 5s TTL window */
    orb_moss_live_test_inject_output_transcript("run-ttl-1", "1", "过期的中间结果", false);
    s_now_ms += 3000;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_async_all();
    ORB_TEST_CHECK(orb_moss_live_test_staged_valid());
    ORB_TEST_EQ_INT(s_bot_start_count, 0);

    /* 5s without update or audio binding -> expired & discarded (never shown as direct text) */
    s_now_ms += 5000;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_async_all();
    ORB_TEST_CHECK(!orb_moss_live_test_staged_valid());
    ORB_TEST_EQ_INT(s_bot_start_count, 0);
    ORB_TEST_EQ_INT(s_bot_text_pushes, 0);

    /* Even if same run_id starts audio 10s later, expired partial MUST NOT pollute it */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-ttl-1", "1", "speech");
    drain_async_all();
    ORB_TEST_EQ_INT((int)orb_moss_live_test_align_char_count(), 0);
    ORB_TEST_EQ_STR(s_last_bot_text, "");

    /* 2. Orphan final transcript without audio.started or response.ended ALSO expires at 5s
     *    without being misclassified as a confirmed text-only reply (even without prior tick). */
    int starts_before = s_bot_start_count;
    int texts_before  = s_bot_text_pushes;
    orb_moss_live_test_inject_output_transcript("run-ttl-final", "2", "无终态孤立终稿", true);
    ORB_TEST_CHECK(orb_moss_live_test_staged_valid());
    s_now_ms += 6000;
    /* Direct response.ended after TTL expiry MUST NOT resurrect expired text */
    orb_moss_live_test_inject_response_ended("run-ttl-final", "2", "completed");
    drain_async_all();
    ORB_TEST_CHECK(!orb_moss_live_test_staged_valid());
    ORB_TEST_EQ_INT(s_bot_start_count, starts_before);
    ORB_TEST_EQ_INT(s_bot_text_pushes, texts_before);

    /* 3. Contrast: explicit response.ended within TTL IS a valid text-only terminal state */
    orb_moss_live_test_inject_output_transcript("run-ttl-ok", "3", "明确纯文本", true);
    s_now_ms += 1000;
    orb_moss_live_test_inject_response_ended("run-ttl-ok", "3", "completed");
    drain_async_all();
    ORB_TEST_CHECK(!orb_moss_live_test_staged_valid());
    ORB_TEST_EQ_INT(s_bot_start_count, starts_before + 1);
    ORB_TEST_CHECK(!s_last_bot_progressive);
    ORB_TEST_EQ_STR(s_last_bot_text, "明确纯文本");
}

static bool s_r24_window_cleared_immediately = false;

static void r24_disconnect_window_flush_cb(void)
{
    orb_moss_live_test_set_disconnect_window_hook(NULL);
    orb_moss_live_test_flush_subtitles();
    drain_async_all();
    s_r24_window_cleared_immediately =
        (s_bot_clear_count == 1 && strcmp(s_last_bot_text, "") == 0 && strcmp(s_last_user_text, "") == 0);
}

static void test_r2_4_disconnect_window_race_explicit_stop_and_reconnect_first_reply(void)
{
    /* 1. Disconnect window concurrency race: worker flushes + LVGL drains immediately after
     *    reset_connection_runtime_state releases play_mu. Cutoff conn_gen MUST already match
     *    atomically so CLEAR is accepted immediately inside the window (never rejected). */
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-r24-dc", "1", "speech");
    orb_moss_live_test_inject_output_transcript("run-r24-dc", "1", "掉线前字幕", false);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "用户中间结果", "1", false, false);
    drain_async_all();
    ORB_TEST_EQ_STR(s_last_bot_text, "掉线前字幕");
    ORB_TEST_EQ_STR(s_last_user_text, "用户中间结果");

    s_r24_window_cleared_immediately = false;
    orb_moss_live_test_set_disconnect_window_hook(r24_disconnect_window_flush_cb);
    set_state_both(SVC_LIVE_STATE_RECONNECT_WAIT);
    drain_async_all();
    s_now_ms += 100;
    orb_moss_live_test_tick_align(s_now_ms);
    drain_async_all();
    ORB_TEST_CHECK(s_r24_window_cleared_immediately);
    ORB_TEST_EQ_INT(s_bot_clear_count, 1);
    ORB_TEST_EQ_STR(s_last_bot_text, "");
    ORB_TEST_EQ_STR(s_last_user_text, "");

    /* New connection after reconnect receives first reply cleanly */
    set_state_both(SVC_LIVE_STATE_READY);
    drain_async_all();
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-r24-reconn", "2", "speech");
    orb_moss_live_test_inject_output_transcript("run-r24-reconn", "2", "重连后首次回复", true);
    drain_async_all();
    ORB_TEST_EQ_STR(s_last_bot_run_id, "run-r24-reconn");
    ORB_TEST_EQ_STR(s_last_bot_text, "重连后首次回复");
    step_playback_ms(200, 50, true);
    ORB_TEST_CHECK(s_last_bot_spoken_chars >= 1);

    /* 2. Explicit session stop (moss_live_stop + worker_stop_session) with synchronous
     *    svc_live_disconnect -> DISCONNECTED callback MUST deliver CLEAR under new session_gen
     *    and clear BOTH bot and user subtitles (and deactivate align). */
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-r24-stop", "1", "speech");
    orb_moss_live_test_inject_output_transcript("run-r24-stop", "1", "尚未播完", false);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "没结束的用户文本", "2", false, false);
    drain_async_all();
    ORB_TEST_EQ_STR(s_last_bot_text, "尚未播完");
    ORB_TEST_EQ_STR(s_last_user_text, "没结束的用户文本");

    s_signal_disconnect_on_live_disconnect = true;
    orb_moss_live_test_explicit_stop();
    drain_async_all();
    s_signal_disconnect_on_live_disconnect = false;
    ORB_TEST_CHECK(!orb_moss_live_test_align_active());
    ORB_TEST_CHECK(s_bot_clear_count >= 1);
    ORB_TEST_EQ_STR(s_last_bot_text, "");
    ORB_TEST_EQ_STR(s_last_user_text, "");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_IDLE);

    /* 3. Wake / start new session after explicit stop: first reply delivers cleanly */
    orb_moss_live_test_start_new_session_gen();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-r24-wake", "3", "speech");
    orb_moss_live_test_inject_output_transcript("run-r24-wake", "3", "停会唤醒后首句", true);
    drain_async_all();
    ORB_TEST_EQ_STR(s_last_bot_run_id, "run-r24-wake");
    ORB_TEST_EQ_STR(s_last_bot_text, "停会唤醒后首句");
    step_playback_ms(200, 50, true);
    ORB_TEST_CHECK(s_last_bot_spoken_chars >= 1);
}

static void test_r3_shutdown_rebuild_preserves_sub_versions_and_applies_new_turn(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    /* Session 1: drive user text, bot run, progressive alignment, explicit stop clear,
     * and a second bot run so ui_sub retains non-zero applied_pub_ver, clear_seq,
     * user_rev, bot_run_seq, bot_text_rev, bot_progress_rev, and bot_freeze_rev. */
    set_state_both(SVC_LIVE_STATE_READY);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "关闭前用户提问", "1", true, false);
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-r3-pre-1", "1", "speech");
    orb_moss_live_test_inject_output_transcript("run-r3-pre-1", "1", "关闭前第一轮回复内容", true);
    drain_async_all();
    step_playback_ms(250, 50, true);
    ORB_TEST_EQ_STR(s_last_user_text, "关闭前用户提问");
    ORB_TEST_EQ_STR(s_last_bot_text, "关闭前第一轮回复内容");
    ORB_TEST_CHECK(s_last_bot_spoken_chars >= 1);

    orb_moss_live_test_explicit_stop();
    drain_async_all();
    ORB_TEST_CHECK(s_bot_clear_count >= 1);

    orb_moss_live_test_start_new_session_gen();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    orb_moss_live_test_inject_audio_started("run-r3-pre-2", "2", "speech");
    orb_moss_live_test_inject_output_transcript("run-r3-pre-2", "2", "关闭前第二轮回复", true);
    drain_async_all();
    step_playback_ms(200, 50, true);
    orb_moss_live_test_inject_interrupted("run-r3-pre-2", "2", "关闭前");
    drain_async_all();

    uint64_t pre_pub_ver = orb_moss_live_test_sub_pub_ver();
    ORB_TEST_CHECK(pre_pub_ver >= 8);
    ORB_TEST_EQ_INT((int)orb_moss_live_test_sub_applied_ver(), (int)pre_pub_ver);

    /* Queue an unconsumed snapshot just before real shutdown so a pending LVGL
     * callback remains in the async queue across scratch teardown. */
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "未消费待处理", "3", false, false);
    ORB_TEST_CHECK(s_async_q_count > 0);

    /* Real non-ESP shutdown path: start worker, then orb_moss_live_shutdown()
     * joins worker and frees scratch without resetting LVGL-side ui_sub. */
    orb_moss_live_backend()->start(NULL);
    orb_moss_live_shutdown();

    /* Pending LVGL callback after scratch is freed must be a safe no-op. */
    drain_async_all();
    ORB_TEST_EQ_STR(s_last_user_text, "");

    /* Rebuild scratch (without resetting ui_sub) and start a new session + reply turn. */
    orb_moss_live_test_flush_subtitles();
    uint64_t rebuilt_pub_ver = orb_moss_live_test_sub_pub_ver();
    ORB_TEST_CHECK(rebuilt_pub_ver >= pre_pub_ver);
    ORB_TEST_EQ_INT((int)orb_moss_live_test_sub_applied_ver(), (int)rebuilt_pub_ver);

    int clears_before = s_bot_clear_count;
    int starts_before = s_bot_start_count;
    int texts_before  = s_bot_text_pushes;
    int prog_before   = s_bot_progress_count;

    orb_moss_live_test_start_new_session_gen();
    drain_async_all();
    ORB_TEST_EQ_INT(s_bot_clear_count, clears_before + 1);

    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    set_state_both(SVC_LIVE_STATE_READY);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "重建后用户新问题", "4", true, false);
    drain_async_all();
    ORB_TEST_EQ_STR(s_last_user_text, "重建后用户新问题");

    set_state_both(SVC_LIVE_STATE_SPEAKING);
    s_played_samples = 0;
    s_last_bot_spoken_chars = 0;
    orb_moss_live_test_inject_audio_started("run-r3-post", "4", "speech");
    orb_moss_live_test_inject_output_transcript("run-r3-post", "4", "重建后新一轮完整字幕回复", true);
    drain_async_all();
    step_playback_ms(300, 50, true);

    ORB_TEST_EQ_INT(s_bot_start_count, starts_before + 1);
    ORB_TEST_EQ_INT(s_bot_text_pushes, texts_before + 1);
    ORB_TEST_CHECK(s_bot_progress_count > prog_before);
    ORB_TEST_EQ_STR(s_last_bot_run_id, "run-r3-post");
    ORB_TEST_EQ_STR(s_last_bot_text, "重建后新一轮完整字幕回复");
    ORB_TEST_CHECK(s_last_bot_spoken_chars >= 1);
    ORB_TEST_CHECK(orb_moss_live_test_sub_pub_ver() > rebuilt_pub_ver);
    ORB_TEST_EQ_INT((int)orb_moss_live_test_sub_applied_ver(),
                    (int)orb_moss_live_test_sub_pub_ver());
}

static void test_local_duck_trigger_restore_stop_and_timeout(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);

    int16_t pcm[320]; /* 20 ms @ 16 kHz */
    memset(pcm, 0x12, sizeof(pcm));

    /* 0. input.speech.started in READY MUST NOT duck playback */
    set_state_both(SVC_LIVE_STATE_READY);
    s_now_ms = 1500;
    orb_moss_live_test_inject_input_speech(true);
    drain_async_all();
    ORB_TEST_CHECK(!s_ducked);
    ORB_TEST_EQ_INT(s_duck_on_count, 0);

    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-dk-1", "1", "speech");
    drain_async_all();
    s_now_ms = 2000;

    /* 1. P0-4: Local mic frames (even loud VAD=true frames) MUST NOT false-trigger ducking */
    for (int i = 0; i < 15; i++) {
        s_now_ms += 20;
        orb_moss_live_test_inject_mic_frame_ex(pcm, 320, true, 0.25f, true);
    }
    ORB_TEST_CHECK(!s_ducked);
    ORB_TEST_EQ_INT(s_duck_on_count, 0);

    /* 2. Server input.speech.started during SPEAKING immediately ducks (-14 dB) without flushing;
     *    server input.completed(outcome="no_response") immediately restores full gain. */
    int flushes_before = s_flush_count;
    orb_moss_live_test_inject_input_speech(true);
    drain_async_all();
    ORB_TEST_CHECK(s_ducked);
    ORB_TEST_EQ_INT(s_duck_on_count, 1);
    ORB_TEST_EQ_INT(s_flush_count, flushes_before); /* NEVER flushes on speech.started */
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);

    s_now_ms += 200;
    orb_moss_live_test_inject_input_speech(false);
    s_now_ms += 200;
    orb_moss_live_test_inject_input_completed("2", "no_response", "");
    drain_async_all();
    ORB_TEST_CHECK(!s_ducked);
    ORB_TEST_EQ_INT(s_duck_off_count, 1);
    ORB_TEST_EQ_INT(s_flush_count, flushes_before);
    orb_moss_live_stats_t st;
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.local_duck_triggers, 1);
    ORB_TEST_EQ_INT(st.local_duck_restores_reject, 1);
    ORB_TEST_EQ_INT(st.local_duck_restores_timeout, 0);
    ORB_TEST_EQ_INT(st.local_duck_stops, 0);

    /* 3. input.speech.stopped grace restore (~800 ms without audio.stop / no_response) */
    s_now_ms += 200;
    orb_moss_live_test_inject_input_speech(true);
    ORB_TEST_CHECK(s_ducked);
    ORB_TEST_EQ_INT(s_duck_on_count, 2);
    s_now_ms += 250;
    uint64_t stop_t0 = s_now_ms;
    orb_moss_live_test_inject_input_speech(false);
    s_now_ms = stop_t0 + 750;
    orb_moss_live_test_tick_duck(s_now_ms);
    ORB_TEST_CHECK(s_ducked); /* Still ducked before 800 ms grace */
    s_now_ms = stop_t0 + 800;
    orb_moss_live_test_tick_duck(s_now_ms);
    ORB_TEST_CHECK(!s_ducked); /* Restored at 800 ms grace */
    ORB_TEST_EQ_INT(s_duck_off_count, 2);
    ORB_TEST_EQ_INT(s_flush_count, flushes_before);
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.local_duck_triggers, 2);
    ORB_TEST_EQ_INT(st.local_duck_restores_timeout, 1);

    /* 4. Overall safety timeout (2200 ms without speech.stopped or audio.stop) restores gain */
    s_now_ms += 200;
    uint64_t duck3_t0 = s_now_ms;
    orb_moss_live_test_inject_input_speech(true);
    ORB_TEST_CHECK(s_ducked);
    ORB_TEST_EQ_INT(s_duck_on_count, 3);
    s_now_ms = duck3_t0 + 2100;
    orb_moss_live_test_tick_duck(s_now_ms);
    ORB_TEST_CHECK(s_ducked);
    s_now_ms = duck3_t0 + 2200;
    orb_moss_live_test_tick_duck(s_now_ms);
    ORB_TEST_CHECK(!s_ducked);
    ORB_TEST_EQ_INT(s_duck_off_count, 3);
    ORB_TEST_EQ_INT(s_flush_count, flushes_before);
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.local_duck_triggers, 3);
    ORB_TEST_EQ_INT(st.local_duck_restores_timeout, 2);

    /* 5. Trigger + Hard stop on server response.audio.stop */
    s_now_ms += 200;
    orb_moss_live_test_inject_input_speech(true);
    ORB_TEST_CHECK(s_ducked);
    ORB_TEST_EQ_INT(s_duck_on_count, 4);
    s_now_ms += 450;
    orb_moss_live_test_inject_audio_stop("run-dk-1", "1");
    drain_async_all();
    ORB_TEST_CHECK(!s_ducked);
    ORB_TEST_EQ_INT(s_flush_count, flushes_before + 1);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.local_duck_triggers, 4);
    ORB_TEST_EQ_INT(st.local_duck_stops, 1);

    /* 6. Trigger + Stop on server response.interrupted (when audio.stop did not precede it) */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-dk-2", "2", "speech");
    s_now_ms += 200;
    orb_moss_live_test_inject_input_speech(true);
    ORB_TEST_CHECK(s_ducked);
    orb_moss_live_test_inject_interrupted("run-dk-2", "2", "停");
    drain_async_all();
    ORB_TEST_CHECK(!s_ducked);
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.local_duck_triggers, 5);
    ORB_TEST_EQ_INT(st.local_duck_stops, 2);
}

static void test_p0_5_uplink_20ms_640b_framing(void)
{
    reset_spies();
    orb_moss_live_test_reset();
    orb_moss_live_test_set_live((svc_live_t *)(uintptr_t)0x1);
    set_state_both(SVC_LIVE_STATE_READY);

    int16_t frame20[320]; /* 1 x 20 ms = 640 B */
    for (int i = 0; i < 320; i++) frame20[i] = (int16_t)(i * 10);

    /* Injecting ONE single 20 ms mic frame MUST immediately emit ONE 640 B PCM uplink frame */
    orb_moss_live_test_inject_mic_frame_ex(frame20, 320, true, 0.08f, true);
    orb_moss_live_test_drain_uplink();
    ORB_TEST_EQ_INT(s_pcm_tx_count, 1);
    ORB_TEST_EQ_INT((int)s_last_pcm_tx_len, 640);

    /* Same during SPEAKING (full-duplex) */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_mic_frame_ex(frame20, 320, true, 0.08f, true);
    orb_moss_live_test_drain_uplink();
    ORB_TEST_EQ_INT(s_pcm_tx_count, 2);
    ORB_TEST_EQ_INT((int)s_last_pcm_tx_len, 640);
}

int main(void)
{
    ORB_TEST_RUN(test_server_only_stop_and_rejection);
    ORB_TEST_RUN(test_bounded_ack_queue_for_server_stop_and_tap_interrupt);
    ORB_TEST_RUN(test_disconnect_conn_gen_cleans_playback_acks_and_subtitles);
    ORB_TEST_RUN(test_rejected_tail_across_speaking_to_ready_boundary);
    ORB_TEST_RUN(test_rejected_speech_stopped_after_playback_end_no_thinking);
    ORB_TEST_RUN(test_ack_queue_requeues_and_retries_on_ws_backpressure);
    ORB_TEST_RUN(test_b1_stale_run_progress_and_disconnect_gen_race);
    ORB_TEST_RUN(test_b2_early_text_before_audio_and_text_only_after_stop);
    ORB_TEST_RUN(test_i1_subtitle_delivery_failure_retries_until_acked);
    ORB_TEST_RUN(test_i2_live_ema_not_learned_before_playback_or_after_stop);
    ORB_TEST_RUN(test_i3_interrupted_missing_text_preserves_frozen_chars);
    ORB_TEST_RUN(test_i4_stage_overflow_excludes_dropped_duration_and_ema);
    ORB_TEST_RUN(test_r2_1_real_lvgl_async_early_text_text_only_freeze_and_clear_same_frame);
    ORB_TEST_RUN(test_r2_2_same_run_rx_retry_worker_tick_interleave_never_regresses);
    ORB_TEST_RUN(test_r2_3_late_audio_after_400ms_restores_alignment_and_interrupt_truncates);
    ORB_TEST_RUN(test_staged_nonfinal_and_orphan_snapshot_expires_after_ttl);
    ORB_TEST_RUN(test_r2_4_disconnect_window_race_explicit_stop_and_reconnect_first_reply);
    ORB_TEST_RUN(test_r3_shutdown_rebuild_preserves_sub_versions_and_applies_new_turn);
    ORB_TEST_RUN(test_local_duck_trigger_restore_stop_and_timeout);
    ORB_TEST_RUN(test_p0_5_uplink_20ms_640b_framing);
    ORB_TEST_SUMMARY("test_moss_duplex");
}
