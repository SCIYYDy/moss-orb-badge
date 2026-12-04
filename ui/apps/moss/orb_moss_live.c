#include "orb_moss_live.h"
#include "orb_moss_emotion_rules.h"
#include "apps/orb_live_async.h"
#include "orb_platform_audio.h"
#include "orb_platform_net.h"
#include "svc_live.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
static const char *TAG = "orb_moss_live";
#define MOSS_LOGI(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#define MOSS_LOGW(fmt, ...) ESP_LOGW(TAG, fmt, ##__VA_ARGS__)
#else
#include <pthread.h>
#include <time.h>
#define MOSS_LOGI(fmt, ...) do { printf("[moss-live] " fmt "\n", ##__VA_ARGS__); fflush(stdout); } while (0)
#define MOSS_LOGW(fmt, ...) do { fprintf(stderr, "[moss-live] WARN: " fmt "\n", ##__VA_ARGS__); fflush(stderr); } while (0)
#endif

/* 32 KB uplink ring buffer (1000 ms @ 16 kHz mono s16le in PSRAM) for zero-drop full duplex */
#define MOSS_UPLINK_RING_BYTES     32768U
#define MOSS_UPLINK_FRAME_BYTES    1280U  /* 40 ms @ 16 kHz mono s16le */
#define MOSS_UPLINK_MAX_BURST      32U    /* Drain full ring per pass without artificial 4-frame choke */
#define MOSS_DOWNLINK_ACK_BURST    4U     /* Cap per-pass ACK sends so downlink never stalls uplink */
/* 512 KB PSRAM downlink PCM staging ring (~16 s @ 16 kHz) so WS RX never blocks */
#define MOSS_DOWNLINK_STAGE_BYTES  (512U * 1024U)
#define MOSS_CHUNK_Q_CAP           256U
#define MOSS_WORKER_STACK_BYTES    6144U
#define MOSS_WORKER_PRIO           4
#define MOSS_WORKER_CORE           0
#define MOSS_EMO_FALLBACK_DELAY_MS 600U

typedef struct {
    bool               active;
    bool               audio_started_seen;
    uint32_t           seq;
    char               run_id[80];
    char               turn_id[32];
    char               kind[24];
    char               user_text[192];
    char               bot_text[384];
    bool               has_first_text;
    uint64_t           first_text_ms;
    bool               tool_called;
    orb_moss_emotion_t tool_emotion;
    float              tool_intensity;
    bool               fallback_eval_done;
    bool               fallback_pushed;
    orb_moss_emotion_t fallback_emotion;
    float              fallback_intensity;
    bool               bot_text_done;
    bool               interrupted;
} moss_emo_round_t;

typedef struct {
    uint32_t rounds_total;
    uint32_t rounds_tool;
    uint32_t rounds_fallback;
    uint32_t rounds_kept;
    uint32_t fallback_overridden;
} moss_emo_stats_t;

typedef struct {
    char     run_id[80];
    char     turn_id[32];
    char     chunk_id[32];
    uint64_t start_sample;
    uint64_t end_sample;
    uint32_t duration_ms;
} moss_play_chunk_t;

typedef struct {
    /* Persistent worker synchronization */
    bool worker_started;
    bool shutdown_req;
#ifdef ESP_PLATFORM
    TaskHandle_t      worker_task;
    SemaphoreHandle_t cmd_mu;
    SemaphoreHandle_t uplink_mu;
    SemaphoreHandle_t play_mu;
    SemaphoreHandle_t wake_sem;
#else
    pthread_t       worker_thread;
    pthread_mutex_t cmd_mu;
    pthread_mutex_t uplink_mu;
    pthread_mutex_t play_mu;
    pthread_cond_t  wake_cv;
    bool            sync_inited;
#endif

    /* Command flags written by LVGL thread (protected by cmd_mu) */
    uint32_t session_gen;
    bool     start_req;
    bool     stop_req;
    bool     interrupt_req;
    bool     mic_mute_dirty;
    bool     mic_muted;
    char     api_key[256]; /* Pre-read on LVGL thread so PSRAM worker never touches NVS */

    /* Active session state (owned by worker thread) */
    svc_live_t *live;
    uint32_t    active_gen;
    bool        session_active;
    bool        mic_started;
    uint64_t    session_t0_ms;
    uint64_t    last_level_push_ms;

    /* Uplink ring buffer in PSRAM (protected by uplink_mu) */
    uint8_t *uplink_ring;
    size_t   uplink_head;
    size_t   uplink_tail;
    size_t   uplink_count;

    /* Per-state uplink telemetry (protected by uplink_mu) */
    volatile int cur_live_state;
    uint64_t     ul_ready_sent;
    uint64_t     ul_ready_drop;
    uint32_t     ul_ready_max_gap_ms;
    uint64_t     ul_ready_last_send_ms;
    uint64_t     ul_spk_sent;
    uint64_t     ul_spk_drop;
    uint32_t     ul_spk_max_gap_ms;
    bool         spk_span_active;
    uint32_t     spk_span_seq;
    uint64_t     spk_span_start_ms;
    uint64_t     spk_span_last_send_ms;
    uint64_t     spk_span_sent;
    uint64_t     spk_span_drop;
    uint32_t     spk_span_frames;
    uint32_t     spk_span_max_gap_ms;

    /* Downlink playback staging ring & chunk tracker in PSRAM (protected by play_mu) */
    uint8_t           *downlink_stage;
    size_t             stage_head;
    size_t             stage_tail;
    size_t             stage_count;
    moss_play_chunk_t *chunk_q;
    uint32_t           q_head;
    uint32_t           q_tail;
    uint64_t           enqueued_samples;
    char               active_run_id[80];
    char               active_turn_id[32];
    char               stopped_run_id[80];
    bool               run_audio_done;
    uint32_t           run_chunks_rx;
    uint32_t           run_chunks_acked;
    volatile bool      barge_in_flag;

    /* Coalesced UI audio level push */
    volatile bool level_push_pending;

    /* Full-duplex concurrent user-speech tracking (protected by cmd_mu) */
    bool user_speech_during_speaking;

    /* Per-round emotion fallback & tool-call rate tracking (protected by cmd_mu) */
    char             pending_user_text[192];
    moss_emo_round_t emo_round;
    uint32_t         emo_round_seq;
    moss_emo_stats_t emo_stats;

    /* Verification & telemetry stats (protected by cmd_mu) */
    orb_moss_live_stats_t stats;
} moss_live_ctx_t;

static moss_live_ctx_t s_ml;

/* ---- Lock Helpers ---- */

static void lock_cmd(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.cmd_mu) xSemaphoreTake(s_ml.cmd_mu, portMAX_DELAY);
#else
    if (s_ml.sync_inited) pthread_mutex_lock(&s_ml.cmd_mu);
#endif
}

static void unlock_cmd(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.cmd_mu) xSemaphoreGive(s_ml.cmd_mu);
#else
    if (s_ml.sync_inited) pthread_mutex_unlock(&s_ml.cmd_mu);
#endif
}

static void lock_uplink(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.uplink_mu) xSemaphoreTake(s_ml.uplink_mu, portMAX_DELAY);
#else
    pthread_mutex_lock(&s_ml.uplink_mu);
#endif
}

static void unlock_uplink(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.uplink_mu) xSemaphoreGive(s_ml.uplink_mu);
#else
    pthread_mutex_unlock(&s_ml.uplink_mu);
#endif
}

static void lock_play(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.play_mu) xSemaphoreTake(s_ml.play_mu, portMAX_DELAY);
#else
    pthread_mutex_lock(&s_ml.play_mu);
#endif
}

static void unlock_play(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.play_mu) xSemaphoreGive(s_ml.play_mu);
#else
    pthread_mutex_unlock(&s_ml.play_mu);
#endif
}

static void wake_worker(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.wake_sem) xSemaphoreGive(s_ml.wake_sem);
#else
    pthread_cond_signal(&s_ml.wake_cv);
#endif
}

static void wait_worker_ms(uint32_t ms)
{
#ifdef ESP_PLATFORM
    if (s_ml.wake_sem) {
        xSemaphoreTake(s_ml.wake_sem, pdMS_TO_TICKS(ms));
    } else {
        vTaskDelay(pdMS_TO_TICKS(ms));
    }
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += (time_t)(ms / 1000U);
    ts.tv_nsec += (long)((ms % 1000U) * 1000000L);
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&s_ml.cmd_mu);
    if (!s_ml.start_req && !s_ml.stop_req && !s_ml.interrupt_req &&
        !s_ml.mic_mute_dirty && !s_ml.shutdown_req) {
        pthread_cond_timedwait(&s_ml.wake_cv, &s_ml.cmd_mu, &ts);
    }
    pthread_mutex_unlock(&s_ml.cmd_mu);
#endif
}

static uint32_t session_rel_ms(void)
{
    uint64_t now = orb_net_now_ms();
    return (s_ml.session_t0_ms && now >= s_ml.session_t0_ms)
           ? (uint32_t)(now - s_ml.session_t0_ms)
           : 0U;
}

/* ---- LVGL Async Dispatch Payloads ---- */

typedef enum {
    MOSS_UI_STATE = 0,
    MOSS_UI_EMOTION,
    MOSS_UI_USER_TEXT,
    MOSS_UI_BOT_TEXT,
    MOSS_UI_LEVEL,
    MOSS_UI_USER_SPEAKING,
} moss_ui_msg_type_t;

typedef struct {
    moss_ui_msg_type_t type;
    uint32_t           gen;
    orb_moss_state_t   state;
    orb_moss_emotion_t emotion;
    float              f0;
    float              f1;
    bool               is_final;
    char               text[192];
} moss_ui_msg_t;

static void moss_ui_async_cb(void *arg)
{
    moss_ui_msg_t *m = (moss_ui_msg_t *)arg;
    if (!m) return;

    if (m->type == MOSS_UI_LEVEL) {
        s_ml.level_push_pending = false;
    }

    lock_cmd();
    uint32_t cur_gen = s_ml.session_gen;
    unlock_cmd();

    if (m->gen != cur_gen) {
        orb_net_free(m);
        return;
    }

    switch (m->type) {
        case MOSS_UI_STATE:
            lock_cmd();
            s_ml.stats.ui_state = m->state;
            unlock_cmd();
            orb_moss_push_state(m->state);
            break;
        case MOSS_UI_EMOTION:
            orb_moss_push_emotion(m->emotion, m->f0);
            break;
        case MOSS_UI_USER_TEXT:
            orb_moss_push_user_text(m->text, m->is_final);
            break;
        case MOSS_UI_BOT_TEXT:
            orb_moss_push_bot_text(m->text, m->is_final);
            break;
        case MOSS_UI_LEVEL:
            orb_moss_push_level(m->f0, m->f1);
            break;
        case MOSS_UI_USER_SPEAKING:
            orb_moss_push_user_speaking(m->is_final);
            break;
    }

    orb_net_free(m);
}

static void post_ui_state(uint32_t gen, orb_moss_state_t st)
{
    moss_ui_msg_t *m = (moss_ui_msg_t *)orb_net_calloc(1, sizeof(moss_ui_msg_t));
    if (!m) return;
    m->type  = MOSS_UI_STATE;
    m->gen   = gen;
    m->state = st;
    if (!orb_live_async_call(moss_ui_async_cb, m)) {
        orb_net_free(m);
    }
}

static void post_ui_emotion(uint32_t gen, orb_moss_emotion_t emo, float intensity)
{
    moss_ui_msg_t *m = (moss_ui_msg_t *)orb_net_calloc(1, sizeof(moss_ui_msg_t));
    if (!m) return;
    m->type    = MOSS_UI_EMOTION;
    m->gen     = gen;
    m->emotion = emo;
    m->f0      = intensity;
    if (!orb_live_async_call(moss_ui_async_cb, m)) {
        orb_net_free(m);
    }
}

static void post_ui_text(uint32_t gen, bool is_bot, const char *text, bool is_final)
{
    moss_ui_msg_t *m = (moss_ui_msg_t *)orb_net_calloc(1, sizeof(moss_ui_msg_t));
    if (!m) return;
    m->type     = is_bot ? MOSS_UI_BOT_TEXT : MOSS_UI_USER_TEXT;
    m->gen      = gen;
    m->is_final = is_final;
    snprintf(m->text, sizeof(m->text), "%s", text ? text : "");
    if (!orb_live_async_call(moss_ui_async_cb, m)) {
        orb_net_free(m);
    }
}

static void post_ui_level(uint32_t gen, float mic, float spk)
{
    if (s_ml.level_push_pending) return;
    moss_ui_msg_t *m = (moss_ui_msg_t *)orb_net_calloc(1, sizeof(moss_ui_msg_t));
    if (!m) return;
    s_ml.level_push_pending = true;
    m->type = MOSS_UI_LEVEL;
    m->gen  = gen;
    m->f0   = mic;
    m->f1   = spk;
    if (!orb_live_async_call(moss_ui_async_cb, m)) {
        s_ml.level_push_pending = false;
        orb_net_free(m);
    }
}

static void post_ui_user_speaking(uint32_t gen, bool active)
{
    moss_ui_msg_t *m = (moss_ui_msg_t *)orb_net_calloc(1, sizeof(moss_ui_msg_t));
    if (!m) return;
    m->type     = MOSS_UI_USER_SPEAKING;
    m->gen      = gen;
    m->is_final = active;
    if (!orb_live_async_call(moss_ui_async_cb, m)) {
        orb_net_free(m);
    }
}

/* ---- Uplink Ring Buffer (Mic Audio Thread -> Worker Thread) ---- */

static void uplink_clear(void)
{
    lock_uplink();
    s_ml.uplink_head  = 0;
    s_ml.uplink_tail  = 0;
    s_ml.uplink_count = 0;
    unlock_uplink();
}

static void uplink_note_drop_locked(size_t dropped_bytes)
{
    if (dropped_bytes == 0) return;
    int st = s_ml.cur_live_state;
    if (st == (int)SVC_LIVE_STATE_SPEAKING) {
        s_ml.ul_spk_drop += dropped_bytes;
        if (s_ml.spk_span_active) {
            s_ml.spk_span_drop += dropped_bytes;
        }
    } else if (st == (int)SVC_LIVE_STATE_READY) {
        s_ml.ul_ready_drop += dropped_bytes;
    }
}

static void uplink_note_sent(svc_live_state_t st, size_t bytes, bool ok)
{
    uint64_t now = orb_net_now_ms();
    lock_uplink();
    if (!ok) {
        if (st == SVC_LIVE_STATE_SPEAKING) {
            s_ml.ul_spk_drop += bytes;
            if (s_ml.spk_span_active) s_ml.spk_span_drop += bytes;
        } else if (st == SVC_LIVE_STATE_READY) {
            s_ml.ul_ready_drop += bytes;
        }
    } else if (st == SVC_LIVE_STATE_SPEAKING) {
        s_ml.ul_spk_sent += bytes;
        if (s_ml.spk_span_active) {
            if (s_ml.spk_span_last_send_ms > 0 && now >= s_ml.spk_span_last_send_ms) {
                uint32_t gap = (uint32_t)(now - s_ml.spk_span_last_send_ms);
                if (gap > s_ml.spk_span_max_gap_ms) s_ml.spk_span_max_gap_ms = gap;
                if (gap > s_ml.ul_spk_max_gap_ms)   s_ml.ul_spk_max_gap_ms   = gap;
            }
            s_ml.spk_span_last_send_ms = now;
            s_ml.spk_span_sent += bytes;
            s_ml.spk_span_frames++;
        }
    } else if (st == SVC_LIVE_STATE_READY) {
        if (s_ml.ul_ready_last_send_ms > 0 && now >= s_ml.ul_ready_last_send_ms) {
            uint32_t gap = (uint32_t)(now - s_ml.ul_ready_last_send_ms);
            if (gap > s_ml.ul_ready_max_gap_ms) s_ml.ul_ready_max_gap_ms = gap;
        }
        s_ml.ul_ready_last_send_ms = now;
        s_ml.ul_ready_sent += bytes;
    }
    uint64_t rs = s_ml.ul_ready_sent, rd = s_ml.ul_ready_drop;
    uint32_t rg = s_ml.ul_ready_max_gap_ms;
    uint64_t ss = s_ml.ul_spk_sent, sd = s_ml.ul_spk_drop;
    uint32_t sg = s_ml.ul_spk_max_gap_ms;
    unlock_uplink();

    lock_cmd();
    s_ml.stats.uplink_ready_bytes_sent       = rs;
    s_ml.stats.uplink_ready_bytes_dropped    = rd;
    s_ml.stats.uplink_ready_max_gap_ms       = rg;
    s_ml.stats.uplink_speaking_bytes_sent    = ss;
    s_ml.stats.uplink_speaking_bytes_dropped = sd;
    s_ml.stats.uplink_speaking_max_gap_ms    = sg;
    unlock_cmd();
}

static void uplink_finish_speaking_span(const char *end_reason)
{
    bool had_span = false;
    uint32_t seq = 0, frames = 0, max_gap = 0, dur_ms = 0;
    uint64_t sent = 0, drop = 0;
    uint64_t now = orb_net_now_ms();

    lock_uplink();
    if (s_ml.spk_span_active) {
        had_span = true;
        s_ml.spk_span_active = false;
        seq    = s_ml.spk_span_seq;
        sent   = s_ml.spk_span_sent;
        drop   = s_ml.spk_span_drop;
        frames = s_ml.spk_span_frames;
        if (s_ml.spk_span_last_send_ms > 0 && now >= s_ml.spk_span_last_send_ms) {
            uint32_t tail_gap = (uint32_t)(now - s_ml.spk_span_last_send_ms);
            if (tail_gap > s_ml.spk_span_max_gap_ms) s_ml.spk_span_max_gap_ms = tail_gap;
            if (tail_gap > s_ml.ul_spk_max_gap_ms)   s_ml.ul_spk_max_gap_ms   = tail_gap;
        }
        max_gap = s_ml.spk_span_max_gap_ms;
        dur_ms  = (now >= s_ml.spk_span_start_ms) ? (uint32_t)(now - s_ml.spk_span_start_ms) : 0U;
    }
    uint64_t sd = s_ml.ul_spk_drop;
    uint32_t sg = s_ml.ul_spk_max_gap_ms;
    unlock_uplink();

    if (had_span) {
        lock_cmd();
        s_ml.stats.uplink_speaking_bytes_dropped = sd;
        s_ml.stats.uplink_speaking_max_gap_ms    = sg;
        unlock_cmd();
        MOSS_LOGI("t=+%ums speaking_uplink_span #%u (%s) dur=%ums sent=%lluB (%u frames) dropped=%lluB max_gap=%ums",
                  session_rel_ms(), (unsigned)seq, end_reason ? end_reason : "end",
                  (unsigned)dur_ms, (unsigned long long)sent, (unsigned)frames,
                  (unsigned long long)drop, (unsigned)max_gap);
    }
}

static void moss_mic_cb(const orb_audio_mic_frame_t *frame, void *user_ctx)
{
    (void)user_ctx;
    if (!frame || !frame->pcm || frame->samples == 0) return;

    /* Fast, non-blocking check: drop uplink audio while muted */
    if (s_ml.mic_muted || !s_ml.session_active) return;

    const uint8_t *src = (const uint8_t *)frame->pcm;
    size_t bytes = frame->samples * sizeof(int16_t);

    lock_uplink();
    if (s_ml.uplink_ring && bytes <= MOSS_UPLINK_RING_BYTES) {
        /* If ring is full (Wi-Fi stall), drop oldest bytes to keep latency fresh */
        if (s_ml.uplink_count + bytes > MOSS_UPLINK_RING_BYTES) {
            size_t drop = (s_ml.uplink_count + bytes) - MOSS_UPLINK_RING_BYTES;
            s_ml.uplink_head = (s_ml.uplink_head + drop) % MOSS_UPLINK_RING_BYTES;
            s_ml.uplink_count -= drop;
            uplink_note_drop_locked(drop);
        }
        size_t first = MOSS_UPLINK_RING_BYTES - s_ml.uplink_tail;
        if (first > bytes) first = bytes;
        memcpy(s_ml.uplink_ring + s_ml.uplink_tail, src, first);
        if (bytes > first) {
            memcpy(s_ml.uplink_ring, src + first, bytes - first);
        }
        s_ml.uplink_tail = (s_ml.uplink_tail + bytes) % MOSS_UPLINK_RING_BYTES;
        s_ml.uplink_count += bytes;
    }
    unlock_uplink();
}

static bool uplink_pop_frame(uint8_t *dst_1280)
{
    bool got = false;
    lock_uplink();
    if (s_ml.uplink_ring && s_ml.uplink_count >= MOSS_UPLINK_FRAME_BYTES) {
        size_t first = MOSS_UPLINK_RING_BYTES - s_ml.uplink_head;
        if (first > MOSS_UPLINK_FRAME_BYTES) first = MOSS_UPLINK_FRAME_BYTES;
        memcpy(dst_1280, s_ml.uplink_ring + s_ml.uplink_head, first);
        if (MOSS_UPLINK_FRAME_BYTES > first) {
            memcpy(dst_1280 + first, s_ml.uplink_ring, MOSS_UPLINK_FRAME_BYTES - first);
        }
        s_ml.uplink_head = (s_ml.uplink_head + MOSS_UPLINK_FRAME_BYTES) % MOSS_UPLINK_RING_BYTES;
        s_ml.uplink_count -= MOSS_UPLINK_FRAME_BYTES;
        got = true;
    }
    unlock_uplink();
    return got;
}

/* ---- Downlink Playback Flush & Sample-Accurate ACK Helper ---- */

static uint32_t flush_playback_and_ack_completed(const char *stop_run_id,
                                                 char *out_run_id, size_t out_run_sz,
                                                 char *out_turn_id, size_t out_turn_sz)
{
    moss_play_chunk_t done_list[32];
    size_t done_cnt = 0;
    uint32_t played_ms = 0;

    lock_play();
    /* Atomically clear staging ring + hardware/SDL playback ring so no stale PCM leaks */
    s_ml.barge_in_flag = true;
    s_ml.stage_head  = 0;
    s_ml.stage_tail  = 0;
    s_ml.stage_count = 0;
    uint64_t played_snap = orb_audio_play_flush();
    if (stop_run_id && stop_run_id[0]) {
        snprintf(s_ml.stopped_run_id, sizeof(s_ml.stopped_run_id), "%s", stop_run_id);
    } else if (s_ml.active_run_id[0]) {
        snprintf(s_ml.stopped_run_id, sizeof(s_ml.stopped_run_id), "%s", s_ml.active_run_id);
    }
    if (out_run_id && out_run_sz > 0) {
        snprintf(out_run_id, out_run_sz, "%s",
                 (stop_run_id && stop_run_id[0]) ? stop_run_id : s_ml.active_run_id);
    }
    if (out_turn_id && out_turn_sz > 0) {
        snprintf(out_turn_id, out_turn_sz, "%s", s_ml.active_turn_id);
    }

    /* 1. Collect any chunks that had already finished playing before flush */
    while (s_ml.chunk_q && s_ml.q_head != s_ml.q_tail) {
        moss_play_chunk_t *head = &s_ml.chunk_q[s_ml.q_head];
        if (played_snap >= head->end_sample) {
            if (done_cnt < 32) {
                done_list[done_cnt++] = *head;
            }
            s_ml.q_head = (s_ml.q_head + 1U) % MOSS_CHUNK_Q_CAP;
        } else {
            break;
        }
    }

    /* 2. Compute played_audio_ms of the in-flight head chunk (per api-notes.md §7.5) */
    if (s_ml.chunk_q && s_ml.q_head != s_ml.q_tail) {
        moss_play_chunk_t *head = &s_ml.chunk_q[s_ml.q_head];
        bool match = (!stop_run_id || !stop_run_id[0] || strcmp(head->run_id, stop_run_id) == 0);
        if (match && played_snap > head->start_sample) {
            uint64_t played_in_chunk = played_snap - head->start_sample;
            played_ms = (uint32_t)((played_in_chunk * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
        }
    }

    /* 3. Drop all remaining queued chunks and realign sample timeline */
    s_ml.q_head = 0;
    s_ml.q_tail = 0;
    s_ml.enqueued_samples = played_snap;
    s_ml.run_audio_done = false;
    unlock_play();

    /* Send playback.chunk.completed for already-finished chunks outside play_mu */
    for (size_t i = 0; i < done_cnt; i++) {
        if (s_ml.live) {
            svc_live_chunk_played(s_ml.live, done_list[i].run_id,
                                  done_list[i].turn_id, done_list[i].chunk_id);
            lock_cmd();
            s_ml.stats.chunks_acked++;
            unlock_cmd();
            MOSS_LOGI("t=+%ums playback.chunk.completed (pre-stop) run=%.12s turn=%s chunk=%s",
                      session_rel_ms(), done_list[i].run_id,
                      done_list[i].turn_id, done_list[i].chunk_id);
        }
    }

    return played_ms;
}

static void drain_completed_chunks(void)
{
    if (!s_ml.live) return;
    uint64_t played = orb_audio_play_get_played_samples();

    for (uint32_t sent = 0; sent < MOSS_DOWNLINK_ACK_BURST; sent++) {
        moss_play_chunk_t item;
        bool has_item = false;
        bool is_final_chunk = false;

        lock_play();
        if (s_ml.chunk_q && s_ml.q_head != s_ml.q_tail) {
            moss_play_chunk_t *head = &s_ml.chunk_q[s_ml.q_head];
            if (played >= head->end_sample) {
                item = *head;
                s_ml.q_head = (s_ml.q_head + 1U) % MOSS_CHUNK_Q_CAP;
                has_item = true;
                s_ml.run_chunks_acked++;
                if (s_ml.run_audio_done && s_ml.q_head == s_ml.q_tail) {
                    is_final_chunk = true;
                    s_ml.run_audio_done = false;
                }
            }
        }
        unlock_play();

        if (!has_item) break;

        if (item.chunk_id[0]) {
            svc_live_chunk_played(s_ml.live, item.run_id, item.turn_id, item.chunk_id);
            lock_cmd();
            s_ml.stats.chunks_acked++;
            if (is_final_chunk) {
                s_ml.stats.runs_completed++;
            }
            unlock_cmd();
            MOSS_LOGI("t=+%ums playback.chunk.completed run=%.12s turn=%s chunk=%s played_samples=%llu%s",
                      session_rel_ms(), item.run_id, item.turn_id, item.chunk_id,
                      (unsigned long long)played,
                      is_final_chunk ? " (+ playback.completed)" : "");
        }
    }
}

/* ---- Emotion Fallback & Per-Round Source Tracking ---- */

static void open_emo_round_locked(const char *run_id, const char *turn_id,
                                  const char *kind, bool audio_started)
{
    memset(&s_ml.emo_round, 0, sizeof(s_ml.emo_round));
    s_ml.emo_round.active             = true;
    s_ml.emo_round.audio_started_seen = audio_started;
    s_ml.emo_round.seq                = ++s_ml.emo_round_seq;
    snprintf(s_ml.emo_round.run_id, sizeof(s_ml.emo_round.run_id), "%s", run_id ? run_id : "");
    snprintf(s_ml.emo_round.turn_id, sizeof(s_ml.emo_round.turn_id), "%s", turn_id ? turn_id : "");
    snprintf(s_ml.emo_round.kind, sizeof(s_ml.emo_round.kind), "%s",
             (kind && kind[0]) ? kind : "speech");
    snprintf(s_ml.emo_round.user_text, sizeof(s_ml.emo_round.user_text), "%s",
             s_ml.pending_user_text);
}

static bool settle_emo_round_locked(moss_emo_round_t *out_settled)
{
    if (!s_ml.emo_round.active) return false;

    *out_settled = s_ml.emo_round;
    memset(&s_ml.emo_round, 0, sizeof(s_ml.emo_round));

    s_ml.emo_stats.rounds_total++;
    if (out_settled->tool_called) {
        s_ml.emo_stats.rounds_tool++;
    } else if (out_settled->fallback_pushed) {
        s_ml.emo_stats.rounds_fallback++;
    } else {
        s_ml.emo_stats.rounds_kept++;
    }
    return true;
}

static void log_settled_emo_round(const moss_emo_round_t *r)
{
    if (!r) return;
    const char *src = "保持";
    const char *emo = "unchanged";
    float inten = 0.0f;

    if (r->tool_called) {
        src   = r->fallback_pushed ? "tool(override)" : "tool";
        emo   = orb_moss_emotion_to_str(r->tool_emotion);
        inten = r->tool_intensity;
    } else if (r->fallback_pushed) {
        src   = "fallback";
        emo   = orb_moss_emotion_to_str(r->fallback_emotion);
        inten = r->fallback_intensity;
    }

    MOSS_LOGI("t=+%ums emo_round #%u run=%.12s turn=%s kind=%s source=%s emo=%s(%.2f)",
              session_rel_ms(), (unsigned)r->seq, r->run_id, r->turn_id,
              r->kind[0] ? r->kind : "speech", src, emo, (double)inten);
}

static void run_emotion_fallback_if_due(uint64_t now_ms, bool is_final_recheck)
{
    char bot_copy[384];
    char user_copy[192];
    char run_copy[80];
    char turn_copy[32];
    char kind_copy[24];
    uint32_t seq = 0;
    uint32_t gen = 0;
    bool due = false;

    lock_cmd();
    moss_emo_round_t *r = &s_ml.emo_round;
    if (r->active && !r->tool_called && !r->fallback_pushed &&
        !r->interrupted && r->has_first_text &&
        now_ms >= r->first_text_ms &&
        (now_ms - r->first_text_ms) >= MOSS_EMO_FALLBACK_DELAY_MS) {
        if (!r->fallback_eval_done || is_final_recheck) {
            r->fallback_eval_done = true;
            due = true;
            seq = r->seq;
            gen = s_ml.active_gen;
            snprintf(bot_copy, sizeof(bot_copy), "%s", r->bot_text);
            snprintf(user_copy, sizeof(user_copy), "%s", r->user_text);
            snprintf(run_copy, sizeof(run_copy), "%s", r->run_id);
            snprintf(turn_copy, sizeof(turn_copy), "%s", r->turn_id);
            snprintf(kind_copy, sizeof(kind_copy), "%s", r->kind);
        }
    }
    unlock_cmd();

    if (!due) return;

    orb_moss_emo_eval_t ev;
    orb_moss_emotion_eval(bot_copy, user_copy, &ev);

    bool push = false;
    lock_cmd();
    if (s_ml.emo_round.active && s_ml.emo_round.seq == seq &&
        !s_ml.emo_round.tool_called && !s_ml.emo_round.fallback_pushed &&
        !s_ml.emo_round.interrupted) {
        if (ev.matched && ev.emotion != ORB_MOSS_EMO_NEUTRAL) {
            s_ml.emo_round.fallback_pushed    = true;
            s_ml.emo_round.fallback_emotion   = ev.emotion;
            s_ml.emo_round.fallback_intensity = ev.intensity;
            snprintf(s_ml.stats.last_emotion, sizeof(s_ml.stats.last_emotion),
                     "%s", orb_moss_emotion_to_str(ev.emotion));
            s_ml.stats.last_intensity = ev.intensity;
            push = true;
        }
    }
    unlock_cmd();

    if (push) {
        MOSS_LOGI("t=+%ums emo_fallback #%u run=%.12s turn=%s kind=%s -> %s(%.2f) score=%.2f reason=%s",
                  session_rel_ms(), (unsigned)seq, run_copy, turn_copy, kind_copy,
                  orb_moss_emotion_to_str(ev.emotion), (double)ev.intensity,
                  (double)ev.confidence, ev.reason);
        post_ui_emotion(gen, ev.emotion, ev.intensity);
    } else if (!is_final_recheck) {
        MOSS_LOGI("t=+%ums emo_fallback #%u run=%.12s turn=%s kind=%s -> 保持(neutral) reason=%s",
                  session_rel_ms(), (unsigned)seq, run_copy, turn_copy, kind_copy, ev.reason);
    }
}

/* ---- svc_live Callbacks (invoked from WS RX Thread) ---- */

static void on_live_state(svc_live_state_t st, void *ud)
{
    (void)ud;
    uint32_t gen = s_ml.active_gen;
    orb_moss_state_t ui_st = ORB_MOSS_STATE_IDLE;
    const char *st_name = "unknown";

    switch (st) {
        case SVC_LIVE_STATE_CONNECTING:
        case SVC_LIVE_STATE_ATTACHING:
        case SVC_LIVE_STATE_CONFIGURING:
            ui_st = ORB_MOSS_STATE_CONNECTING;
            st_name = (st == SVC_LIVE_STATE_CONNECTING) ? "CONNECTING"
                    : (st == SVC_LIVE_STATE_ATTACHING) ? "ATTACHING" : "CONFIGURING";
            break;
        case SVC_LIVE_STATE_READY:
            ui_st = ORB_MOSS_STATE_LISTENING;
            st_name = "READY";
            break;
        case SVC_LIVE_STATE_SPEAKING:
            ui_st = ORB_MOSS_STATE_SPEAKING;
            st_name = "SPEAKING";
            break;
        case SVC_LIVE_STATE_RECONNECT_WAIT:
            ui_st = ORB_MOSS_STATE_CONNECTING;
            st_name = "RECONNECT_WAIT";
            break;
        case SVC_LIVE_STATE_DISCONNECTED:
            ui_st = ORB_MOSS_STATE_IDLE;
            st_name = "DISCONNECTED";
            break;
    }

    if (st != SVC_LIVE_STATE_SPEAKING) {
        uplink_finish_speaking_span(st_name);
    }
    lock_uplink();
    s_ml.cur_live_state = (int)st;
    if (st == SVC_LIVE_STATE_SPEAKING && !s_ml.spk_span_active) {
        uint64_t now = orb_net_now_ms();
        s_ml.spk_span_active       = true;
        s_ml.spk_span_seq++;
        s_ml.spk_span_start_ms     = now;
        s_ml.spk_span_last_send_ms = now;
        s_ml.spk_span_sent         = 0;
        s_ml.spk_span_drop         = 0;
        s_ml.spk_span_frames       = 0;
        s_ml.spk_span_max_gap_ms   = 0;
        uint32_t spans = s_ml.spk_span_seq;
        unlock_uplink();
        lock_cmd();
        s_ml.stats.speaking_spans = spans;
        unlock_cmd();
    } else {
        if (st == SVC_LIVE_STATE_READY) {
            s_ml.ul_ready_last_send_ms = orb_net_now_ms();
        }
        unlock_uplink();
    }

    MOSS_LOGI("t=+%ums state=%s", session_rel_ms(), st_name);
    if (s_ml.session_active || st == SVC_LIVE_STATE_DISCONNECTED) {
        post_ui_state(gen, ui_st);
    }
}

static void on_live_audio_started(const char *run_id, const char *turn_id,
                                  const char *kind, void *ud)
{
    (void)ud;
    lock_play();
    s_ml.barge_in_flag = false;
    s_ml.stopped_run_id[0] = '\0';
    snprintf(s_ml.active_run_id, sizeof(s_ml.active_run_id), "%s", run_id ? run_id : "");
    snprintf(s_ml.active_turn_id, sizeof(s_ml.active_turn_id), "%s", turn_id ? turn_id : "");
    s_ml.run_audio_done = false;
    s_ml.run_chunks_rx = 0;
    s_ml.run_chunks_acked = 0;
    if (s_ml.q_head == s_ml.q_tail && s_ml.stage_count == 0 &&
        orb_audio_play_get_buffered_samples() == 0) {
        s_ml.enqueued_samples = orb_audio_play_get_played_samples();
    }
    unlock_play();

    moss_emo_round_t prev_round;
    bool has_prev = false;
    const char *rid = run_id ? run_id : "";
    const char *tid = turn_id ? turn_id : "";
    const char *knd = (kind && kind[0]) ? kind : "speech";

    lock_cmd();
    s_ml.user_speech_during_speaking = false;
    if (s_ml.emo_round.active) {
        if (!s_ml.emo_round.audio_started_seen && s_ml.emo_round.run_id[0] == '\0') {
            /* Pre-audio tool call or early transcript belongs to this newly started run */
            s_ml.emo_round.audio_started_seen = true;
            snprintf(s_ml.emo_round.run_id, sizeof(s_ml.emo_round.run_id), "%s", rid);
            snprintf(s_ml.emo_round.turn_id, sizeof(s_ml.emo_round.turn_id), "%s", tid);
            snprintf(s_ml.emo_round.kind, sizeof(s_ml.emo_round.kind), "%s", knd);
        } else if (rid[0] && strcmp(s_ml.emo_round.run_id, rid) == 0 &&
                   strcmp(s_ml.emo_round.turn_id, tid) == 0) {
            s_ml.emo_round.audio_started_seen = true;
            snprintf(s_ml.emo_round.kind, sizeof(s_ml.emo_round.kind), "%s", knd);
        } else {
            has_prev = settle_emo_round_locked(&prev_round);
            open_emo_round_locked(rid, tid, knd, true);
        }
    } else {
        open_emo_round_locked(rid, tid, knd, true);
    }
    unlock_cmd();

    if (has_prev) {
        log_settled_emo_round(&prev_round);
    }

    MOSS_LOGI("t=+%ums audio.started run=%.12s turn=%s kind=%s",
              session_rel_ms(), rid, tid, knd);
    post_ui_state(s_ml.active_gen, ORB_MOSS_STATE_SPEAKING);
}

static void drain_downlink_stage(void)
{
    int16_t tmp[512]; /* 1024 B = 32 ms @ 16 kHz */
    for (int iter = 0; iter < 8; iter++) {
        lock_play();
        if (s_ml.barge_in_flag || !s_ml.session_active ||
            !s_ml.downlink_stage || s_ml.stage_count < sizeof(int16_t)) {
            unlock_play();
            break;
        }
        size_t avail_bytes = s_ml.stage_count & ~1U;
        size_t take_bytes = avail_bytes > sizeof(tmp) ? sizeof(tmp) : avail_bytes;
        size_t first = MOSS_DOWNLINK_STAGE_BYTES - s_ml.stage_head;
        if (first > take_bytes) first = take_bytes;
        memcpy(tmp, s_ml.downlink_stage + s_ml.stage_head, first);
        if (take_bytes > first) {
            memcpy((uint8_t *)tmp + first, s_ml.downlink_stage, take_bytes - first);
        }

        size_t take_samples = take_bytes / sizeof(int16_t);
        size_t written = orb_audio_play_write(tmp, take_samples, 0);
        size_t written_bytes = written * sizeof(int16_t);
        s_ml.stage_head = (s_ml.stage_head + written_bytes) % MOSS_DOWNLINK_STAGE_BYTES;
        s_ml.stage_count -= written_bytes;
        unlock_play();

        if (written < take_samples) {
            break; /* Hardware/SDL playback ring full; resume on next 10 ms tick */
        }
    }
}

static void on_live_audio_chunk(const svc_live_audio_chunk_t *chunk, void *ud)
{
    (void)ud;
    if (!chunk || !chunk->pcm || chunk->pcm_len < sizeof(int16_t)) return;

    size_t pcm_bytes = chunk->pcm_len & ~1U;

    lock_play();
    if (s_ml.barge_in_flag || !s_ml.session_active || !s_ml.downlink_stage ||
        (s_ml.stopped_run_id[0] != '\0' && strcmp(s_ml.stopped_run_id, chunk->run_id) == 0)) {
        unlock_play();
        return;
    }

    size_t free_bytes = (MOSS_DOWNLINK_STAGE_BYTES - s_ml.stage_count) & ~1U;
    size_t copy_bytes = pcm_bytes < free_bytes ? pcm_bytes : free_bytes;
    if (copy_bytes > 0) {
        size_t first = MOSS_DOWNLINK_STAGE_BYTES - s_ml.stage_tail;
        if (first > copy_bytes) first = copy_bytes;
        memcpy(s_ml.downlink_stage + s_ml.stage_tail, chunk->pcm, first);
        if (copy_bytes > first) {
            memcpy(s_ml.downlink_stage, chunk->pcm + first, copy_bytes - first);
        }
        s_ml.stage_tail = (s_ml.stage_tail + copy_bytes) % MOSS_DOWNLINK_STAGE_BYTES;
        s_ml.stage_count += copy_bytes;
    }

    size_t written_samples = copy_bytes / sizeof(int16_t);
    uint64_t start_s = s_ml.enqueued_samples;
    uint64_t end_s   = start_s + (uint64_t)written_samples;
    s_ml.enqueued_samples = end_s;
    s_ml.run_chunks_rx++;

    if (s_ml.chunk_q) {
        uint32_t next = (s_ml.q_tail + 1U) % MOSS_CHUNK_Q_CAP;
        if (next != s_ml.q_head) {
            moss_play_chunk_t *it = &s_ml.chunk_q[s_ml.q_tail];
            snprintf(it->run_id, sizeof(it->run_id), "%s", chunk->run_id);
            snprintf(it->turn_id, sizeof(it->turn_id), "%s", chunk->turn_id);
            snprintf(it->chunk_id, sizeof(it->chunk_id), "%s", chunk->chunk_id);
            it->start_sample = start_s;
            it->end_sample   = end_s;
            it->duration_ms  = chunk->duration_ms;
            s_ml.q_tail = next;
        }
    }
    unlock_play();

    lock_cmd();
    s_ml.stats.chunks_received++;
    unlock_cmd();
}

static void on_live_audio_done(const char *run_id, const char *turn_id, void *ud)
{
    (void)ud;
    lock_play();
    if (!run_id || !run_id[0] || strcmp(s_ml.active_run_id, run_id) == 0) {
        s_ml.run_audio_done = true;
    }
    unlock_play();
    MOSS_LOGI("t=+%ums audio.done run=%.12s turn=%s",
              session_rel_ms(), run_id ? run_id : "", turn_id ? turn_id : "");
}

static int32_t on_live_audio_stop(const char *run_id, const char *turn_id,
                                  const char *reason, void *ud)
{
    (void)ud;
    uint32_t played_ms = flush_playback_and_ack_completed(run_id, NULL, 0, NULL, 0);

    lock_cmd();
    s_ml.user_speech_during_speaking = false;
    s_ml.stats.barge_in_stops++;
    if (s_ml.emo_round.active &&
        (!run_id || !run_id[0] || !s_ml.emo_round.run_id[0] ||
         strcmp(s_ml.emo_round.run_id, run_id) == 0)) {
        s_ml.emo_round.interrupted = true;
    }
    unlock_cmd();

    MOSS_LOGI("t=+%ums playback.stopped run=%.12s turn=%s reason=%s played_ms=%u",
              session_rel_ms(), run_id ? run_id : "", turn_id ? turn_id : "",
              reason ? reason : "barge-in", (unsigned)played_ms);

    post_ui_user_speaking(s_ml.active_gen, false);
    post_ui_level(s_ml.active_gen, orb_live_rms_to_level(orb_audio_mic_get_rms()), 0.0f);
    post_ui_state(s_ml.active_gen, ORB_MOSS_STATE_LISTENING);
    return (int32_t)played_ms;
}

static void on_live_interrupted(const char *run_id, const char *turn_id,
                                const char *reason, const char *partial_text, void *ud)
{
    (void)ud;
    lock_cmd();
    s_ml.stats.interrupted_events++;
    if (s_ml.emo_round.active &&
        (!run_id || !run_id[0] || !s_ml.emo_round.run_id[0] ||
         strcmp(s_ml.emo_round.run_id, run_id) == 0)) {
        s_ml.emo_round.interrupted = true;
    }
    unlock_cmd();

    MOSS_LOGI("t=+%ums response.interrupted run=%.12s turn=%s reason=%s text=\"%s\"",
              session_rel_ms(), run_id ? run_id : "", turn_id ? turn_id : "",
              reason ? reason : "barge-in", partial_text ? partial_text : "");
    post_ui_state(s_ml.active_gen, ORB_MOSS_STATE_LISTENING);
}

static void on_live_transcript(svc_live_role_t role, const char *text,
                               const char *stable_text, bool is_final, void *ud)
{
    (void)stable_text;
    (void)ud;
    if (!text || text[0] == '\0') return;

    bool is_bot = (role == SVC_LIVE_ROLE_BOT);
    bool try_final_fallback = false;
    lock_cmd();
    if (is_bot) {
        snprintf(s_ml.stats.last_bot_text, sizeof(s_ml.stats.last_bot_text), "%s", text);
        if (!s_ml.emo_round.active) {
            open_emo_round_locked("", "", "speech", false);
        }
        if (!s_ml.emo_round.has_first_text) {
            s_ml.emo_round.has_first_text = true;
            s_ml.emo_round.first_text_ms  = orb_net_now_ms();
            if (s_ml.emo_round.user_text[0] == '\0' && s_ml.pending_user_text[0] != '\0') {
                snprintf(s_ml.emo_round.user_text, sizeof(s_ml.emo_round.user_text), "%s",
                         s_ml.pending_user_text);
            }
        }
        snprintf(s_ml.emo_round.bot_text, sizeof(s_ml.emo_round.bot_text), "%s", text);
        if (is_final) {
            s_ml.emo_round.bot_text_done = true;
            if (!s_ml.emo_round.tool_called && !s_ml.emo_round.fallback_pushed &&
                !s_ml.emo_round.interrupted && s_ml.emo_round.fallback_eval_done) {
                try_final_fallback = true;
            }
        }
    } else {
        snprintf(s_ml.stats.last_user_text, sizeof(s_ml.stats.last_user_text), "%s", text);
        snprintf(s_ml.pending_user_text, sizeof(s_ml.pending_user_text), "%s", text);
    }
    unlock_cmd();

    MOSS_LOGI("t=+%ums transcript role=%s final=%d text=\"%s\"",
              session_rel_ms(), is_bot ? "bot" : "user", is_final ? 1 : 0, text);

    post_ui_text(s_ml.active_gen, is_bot, text, is_final);

    if (try_final_fallback) {
        run_emotion_fallback_if_due(orb_net_now_ms(), true);
    }

    if (!is_bot && is_final) {
        if (s_ml.live && svc_live_get_state(s_ml.live) == SVC_LIVE_STATE_READY) {
            post_ui_state(s_ml.active_gen, ORB_MOSS_STATE_THINKING);
        }
    }
}

static void on_live_emotion(svc_live_emotion_t emo, const char *emo_str,
                            float intensity, void *ud)
{
    (void)emo;
    (void)ud;
    orb_moss_emotion_t ui_emo = orb_moss_emotion_from_str(emo_str);
    bool overrode_fallback = false;

    lock_cmd();
    s_ml.stats.emotion_events++;
    snprintf(s_ml.stats.last_emotion, sizeof(s_ml.stats.last_emotion),
             "%s", emo_str ? emo_str : "neutral");
    s_ml.stats.last_intensity = intensity;

    if (!s_ml.emo_round.active) {
        open_emo_round_locked("", "", "speech", false);
    }
    if (s_ml.emo_round.fallback_pushed) {
        overrode_fallback = true;
        s_ml.emo_stats.fallback_overridden++;
    }
    s_ml.emo_round.tool_called    = true;
    s_ml.emo_round.tool_emotion   = ui_emo;
    s_ml.emo_round.tool_intensity = intensity;
    unlock_cmd();

    MOSS_LOGI("t=+%ums set_emotion emo=%s intensity=%.2f%s",
              session_rel_ms(), emo_str ? emo_str : "neutral", (double)intensity,
              overrode_fallback ? " (overrides fallback)" : "");
    post_ui_emotion(s_ml.active_gen, ui_emo, intensity);
}

static void on_live_watchdog_timeout(void *ud)
{
    (void)ud;
    lock_cmd();
    s_ml.stats.watchdog_timeouts++;
    unlock_cmd();
    MOSS_LOGW("t=+%ums 10s reply watchdog timeout -> reset to LISTENING", session_rel_ms());
    post_ui_state(s_ml.active_gen, ORB_MOSS_STATE_LISTENING);
}

static void on_live_input_speech(bool started, void *ud)
{
    (void)ud;
    svc_live_state_t lst = s_ml.live ? svc_live_get_state(s_ml.live)
                                     : (svc_live_state_t)s_ml.cur_live_state;
    bool rejected = false;

    /* Server-only barge-in: NEVER stop local playback on input.speech.started.
     * Wait for explicit response.audio.stop; if input.speech.stopped arrives while
     * still SPEAKING, the server rejected the concurrent audio and MOSS keeps talking. */
    lock_cmd();
    if (started) {
        s_ml.stats.input_speech_started++;
        if (lst == SVC_LIVE_STATE_SPEAKING) {
            s_ml.user_speech_during_speaking = true;
        }
    } else {
        s_ml.stats.input_speech_stopped++;
        if (s_ml.user_speech_during_speaking && lst == SVC_LIVE_STATE_SPEAKING) {
            s_ml.stats.barge_in_rejections++;
            rejected = true;
        }
        s_ml.user_speech_during_speaking = false;
    }
    unlock_cmd();

    if (started) {
        MOSS_LOGI("t=+%ums input.speech.started (live_state=%d)", session_rel_ms(), (int)lst);
    } else if (rejected) {
        MOSS_LOGI("t=+%ums input.speech.stopped -> server rejected (MOSS continues speaking)",
                  session_rel_ms());
    } else {
        MOSS_LOGI("t=+%ums input.speech.stopped (live_state=%d)", session_rel_ms(), (int)lst);
    }

    post_ui_user_speaking(s_ml.active_gen, started);
}

static void on_live_transcript_revised(const char *text, const char *stable_text,
                                       const char *turn_id, void *ud)
{
    (void)stable_text;
    (void)ud;
    if (!text || text[0] == '\0') return;

    lock_cmd();
    s_ml.stats.transcript_revised++;
    snprintf(s_ml.stats.last_user_text, sizeof(s_ml.stats.last_user_text), "%s", text);
    snprintf(s_ml.pending_user_text, sizeof(s_ml.pending_user_text), "%s", text);
    unlock_cmd();

    MOSS_LOGI("t=+%ums transcript.revised turn=%s text=\"%s\"",
              session_rel_ms(), turn_id ? turn_id : "", text);
    post_ui_text(s_ml.active_gen, false, text, false);
}

static void on_live_error(const char *code, const char *message, void *ud)
{
    (void)ud;
    MOSS_LOGW("t=+%ums error code=%s msg=%s",
              session_rel_ms(), code ? code : "error", message ? message : "");
}

static void on_live_raw_event(const char *action, const char *json, size_t len, void *ud)
{
    (void)ud;
    if (!action || !json || len == 0) return;
    if (strncmp(action, "input.", 6) != 0 &&
        strcmp(action, "response.audio.started") != 0 &&
        strcmp(action, "response.audio.done") != 0 &&
        strcmp(action, "response.audio.stop") != 0 &&
        strcmp(action, "response.interrupted") != 0 &&
        strcmp(action, "response.ended") != 0 &&
        strcmp(action, "output.transcript.done") != 0 &&
        strcmp(action, "error") != 0) {
        return;
    }
    char buf[512];
    size_t n = len < (sizeof(buf) - 1) ? len : (sizeof(buf) - 1);
    memcpy(buf, json, n);
    buf[n] = '\0';
    MOSS_LOGI("t=+%ums RAW_RX [%s] %s", session_rel_ms(), action, buf);
}

/* ---- Session Lifecycle (Worker Thread Only) ---- */

static void worker_stop_session(bool push_idle)
{
    uint32_t gen = s_ml.active_gen;
    s_ml.session_active = false;
    s_ml.barge_in_flag  = true;

    if (s_ml.mic_started) {
        orb_audio_mic_stop();
        s_ml.mic_started = false;
    }
    uplink_clear();

    lock_play();
    s_ml.stage_head  = 0;
    s_ml.stage_tail  = 0;
    s_ml.stage_count = 0;
    uint64_t snap = orb_audio_play_flush();
    s_ml.q_head = 0;
    s_ml.q_tail = 0;
    s_ml.enqueued_samples = snap;
    s_ml.active_run_id[0] = '\0';
    s_ml.active_turn_id[0] = '\0';
    s_ml.stopped_run_id[0] = '\0';
    s_ml.run_audio_done = false;
    unlock_play();

    bool had_live = (s_ml.live != NULL);
    if (s_ml.live) {
        MOSS_LOGI("t=+%ums disconnecting MOSS Live (close 1000)", session_rel_ms());
        svc_live_disconnect(s_ml.live);
        svc_live_destroy(s_ml.live);
        s_ml.live = NULL;
    }

    moss_emo_round_t last_round;
    bool had_last = false;
    moss_emo_stats_t est;

    lock_cmd();
    had_last = settle_emo_round_locked(&last_round);
    est = s_ml.emo_stats;
    memset(&s_ml.emo_stats, 0, sizeof(s_ml.emo_stats));
    s_ml.emo_round_seq = 0;
    s_ml.pending_user_text[0] = '\0';
    s_ml.stats.session_active = false;
    memset(s_ml.api_key, 0, sizeof(s_ml.api_key));
    unlock_cmd();

    if (had_last) {
        log_settled_emo_round(&last_round);
    }
    if (had_live || est.rounds_total > 0) {
        double rate = (est.rounds_total > 0)
                      ? (100.0 * (double)est.rounds_tool / (double)est.rounds_total)
                      : 0.0;
        MOSS_LOGI("session emotion summary: rounds=%u tool=%u fallback=%u 保持=%u overridden=%u tool_rate=%.1f%%",
                  (unsigned)est.rounds_total,
                  (unsigned)est.rounds_tool,
                  (unsigned)est.rounds_fallback,
                  (unsigned)est.rounds_kept,
                  (unsigned)est.fallback_overridden,
                  rate);
    }

    uplink_finish_speaking_span("disconnect");
    if (had_live) {
        lock_uplink();
        uint64_t rs = s_ml.ul_ready_sent, rd = s_ml.ul_ready_drop;
        uint32_t rg = s_ml.ul_ready_max_gap_ms;
        uint64_t ss = s_ml.ul_spk_sent, sd = s_ml.ul_spk_drop;
        uint32_t sg = s_ml.ul_spk_max_gap_ms, sp = s_ml.spk_span_seq;
        unlock_uplink();
        MOSS_LOGI("session uplink summary: READY(sent=%lluB drop=%lluB max_gap=%ums) "
                  "SPEAKING(spans=%u sent=%lluB drop=%lluB max_gap=%ums)",
                  (unsigned long long)rs, (unsigned long long)rd, (unsigned)rg,
                  (unsigned)sp, (unsigned long long)ss, (unsigned long long)sd, (unsigned)sg);
    }

    if (push_idle) {
        post_ui_level(gen, 0.0f, 0.0f);
        post_ui_state(gen, ORB_MOSS_STATE_IDLE);
    }
}

static void worker_start_session(uint32_t gen, const char *api_key, bool muted)
{
    worker_stop_session(false);

    if (!api_key || api_key[0] == '\0') {
        MOSS_LOGW("MOSS API key missing; entering ERROR");
        post_ui_state(gen, ORB_MOSS_STATE_ERROR);
        return;
    }

    if (!s_ml.uplink_ring) {
        s_ml.uplink_ring = (uint8_t *)orb_net_malloc(MOSS_UPLINK_RING_BYTES);
    }
    if (!s_ml.downlink_stage) {
        s_ml.downlink_stage = (uint8_t *)orb_net_malloc(MOSS_DOWNLINK_STAGE_BYTES);
    }
    if (!s_ml.chunk_q) {
        s_ml.chunk_q = (moss_play_chunk_t *)orb_net_calloc(MOSS_CHUNK_Q_CAP, sizeof(moss_play_chunk_t));
    }
    if (!s_ml.uplink_ring || !s_ml.downlink_stage || !s_ml.chunk_q) {
        MOSS_LOGW("PSRAM allocation failed for MOSS Live buffers");
        post_ui_state(gen, ORB_MOSS_STATE_ERROR);
        return;
    }

    s_ml.active_gen    = gen;
    s_ml.session_t0_ms = orb_net_now_ms();
    s_ml.barge_in_flag = false;
    uplink_clear();
    lock_uplink();
    s_ml.cur_live_state        = (int)SVC_LIVE_STATE_CONNECTING;
    s_ml.ul_ready_sent         = 0;
    s_ml.ul_ready_drop         = 0;
    s_ml.ul_ready_max_gap_ms   = 0;
    s_ml.ul_ready_last_send_ms = 0;
    s_ml.ul_spk_sent           = 0;
    s_ml.ul_spk_drop           = 0;
    s_ml.ul_spk_max_gap_ms     = 0;
    s_ml.spk_span_active       = false;
    s_ml.spk_span_seq          = 0;
    s_ml.spk_span_start_ms     = 0;
    s_ml.spk_span_last_send_ms = 0;
    s_ml.spk_span_sent         = 0;
    s_ml.spk_span_drop         = 0;
    s_ml.spk_span_frames       = 0;
    s_ml.spk_span_max_gap_ms   = 0;
    unlock_uplink();

    lock_play();
    s_ml.stage_head  = 0;
    s_ml.stage_tail  = 0;
    s_ml.stage_count = 0;
    uint64_t snap = orb_audio_play_flush();
    s_ml.q_head = 0;
    s_ml.q_tail = 0;
    s_ml.enqueued_samples = snap;
    s_ml.active_run_id[0] = '\0';
    s_ml.active_turn_id[0] = '\0';
    s_ml.stopped_run_id[0] = '\0';
    s_ml.run_audio_done = false;
    unlock_play();

    lock_cmd();
    memset(&s_ml.stats, 0, sizeof(s_ml.stats));
    s_ml.stats.session_active = true;
    s_ml.stats.ui_state = ORB_MOSS_STATE_CONNECTING;
    unlock_cmd();

    post_ui_state(gen, ORB_MOSS_STATE_CONNECTING);

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.api_key              = api_key;
    cfg.auto_reconnect       = true;
    cfg.mic_enabled_on_open  = !muted;
    cfg.connect_timeout_ms   = 10000;
    cfg.ping_interval_ms     = SVC_LIVE_DEFAULT_PING_MS;
    cfg.reply_watchdog_ms    = SVC_LIVE_DEFAULT_WATCHDOG_MS;
    cfg.cbs.on_state            = on_live_state;
    cfg.cbs.on_audio_started    = on_live_audio_started;
    cfg.cbs.on_audio_chunk      = on_live_audio_chunk;
    cfg.cbs.on_audio_done       = on_live_audio_done;
    cfg.cbs.on_audio_stop       = on_live_audio_stop;
    cfg.cbs.on_interrupted      = on_live_interrupted;
    cfg.cbs.on_transcript       = on_live_transcript;
    cfg.cbs.on_emotion          = on_live_emotion;
    cfg.cbs.on_watchdog_timeout  = on_live_watchdog_timeout;
    cfg.cbs.on_error             = on_live_error;
    cfg.cbs.on_input_speech      = on_live_input_speech;
    cfg.cbs.on_transcript_revised = on_live_transcript_revised;
    cfg.cbs.on_raw_event         = on_live_raw_event;
    cfg.user_data = &s_ml;

    s_ml.live = svc_live_create(&cfg);
    if (!s_ml.live || svc_live_connect(s_ml.live) != ORB_NET_OK) {
        MOSS_LOGW("svc_live_connect failed");
        worker_stop_session(false);
        post_ui_state(gen, ORB_MOSS_STATE_ERROR);
        return;
    }

    s_ml.session_active = true;

    orb_audio_mic_cfg_t mcfg = ORB_AUDIO_MIC_CFG_DEFAULT();
    mcfg.enable_aec = true;
    mcfg.enable_ns  = true;
    mcfg.enable_vad = true;
    if (orb_audio_mic_start(&mcfg, moss_mic_cb, &s_ml)) {
        s_ml.mic_started = true;
    } else {
        MOSS_LOGW("orb_audio_mic_start failed; continuing receive-only");
    }

    MOSS_LOGI("t=+0ms session started (gen=%u, mic=%d, muted=%d)",
              (unsigned)gen, s_ml.mic_started ? 1 : 0, muted ? 1 : 0);
}

static void worker_handle_user_interrupt(void)
{
    if (!s_ml.session_active || !s_ml.live) return;

    char run_id[80] = {0};
    char turn_id[32] = {0};
    uint32_t played_ms = flush_playback_and_ack_completed(NULL, run_id, sizeof(run_id),
                                                          turn_id, sizeof(turn_id));
    if (run_id[0]) {
        svc_live_playback_stopped(s_ml.live, run_id, turn_id, played_ms);
    }

    lock_cmd();
    s_ml.stats.barge_in_stops++;
    if (s_ml.emo_round.active &&
        (!run_id[0] || !s_ml.emo_round.run_id[0] ||
         strcmp(s_ml.emo_round.run_id, run_id) == 0)) {
        s_ml.emo_round.interrupted = true;
    }
    unlock_cmd();

    MOSS_LOGI("t=+%ums user-tap interrupt -> playback.stopped run=%.12s turn=%s played_ms=%u",
              session_rel_ms(), run_id, turn_id, (unsigned)played_ms);

    post_ui_level(s_ml.active_gen, orb_live_rms_to_level(orb_audio_mic_get_rms()), 0.0f);
    post_ui_state(s_ml.active_gen, ORB_MOSS_STATE_LISTENING);
}

static void drain_uplink_frames(bool muted, uint8_t *uplink_frame)
{
    if (!s_ml.session_active || !s_ml.live) return;
    svc_live_state_t lst = svc_live_get_state(s_ml.live);
    if (!muted && (lst == SVC_LIVE_STATE_READY || lst == SVC_LIVE_STATE_SPEAKING)) {
        uint32_t burst = 0;
        while (burst < MOSS_UPLINK_MAX_BURST && uplink_pop_frame(uplink_frame)) {
            int rc = svc_live_send_pcm(s_ml.live, uplink_frame, MOSS_UPLINK_FRAME_BYTES);
            uplink_note_sent(lst, MOSS_UPLINK_FRAME_BYTES, rc == ORB_NET_OK);
            burst++;
        }
    } else {
        uplink_clear();
    }
}

static void moss_worker_loop(void)
{
    uint8_t uplink_frame[MOSS_UPLINK_FRAME_BYTES];

    while (true) {
        bool do_shutdown = false;
        bool do_start    = false;
        bool do_stop     = false;
        bool do_intr     = false;
        bool do_mute     = false;
        bool muted       = false;
        uint32_t gen     = 0;
        char key_copy[256] = {0};

        lock_cmd();
        do_shutdown = s_ml.shutdown_req;
        do_start    = s_ml.start_req;
        do_stop     = s_ml.stop_req;
        do_intr     = s_ml.interrupt_req;
        do_mute     = s_ml.mic_mute_dirty;
        muted       = s_ml.mic_muted;
        gen         = s_ml.session_gen;
        if (do_start) {
            snprintf(key_copy, sizeof(key_copy), "%s", s_ml.api_key);
        }
        s_ml.start_req      = false;
        s_ml.stop_req       = false;
        s_ml.interrupt_req  = false;
        s_ml.mic_mute_dirty = false;
        unlock_cmd();

        if (do_shutdown) {
            worker_stop_session(false);
            memset(key_copy, 0, sizeof(key_copy));
            break;
        }
        if (do_stop) {
            worker_stop_session(true);
        }
        if (do_start) {
            worker_start_session(gen, key_copy, muted);
            memset(key_copy, 0, sizeof(key_copy));
        }
        if (do_intr) {
            worker_handle_user_interrupt();
        }
        if (do_mute && s_ml.session_active && s_ml.live) {
            MOSS_LOGI("t=+%ums mic_state enabled=%d", session_rel_ms(), muted ? 0 : 1);
            if (muted) uplink_clear();
            svc_live_set_mic(s_ml.live, !muted);
        }

        if (s_ml.session_active && s_ml.live) {
            svc_live_poll(s_ml.live);

            /* Drain 40 ms PCM uplink frames BEFORE downlink work (non-blocking priority) */
            drain_uplink_frames(muted, uplink_frame);

            /* Drain PSRAM downlink staging ring into playback ring, then bounded ACKs */
            drain_downlink_stage();
            drain_completed_chunks();

            /* Drain again AFTER downlink work so ACKs never delay newly arrived mic frames */
            drain_uplink_frames(muted, uplink_frame);

            /* Check 600 ms emotion fallback timer for active reply round */
            run_emotion_fallback_if_due(orb_net_now_ms(), false);

            /* ~25 Hz audio level updates to face mouth & outer listening ring */
            uint64_t now = orb_net_now_ms();
            if (now - s_ml.last_level_push_ms >= 40) {
                s_ml.last_level_push_ms = now;
                float mic_lvl = muted ? 0.0f : orb_live_rms_to_level(orb_audio_mic_get_rms());
                float spk_lvl = orb_live_rms_to_level(orb_audio_play_get_rms());
                post_ui_level(s_ml.active_gen, mic_lvl, spk_lvl);
            }

            wait_worker_ms(10);
        } else {
            wait_worker_ms(100);
        }
    }
}

#ifdef ESP_PLATFORM
static void moss_worker_task_fn(void *arg)
{
    (void)arg;
    moss_worker_loop();
    vTaskSuspend(NULL);
}
#else
static void *moss_worker_thread_fn(void *arg)
{
    (void)arg;
    moss_worker_loop();
    return NULL;
}
#endif

static bool ensure_worker_started(void)
{
    if (s_ml.worker_started) return true;

#ifdef ESP_PLATFORM
    if (!s_ml.cmd_mu)    s_ml.cmd_mu    = xSemaphoreCreateMutex();
    if (!s_ml.uplink_mu) s_ml.uplink_mu = xSemaphoreCreateMutex();
    if (!s_ml.play_mu)   s_ml.play_mu   = xSemaphoreCreateMutex();
    if (!s_ml.wake_sem)  s_ml.wake_sem  = xSemaphoreCreateBinary();
    if (!s_ml.cmd_mu || !s_ml.uplink_mu || !s_ml.play_mu || !s_ml.wake_sem) {
        return false;
    }

    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        moss_worker_task_fn, "orb_moss_live",
        MOSS_WORKER_STACK_BYTES, NULL,
        MOSS_WORKER_PRIO, &s_ml.worker_task,
        MOSS_WORKER_CORE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCore(
            moss_worker_task_fn, "orb_moss_live",
            MOSS_WORKER_STACK_BYTES, NULL,
            MOSS_WORKER_PRIO, &s_ml.worker_task,
            MOSS_WORKER_CORE
        );
    }
    if (ok != pdPASS) return false;
#else
    if (!s_ml.sync_inited) {
        pthread_mutex_init(&s_ml.cmd_mu, NULL);
        pthread_mutex_init(&s_ml.uplink_mu, NULL);
        pthread_mutex_init(&s_ml.play_mu, NULL);
        pthread_cond_init(&s_ml.wake_cv, NULL);
        s_ml.sync_inited = true;
    }
    s_ml.shutdown_req = false;
    if (pthread_create(&s_ml.worker_thread, NULL, moss_worker_thread_fn, NULL) != 0) {
        return false;
    }
#endif
    s_ml.worker_started = true;
    return true;
}

/* ---- orb_moss_backend_t Vtable (invoked on LVGL Thread) ---- */

static void moss_live_start(void *ctx)
{
    (void)ctx;
    if (!ensure_worker_started()) {
        orb_moss_push_state(ORB_MOSS_STATE_ERROR);
        return;
    }

    /* Pre-read API key on LVGL thread (internal SRAM stack on ESP32-S3) */
    char key_buf[256] = {0};
    (void)orb_net_get_api_key(key_buf, sizeof(key_buf));

    lock_cmd();
    s_ml.session_gen++;
    snprintf(s_ml.api_key, sizeof(s_ml.api_key), "%s", key_buf);
    s_ml.stop_req      = false;
    s_ml.interrupt_req = false;
    s_ml.start_req     = true;
    wake_worker();
    unlock_cmd();

    memset(key_buf, 0, sizeof(key_buf));
}

static void moss_live_stop(void *ctx)
{
    (void)ctx;
    if (!s_ml.worker_started) return;

    lock_cmd();
    s_ml.session_gen++;
    s_ml.start_req     = false;
    s_ml.interrupt_req = false;
    s_ml.stop_req      = true;
    wake_worker();
    unlock_cmd();
}

static void moss_live_interrupt(void *ctx)
{
    (void)ctx;
    if (!s_ml.worker_started) return;

    lock_cmd();
    s_ml.interrupt_req = true;
    wake_worker();
    unlock_cmd();
}

static void moss_live_set_mic_muted(void *ctx, bool muted)
{
    (void)ctx;
    if (!s_ml.worker_started) {
        s_ml.mic_muted = muted;
        return;
    }

    lock_cmd();
    s_ml.mic_muted      = muted;
    s_ml.mic_mute_dirty = true;
    wake_worker();
    unlock_cmd();
}

static const orb_moss_backend_t s_moss_live_backend = {
    .start         = moss_live_start,
    .stop          = moss_live_stop,
    .interrupt     = moss_live_interrupt,
    .set_mic_muted = moss_live_set_mic_muted,
    .ctx           = NULL,
};

const orb_moss_backend_t *orb_moss_live_backend(void)
{
    return &s_moss_live_backend;
}

void orb_moss_live_get_stats(orb_moss_live_stats_t *out)
{
    if (!out) return;
    if (!s_ml.worker_started) {
        memset(out, 0, sizeof(*out));
        return;
    }
    lock_cmd();
    *out = s_ml.stats;
    unlock_cmd();
}

void orb_moss_live_shutdown(void)
{
    if (!s_ml.worker_started) return;
#ifndef ESP_PLATFORM
    lock_cmd();
    s_ml.session_gen++;
    s_ml.shutdown_req = true;
    wake_worker();
    unlock_cmd();

    pthread_join(s_ml.worker_thread, NULL);
    s_ml.worker_started = false;

    orb_net_free(s_ml.uplink_ring);
    orb_net_free(s_ml.downlink_stage);
    orb_net_free(s_ml.chunk_q);
    s_ml.uplink_ring    = NULL;
    s_ml.downlink_stage = NULL;
    s_ml.chunk_q        = NULL;
#else
    moss_live_stop(NULL);
#endif
}

#ifdef ORB_MOSS_LIVE_TESTING
void orb_moss_live_test_reset(void)
{
    memset(&s_ml, 0, sizeof(s_ml));
    s_ml.active_gen = 1;
    s_ml.session_gen = 1;
    s_ml.session_active = true;
    s_ml.session_t0_ms = orb_net_now_ms();
}

void orb_moss_live_test_inject_audio_started(const char *run_id, const char *turn_id,
                                            const char *kind)
{
    on_live_audio_started(run_id, turn_id, kind, &s_ml);
}

void orb_moss_live_test_inject_transcript(svc_live_role_t role, const char *text,
                                          bool is_final)
{
    on_live_transcript(role, text, text, is_final, &s_ml);
}

void orb_moss_live_test_inject_emotion(const char *emo_str, float intensity)
{
    on_live_emotion(svc_live_parse_emotion(emo_str), emo_str, intensity, &s_ml);
}

void orb_moss_live_test_inject_audio_stop(const char *run_id, const char *turn_id)
{
    (void)on_live_audio_stop(run_id, turn_id, "barge-in", &s_ml);
}

void orb_moss_live_test_inject_interrupted(const char *run_id, const char *turn_id,
                                           const char *partial_text)
{
    on_live_interrupted(run_id, turn_id, "barge-in", partial_text, &s_ml);
}

void orb_moss_live_test_inject_state(svc_live_state_t st)
{
    on_live_state(st, &s_ml);
}

void orb_moss_live_test_inject_input_speech(bool started)
{
    on_live_input_speech(started, &s_ml);
}

void orb_moss_live_test_inject_transcript_revised(const char *text, const char *turn_id)
{
    on_live_transcript_revised(text, text, turn_id, &s_ml);
}

void orb_moss_live_test_inject_mic_frame(const int16_t *pcm, size_t samples, bool vad_speech)
{
    if (!s_ml.uplink_ring) {
        s_ml.uplink_ring = (uint8_t *)orb_net_malloc(MOSS_UPLINK_RING_BYTES);
    }
    orb_audio_mic_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.pcm        = pcm;
    frame.samples    = samples;
    frame.rms        = vad_speech ? 0.35f : 0.001f;
    frame.vad_speech = vad_speech;
    frame.aec_active = true;
    moss_mic_cb(&frame, &s_ml);
}

void orb_moss_live_test_get_stats(orb_moss_live_stats_t *out)
{
    if (!out) return;
    *out = s_ml.stats;
}

bool orb_moss_live_test_barge_in_flushed(void)
{
    return s_ml.barge_in_flag;
}

void orb_moss_live_test_tick(uint64_t now_ms)
{
    run_emotion_fallback_if_due(now_ms, false);
}

void orb_moss_live_test_end_session(uint32_t *out_total, uint32_t *out_tool,
                                    uint32_t *out_fallback, uint32_t *out_kept,
                                    uint32_t *out_overridden)
{
    moss_emo_round_t last_round;
    bool had_last = settle_emo_round_locked(&last_round);
    if (had_last) {
        log_settled_emo_round(&last_round);
    }
    if (out_total)      *out_total      = s_ml.emo_stats.rounds_total;
    if (out_tool)       *out_tool       = s_ml.emo_stats.rounds_tool;
    if (out_fallback)   *out_fallback   = s_ml.emo_stats.rounds_fallback;
    if (out_kept)       *out_kept       = s_ml.emo_stats.rounds_kept;
    if (out_overridden) *out_overridden = s_ml.emo_stats.fallback_overridden;
    worker_stop_session(false);
}
#endif
