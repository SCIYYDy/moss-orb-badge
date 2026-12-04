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
void orb_moss_live_test_inject_state(svc_live_state_t st);
void orb_moss_live_test_inject_audio_started(const char *run_id, const char *turn_id,
                                             const char *kind);
void orb_moss_live_test_inject_input_speech(bool started);
void orb_moss_live_test_inject_transcript(svc_live_role_t role, const char *text,
                                          bool is_final);
void orb_moss_live_test_inject_transcript_revised(const char *text, const char *turn_id);
void orb_moss_live_test_inject_audio_stop(const char *run_id, const char *turn_id);
void orb_moss_live_test_inject_interrupted(const char *run_id, const char *turn_id,
                                           const char *partial_text);
void orb_moss_live_test_inject_mic_frame(const int16_t *pcm, size_t samples, bool vad_speech);
void orb_moss_live_test_get_stats(orb_moss_live_stats_t *out);
bool orb_moss_live_test_barge_in_flushed(void);

/* ---- Platform & UI Spies ---- */

static uint64_t          s_now_ms = 1000;
static int               s_flush_count = 0;
static orb_moss_state_t  s_last_ui_state = ORB_MOSS_STATE_IDLE;
static int               s_user_speaking_on_count = 0;
static int               s_user_speaking_off_count = 0;
static bool              s_last_user_speaking = false;
static char              s_last_user_text[192];
static int               s_user_text_pushes = 0;

static void reset_spies(void)
{
    s_now_ms = 1000;
    s_flush_count = 0;
    s_last_ui_state = ORB_MOSS_STATE_IDLE;
    s_user_speaking_on_count = 0;
    s_user_speaking_off_count = 0;
    s_last_user_speaking = false;
    s_last_user_text[0] = '\0';
    s_user_text_pushes = 0;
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
    (void)text;
    (void)is_final;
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
    return 1600;
}
uint64_t orb_audio_play_get_played_samples(void) { return 1600; }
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
    (void)live; (void)r; (void)t; (void)c;
    return 0;
}
int svc_live_playback_stopped(svc_live_t *live, const char *r, const char *t, uint32_t ms)
{
    (void)live; (void)r; (void)t; (void)ms;
    return 0;
}
svc_live_state_t svc_live_get_state(const svc_live_t *live)
{
    (void)live;
    return SVC_LIVE_STATE_SPEAKING;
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

int main(void)
{
    ORB_TEST_RUN(test_server_only_stop_and_rejection);
    ORB_TEST_SUMMARY("test_moss_duplex");
}
