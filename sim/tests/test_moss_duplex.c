#include "orb_test.h"
#include "apps/moss/orb_moss.h"
#include "apps/moss/orb_moss_live.h"
#include "apps/orb_live_async.h"
#include "orb_platform_audio.h"
#include "orb_platform_net.h"
#include "svc_live.h"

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
void orb_moss_live_test_inject_transcript(svc_live_role_t role, const char *text,
                                          bool is_final);
void orb_moss_live_test_inject_transcript_ex(svc_live_role_t role, const char *text,
                                             const char *turn_id, bool is_final,
                                             bool rejected);
void orb_moss_live_test_inject_transcript_revised(const char *text, const char *turn_id);
void orb_moss_live_test_inject_audio_stop(const char *run_id, const char *turn_id);
int32_t orb_moss_live_test_inject_audio_stop_rc(const char *run_id, const char *turn_id);
void orb_moss_live_test_user_tap_interrupt(void);
void orb_moss_live_test_drain_playback_and_acks(void);
void orb_moss_live_test_inject_interrupted(const char *run_id, const char *turn_id,
                                           const char *partial_text);
void orb_moss_live_test_inject_mic_frame(const int16_t *pcm, size_t samples, bool vad_speech);
void orb_moss_live_test_get_stats(orb_moss_live_stats_t *out);
bool orb_moss_live_test_barge_in_flushed(void);
size_t orb_moss_live_test_stage_bytes(void);
uint32_t orb_moss_live_test_pending_acks(void);
const char *orb_moss_live_test_pending_user_text(void);
uint32_t orb_moss_live_test_conn_gen(void);

/* ---- Platform & UI Spies ---- */

typedef struct {
    bool     is_stopped; /* false = chunk.completed, true = playback.stopped */
    char     run_id[80];
    char     turn_id[32];
    char     chunk_id[32];
    uint32_t played_ms;
} spy_ack_t;

static uint64_t          s_now_ms = 1000;
static int               s_flush_count = 0;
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
static spy_ack_t         s_ack_log[32];
static int               s_ack_log_count = 0;
static int               s_chunk_fail_count = 0;
static int               s_chunk_fail_rc = ORB_NET_ERR_QUEUE_FULL;
static int               s_stop_fail_count = 0;
static int               s_stop_fail_rc = ORB_NET_ERR_QUEUE_FULL;

static void reset_spies(void)
{
    s_now_ms = 1000;
    s_flush_count = 0;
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
    memset(s_ack_log, 0, sizeof(s_ack_log));
    s_ack_log_count = 0;
    s_chunk_fail_count = 0;
    s_chunk_fail_rc = ORB_NET_ERR_QUEUE_FULL;
    s_stop_fail_count = 0;
    s_stop_fail_rc = ORB_NET_ERR_QUEUE_FULL;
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
    (void)run_seq;
    (void)run_id;
    (void)progressive;
    s_last_bot_text[0] = '\0';
}

void orb_moss_push_bot_run_text(uint32_t run_seq, const char *text, bool is_final)
{
    (void)run_seq;
    (void)is_final;
    s_bot_text_pushes++;
    snprintf(s_last_bot_text, sizeof(s_last_bot_text), "%s", text ? text : "");
}

void orb_moss_push_bot_progress(uint32_t run_seq, size_t spoken_chars)
{
    (void)run_seq;
    (void)spoken_chars;
}

void orb_moss_push_bot_freeze(uint32_t run_seq, size_t frozen_chars)
{
    (void)run_seq;
    (void)frozen_chars;
}

void orb_moss_push_bot_clear(void)
{
    s_last_bot_text[0] = '\0';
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
    if (cb) cb(user_data);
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
    return s_played_samples;
}
uint64_t orb_audio_play_get_played_samples(void) { return s_played_samples; }
size_t orb_audio_play_get_buffered_samples(void) { return 0; }
float orb_audio_play_get_rms(void) { return 0.2f; }

svc_live_t *svc_live_create(const svc_live_config_t *cfg) { (void)cfg; return NULL; }
int svc_live_connect(svc_live_t *live) { (void)live; return -1; }
void svc_live_disconnect(svc_live_t *live) { (void)live; }
void svc_live_destroy(svc_live_t *live) { (void)live; }
void svc_live_poll(svc_live_t *live) { (void)live; }
int svc_live_send_pcm(svc_live_t *live, const uint8_t *pcm, size_t len)
{
    (void)live; (void)pcm; (void)len;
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
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);

    orb_moss_live_test_inject_state(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-1", "1", "speech");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_CHECK(!orb_moss_live_test_barge_in_flushed());

    /* 1. Local loud VAD mic frames MUST NOT stop playback locally */
    int16_t loud[320];
    for (int i = 0; i < 320; i++) loud[i] = 12000;
    for (int f = 0; f < 10; f++) {
        orb_moss_live_test_inject_mic_frame(loud, 320, true);
    }
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);
    ORB_TEST_CHECK(!orb_moss_live_test_barge_in_flushed());

    /* 2. Server input.speech.started during SPEAKING lights up duplex halo,
     *    updates revised user caption, and NEVER stops playback */
    orb_moss_live_test_inject_input_speech(true);
    ORB_TEST_EQ_INT(s_user_speaking_on_count, 1);
    ORB_TEST_CHECK(s_last_user_speaking);
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);

    orb_moss_live_test_inject_transcript_revised("嗯", "2");
    ORB_TEST_EQ_INT(s_user_text_pushes, 1);
    ORB_TEST_EQ_STR(s_last_user_text, "嗯");
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);

    /* 3. Server rejects (input.speech.stopped without response.audio.stop):
     *    halo fades out, rejection counted, MOSS keeps speaking */
    orb_moss_live_test_inject_input_speech(false);
    ORB_TEST_EQ_INT(s_user_speaking_off_count, 1);
    ORB_TEST_CHECK(!s_last_user_speaking);
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);
    ORB_TEST_CHECK(!orb_moss_live_test_barge_in_flushed());

    orb_moss_live_stats_t st;
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.input_speech_started, 1);
    ORB_TEST_EQ_INT(st.input_speech_stopped, 1);
    ORB_TEST_EQ_INT(st.transcript_revised, 1);
    ORB_TEST_EQ_INT(st.barge_in_rejections, 1);
    ORB_TEST_EQ_INT(st.barge_in_stops, 0);

    /* 4. Real server barge-in: input.speech.started -> response.audio.stop -> response.interrupted
     *    ONLY response.audio.stop flushes playback and switches UI to LISTENING */
    orb_moss_live_test_inject_input_speech(true);
    ORB_TEST_EQ_INT(s_flush_count, 0);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_SPEAKING);

    orb_moss_live_test_inject_audio_stop("run-1", "1");
    ORB_TEST_EQ_INT(s_flush_count, 1);
    ORB_TEST_CHECK(orb_moss_live_test_barge_in_flushed());
    ORB_TEST_CHECK(!s_last_user_speaking);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);

    orb_moss_live_test_inject_interrupted("run-1", "1", "好呀");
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
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_BOT, "我在听呢", "1", false, false);
    orb_moss_live_test_inject_audio_chunk("run-dc-1", "1", "1", pcm, 1600);
    orb_moss_live_test_inject_audio_chunk("run-dc-1", "1", "2", pcm, 1600);
    orb_moss_live_test_inject_input_speech(true);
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
    ORB_TEST_CHECK(s_last_user_speaking);
    ORB_TEST_CHECK(orb_moss_live_test_stage_bytes() > 0);

    uint32_t g0 = orb_moss_live_test_conn_gen();
    int flushes_before = s_flush_count;

    /* Disconnect -> RECONNECT_WAIT must flush playback, stage, ack_q, halo, subtitles */
    set_state_both(SVC_LIVE_STATE_RECONNECT_WAIT);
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
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");
    ORB_TEST_EQ_STR(s_last_user_text, "我好难过");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_THINKING);

    /* MOSS starts speaking */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-rj-1", "1", "speech");

    /* Concurrent interference during SPEAKING (named turn="2") */
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_transcript_revised("哎呀", "2");
    /* Concurrent revised must NOT overwrite pending_user_text */
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");

    /* Server rejects (speech.stopped while still SPEAKING) */
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_stats_t st;
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.barge_in_rejections, 1);

    /* Playback finishes -> state transitions to READY BEFORE trailing transcript.done arrives */
    set_state_both(SVC_LIVE_STATE_READY);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);
    int pushes_before = s_user_text_pushes;

    /* Trailing input.transcript.done for turn="2" arrives in READY:
     * MUST NOT overwrite user subtitle, pending_user_text, last_user_text, or enter THINKING! */
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "哎呀，我水杯放哪儿去了",
                                            "2", true, false);
    ORB_TEST_EQ_INT(s_user_text_pushes, pushes_before);
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_STR(st.last_user_text, "我好难过");

    /* Anonymous rejection (no revised before speech.stopped) crossing SPEAKING -> READY */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-rj-2", "2", "speech");
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_input_speech(false);
    set_state_both(SVC_LIVE_STATE_READY);
    pushes_before = s_user_text_pushes;
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "嗯嗯", "3", true, false);
    ORB_TEST_EQ_INT(s_user_text_pushes, pushes_before);
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);

    /* Genuine new utterance in READY MUST work normally */
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "明天天气怎么样", "4", true, false);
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
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_THINKING);

    /* MOSS starts speaking */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-pb-1", "1", "speech");

    /* Overlapping user speech begins during SPEAKING (named turn="2") */
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_transcript_revised("哎呀", "2");
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");

    /* Playback finishes -> state returns to READY BEFORE speech.stopped arrives (NO audio.stop!) */
    set_state_both(SVC_LIVE_STATE_READY);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);

    /* Now input.speech.stopped arrives in READY -> MUST still be attributed as rejected */
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_stats_t st;
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.barge_in_rejections, 1);

    /* Trailing input.transcript.done for turn="2" arrives in READY:
     * UI MUST stay LISTENING (never THINKING), pending_user_text & last_user_text untouched. */
    int pushes_before = s_user_text_pushes;
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "哎呀，我水杯放哪儿去了",
                                            "2", true, false);
    ORB_TEST_EQ_INT(s_user_text_pushes, pushes_before);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_STR(st.last_user_text, "我好难过");

    /* Reverse order after playback end: transcript.done arrives BEFORE speech.stopped in READY */
    set_state_both(SVC_LIVE_STATE_SPEAKING);
    orb_moss_live_test_inject_audio_started("run-pb-2", "2", "speech");
    orb_moss_live_test_inject_input_speech(true);
    set_state_both(SVC_LIVE_STATE_READY);
    pushes_before = s_user_text_pushes;
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "自言自语", "3", true, false);
    orb_moss_live_test_inject_input_speech(false);
    ORB_TEST_EQ_INT(s_user_text_pushes, pushes_before);
    ORB_TEST_EQ_INT(s_last_ui_state, ORB_MOSS_STATE_LISTENING);
    ORB_TEST_EQ_STR(orb_moss_live_test_pending_user_text(), "我好难过");
    orb_moss_live_test_get_stats(&st);
    ORB_TEST_EQ_INT(st.barge_in_rejections, 2);

    /* Subsequent genuine utterance in READY MUST enter THINKING normally */
    orb_moss_live_test_inject_input_speech(true);
    orb_moss_live_test_inject_input_speech(false);
    orb_moss_live_test_inject_transcript_ex(SVC_LIVE_ROLE_USER, "明天天气怎么样", "4", true, false);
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

int main(void)
{
    ORB_TEST_RUN(test_server_only_stop_and_rejection);
    ORB_TEST_RUN(test_bounded_ack_queue_for_server_stop_and_tap_interrupt);
    ORB_TEST_RUN(test_disconnect_conn_gen_cleans_playback_acks_and_subtitles);
    ORB_TEST_RUN(test_rejected_tail_across_speaking_to_ready_boundary);
    ORB_TEST_RUN(test_rejected_speech_stopped_after_playback_end_no_thinking);
    ORB_TEST_RUN(test_ack_queue_requeues_and_retries_on_ws_backpressure);
    ORB_TEST_SUMMARY("test_moss_duplex");
}
