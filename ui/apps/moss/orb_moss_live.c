#include "orb_moss_live.h"
#include "orb_moss_align.h"
#include "orb_moss_emotion_rules.h"
#include "orb_moss_subtitle.h"
#include "apps/orb_live_async.h"
#include "orb_platform_audio.h"
#include "orb_platform_net.h"
#include "svc_live.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
extern void orb_diag_log_task_cpu(const char *tag);
static const char *TAG = "orb_moss_live";
#define MOSS_LOGI(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#define MOSS_LOGW(fmt, ...) ESP_LOGW(TAG, fmt, ##__VA_ARGS__)
#else
#include <pthread.h>
#include <time.h>
#define MOSS_LOGI(fmt, ...) do { printf("[moss-live] " fmt "\n", ##__VA_ARGS__); fflush(stdout); } while (0)
#define MOSS_LOGW(fmt, ...) do { fprintf(stderr, "[moss-live] WARN: " fmt "\n", ##__VA_ARGS__); fflush(stderr); } while (0)
#endif

/* 64 KB uplink ring buffer (2000 ms @ 16 kHz mono s16le in PSRAM) for zero-drop full duplex */
#define MOSS_UPLINK_RING_BYTES     65536U
#define MOSS_UPLINK_FRAME_BYTES    640U   /* 20 ms @ 16 kHz mono s16le (matches orb_afe_fetch 20 ms callback) */
#define MOSS_UPLINK_MAX_BURST      32U    /* Drain full ring per pass without artificial 4-frame choke */
#define MOSS_DOWNLINK_ACK_BURST    4U     /* Cap per-pass ACK sends so downlink never stalls uplink */
/* 512 KB PSRAM downlink PCM staging ring (~16 s @ 16 kHz) so WS RX never blocks;
 * reclaimed on worker_stop_session() to preserve PSRAM for Frame imagegen. */
#define MOSS_DOWNLINK_STAGE_BYTES  (512U * 1024U)
#define MOSS_CHUNK_Q_CAP           256U
#define MOSS_ACK_Q_CAP             64U
#define MOSS_MAX_REJECTED_TURNS    8U
#define MOSS_WORKER_STACK_BYTES    6144U
#define MOSS_WORKER_PRIO           6
#define MOSS_WORKER_CORE           0
#define MOSS_EMO_FALLBACK_DELAY_MS    220U
#define MOSS_EMO_MIDTURN_INTERVAL_MS  1400U
#define MOSS_EMO_MIDTURN_CHAR_DELTA   16U
#define MOSS_EMO_INTENSITY_SHIFT_MIN  0.15f
#define MOSS_ALIGN_PUSH_INTERVAL_MS 50U
#define MOSS_ALIGN_LOG_INTERVAL_MS  500U
#define MOSS_SUB_TEXT_CAP           512U
#define MOSS_MAX_RETIRED_RUNS       8U
#define MOSS_STAGED_TEXT_TTL_MS     5000U

_Static_assert(MOSS_SUB_TEXT_CAP == ORB_MOSS_ALIGN_MAX_CHARS + 1U,
               "MOSS_SUB_TEXT_CAP must cover ORB_MOSS_ALIGN_MAX_CHARS + NUL");

typedef enum {
    MOSS_EMO_SRC_THINKING = 0,
    MOSS_EMO_SRC_FALLBACK = 1,
    MOSS_EMO_SRC_TOOL     = 2,
} moss_emo_src_t;

typedef enum {
    MOSS_ACK_CHUNK_COMPLETED = 0,
    MOSS_ACK_PLAYBACK_STOPPED,
} moss_ack_type_t;

typedef struct {
    moss_ack_type_t type;
    uint32_t        conn_gen;
    char            run_id[80];
    char            turn_id[80];
    char            chunk_id[32];
    uint32_t        played_ms;
    bool            is_final_chunk;
    bool            pre_stop;
} moss_ack_item_t;

typedef struct {
    bool               active;
    bool               audio_started_seen;
    uint32_t           seq;
    char               run_id[80];
    char               turn_id[80];
    char               kind[24];
    char               user_text[192];
    char               bot_text[MOSS_SUB_TEXT_CAP];
    size_t             bot_total_chars;
    uint32_t           bot_total_punct;
    bool               has_first_text;
    uint64_t           first_text_ms;
    bool               tool_called;
    orb_moss_emotion_t tool_emotion;
    float              tool_intensity;
    bool               fallback_eval_done;
    bool               fallback_pushed;
    orb_moss_emotion_t fallback_emotion;
    float              fallback_intensity;
    uint64_t           last_fb_ms;
    size_t             last_fb_chars;
    uint32_t           last_fb_punct_count;
    uint32_t           fallback_push_count;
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
    char     turn_id[80];
    char     chunk_id[32];
    uint64_t start_sample;
    uint64_t end_sample;
    uint32_t duration_ms;
} moss_play_chunk_t;

typedef struct {
    uint32_t           seq;
    char               run_id[80];
    char               turn_id[80];
    char               kind[24];
    bool               tool_called;
    orb_moss_emotion_t tool_emotion;
    float              tool_intensity;
    bool               fallback_pushed;
    orb_moss_emotion_t fallback_emotion;
    float              fallback_intensity;
} moss_emo_summary_t;

typedef struct {
    /* Monotonic publish version & LVGL-thread apply-confirmed watermark (protected by play_mu) */
    uint64_t pub_ver;
    uint64_t applied_ver;
    bool     cb_pending;

    /* Session & connection generations stamped at mutation time */
    uint32_t gen;
    uint32_t conn_gen;

    /* Explicit disconnect / session-stop clear sequence */
    uint32_t clear_seq;

    /* User subtitle latest snapshot */
    uint32_t user_rev;
    bool     user_is_final;
    size_t   user_len;
    char     user_text[MOSS_SUB_TEXT_CAP];

    /* Bot subtitle latest snapshot */
    bool     bot_has_run;
    uint32_t bot_run_seq;
    char     bot_run_id[80];
    bool     bot_progressive;

    bool     bot_has_text;
    bool     bot_text_is_final;
    uint32_t bot_text_rev;
    size_t   bot_text_len;
    char     bot_text[MOSS_SUB_TEXT_CAP];

    uint32_t bot_progress_rev;
    size_t   bot_spoken_chars;

    bool     bot_frozen;
    uint32_t bot_freeze_rev;
    size_t   bot_frozen_chars;
} moss_sub_snapshot_t;

typedef struct {
    uint64_t applied_pub_ver;
    uint32_t clear_seq;
    uint32_t user_rev;
    bool     bot_active;
    uint32_t bot_run_seq;
    bool     bot_progressive;
    uint32_t bot_text_rev;
    uint32_t bot_progress_rev;
    bool     bot_frozen;
    uint32_t bot_freeze_rev;
} moss_ui_sub_state_t;

typedef struct {
    bool     valid;
    char     run_id[80];
    char     turn_id[80];
    bool     is_final;
    uint64_t updated_ms;
    size_t   clean_len;
    char     clean_text[MOSS_SUB_TEXT_CAP];
} moss_staged_text_run_t;

/* Heap/PSRAM scratch buffers kept strictly OFF both worker and WS RX stacks */
typedef struct {
    /* Single-channel subtitle snapshot mailbox (placed first for compact Xtensa offsets) */
    moss_sub_snapshot_t    sub_state;    /* protected by play_mu */
    moss_sub_snapshot_t    sub_ui_copy;  /* LVGL-thread-only copy (keeps LVGL stack small) */

    /* Worker-thread-only buffers */
    uint8_t          uplink_frame[MOSS_UPLINK_FRAME_BYTES];
    int16_t          downlink_tmp[512];
    char             worker_key_copy[256];
    char             worker_align_run_id[80];
    moss_ack_item_t  worker_ack_item;

    /* WS-RX-callback-only log & settled emotion summary buffers */
    char               rx_raw_log_buf[512];
    moss_emo_summary_t rx_emo_summary;

    /* Speech-to-subtitle alignment state & sanitize buffer (protected by play_mu) */
    orb_moss_align_t       align;
    char                   align_clean_buf[MOSS_SUB_TEXT_CAP];
    moss_staged_text_run_t staged_text;
    char                   stopped_runs[MOSS_MAX_RETIRED_RUNS][80];
    size_t                 stopped_runs_pos;
    char                   retired_runs[MOSS_MAX_RETIRED_RUNS][80];
    size_t                 retired_runs_pos;
    char                   ended_no_audio_run_id[80];
    uint64_t               ended_no_audio_ms;

    /* Emotion fallback evaluation buffers (serialized by fb_mu) */
    char                fb_bot_copy[MOSS_SUB_TEXT_CAP];
    char                fb_user_copy[192];
    char                fb_run_copy[80];
    char                fb_turn_copy[80];
    char                fb_kind_copy[24];
    orb_moss_emo_eval_t fb_eval;

/* Server-driven playback ducking timers (1:1 aligned with browser ducking.js):
 * Triggered immediately on input.speech.started during SPEAKING (-14 dB, 40 ms fade-out);
 * restored on input.completed(no_response), 800 ms after input.speech.stopped without audio.stop,
 * or 2200 ms hard safety cap; hard-stopped & cleared on response.audio.stop / response.interrupted. */
#define MOSS_DUCK_SPEECH_STOP_GRACE_MS  800ULL
#define MOSS_DUCK_TIMEOUT_MS            2200ULL

/* Low-rate MOSS choppiness & loudness telemetry (kept off worker/WS stacks) */
    uint64_t               diag_last_log_ms;
    uint64_t               diag_last_rx_ms;
    uint32_t               diag_rx_hist[6]; /* <50, 50-100, 100-200, 200-400, 400-800, >=800 ms */
    uint32_t               diag_rx_max_dt_ms;
    uint32_t               diag_rx_chunks;
    uint16_t               diag_rx_peak;
    double                 diag_rx_sq_sum;
    uint64_t               diag_rx_samples;
    uint32_t               diag_vad_spk_frames;
    uint32_t               diag_vad_spk_hits;
    orb_audio_play_stats_t diag_play_stats;
    orb_audio_mic_stats_t  diag_mic_stats;
    orb_ws_tx_stats_t      diag_ws_stats;
} moss_live_scratch_t;

typedef struct {
    /* Persistent worker synchronization */
    bool worker_started;
    bool shutdown_req;
#ifdef ESP_PLATFORM
    TaskHandle_t      worker_task;
    SemaphoreHandle_t cmd_mu;
    SemaphoreHandle_t uplink_mu;
    SemaphoreHandle_t play_mu;
    SemaphoreHandle_t fb_mu;
    SemaphoreHandle_t wake_sem;
#else
    pthread_t       worker_thread;
    pthread_mutex_t cmd_mu;
    pthread_mutex_t uplink_mu;
    pthread_mutex_t play_mu;
    pthread_mutex_t fb_mu;
    pthread_cond_t  wake_cv;
    bool            sync_inited;
#endif

    /* PSRAM scratch buffers (allocated once, freed in shutdown) */
    moss_live_scratch_t *scratch;

    /* Command flags written by LVGL thread (protected by cmd_mu) */
    uint32_t session_gen;
    bool     start_req;
    bool     stop_req;
    bool     interrupt_req;
    bool     mic_mute_dirty;
    bool     mic_muted;
    char        api_key[256]; /* Pre-read on LVGL thread so PSRAM worker never touches NVS */
    const char *api_key_src;  /* "override" or "nvs" (static literal, never contains key) */

    /* Active session state (owned by worker thread) */
    svc_live_t *live;
    uint32_t    active_gen;
    bool        session_active;
    bool        rt_ps_held;
    bool        mic_started;
    uint64_t    session_t0_ms;
    uint64_t    last_level_push_ms;
    uint64_t    last_align_push_ms;
    uint64_t    last_align_log_ms;

    /* Uplink ring buffer in PSRAM (protected by uplink_mu; reclaimed on stop) */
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

    /* Server-driven playback ducking state (protected by uplink_mu; audio call always outside lock) */
    bool         duck_active;
    uint64_t     duck_started_ms;
    bool         duck_speech_stopped;
    uint64_t     duck_speech_stopped_ms;

    /* Downlink playback staging ring, chunk tracker & bounded ACK queue in PSRAM
     * (protected by play_mu; reclaimed on worker_stop_session) */
    uint32_t           pub_gen;
    uint32_t           conn_gen;
    uint32_t           bot_run_seq;
    uint32_t           active_run_seq;
    uint8_t           *downlink_stage;
    size_t             stage_head;
    size_t             stage_tail;
    size_t             stage_count;
    moss_play_chunk_t *chunk_q;
    uint32_t           q_head;
    uint32_t           q_tail;
    moss_ack_item_t   *ack_q;
    uint32_t           ack_head;
    uint32_t           ack_tail;
    uint32_t           ack_count;
    uint32_t           ack_dropped;
    uint64_t           enqueued_samples;
    uint64_t           run_start_sample;
    uint64_t           run_recv_samples;
    uint32_t           align_last_recv_ms;
    bool               align_done_logged;
    char               active_run_id[80];
    char               active_turn_id[80];
    char               stopped_run_id[80];
    char               stopped_turn_id[80];
    bool               active_run_has_audio;
    bool               run_audio_done;
    uint32_t           run_chunks_rx;
    uint32_t           run_chunks_acked;
    volatile bool      barge_in_flag;

    /* Coalesced UI audio level push & monotonic non-subtitle UI ordering sequences (under cmd_mu) */
    volatile bool level_push_pending;
    uint64_t      ui_state_seq_tx;
    uint64_t      ui_usr_spk_seq_tx;

    /* LVGL-thread-only arbitration state (never touched off LVGL thread) */
    uint64_t            ui_state_seq_rx;
    uint64_t            ui_usr_spk_seq_rx;
    uint32_t            ui_emo_gen;
    uint32_t            ui_emo_conn_gen;
    uint32_t            ui_emo_round_seq;
    moss_emo_src_t      ui_emo_source;
    bool                ui_emo_has_applied;
    moss_ui_sub_state_t ui_sub;

    /* Turn-correlated concurrent speech & server-rejection tracking (protected by cmd_mu) */
    bool     in_user_speech;
    bool     user_speech_during_speaking;
    bool     speech_barge_in_accepted;
    bool     speech_done_seen;
    char     concurrent_speech_turn[80];
    char     concurrent_user_text[192];
    char     rejected_turns[MOSS_MAX_REJECTED_TURNS][80];
    size_t   rejected_turn_pos;
    uint32_t rejected_anon_pending;

    /* Per-round emotion fallback & tool-call rate tracking (protected by cmd_mu) */
    char               pending_user_text[192];
    moss_emo_round_t   emo_round;
    uint32_t           emo_round_seq;
    orb_moss_emotion_t last_applied_emo;
    moss_emo_stats_t   emo_stats;

    /* Verification & telemetry stats (protected by cmd_mu) */
    orb_moss_live_stats_t stats;
} moss_live_ctx_t;

static moss_live_ctx_t s_ml;

#ifndef ESP_PLATFORM
typedef struct {
    uint64_t pub_ver;
    uint32_t clear_seq;
    uint32_t user_rev;
    uint32_t bot_text_rev;
    uint32_t bot_progress_rev;
    uint32_t bot_freeze_rev;
} moss_sub_monotone_t;

/* Monotonic subtitle mailbox counters preserved across non-ESP scratch teardown/rebuild
 * so new sessions never regress below LVGL-side s_ml.ui_sub watermarks. */
static moss_sub_monotone_t s_sub_monotone;
#endif

/* ---- Lock Helpers (strictly non-nested) ---- */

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
    if (s_ml.sync_inited) pthread_mutex_lock(&s_ml.uplink_mu);
#endif
}

static void unlock_uplink(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.uplink_mu) xSemaphoreGive(s_ml.uplink_mu);
#else
    if (s_ml.sync_inited) pthread_mutex_unlock(&s_ml.uplink_mu);
#endif
}

static void lock_play(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.play_mu) xSemaphoreTake(s_ml.play_mu, portMAX_DELAY);
#else
    if (s_ml.sync_inited) pthread_mutex_lock(&s_ml.play_mu);
#endif
}

static void unlock_play(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.play_mu) xSemaphoreGive(s_ml.play_mu);
#else
    if (s_ml.sync_inited) pthread_mutex_unlock(&s_ml.play_mu);
#endif
}

static void lock_fb(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.fb_mu) xSemaphoreTake(s_ml.fb_mu, portMAX_DELAY);
#else
    if (s_ml.sync_inited) pthread_mutex_lock(&s_ml.fb_mu);
#endif
}

static void unlock_fb(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.fb_mu) xSemaphoreGive(s_ml.fb_mu);
#else
    if (s_ml.sync_inited) pthread_mutex_unlock(&s_ml.fb_mu);
#endif
}

static void wake_worker(void)
{
#ifdef ESP_PLATFORM
    if (s_ml.wake_sem) xSemaphoreGive(s_ml.wake_sem);
#else
    if (s_ml.sync_inited) pthread_cond_signal(&s_ml.wake_cv);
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

#ifndef ESP_PLATFORM
static void restore_sub_monotone_locked(moss_sub_snapshot_t *p)
{
    p->pub_ver          = s_sub_monotone.pub_ver;
    p->applied_ver      = s_sub_monotone.pub_ver;
    p->cb_pending       = false;
    p->clear_seq        = s_sub_monotone.clear_seq;
    p->user_rev         = s_sub_monotone.user_rev;
    p->bot_text_rev     = s_sub_monotone.bot_text_rev;
    p->bot_progress_rev = s_sub_monotone.bot_progress_rev;
    p->bot_freeze_rev   = s_sub_monotone.bot_freeze_rev;
}
#endif

static bool ensure_scratch(void)
{
#ifndef ESP_PLATFORM
    if (s_ml.scratch) {
        return true;
    }
    moss_live_scratch_t *sc = (moss_live_scratch_t *)orb_net_calloc(1, sizeof(moss_live_scratch_t));
    if (!sc) {
        return false;
    }
    lock_play();
    if (!s_ml.scratch) {
        restore_sub_monotone_locked(&sc->sub_state);
        s_ml.scratch = sc;
        sc = NULL;
    }
    unlock_play();
    if (sc) {
        orb_net_free(sc);
    }
#else
    if (!s_ml.scratch) {
        s_ml.scratch = (moss_live_scratch_t *)orb_net_calloc(1, sizeof(moss_live_scratch_t));
    }
#endif
    return (s_ml.scratch != NULL);
}

static uint32_t session_rel_ms(void)
{
    uint64_t now = orb_net_now_ms();
    return (s_ml.session_t0_ms && now >= s_ml.session_t0_ms)
           ? (uint32_t)(now - s_ml.session_t0_ms)
           : 0U;
}

/* Single authoritative connection cutoff generation (protected by play_mu) */
static uint32_t get_conn_gen(void)
{
    lock_play();
    uint32_t cg = s_ml.conn_gen;
    unlock_play();
    return cg;
}

static svc_live_state_t get_live_state_safe(void)
{
    if (s_ml.live) {
        return svc_live_get_state(s_ml.live);
    }
    return (svc_live_state_t)s_ml.cur_live_state;
}

/* ---- LVGL Async Dispatch Payloads (compact per-type sizing) ---- */

typedef enum {
    MOSS_UI_STATE = 0,
    MOSS_UI_EMOTION,
    MOSS_UI_LEVEL,
    MOSS_UI_USER_SPEAKING,
} moss_ui_msg_type_t;

typedef struct {
    moss_ui_msg_type_t type;
    uint32_t           gen;
    uint32_t           conn_gen;
} moss_ui_msg_hdr_t;

typedef struct {
    moss_ui_msg_hdr_t hdr;
    uint64_t          seq;
    orb_moss_state_t  state;
} moss_ui_state_msg_t;

typedef struct {
    moss_ui_msg_hdr_t  hdr;
    uint32_t           round_seq;
    moss_emo_src_t     emo_src;
    orb_moss_emotion_t emotion;
    float              intensity;
} moss_ui_emo_msg_t;

typedef struct {
    moss_ui_msg_hdr_t hdr;
    float             mic;
    float             spk;
} moss_ui_level_msg_t;

typedef struct {
    moss_ui_msg_hdr_t hdr;
    uint64_t          seq;
    bool              active;
} moss_ui_bool_msg_t;

static void moss_ui_async_cb(void *arg)
{
    moss_ui_msg_hdr_t *hdr = (moss_ui_msg_hdr_t *)arg;
    if (!hdr) return;

    if (hdr->type == MOSS_UI_LEVEL) {
        s_ml.level_push_pending = false;
    }

    lock_cmd();
    uint32_t cur_gen = s_ml.session_gen;
    unlock_cmd();
    uint32_t cur_conn_gen = get_conn_gen();

    if (hdr->gen != cur_gen) {
        orb_net_free(hdr);
        return;
    }
    /* Drop stale per-connection UI events (emotions, halo, state) after disconnect */
    if (hdr->conn_gen != 0 && cur_conn_gen != 0 && hdr->conn_gen != cur_conn_gen) {
        orb_net_free(hdr);
        return;
    }

    switch (hdr->type) {
        case MOSS_UI_STATE: {
            moss_ui_state_msg_t *m = (moss_ui_state_msg_t *)hdr;
            if (m->seq <= s_ml.ui_state_seq_rx) {
                break;
            }
            s_ml.ui_state_seq_rx = m->seq;
            lock_cmd();
            s_ml.stats.ui_state = m->state;
            unlock_cmd();
            orb_moss_push_state(m->state);
            break;
        }
        case MOSS_UI_EMOTION: {
            moss_ui_emo_msg_t *m = (moss_ui_emo_msg_t *)hdr;
            /* LVGL-side priority arbitration:
             *  - Newer round_seq always supersedes older round_seq.
             *  - Within the same round_seq, TOOL strictly beats FALLBACK even if
             *    async enqueue/delivery order was inverted across threads. */
            if (s_ml.ui_emo_gen != hdr->gen || s_ml.ui_emo_conn_gen != hdr->conn_gen) {
                s_ml.ui_emo_gen         = hdr->gen;
                s_ml.ui_emo_conn_gen    = hdr->conn_gen;
                s_ml.ui_emo_round_seq   = 0;
                s_ml.ui_emo_source      = MOSS_EMO_SRC_THINKING;
                s_ml.ui_emo_has_applied = false;
            }
            if (s_ml.ui_emo_has_applied) {
                if (m->round_seq < s_ml.ui_emo_round_seq) {
                    break;
                }
                if (m->round_seq == s_ml.ui_emo_round_seq &&
                    m->emo_src < s_ml.ui_emo_source) {
                    break;
                }
            }
            s_ml.ui_emo_round_seq   = m->round_seq;
            s_ml.ui_emo_source      = m->emo_src;
            s_ml.ui_emo_has_applied = true;
            orb_moss_push_emotion(m->emotion, m->intensity);
            break;
        }
        case MOSS_UI_LEVEL: {
            moss_ui_level_msg_t *m = (moss_ui_level_msg_t *)hdr;
            orb_moss_push_level(m->mic, m->spk);
            break;
        }
        case MOSS_UI_USER_SPEAKING: {
            moss_ui_bool_msg_t *m = (moss_ui_bool_msg_t *)hdr;
            if (m->seq <= s_ml.ui_usr_spk_seq_rx) {
                break;
            }
            s_ml.ui_usr_spk_seq_rx = m->seq;
            orb_moss_push_user_speaking(m->active);
            break;
        }
    }

    orb_net_free(hdr);
}

static void post_ui_state(uint32_t gen, uint32_t conn_gen, orb_moss_state_t st)
{
    moss_ui_state_msg_t *m = (moss_ui_state_msg_t *)orb_net_calloc(1, sizeof(*m));
    if (!m) return;
    lock_cmd();
    uint64_t seq = ++s_ml.ui_state_seq_tx;
    unlock_cmd();
    m->hdr.type     = MOSS_UI_STATE;
    m->hdr.gen      = gen;
    m->hdr.conn_gen = conn_gen;
    m->seq          = seq;
    m->state        = st;
    if (!orb_live_async_call(moss_ui_async_cb, m)) {
        orb_net_free(m);
    }
}

static void post_ui_emotion(uint32_t gen, uint32_t conn_gen, uint32_t round_seq,
                            moss_emo_src_t src, orb_moss_emotion_t emo, float intensity)
{
    moss_ui_emo_msg_t *m = (moss_ui_emo_msg_t *)orb_net_calloc(1, sizeof(*m));
    if (!m) return;
    m->hdr.type     = MOSS_UI_EMOTION;
    m->hdr.gen      = gen;
    m->hdr.conn_gen = conn_gen;
    m->round_seq    = round_seq;
    m->emo_src      = src;
    m->emotion      = emo;
    m->intensity    = intensity;
    if (!orb_live_async_call(moss_ui_async_cb, m)) {
        orb_net_free(m);
    }
}

static size_t utf8_clamp_len(const char *s, size_t max_bytes)
{
    if (!s || max_bytes == 0) return 0;
    size_t len = strlen(s);
    if (len <= max_bytes) return len;
    len = max_bytes;
    while (len > 0 && (((unsigned char)s[len] & 0xC0U) == 0x80U)) {
        len--;
    }
    return len;
}

static void flush_bot_subtitle_publish(void);

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static bool post_ui_text(uint32_t gen, uint32_t conn_gen, bool is_bot,
                         const char *text, bool is_final)
{
    (void)is_bot;
    if (!ensure_scratch()) return false;
    const char *src = text ? text : "";
    size_t copy_len = utf8_clamp_len(src, MOSS_SUB_TEXT_CAP - 1U);

    lock_play();
    if (conn_gen != 0 && conn_gen != s_ml.conn_gen) {
        unlock_play();
        return false;
    }
    if (gen != 0 && s_ml.pub_gen != 0 && gen != s_ml.pub_gen) {
        unlock_play();
        return false;
    }
    moss_sub_snapshot_t *p = &s_ml.scratch->sub_state;
    p->gen      = s_ml.pub_gen ? s_ml.pub_gen : gen;
    p->conn_gen = s_ml.conn_gen;
    if (copy_len > 0) {
        memcpy(p->user_text, src, copy_len);
    }
    p->user_text[copy_len] = '\0';
    p->user_len      = copy_len;
    p->user_is_final = is_final;
    p->user_rev++;
    p->pub_ver++;
    unlock_play();

    flush_bot_subtitle_publish();
    return true;
}

static void post_ui_level(uint32_t gen, uint32_t conn_gen, float mic, float spk)
{
    if (s_ml.level_push_pending) return;
    moss_ui_level_msg_t *m = (moss_ui_level_msg_t *)orb_net_calloc(1, sizeof(*m));
    if (!m) return;
    s_ml.level_push_pending = true;
    m->hdr.type     = MOSS_UI_LEVEL;
    m->hdr.gen      = gen;
    m->hdr.conn_gen = conn_gen;
    m->mic          = mic;
    m->spk          = spk;
    if (!orb_live_async_call(moss_ui_async_cb, m)) {
        s_ml.level_push_pending = false;
        orb_net_free(m);
    }
}

static void post_ui_user_speaking(uint32_t gen, uint32_t conn_gen, bool active)
{
    moss_ui_bool_msg_t *m = (moss_ui_bool_msg_t *)orb_net_calloc(1, sizeof(*m));
    if (!m) return;
    lock_cmd();
    uint64_t seq = ++s_ml.ui_usr_spk_seq_tx;
    unlock_cmd();
    m->hdr.type     = MOSS_UI_USER_SPEAKING;
    m->hdr.gen      = gen;
    m->hdr.conn_gen = conn_gen;
    m->seq          = seq;
    m->active       = active;
    if (!orb_live_async_call(moss_ui_async_cb, m)) {
        orb_net_free(m);
    }
}

/* ---- Retryable Bot Subtitle Publish Mailbox (protected by play_mu) ---- */

static uint32_t next_bot_run_seq_locked(void)
{
    s_ml.bot_run_seq++;
    if (s_ml.bot_run_seq == 0) {
        s_ml.bot_run_seq = 1;
    }
    return s_ml.bot_run_seq;
}

static bool run_ring_contains_locked(char ring[MOSS_MAX_RETIRED_RUNS][80], const char *run_id)
{
    if (!run_id || !run_id[0]) return false;
    for (size_t i = 0; i < MOSS_MAX_RETIRED_RUNS; i++) {
        if (ring[i][0] && strcmp(ring[i], run_id) == 0) {
            return true;
        }
    }
    return false;
}

static void run_ring_push_locked(char ring[MOSS_MAX_RETIRED_RUNS][80], size_t *pos, const char *run_id)
{
    if (!run_id || !run_id[0] || !pos) return;
    if (run_ring_contains_locked(ring, run_id)) return;
    snprintf(ring[*pos], 80, "%s", run_id);
    *pos = (*pos + 1U) % MOSS_MAX_RETIRED_RUNS;
}

static bool is_run_stopped_locked(const char *run_id, const char *turn_id)
{
    if (!s_ml.scratch) return false;
    if (run_id && run_id[0]) {
        return run_ring_contains_locked(s_ml.scratch->stopped_runs, run_id);
    }
    if (s_ml.stopped_run_id[0] == '\0') {
        return false;
    }
    if (turn_id && turn_id[0] && s_ml.stopped_turn_id[0]) {
        return (strcmp(turn_id, s_ml.stopped_turn_id) == 0);
    }
    return (s_ml.scratch->align.frozen &&
            strcmp(s_ml.stopped_run_id, s_ml.active_run_id) == 0);
}

static bool is_run_retired_locked(const char *run_id)
{
    if (!s_ml.scratch || !run_id || !run_id[0]) return false;
    return run_ring_contains_locked(s_ml.scratch->retired_runs, run_id);
}

static void retire_active_run_locked(void)
{
    if (!s_ml.scratch || !s_ml.active_run_id[0]) return;
    run_ring_push_locked(s_ml.scratch->retired_runs, &s_ml.scratch->retired_runs_pos,
                         s_ml.active_run_id);
}

static bool staged_matches_locked(const char *run_id, const char *turn_id)
{
    if (!s_ml.scratch || !s_ml.scratch->staged_text.valid) return false;
    const moss_staged_text_run_t *st = &s_ml.scratch->staged_text;
    if (run_id && run_id[0] && st->run_id[0]) {
        return (strcmp(st->run_id, run_id) == 0);
    }
    if (st->run_id[0] == '\0' && turn_id && turn_id[0] && st->turn_id[0]) {
        return (strcmp(st->turn_id, turn_id) == 0);
    }
    return ((!run_id || !run_id[0]) && (!turn_id || !turn_id[0]));
}

static void expire_staged_text_if_stale_locked(uint64_t now_ms)
{
    if (!s_ml.scratch) return;
    moss_staged_text_run_t *st = &s_ml.scratch->staged_text;
    if (st->valid && now_ms >= st->updated_ms &&
        (now_ms - st->updated_ms) >= MOSS_STAGED_TEXT_TTL_MS) {
        memset(st, 0, sizeof(*st));
    }
    if (s_ml.scratch->ended_no_audio_run_id[0] != '\0' &&
        now_ms >= s_ml.scratch->ended_no_audio_ms &&
        (now_ms - s_ml.scratch->ended_no_audio_ms) >= MOSS_STAGED_TEXT_TTL_MS) {
        s_ml.scratch->ended_no_audio_run_id[0] = '\0';
        s_ml.scratch->ended_no_audio_ms = 0;
    }
}

static void reset_run_tracking_locked(void)
{
    s_ml.active_run_seq        = 0;
    s_ml.active_run_id[0]      = '\0';
    s_ml.active_turn_id[0]     = '\0';
    s_ml.stopped_run_id[0]     = '\0';
    s_ml.stopped_turn_id[0]    = '\0';
    s_ml.active_run_has_audio  = false;
    s_ml.run_audio_done        = false;
    if (s_ml.scratch) {
        memset(&s_ml.scratch->staged_text, 0, sizeof(s_ml.scratch->staged_text));
        memset(s_ml.scratch->stopped_runs, 0, sizeof(s_ml.scratch->stopped_runs));
        s_ml.scratch->stopped_runs_pos = 0;
        memset(s_ml.scratch->retired_runs, 0, sizeof(s_ml.scratch->retired_runs));
        s_ml.scratch->retired_runs_pos = 0;
        s_ml.scratch->ended_no_audio_run_id[0] = '\0';
        s_ml.scratch->ended_no_audio_ms = 0;
    }
}

static void sub_pub_begin_run_locked(uint32_t run_seq, const char *run_id, bool progressive)
{
    if (!s_ml.scratch) return;
    moss_sub_snapshot_t *p = &s_ml.scratch->sub_state;
    p->gen               = s_ml.pub_gen;
    p->conn_gen          = s_ml.conn_gen;
    p->bot_has_run       = true;
    p->bot_run_seq       = run_seq;
    snprintf(p->bot_run_id, sizeof(p->bot_run_id), "%s", run_id ? run_id : "");
    p->bot_progressive   = progressive;
    p->bot_has_text      = false;
    p->bot_text_is_final = false;
    p->bot_text_rev      = 0;
    p->bot_text_len      = 0;
    p->bot_text[0]       = '\0';
    p->bot_progress_rev  = 0;
    p->bot_spoken_chars  = 0;
    p->bot_frozen        = false;
    p->bot_freeze_rev    = 0;
    p->bot_frozen_chars  = 0;
    p->pub_ver++;
}

static void sub_pub_set_text_locked(const char *clean_text, size_t clean_len, bool is_final)
{
    if (!s_ml.scratch) return;
    moss_sub_snapshot_t *p = &s_ml.scratch->sub_state;
    if (!p->bot_has_run || p->bot_frozen) return;
    if (clean_len >= sizeof(p->bot_text)) {
        clean_len = sizeof(p->bot_text) - 1U;
    }
    if (clean_len > 0 && clean_text) {
        memcpy(p->bot_text, clean_text, clean_len);
    }
    p->bot_text[clean_len] = '\0';
    p->bot_text_len        = clean_len;
    p->bot_text_is_final   = is_final;
    p->bot_has_text        = true;
    p->bot_text_rev++;
    if (p->bot_text_rev == 0) {
        p->bot_text_rev = 1;
    }
    p->pub_ver++;
}

static void sub_pub_set_progress_locked(size_t spoken_chars)
{
    if (!s_ml.scratch) return;
    moss_sub_snapshot_t *p = &s_ml.scratch->sub_state;
    if (!p->bot_has_run || !p->bot_progressive || p->bot_frozen) return;
    if (p->bot_progress_rev == 0 && spoken_chars == 0) {
        return;
    }
    if (p->bot_progress_rev == 0 || spoken_chars != p->bot_spoken_chars) {
        p->bot_spoken_chars = spoken_chars;
        p->bot_progress_rev++;
        p->pub_ver++;
    }
}

static void sub_pub_freeze_locked(size_t frozen_chars)
{
    if (!s_ml.scratch) return;
    moss_sub_snapshot_t *p = &s_ml.scratch->sub_state;
    if (!p->bot_has_run) return;
    if (p->bot_frozen) {
        if (frozen_chars < p->bot_frozen_chars) {
            p->bot_frozen_chars = frozen_chars;
            p->bot_freeze_rev++;
            p->pub_ver++;
        }
    } else {
        p->bot_frozen       = true;
        p->bot_frozen_chars = frozen_chars;
        p->bot_freeze_rev++;
        p->pub_ver++;
    }
}

static void sub_pub_schedule_clear_locked(bool clear_subtitles)
{
    if (!s_ml.scratch) return;
    moss_sub_snapshot_t *p = &s_ml.scratch->sub_state;
    p->gen               = s_ml.pub_gen;
    p->conn_gen          = s_ml.conn_gen;
    p->bot_has_run       = false;
    p->bot_has_text      = false;
    p->bot_text_is_final = false;
    p->bot_text_len      = 0;
    p->bot_text[0]       = '\0';
    p->bot_progress_rev  = 0;
    p->bot_spoken_chars  = 0;
    p->bot_frozen        = false;
    p->bot_freeze_rev    = 0;
    p->bot_frozen_chars  = 0;
    if (clear_subtitles) {
        p->clear_seq++;
        p->user_text[0]  = '\0';
        p->user_len      = 0;
        p->user_is_final = true;
        p->user_rev++;
        p->pub_ver++;
    }
}

static void promote_staged_text_to_direct_locked(void)
{
    if (!s_ml.scratch || !s_ml.scratch->staged_text.valid) return;
    moss_staged_text_run_t *st = &s_ml.scratch->staged_text;
    if (s_ml.active_run_id[0] &&
        (!st->run_id[0] || strcmp(s_ml.active_run_id, st->run_id) != 0)) {
        retire_active_run_locked();
    }
    snprintf(s_ml.active_run_id, sizeof(s_ml.active_run_id), "%s", st->run_id);
    snprintf(s_ml.active_turn_id, sizeof(s_ml.active_turn_id), "%s", st->turn_id);
    s_ml.active_run_has_audio = false;
    s_ml.run_audio_done       = false;
    s_ml.active_run_seq       = next_bot_run_seq_locked();
    /* Keep session EMA rate while deactivating audio alignment for this direct-display run */
    s_ml.scratch->align.active = false;
    s_ml.scratch->align.frozen = false;

    sub_pub_begin_run_locked(s_ml.active_run_seq, st->run_id, false);
    sub_pub_set_text_locked(st->clean_text, st->clean_len, st->is_final);
    memset(st, 0, sizeof(*st));
}

static void moss_sub_async_cb(void *arg)
{
    (void)arg;

    lock_cmd();
    uint32_t cur_gen = s_ml.session_gen;
    unlock_cmd();

    uint32_t cur_conn_gen = 0;
    bool have_snap = false;
    lock_play();
    if (s_ml.scratch) {
        s_ml.scratch->sub_state.cb_pending = false;
        cur_conn_gen = s_ml.conn_gen;
        s_ml.scratch->sub_ui_copy = s_ml.scratch->sub_state;
        have_snap = true;
    }
    unlock_play();

    if (!have_snap) {
        return;
    }

    const moss_sub_snapshot_t *snap = &s_ml.scratch->sub_ui_copy;
    moss_ui_sub_state_t *ui = &s_ml.ui_sub;

    /* Drop stale session/connection snapshot without advancing applied_ver */
    if (snap->gen != cur_gen) {
        return;
    }
    if (snap->conn_gen != 0 && cur_conn_gen != 0 && snap->conn_gen != cur_conn_gen) {
        return;
    }

    /* Strictly monotonic publish version: older or already-applied snapshot cannot overwrite */
    if (snap->pub_ver == 0 || snap->pub_ver <= ui->applied_pub_ver) {
        lock_play();
        if (s_ml.scratch && snap->pub_ver > s_ml.scratch->sub_state.applied_ver) {
            s_ml.scratch->sub_state.applied_ver = snap->pub_ver;
        }
        unlock_play();
        return;
    }

    /* 1. Explicit disconnect / session-stop clear always precedes any post-clear content */
    if (snap->clear_seq > ui->clear_seq) {
        ui->clear_seq        = snap->clear_seq;
        ui->bot_active       = false;
        ui->bot_progressive  = false;
        ui->bot_text_rev     = 0;
        ui->bot_progress_rev = 0;
        ui->bot_frozen       = false;
        ui->bot_freeze_rev   = 0;
        orb_moss_push_bot_clear();
    }

    /* 2. User subtitle update (including clear-to-empty) */
    if (snap->user_rev > ui->user_rev) {
        ui->user_rev = snap->user_rev;
        orb_moss_push_user_text(snap->user_text, snap->user_is_final);
    }

    /* 3. Bot subtitle deterministic order: START -> TEXT -> FREEZE / PROGRESS */
    if (snap->bot_has_run && snap->bot_run_seq != 0) {
        if (!ui->bot_active || snap->bot_run_seq > ui->bot_run_seq) {
            ui->bot_active       = true;
            ui->bot_run_seq      = snap->bot_run_seq;
            ui->bot_progressive  = snap->bot_progressive;
            ui->bot_text_rev     = 0;
            ui->bot_progress_rev = 0;
            ui->bot_frozen       = false;
            ui->bot_freeze_rev   = 0;
            orb_moss_push_bot_start(snap->bot_run_seq, snap->bot_run_id, snap->bot_progressive);
        }

        if (ui->bot_active && snap->bot_run_seq == ui->bot_run_seq) {
            /* Apply text strictly BEFORE freeze so same-frame TEXT + FREEZE never drops text */
            if (snap->bot_has_text && !ui->bot_frozen &&
                snap->bot_text_rev > ui->bot_text_rev) {
                ui->bot_text_rev = snap->bot_text_rev;
                orb_moss_push_bot_run_text(snap->bot_run_seq, snap->bot_text,
                                           snap->bot_text_is_final);
            }

            if (snap->bot_frozen) {
                if (!ui->bot_frozen || snap->bot_freeze_rev > ui->bot_freeze_rev) {
                    ui->bot_frozen     = true;
                    ui->bot_freeze_rev = snap->bot_freeze_rev;
                    orb_moss_push_bot_freeze(snap->bot_run_seq, snap->bot_frozen_chars);
                }
            } else if (ui->bot_progressive && !ui->bot_frozen) {
                if (snap->bot_progress_rev > ui->bot_progress_rev) {
                    ui->bot_progress_rev = snap->bot_progress_rev;
                    orb_moss_push_bot_progress(snap->bot_run_seq, snap->bot_spoken_chars);
                }
            }
        }
    }

    ui->applied_pub_ver = snap->pub_ver;

    /* 4. Acknowledge ONLY AFTER UI actually applied snap->pub_ver; reschedule if mutated mid-apply */
    bool reschedule = false;
    lock_play();
    if (s_ml.scratch) {
        moss_sub_snapshot_t *st = &s_ml.scratch->sub_state;
        if (snap->pub_ver > st->applied_ver) {
            st->applied_ver = snap->pub_ver;
        }
        if (st->pub_ver > st->applied_ver && !st->cb_pending) {
            st->cb_pending = true;
            reschedule = true;
        }
    }
    unlock_play();

    if (reschedule) {
        if (!orb_live_async_call(moss_sub_async_cb, NULL)) {
            lock_play();
            if (s_ml.scratch) {
                s_ml.scratch->sub_state.cb_pending = false;
            }
            unlock_play();
        }
    }
}

static void flush_bot_subtitle_publish(void)
{
    if (!ensure_scratch()) return;

    bool schedule = false;
    lock_play();
    moss_sub_snapshot_t *p = &s_ml.scratch->sub_state;
    if (p->pub_ver > p->applied_ver && !p->cb_pending) {
        p->cb_pending = true;
        schedule = true;
    }
    unlock_play();

    if (!schedule) {
        return;
    }

    if (!orb_live_async_call(moss_sub_async_cb, NULL)) {
        lock_play();
        if (s_ml.scratch) {
            s_ml.scratch->sub_state.cb_pending = false;
        }
        unlock_play();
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
    bool clear_duck = s_ml.duck_active;
    s_ml.duck_active            = false;
    s_ml.duck_speech_stopped    = false;
    s_ml.duck_speech_stopped_ms = 0;
    unlock_uplink();

    if (clear_duck) {
        orb_audio_play_set_duck(false);
    }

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

    bool frame_ready = false;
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
        frame_ready = (s_ml.uplink_count >= MOSS_UPLINK_FRAME_BYTES);
    }
    if (s_ml.spk_span_active && s_ml.scratch) {
        s_ml.scratch->diag_vad_spk_frames++;
        if (frame->vad_speech) {
            s_ml.scratch->diag_vad_spk_hits++;
        }
    }
    unlock_uplink();

    if (frame_ready) {
        /* P0-5: Immediately wake worker so 20 ms PCM uplink sends without 0-10 ms poll delay */
        wake_worker();
    }
}

static bool uplink_pop_frame(uint8_t *dst_frame)
{
    bool got = false;
    lock_uplink();
    if (s_ml.uplink_ring && s_ml.uplink_count >= MOSS_UPLINK_FRAME_BYTES) {
        size_t first = MOSS_UPLINK_RING_BYTES - s_ml.uplink_head;
        if (first > MOSS_UPLINK_FRAME_BYTES) first = MOSS_UPLINK_FRAME_BYTES;
        memcpy(dst_frame, s_ml.uplink_ring + s_ml.uplink_head, first);
        if (MOSS_UPLINK_FRAME_BYTES > first) {
            memcpy(dst_frame + first, s_ml.uplink_ring, MOSS_UPLINK_FRAME_BYTES - first);
        }
        s_ml.uplink_head = (s_ml.uplink_head + MOSS_UPLINK_FRAME_BYTES) % MOSS_UPLINK_RING_BYTES;
        s_ml.uplink_count -= MOSS_UPLINK_FRAME_BYTES;
        got = true;
    }
    unlock_uplink();
    return got;
}

/* ---- Bounded Playback ACK Queue & Zero-Stack-Bloat Flush Helper ---- */

static bool ack_q_evict_chunk_locked(void)
{
    /* Prefer evicting the oldest CHUNK_COMPLETED so playback.stopped is never dropped */
    for (uint32_t i = 0; i < s_ml.ack_count; i++) {
        uint32_t idx = (s_ml.ack_head + i) % MOSS_ACK_Q_CAP;
        if (s_ml.ack_q[idx].type == MOSS_ACK_CHUNK_COMPLETED) {
            for (uint32_t j = i; j > 0; j--) {
                uint32_t dst = (s_ml.ack_head + j) % MOSS_ACK_Q_CAP;
                uint32_t src = (s_ml.ack_head + j - 1U) % MOSS_ACK_Q_CAP;
                s_ml.ack_q[dst] = s_ml.ack_q[src];
            }
            s_ml.ack_head = (s_ml.ack_head + 1U) % MOSS_ACK_Q_CAP;
            s_ml.ack_count--;
            s_ml.ack_dropped++;
            return true;
        }
    }
    return false;
}

static bool ack_q_push_locked(moss_ack_type_t type, uint32_t conn_gen,
                              const char *run_id, const char *turn_id,
                              const char *chunk_id, uint32_t played_ms,
                              bool is_final_chunk, bool pre_stop)
{
    if (!s_ml.ack_q) return false;

    if (s_ml.ack_count >= MOSS_ACK_Q_CAP) {
        if (!ack_q_evict_chunk_locked()) {
            if (type == MOSS_ACK_PLAYBACK_STOPPED) {
                /* All slots hold playback.stopped; evict oldest to preserve the latest stop */
                s_ml.ack_head = (s_ml.ack_head + 1U) % MOSS_ACK_Q_CAP;
                s_ml.ack_count--;
                s_ml.ack_dropped++;
            } else {
                s_ml.ack_dropped++;
                return false;
            }
        }
    }

    moss_ack_item_t *slot = &s_ml.ack_q[s_ml.ack_tail];
    memset(slot, 0, sizeof(*slot));
    slot->type           = type;
    slot->conn_gen       = conn_gen;
    slot->played_ms      = played_ms;
    slot->is_final_chunk = is_final_chunk;
    slot->pre_stop       = pre_stop;
    snprintf(slot->run_id, sizeof(slot->run_id), "%s", run_id ? run_id : "");
    snprintf(slot->turn_id, sizeof(slot->turn_id), "%s", turn_id ? turn_id : "");
    snprintf(slot->chunk_id, sizeof(slot->chunk_id), "%s", chunk_id ? chunk_id : "");

    s_ml.ack_tail = (s_ml.ack_tail + 1U) % MOSS_ACK_Q_CAP;
    s_ml.ack_count++;
    return true;
}

static bool ack_q_push_front_locked(const moss_ack_item_t *item)
{
    if (!s_ml.ack_q || !item) return false;

    if (s_ml.ack_count >= MOSS_ACK_Q_CAP) {
        if (!ack_q_evict_chunk_locked()) {
            if (item->type == MOSS_ACK_PLAYBACK_STOPPED) {
                s_ml.ack_tail = (s_ml.ack_tail + MOSS_ACK_Q_CAP - 1U) % MOSS_ACK_Q_CAP;
                s_ml.ack_count--;
                s_ml.ack_dropped++;
            } else {
                s_ml.ack_dropped++;
                return false;
            }
        }
    }

    s_ml.ack_head = (s_ml.ack_head + MOSS_ACK_Q_CAP - 1U) % MOSS_ACK_Q_CAP;
    s_ml.ack_q[s_ml.ack_head] = *item;
    s_ml.ack_count++;
    return true;
}

static bool is_ws_backpressure_rc(int rc)
{
    return (rc == ORB_NET_ERR_QUEUE_FULL ||
            rc == ORB_NET_ERR_TIMEOUT ||
            rc == ORB_NET_ERR_NOMEM);
}

static uint32_t flush_playback_and_enqueue_acks(const char *stop_run_id,
                                                const char *stop_turn_id,
                                                bool enqueue_stopped,
                                                char *out_run_id, size_t out_run_sz,
                                                char *out_turn_id, size_t out_turn_sz,
                                                size_t *out_frozen_chars)
{
    uint32_t played_ms = 0;
    size_t   frozen_chars = 0;

    lock_play();
    uint32_t cgen = s_ml.conn_gen;

    /* Atomically clear staging ring + hardware/SDL playback ring so no stale PCM leaks */
    s_ml.barge_in_flag = true;
    s_ml.stage_head  = 0;
    s_ml.stage_tail  = 0;
    s_ml.stage_count = 0;
    uint64_t played_snap = orb_audio_play_flush();

    const char *eff_run  = (stop_run_id && stop_run_id[0]) ? stop_run_id : s_ml.active_run_id;
    const char *eff_turn = (stop_turn_id && stop_turn_id[0]) ? stop_turn_id : s_ml.active_turn_id;

    if (eff_run && eff_run[0]) {
        snprintf(s_ml.stopped_run_id, sizeof(s_ml.stopped_run_id), "%s", eff_run);
        if (s_ml.scratch) {
            run_ring_push_locked(s_ml.scratch->stopped_runs, &s_ml.scratch->stopped_runs_pos, eff_run);
        }
    }
    if (eff_turn && eff_turn[0]) {
        snprintf(s_ml.stopped_turn_id, sizeof(s_ml.stopped_turn_id), "%s", eff_turn);
    }
    if (staged_matches_locked(eff_run, eff_turn)) {
        memset(&s_ml.scratch->staged_text, 0, sizeof(s_ml.scratch->staged_text));
    }
    if (out_run_id && out_run_sz > 0) {
        snprintf(out_run_id, out_run_sz, "%s", eff_run ? eff_run : "");
    }
    if (out_turn_id && out_turn_sz > 0) {
        snprintf(out_turn_id, out_turn_sz, "%s", eff_turn ? eff_turn : "");
    }

    /* Freeze subtitle alignment at the exact run-relative sample position played before flush */
    uint64_t run_played_samples = (played_snap > s_ml.run_start_sample)
                                  ? (played_snap - s_ml.run_start_sample) : 0ULL;
    uint32_t run_played_ms = (uint32_t)((run_played_samples * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
    if (s_ml.scratch) {
        frozen_chars = orb_moss_align_freeze(&s_ml.scratch->align, eff_run, run_played_ms);
        if (s_ml.scratch->sub_state.bot_has_run &&
            (!eff_run || !eff_run[0] || strcmp(s_ml.scratch->sub_state.bot_run_id, eff_run) == 0)) {
            sub_pub_freeze_locked(frozen_chars);
        }
    }

    /* 1. Move any chunks that already finished playing directly into bounded PSRAM ack_q */
    while (s_ml.chunk_q && s_ml.q_head != s_ml.q_tail) {
        moss_play_chunk_t *head = &s_ml.chunk_q[s_ml.q_head];
        if (played_snap >= head->end_sample) {
            if (head->chunk_id[0]) {
                ack_q_push_locked(MOSS_ACK_CHUNK_COMPLETED, cgen,
                                  head->run_id, head->turn_id, head->chunk_id,
                                  0, false, true);
            }
            s_ml.q_head = (s_ml.q_head + 1U) % MOSS_CHUNK_Q_CAP;
        } else {
            break;
        }
    }

    /* 2. Compute played_audio_ms of the in-flight head chunk (per api-notes.md §7.5) */
    if (s_ml.chunk_q && s_ml.q_head != s_ml.q_tail) {
        moss_play_chunk_t *head = &s_ml.chunk_q[s_ml.q_head];
        bool match = (!eff_run || !eff_run[0] || strcmp(head->run_id, eff_run) == 0);
        if (match && played_snap > head->start_sample) {
            uint64_t played_in_chunk = played_snap - head->start_sample;
            played_ms = (uint32_t)((played_in_chunk * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
        }
    }

    /* 3. Enqueue playback.stopped strictly AFTER pre-stop chunk completions */
    if (enqueue_stopped && eff_run && eff_run[0]) {
        ack_q_push_locked(MOSS_ACK_PLAYBACK_STOPPED, cgen,
                          eff_run, eff_turn ? eff_turn : "", "",
                          played_ms, false, false);
    }

    /* 4. Drop all remaining queued chunks and realign sample timeline */
    s_ml.q_head = 0;
    s_ml.q_tail = 0;
    s_ml.enqueued_samples = played_snap;
    s_ml.run_audio_done = false;
    unlock_play();

    if (out_frozen_chars) {
        *out_frozen_chars = frozen_chars;
    }
    return played_ms;
}

static void collect_completed_chunks_to_ack_q(void)
{
    uint64_t played = orb_audio_play_get_played_samples();

    lock_play();
    uint32_t cgen = s_ml.conn_gen;
    for (uint32_t moved = 0; moved < MOSS_DOWNLINK_ACK_BURST; moved++) {
        if (!s_ml.chunk_q || s_ml.q_head == s_ml.q_tail) break;
        if (s_ml.ack_count >= MOSS_ACK_Q_CAP) break; /* Apply backpressure to chunk_q instead of evicting ACKs */
        moss_play_chunk_t *head = &s_ml.chunk_q[s_ml.q_head];
        if (played < head->end_sample) break;

        s_ml.q_head = (s_ml.q_head + 1U) % MOSS_CHUNK_Q_CAP;
        s_ml.run_chunks_acked++;
        bool is_final_chunk = false;
        if (s_ml.run_audio_done && s_ml.q_head == s_ml.q_tail) {
            is_final_chunk = true;
            s_ml.run_audio_done = false;
        }
        if (head->chunk_id[0]) {
            ack_q_push_locked(MOSS_ACK_CHUNK_COMPLETED, cgen,
                              head->run_id, head->turn_id, head->chunk_id,
                              0, is_final_chunk, false);
        }
    }
    unlock_play();
}

static void drain_ack_queue(void)
{
    if (!s_ml.live || !s_ml.session_active || !ensure_scratch()) return;

    svc_live_state_t lst = svc_live_get_state(s_ml.live);
    if (lst != SVC_LIVE_STATE_READY && lst != SVC_LIVE_STATE_SPEAKING) {
        return;
    }

    moss_ack_item_t *it = &s_ml.scratch->worker_ack_item;
    uint32_t normal_sent = 0;

    while (true) {
        bool has_item = false;
        uint32_t cur_cgen = 0;

        lock_play();
        cur_cgen = s_ml.conn_gen;
        if (s_ml.ack_q && s_ml.ack_count > 0) {
            moss_ack_item_t *head = &s_ml.ack_q[s_ml.ack_head];
            /* Cap routine chunk ACKs per tick so uplink PCM is never starved,
             * while letting pre-stop chunk ACKs + playback.stopped flush immediately. */
            bool urgent = (head->type == MOSS_ACK_PLAYBACK_STOPPED || head->pre_stop);
            if (urgent || normal_sent < MOSS_DOWNLINK_ACK_BURST) {
                *it = *head;
                s_ml.ack_head = (s_ml.ack_head + 1U) % MOSS_ACK_Q_CAP;
                s_ml.ack_count--;
                has_item = true;
                if (!urgent) normal_sent++;
            }
        }
        unlock_play();

        if (!has_item) break;
        if (it->conn_gen != cur_cgen) continue; /* Stale ACK from dead connection */

        lst = svc_live_get_state(s_ml.live);
        if (lst != SVC_LIVE_STATE_READY && lst != SVC_LIVE_STATE_SPEAKING) {
            break;
        }

        if (it->type == MOSS_ACK_CHUNK_COMPLETED) {
            if (it->chunk_id[0]) {
                int rc = svc_live_chunk_played(s_ml.live, it->run_id, it->turn_id, it->chunk_id);
                if (rc == ORB_NET_OK) {
                    lock_cmd();
                    s_ml.stats.chunks_acked++;
                    if (it->is_final_chunk) {
                        s_ml.stats.runs_completed++;
                    }
                    unlock_cmd();
                    MOSS_LOGI("t=+%ums playback.chunk.completed%s run=%.12s turn=%s chunk=%s%s",
                              session_rel_ms(),
                              it->pre_stop ? " (pre-stop)" : "",
                              it->run_id, it->turn_id, it->chunk_id,
                              it->is_final_chunk ? " (+ playback.completed)" : "");
                } else if (is_ws_backpressure_rc(rc)) {
                    lock_play();
                    if (it->conn_gen == s_ml.conn_gen) {
                        (void)ack_q_push_front_locked(it);
                    }
                    unlock_play();
                    MOSS_LOGW("t=+%ums playback.chunk.completed backpressure (rc=%d), requeued run=%.12s chunk=%s",
                              session_rel_ms(), rc, it->run_id, it->chunk_id);
                    break;
                } else {
                    MOSS_LOGW("t=+%ums playback.chunk.completed failed (rc=%d) run=%.12s chunk=%s",
                              session_rel_ms(), rc, it->run_id, it->chunk_id);
                    if (rc == ORB_NET_ERR_CLOSED) break;
                }
            }
        } else if (it->type == MOSS_ACK_PLAYBACK_STOPPED) {
            if (it->run_id[0]) {
                int rc = svc_live_playback_stopped(s_ml.live, it->run_id, it->turn_id, it->played_ms);
                if (rc == ORB_NET_OK) {
                    MOSS_LOGI("t=+%ums playback.stopped (tx) run=%.12s turn=%s played_ms=%u",
                              session_rel_ms(), it->run_id, it->turn_id, (unsigned)it->played_ms);
                } else if (is_ws_backpressure_rc(rc)) {
                    lock_play();
                    if (it->conn_gen == s_ml.conn_gen) {
                        (void)ack_q_push_front_locked(it);
                    }
                    unlock_play();
                    MOSS_LOGW("t=+%ums playback.stopped backpressure (rc=%d), requeued run=%.12s turn=%s",
                              session_rel_ms(), rc, it->run_id, it->turn_id);
                    break;
                } else {
                    MOSS_LOGW("t=+%ums playback.stopped failed (rc=%d) run=%.12s turn=%s",
                              session_rel_ms(), rc, it->run_id, it->turn_id);
                    if (rc == ORB_NET_ERR_CLOSED) break;
                }
            }
        }
    }
}

/* ---- Turn-Correlated Rejection Helpers (under cmd_mu) ---- */

static bool moss_is_turn_rejected_locked(const char *turn_id)
{
    if (!turn_id || !turn_id[0]) return false;
    for (size_t i = 0; i < MOSS_MAX_REJECTED_TURNS; i++) {
        if (s_ml.rejected_turns[i][0] && strcmp(s_ml.rejected_turns[i], turn_id) == 0) {
            return true;
        }
    }
    return false;
}

static void moss_mark_turn_rejected_locked(const char *turn_id)
{
    if (!turn_id || !turn_id[0]) return;
    if (moss_is_turn_rejected_locked(turn_id)) return;
    snprintf(s_ml.rejected_turns[s_ml.rejected_turn_pos],
             sizeof(s_ml.rejected_turns[0]), "%s", turn_id);
    s_ml.rejected_turn_pos = (s_ml.rejected_turn_pos + 1U) % MOSS_MAX_REJECTED_TURNS;
}

static void moss_reset_rejection_state_locked(void)
{
    s_ml.in_user_speech              = false;
    s_ml.user_speech_during_speaking = false;
    s_ml.speech_barge_in_accepted    = false;
    s_ml.speech_done_seen            = false;
    s_ml.concurrent_speech_turn[0]   = '\0';
    s_ml.concurrent_user_text[0]     = '\0';
    memset(s_ml.rejected_turns, 0, sizeof(s_ml.rejected_turns));
    s_ml.rejected_turn_pos           = 0;
    s_ml.rejected_anon_pending       = 0;
}

static bool moss_check_or_bind_rejected_locked(const char *turn_id, bool is_final,
                                               svc_live_state_t lst)
{
    (void)lst;
    if (turn_id && turn_id[0] && moss_is_turn_rejected_locked(turn_id)) {
        return true;
    }
    if (!s_ml.in_user_speech && s_ml.rejected_anon_pending > 0) {
        if (turn_id && turn_id[0]) {
            moss_mark_turn_rejected_locked(turn_id);
            s_ml.rejected_anon_pending--;
        } else if (is_final) {
            s_ml.rejected_anon_pending--;
        }
        return true;
    }
    return false;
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

static bool settle_emo_round_locked(moss_emo_summary_t *out_settled)
{
    if (!s_ml.emo_round.active) return false;

    if (out_settled) {
        memset(out_settled, 0, sizeof(*out_settled));
        out_settled->seq                = s_ml.emo_round.seq;
        snprintf(out_settled->run_id, sizeof(out_settled->run_id), "%s", s_ml.emo_round.run_id);
        snprintf(out_settled->turn_id, sizeof(out_settled->turn_id), "%s", s_ml.emo_round.turn_id);
        snprintf(out_settled->kind, sizeof(out_settled->kind), "%s", s_ml.emo_round.kind);
        out_settled->tool_called        = s_ml.emo_round.tool_called;
        out_settled->tool_emotion       = s_ml.emo_round.tool_emotion;
        out_settled->tool_intensity     = s_ml.emo_round.tool_intensity;
        out_settled->fallback_pushed    = s_ml.emo_round.fallback_pushed;
        out_settled->fallback_emotion   = s_ml.emo_round.fallback_emotion;
        out_settled->fallback_intensity = s_ml.emo_round.fallback_intensity;
    }
    bool tool_called     = s_ml.emo_round.tool_called;
    bool fallback_pushed = s_ml.emo_round.fallback_pushed;
    memset(&s_ml.emo_round, 0, sizeof(s_ml.emo_round));

    s_ml.emo_stats.rounds_total++;
    if (tool_called) {
        s_ml.emo_stats.rounds_tool++;
    } else if (fallback_pushed) {
        s_ml.emo_stats.rounds_fallback++;
    } else {
        s_ml.emo_stats.rounds_kept++;
    }
    return true;
}

static void log_settled_emo_round(const moss_emo_summary_t *r)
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

static void count_text_chars_and_punct(const char *s, size_t *out_chars, uint32_t *out_punct)
{
    size_t chars = 0;
    uint32_t punct = 0;
    if (s) {
        size_t len = strlen(s);
        for (size_t i = 0; i < len; i++) {
            unsigned char c = (unsigned char)s[i];
            if ((c & 0xC0U) != 0x80U && c != ' ' && c != '\t' && c != '\r' && c != '\n') {
                chars++;
            }
            if (c == '!' || c == '?' || c == ';' || c == '\n') {
                punct++;
            } else if (c == '.') {
                bool prev_d = (i > 0 && s[i - 1] >= '0' && s[i - 1] <= '9');
                bool next_d = (i + 1 < len && s[i + 1] >= '0' && s[i + 1] <= '9');
                if (!(prev_d && next_d)) punct++;
            } else if (i + 2 < len &&
                       ((c == 0xE3 && (unsigned char)s[i + 1] == 0x80 &&
                         (unsigned char)s[i + 2] == 0x82) ||
                        (c == 0xEF && (unsigned char)s[i + 1] == 0xBC &&
                         ((unsigned char)s[i + 2] == 0x81 ||
                          (unsigned char)s[i + 2] == 0x9F ||
                          (unsigned char)s[i + 2] == 0x9B)))) {
                /* UTF-8: 。 ！ ？ ； */
                punct++;
            }
        }
    }
    if (out_chars) *out_chars = chars;
    if (out_punct) *out_punct = punct;
}

static void copy_utf8_tail(char *dst, size_t dst_cap, const char *src)
{
    if (!dst || dst_cap == 0) return;
    if (!src || src[0] == '\0') {
        dst[0] = '\0';
        return;
    }
    size_t slen = strlen(src);
    if (slen < dst_cap) {
        memcpy(dst, src, slen + 1U);
        return;
    }
    size_t start = slen - (dst_cap - 1U);
    /* Advance past any UTF-8 continuation bytes so we never split a codepoint */
    while (start < slen && (((unsigned char)src[start] & 0xC0U) == 0x80U)) {
        start++;
    }
    size_t n = slen - start;
    if (n >= dst_cap) n = dst_cap - 1U;
    if (n > 0) {
        memcpy(dst, src + start, n);
    }
    dst[n] = '\0';
}

static void run_emotion_fallback_if_due(uint64_t now_ms, bool is_final_recheck,
                                        bool force_before_settle)
{
    if (!ensure_scratch()) return;

    lock_fb();
    moss_live_scratch_t *sc = s_ml.scratch;
    uint32_t seq  = 0;
    uint32_t gen  = 0;
    uint32_t cgen = get_conn_gen();
    bool due = false;
    orb_moss_emotion_t prev_emo = ORB_MOSS_EMO_NEUTRAL;
    size_t cur_chars = 0;
    uint32_t cur_punct = 0;

    lock_cmd();
    moss_emo_round_t *r = &s_ml.emo_round;
    if (r->active && !r->tool_called && !r->interrupted && r->has_first_text &&
        now_ms >= r->first_text_ms) {
        cur_chars = r->bot_total_chars;
        cur_punct = r->bot_total_punct;
        if (cur_chars == 0 && r->bot_text[0] != '\0') {
            count_text_chars_and_punct(r->bot_text, &cur_chars, &cur_punct);
        }
        if (!r->fallback_eval_done) {
            if (force_before_settle ||
                (now_ms - r->first_text_ms) >= MOSS_EMO_FALLBACK_DELAY_MS) {
                due = true;
            }
        } else if (is_final_recheck) {
            if (!r->fallback_pushed ||
                ((cur_punct > r->last_fb_punct_count || cur_chars >= r->last_fb_chars + 8U) &&
                 (force_before_settle ||
                  (now_ms >= r->last_fb_ms && (now_ms - r->last_fb_ms) >= 600U)))) {
                due = true;
            }
        } else {
            /* Mid-turn dynamic re-evaluation: after >= 1400 ms since last fallback eval,
             * re-score whenever text crosses a new sentence boundary or grows >= 16 UTF-8 chars. */
            if (now_ms >= r->last_fb_ms &&
                (now_ms - r->last_fb_ms) >= MOSS_EMO_MIDTURN_INTERVAL_MS &&
                (cur_punct > r->last_fb_punct_count ||
                 cur_chars >= r->last_fb_chars + MOSS_EMO_MIDTURN_CHAR_DELTA)) {
                due = true;
            }
        }

        if (due) {
            r->fallback_eval_done  = true;
            r->last_fb_ms          = now_ms;
            r->last_fb_chars       = cur_chars;
            r->last_fb_punct_count = cur_punct;
            seq      = r->seq;
            gen      = s_ml.active_gen;
            prev_emo = r->fallback_pushed ? r->fallback_emotion : s_ml.last_applied_emo;
            snprintf(sc->fb_bot_copy, sizeof(sc->fb_bot_copy), "%s", r->bot_text);
            snprintf(sc->fb_user_copy, sizeof(sc->fb_user_copy), "%s", r->user_text);
            snprintf(sc->fb_run_copy, sizeof(sc->fb_run_copy), "%s", r->run_id);
            snprintf(sc->fb_turn_copy, sizeof(sc->fb_turn_copy), "%s", r->turn_id);
            snprintf(sc->fb_kind_copy, sizeof(sc->fb_kind_copy), "%s", r->kind);
        }
    }
    unlock_cmd();

    if (!due) {
        unlock_fb();
        return;
    }

    /* Evaluate clause-aware semantic rules strictly on RAW text (emojis preserved!) */
    orb_moss_emotion_eval_clause(sc->fb_bot_copy, sc->fb_user_copy,
                                 prev_emo, seq, &sc->fb_eval);

    bool push = false;
    orb_moss_emotion_t push_emo = ORB_MOSS_EMO_NEUTRAL;
    float push_int = 0.50f;
    uint32_t fb_idx = 0;
    uint32_t cgen_now = get_conn_gen();
    lock_cmd();
    if (s_ml.emo_round.active && s_ml.emo_round.seq == seq &&
        cgen_now == cgen &&
        !s_ml.emo_round.tool_called && !s_ml.emo_round.interrupted) {
        if (sc->fb_eval.matched && sc->fb_eval.emotion != ORB_MOSS_EMO_NEUTRAL) {
            bool first_push = !s_ml.emo_round.fallback_pushed;
            bool emo_changed = (sc->fb_eval.emotion != s_ml.emo_round.fallback_emotion);
            bool int_shifted = (fabsf(sc->fb_eval.intensity - s_ml.emo_round.fallback_intensity) >=
                                MOSS_EMO_INTENSITY_SHIFT_MIN);
            if (first_push || emo_changed || int_shifted) {
                s_ml.emo_round.fallback_pushed    = true;
                s_ml.emo_round.fallback_emotion   = sc->fb_eval.emotion;
                s_ml.emo_round.fallback_intensity = sc->fb_eval.intensity;
                s_ml.emo_round.fallback_push_count++;
                s_ml.last_applied_emo             = sc->fb_eval.emotion;
                snprintf(s_ml.stats.last_emotion, sizeof(s_ml.stats.last_emotion),
                         "%s", orb_moss_emotion_to_str(sc->fb_eval.emotion));
                s_ml.stats.last_intensity = sc->fb_eval.intensity;
                push     = true;
                push_emo = sc->fb_eval.emotion;
                push_int = sc->fb_eval.intensity;
                fb_idx   = s_ml.emo_round.fallback_push_count;
            }
        } else if (strcmp(sc->fb_eval.reason, "short_backchannel_keep_neutral") != 0 &&
                   cur_chars >= 6U && prev_emo != ORB_MOSS_EMO_NEUTRAL) {
            /* Non-backchannel reply resolved to NEUTRAL (e.g. explicit negation):
             * release previous expression smoothly instead of locking stale face across turns. */
            s_ml.emo_round.fallback_pushed    = true;
            s_ml.emo_round.fallback_emotion   = ORB_MOSS_EMO_NEUTRAL;
            s_ml.emo_round.fallback_intensity = 0.50f;
            s_ml.emo_round.fallback_push_count++;
            s_ml.last_applied_emo             = ORB_MOSS_EMO_NEUTRAL;
            snprintf(s_ml.stats.last_emotion, sizeof(s_ml.stats.last_emotion), "neutral");
            s_ml.stats.last_intensity = 0.50f;
            push     = true;
            push_emo = ORB_MOSS_EMO_NEUTRAL;
            push_int = 0.50f;
            fb_idx   = s_ml.emo_round.fallback_push_count;
        }
    }
    unlock_cmd();

    if (push) {
        MOSS_LOGI("t=+%ums emo_fallback #%u[%u] run=%.12s turn=%s kind=%s -> %s(%.2f) score=%.2f reason=%s",
                  session_rel_ms(), (unsigned)seq, (unsigned)fb_idx,
                  sc->fb_run_copy, sc->fb_turn_copy, sc->fb_kind_copy,
                  orb_moss_emotion_to_str(push_emo), (double)push_int,
                  (double)sc->fb_eval.confidence, sc->fb_eval.reason);
        post_ui_emotion(gen, cgen, seq, MOSS_EMO_SRC_FALLBACK, push_emo, push_int);
    } else if (!is_final_recheck && fb_idx == 0) {
        MOSS_LOGI("t=+%ums emo_fallback #%u run=%.12s turn=%s kind=%s -> 保持(%s) reason=%s",
                  session_rel_ms(), (unsigned)seq, sc->fb_run_copy, sc->fb_turn_copy,
                  sc->fb_kind_copy, orb_moss_emotion_to_str(prev_emo), sc->fb_eval.reason);
    }
    unlock_fb();
}

/* ---- Connection-Generation Runtime Cleanup ---- */

#ifdef ORB_MOSS_LIVE_TESTING
static void (*s_test_disconnect_window_cb)(void) = NULL;
#endif

static uint32_t reset_connection_runtime_state(uint32_t ui_gen, bool clear_subtitles)
{
    /* 1. Increment conn_gen and flush playback, staging ring, chunk_q, and pending ACKs */
    lock_play();
    uint32_t new_cgen = ++s_ml.conn_gen;
    if (new_cgen == 0) new_cgen = ++s_ml.conn_gen;
    if (ui_gen != 0) s_ml.pub_gen = ui_gen;
    s_ml.barge_in_flag     = true;
    s_ml.stage_head        = 0;
    s_ml.stage_tail        = 0;
    s_ml.stage_count       = 0;
    uint64_t snap          = orb_audio_play_flush();
    s_ml.q_head            = 0;
    s_ml.q_tail            = 0;
    s_ml.ack_head          = 0;
    s_ml.ack_tail          = 0;
    s_ml.ack_count         = 0;
    s_ml.enqueued_samples  = snap;
    s_ml.run_start_sample  = snap;
    s_ml.run_recv_samples  = 0;
    s_ml.align_last_recv_ms = 0;
    s_ml.align_done_logged = false;
    if (s_ml.scratch) {
        orb_moss_align_reset(&s_ml.scratch->align);
        sub_pub_schedule_clear_locked(clear_subtitles);
    }
    reset_run_tracking_locked();
    s_ml.run_chunks_rx     = 0;
    s_ml.run_chunks_acked  = 0;
    unlock_play();

#ifdef ORB_MOSS_LIVE_TESTING
    if (s_test_disconnect_window_cb) {
        s_test_disconnect_window_cb();
    }
#endif

    /* 2. Discard buffered uplink PCM from dead connection */
    uplink_clear();

    /* 3. Clear turn-rejection & emotion round state (conn_gen cutoff already updated atomically above) */
    moss_emo_summary_t settled;
    bool had_prev = false;
    lock_cmd();
    had_prev = settle_emo_round_locked(&settled);
    moss_reset_rejection_state_locked();
    s_ml.pending_user_text[0] = '\0';
    unlock_cmd();

    if (had_prev) {
        log_settled_emo_round(&settled);
    }

    /* 4. Push UI cleanup tagged with the new connection generation */
    if (!s_ml.shutdown_req) {
        post_ui_user_speaking(ui_gen, new_cgen, false);
        post_ui_level(ui_gen, new_cgen, 0.0f, 0.0f);
        if (clear_subtitles) {
            flush_bot_subtitle_publish();
        }
    }

    return new_cgen;
}

/* ---- svc_live Callbacks (invoked from WS RX Thread) ---- */

static void on_live_state(svc_live_state_t st, void *ud)
{
    (void)ud;
    uint32_t gen = s_ml.active_gen;
    orb_moss_state_t ui_st = ORB_MOSS_STATE_IDLE;
    const char *st_name = "unknown";
    bool conn_dropped = false;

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
            conn_dropped = true;
            break;
        case SVC_LIVE_STATE_DISCONNECTED:
            ui_st = ORB_MOSS_STATE_IDLE;
            st_name = "DISCONNECTED";
            conn_dropped = true;
            break;
    }

    if (st != SVC_LIVE_STATE_SPEAKING) {
        uplink_finish_speaking_span(st_name);
    }
    lock_uplink();
    int prev_live_state = s_ml.cur_live_state;
    s_ml.cur_live_state = (int)st;
    if (st == SVC_LIVE_STATE_SPEAKING && !s_ml.spk_span_active) {
        uint64_t now = orb_net_now_ms();
        s_ml.spk_span_active       = true;
        s_ml.spk_span_seq++;
        s_ml.spk_span_start_ms     = now;
        s_ml.spk_span_last_send_ms = now;
        s_ml.spk_span_sent         = 0;
        s_ml.spk_span_drop         = 0;
        s_ml.spk_span_frames        = 0;
        s_ml.spk_span_max_gap_ms    = 0;
        s_ml.duck_active            = false;
        s_ml.duck_speech_stopped    = false;
        s_ml.duck_speech_stopped_ms = 0;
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

    uint32_t cgen = get_conn_gen();
    if (conn_dropped) {
        /* Immediately flush playback, stale downlink ring, pending ACKs, halo, and subtitles */
        cgen = reset_connection_runtime_state(gen, true);
    } else if (prev_live_state == (int)SVC_LIVE_STATE_SPEAKING && st == SVC_LIVE_STATE_READY) {
        /* Settle the just-finished speaking round so next turn's pre-audio set_emotion or
         * early transcript opens a clean new round instead of binding into the finished run. */
        bool had_settled = false;
        moss_emo_summary_t *sum = s_ml.scratch ? &s_ml.scratch->rx_emo_summary : NULL;
        lock_cmd();
        if (s_ml.emo_round.active &&
            (s_ml.emo_round.audio_started_seen || s_ml.emo_round.interrupted)) {
            had_settled = settle_emo_round_locked(sum);
        }
        unlock_cmd();
        if (had_settled && sum) {
            log_settled_emo_round(sum);
        }
    }

    MOSS_LOGI("t=+%ums state=%s (conn_gen=%u)", session_rel_ms(), st_name, (unsigned)cgen);
    if (!s_ml.shutdown_req && (s_ml.session_active || st == SVC_LIVE_STATE_DISCONNECTED)) {
        post_ui_state(gen, cgen, ui_st);
    }
}

static void on_live_audio_started(const char *run_id, const char *turn_id,
                                  const char *kind, void *ud)
{
    (void)ud;
    const char *rid = run_id ? run_id : "";
    const char *tid = turn_id ? turn_id : "";
    const char *knd = (kind && kind[0]) ? kind : "speech";

    uint64_t now_ms = orb_net_now_ms();
    lock_play();
    expire_staged_text_if_stale_locked(now_ms);
    bool already_direct_same_run = (s_ml.active_run_id[0] != '\0' && rid[0] != '\0' &&
                                    strcmp(s_ml.active_run_id, rid) == 0 &&
                                    !s_ml.active_run_has_audio);
    size_t carry_len = 0;
    bool carry_final = false;
    bool has_carry = false;
    if (already_direct_same_run && s_ml.scratch &&
        s_ml.scratch->sub_state.bot_has_run && s_ml.scratch->sub_state.bot_has_text) {
        carry_len = s_ml.scratch->sub_state.bot_text_len;
        if (carry_len >= sizeof(s_ml.scratch->align_clean_buf)) {
            carry_len = sizeof(s_ml.scratch->align_clean_buf) - 1U;
        }
        if (carry_len > 0) {
            memcpy(s_ml.scratch->align_clean_buf, s_ml.scratch->sub_state.bot_text, carry_len);
        }
        s_ml.scratch->align_clean_buf[carry_len] = '\0';
        carry_final = s_ml.scratch->sub_state.bot_text_is_final;
        has_carry = true;
    }
    s_ml.barge_in_flag = false;
    if (!already_direct_same_run && s_ml.active_run_id[0] != '\0' &&
        (!rid[0] || strcmp(s_ml.active_run_id, rid) != 0)) {
        retire_active_run_locked();
    }
    snprintf(s_ml.active_run_id, sizeof(s_ml.active_run_id), "%s", rid);
    snprintf(s_ml.active_turn_id, sizeof(s_ml.active_turn_id), "%s", tid);
    s_ml.active_run_has_audio = true;
    s_ml.run_audio_done = false;
    if (s_ml.scratch) {
        s_ml.scratch->diag_last_rx_ms = 0;
    }
    orb_audio_play_set_stream_active(true);
    s_ml.run_chunks_rx = 0;
    s_ml.run_chunks_acked = 0;
    if (s_ml.q_head == s_ml.q_tail && s_ml.stage_count == 0 &&
        orb_audio_play_get_buffered_samples() == 0) {
        s_ml.enqueued_samples = orb_audio_play_get_played_samples();
    }
    s_ml.run_start_sample  = s_ml.enqueued_samples;
    s_ml.run_recv_samples  = 0;
    s_ml.align_last_recv_ms = 0;
    s_ml.align_done_logged = false;
    s_ml.active_run_seq = next_bot_run_seq_locked();
    if (s_ml.scratch) {
        orb_moss_align_start_run(&s_ml.scratch->align, rid);
        sub_pub_begin_run_locked(s_ml.active_run_seq, rid, true);
        if (staged_matches_locked(rid, tid)) {
            moss_staged_text_run_t *st = &s_ml.scratch->staged_text;
            orb_moss_align_on_text(&s_ml.scratch->align, rid, st->clean_text, st->is_final);
            sub_pub_set_text_locked(st->clean_text, st->clean_len, st->is_final);
            memset(st, 0, sizeof(*st));
        } else if (has_carry) {
            orb_moss_align_on_text(&s_ml.scratch->align, rid,
                                   s_ml.scratch->align_clean_buf, carry_final);
            sub_pub_set_text_locked(s_ml.scratch->align_clean_buf, carry_len, carry_final);
        }
        if (rid[0] && strcmp(s_ml.scratch->ended_no_audio_run_id, rid) == 0) {
            s_ml.scratch->ended_no_audio_run_id[0] = '\0';
            s_ml.scratch->ended_no_audio_ms = 0;
        }
    }
    uint32_t pub_gen  = s_ml.pub_gen;
    uint32_t pub_cgen = s_ml.conn_gen;
    unlock_play();

    moss_emo_summary_t prev_round;
    bool has_prev = false;

    lock_cmd();
    if (!s_ml.in_user_speech) {
        s_ml.user_speech_during_speaking = false;
    }
    if (s_ml.emo_round.active) {
        if (!s_ml.emo_round.audio_started_seen && s_ml.emo_round.run_id[0] == '\0') {
            /* Pre-audio tool call or early transcript belongs to this newly started run */
            s_ml.emo_round.audio_started_seen = true;
            snprintf(s_ml.emo_round.run_id, sizeof(s_ml.emo_round.run_id), "%s", rid);
            snprintf(s_ml.emo_round.turn_id, sizeof(s_ml.emo_round.turn_id), "%s", tid);
            snprintf(s_ml.emo_round.kind, sizeof(s_ml.emo_round.kind), "%s", knd);
        } else if (rid[0] && strcmp(s_ml.emo_round.run_id, rid) == 0) {
            s_ml.emo_round.audio_started_seen = true;
            if (tid[0] && s_ml.emo_round.turn_id[0] == '\0') {
                snprintf(s_ml.emo_round.turn_id, sizeof(s_ml.emo_round.turn_id), "%s", tid);
            }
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
    flush_bot_subtitle_publish();
    post_ui_state(pub_gen, pub_cgen, ORB_MOSS_STATE_SPEAKING);
}

static void drain_downlink_stage(void)
{
    if (!ensure_scratch()) return;
    int16_t *tmp = s_ml.scratch->downlink_tmp;
    const size_t tmp_bytes = sizeof(s_ml.scratch->downlink_tmp);

    for (int iter = 0; iter < 8; iter++) {
        lock_play();
        if (s_ml.barge_in_flag || !s_ml.session_active ||
            !s_ml.downlink_stage || s_ml.stage_count < sizeof(int16_t)) {
            unlock_play();
            break;
        }
        size_t avail_bytes = s_ml.stage_count & ~1U;
        size_t take_bytes = avail_bytes > tmp_bytes ? tmp_bytes : avail_bytes;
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
        is_run_stopped_locked(chunk->run_id, chunk->turn_id) ||
        is_run_retired_locked(chunk->run_id) ||
        (s_ml.active_run_id[0] != '\0' && chunk->run_id[0] != '\0' &&
         strcmp(s_ml.active_run_id, chunk->run_id) != 0)) {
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

    bool stage_dropped = (copy_bytes < pcm_bytes);
    size_t written_samples = copy_bytes / sizeof(int16_t);
    uint64_t start_s = s_ml.enqueued_samples;
    uint64_t end_s   = start_s + (uint64_t)written_samples;
    s_ml.enqueued_samples = end_s;
    s_ml.run_chunks_rx++;
    s_ml.run_recv_samples += (uint64_t)written_samples;
    if (s_ml.scratch) {
        /* Downlink WS inter-arrival histogram + raw MOSS PCM peak/RMS measurement */
        uint64_t rx_now = orb_net_now_ms();
        if (s_ml.scratch->diag_last_rx_ms > 0 && rx_now >= s_ml.scratch->diag_last_rx_ms) {
            uint32_t dt = (uint32_t)(rx_now - s_ml.scratch->diag_last_rx_ms);
            if (dt > s_ml.scratch->diag_rx_max_dt_ms) s_ml.scratch->diag_rx_max_dt_ms = dt;
            int b = (dt < 50u) ? 0 : (dt < 100u) ? 1 : (dt < 200u) ? 2 :
                    (dt < 400u) ? 3 : (dt < 800u) ? 4 : 5;
            s_ml.scratch->diag_rx_hist[b]++;
        }
        s_ml.scratch->diag_last_rx_ms = rx_now;
        s_ml.scratch->diag_rx_chunks++;
        const int16_t *pcm16 = (const int16_t *)chunk->pcm;
        size_t n_s = pcm_bytes / sizeof(int16_t);
        double sq = 0.0;
        uint16_t pk = s_ml.scratch->diag_rx_peak;
        for (size_t i = 0; i < n_s; i++) {
            int32_t v = pcm16[i];
            int32_t a = v < 0 ? -v : v;
            if (a > 32767) a = 32767;
            if ((uint16_t)a > pk) pk = (uint16_t)a;
            double nf = (double)v / 32768.0;
            sq += nf * nf;
        }
        s_ml.scratch->diag_rx_peak = pk;
        s_ml.scratch->diag_rx_sq_sum += sq;
        s_ml.scratch->diag_rx_samples += (uint64_t)n_s;

        /* Account strictly by samples actually buffered; never fall back to chunk->duration_ms
         * when staging rejected bytes, and exclude dropped runs from EMA speech-rate learning. */
        uint32_t cum_ms = (uint32_t)((s_ml.run_recv_samples * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
        if (cum_ms > s_ml.align_last_recv_ms) {
            uint32_t delta_ms = cum_ms - s_ml.align_last_recv_ms;
            s_ml.align_last_recv_ms = cum_ms;
            orb_moss_align_on_audio_chunk(&s_ml.scratch->align, chunk->run_id, delta_ms);
        }
        if (stage_dropped) {
            orb_moss_align_mark_audio_dropped(&s_ml.scratch->align, chunk->run_id);
        }
    }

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

    if (stage_dropped) {
        MOSS_LOGW("t=+%ums downlink stage overflow run=%.12s dropped=%zuB (written=%zuB)",
                  session_rel_ms(), chunk->run_id, pcm_bytes - copy_bytes, copy_bytes);
    }

    lock_cmd();
    s_ml.stats.chunks_received++;
    unlock_cmd();
    wake_worker();
}

static void on_live_audio_done(const char *run_id, const char *turn_id, void *ud)
{
    (void)ud;
    lock_play();
    if (!is_run_stopped_locked(run_id, turn_id) && !is_run_retired_locked(run_id)) {
        if (!run_id || !run_id[0] || strcmp(s_ml.active_run_id, run_id) == 0) {
            s_ml.run_audio_done = true;
            orb_audio_play_set_stream_active(false);
        }
        if (s_ml.scratch) {
            orb_moss_align_on_audio_done(&s_ml.scratch->align, run_id);
        }
    }
    unlock_play();
    MOSS_LOGI("t=+%ums audio.done run=%.12s turn=%s",
              session_rel_ms(), run_id ? run_id : "", turn_id ? turn_id : "");
}

static int32_t on_live_audio_stop(const char *run_id, const char *turn_id,
                                  const char *reason, void *ud)
{
    (void)ud;
    /* Flush playback & enqueue pre-stop chunk ACKs + playback.stopped into bounded PSRAM ack_q.
     * Return -1 so svc_live lets our worker transmit ACKs off the WS RX stack/thread. */
    size_t frozen_chars = 0;
    uint32_t played_ms = flush_playback_and_enqueue_acks(run_id, turn_id, true,
                                                         NULL, 0, NULL, 0,
                                                         &frozen_chars);

    uint32_t duck_lead_ms = 0;
    bool was_ducked = false;
    lock_uplink();
    if (s_ml.duck_active) {
        uint64_t now_ms = orb_net_now_ms();
        was_ducked   = true;
        duck_lead_ms = (now_ms >= s_ml.duck_started_ms)
                     ? (uint32_t)(now_ms - s_ml.duck_started_ms) : 0U;
        s_ml.duck_active            = false;
        s_ml.duck_speech_stopped    = false;
        s_ml.duck_speech_stopped_ms = 0;
    }
    unlock_uplink();

    uint32_t cgen = get_conn_gen();
    lock_cmd();
    if (was_ducked) {
        s_ml.stats.local_duck_stops++;
    }
    s_ml.speech_barge_in_accepted    = true;
    s_ml.user_speech_during_speaking = false;
    s_ml.rejected_anon_pending = 0;
    if (s_ml.concurrent_user_text[0] != '\0') {
        /* Server accepted barge-in: promote early concurrent utterance into user context */
        snprintf(s_ml.pending_user_text, sizeof(s_ml.pending_user_text), "%s",
                 s_ml.concurrent_user_text);
        snprintf(s_ml.stats.last_user_text, sizeof(s_ml.stats.last_user_text), "%s",
                 s_ml.concurrent_user_text);
    }
    s_ml.concurrent_speech_turn[0] = '\0';
    s_ml.concurrent_user_text[0]   = '\0';
    s_ml.stats.barge_in_stops++;
    if (s_ml.emo_round.active &&
        (!run_id || !run_id[0] || !s_ml.emo_round.run_id[0] ||
         strcmp(s_ml.emo_round.run_id, run_id) == 0)) {
        s_ml.emo_round.interrupted = true;
    }
    unlock_cmd();

    wake_worker();

    MOSS_LOGI("t=+%ums playback.stopped (queued) run=%.12s turn=%s reason=%s played_ms=%u frozen_chars=%zu%s%u%s",
              session_rel_ms(), run_id ? run_id : "", turn_id ? turn_id : "",
              reason ? reason : "barge-in", (unsigned)played_ms, frozen_chars,
              was_ducked ? " duck_lead=" : "", (unsigned)duck_lead_ms,
              was_ducked ? "ms" : "");

    flush_bot_subtitle_publish();
    post_ui_user_speaking(s_ml.active_gen, cgen, false);
    post_ui_level(s_ml.active_gen, cgen, orb_live_rms_to_level(orb_audio_mic_get_rms()), 0.0f);
    post_ui_state(s_ml.active_gen, cgen, ORB_MOSS_STATE_LISTENING);
    return -1;
}

static void on_live_interrupted(const char *run_id, const char *turn_id,
                                const char *reason, const char *partial_text, void *ud)
{
    (void)ud;
    bool was_ducked_int = false;
    lock_uplink();
    if (s_ml.duck_active) {
        was_ducked_int              = true;
        s_ml.duck_active            = false;
        s_ml.duck_speech_stopped    = false;
        s_ml.duck_speech_stopped_ms = 0;
    }
    unlock_uplink();
    if (was_ducked_int) {
        orb_audio_play_set_duck(false);
    }

    uint32_t cgen = get_conn_gen();
    lock_cmd();
    if (was_ducked_int) {
        s_ml.stats.local_duck_stops++;
    }
    s_ml.speech_barge_in_accepted    = true;
    s_ml.user_speech_during_speaking = false;
    s_ml.rejected_anon_pending = 0;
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

    /* Calibrate frozen spoken position against server interrupted text (clamp-only).
     * If response.audio.stop did not precede response.interrupted, freeze at played_samples first. */
    uint64_t played_now = orb_audio_play_get_played_samples();
    lock_play();
    if (run_id && run_id[0]) {
        snprintf(s_ml.stopped_run_id, sizeof(s_ml.stopped_run_id), "%s", run_id);
        if (s_ml.scratch) {
            run_ring_push_locked(s_ml.scratch->stopped_runs, &s_ml.scratch->stopped_runs_pos, run_id);
        }
    }
    if (turn_id && turn_id[0]) {
        snprintf(s_ml.stopped_turn_id, sizeof(s_ml.stopped_turn_id), "%s", turn_id);
    }
    if (s_ml.scratch) {
        if (staged_matches_locked(run_id ? run_id : "", turn_id ? turn_id : "")) {
            memset(&s_ml.scratch->staged_text, 0, sizeof(s_ml.scratch->staged_text));
        }
        if (!s_ml.scratch->align.frozen) {
            uint64_t run_samples = (played_now > s_ml.run_start_sample)
                                   ? (played_now - s_ml.run_start_sample) : 0ULL;
            uint32_t run_ms = (uint32_t)((run_samples * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
            (void)orb_moss_align_freeze(&s_ml.scratch->align, run_id, run_ms);
        }
        const char *clean_p = NULL;
        if (partial_text && partial_text[0]) {
            size_t clen = orb_moss_sanitize_subtitle(partial_text,
                                                     s_ml.scratch->align_clean_buf,
                                                     sizeof(s_ml.scratch->align_clean_buf));
            if (clen > 0) {
                clean_p = s_ml.scratch->align_clean_buf;
            }
        }
        size_t cal_chars = orb_moss_align_on_interrupted_text(&s_ml.scratch->align, run_id, clean_p);
        if (s_ml.scratch->sub_state.bot_has_run &&
            (!run_id || !run_id[0] || strcmp(s_ml.scratch->sub_state.bot_run_id, run_id) == 0)) {
            sub_pub_freeze_locked(cal_chars);
        }
    }
    unlock_play();
    flush_bot_subtitle_publish();

    post_ui_state(s_ml.active_gen, cgen, ORB_MOSS_STATE_LISTENING);
}

static void on_live_response_ended(const char *run_id, const char *turn_id,
                                   const char *status, void *ud)
{
    (void)ud;
    const char *rid = run_id ? run_id : "";
    const char *tid = turn_id ? turn_id : "";
    bool flush_bot = false;

    bool is_aborted = (status &&
                       (strcmp(status, "cancelled") == 0 ||
                        strcmp(status, "canceled") == 0 ||
                        strcmp(status, "interrupted") == 0 ||
                        strcmp(status, "failed") == 0));

    uint64_t now_ms = orb_net_now_ms();
    lock_play();
    expire_staged_text_if_stale_locked(now_ms);
    if (s_ml.scratch && !is_run_stopped_locked(rid, tid) && !is_run_retired_locked(rid)) {
        if (is_aborted) {
            if (staged_matches_locked(rid, tid)) {
                memset(&s_ml.scratch->staged_text, 0, sizeof(s_ml.scratch->staged_text));
            }
            if (rid[0] && strcmp(s_ml.scratch->ended_no_audio_run_id, rid) == 0) {
                s_ml.scratch->ended_no_audio_run_id[0] = '\0';
                s_ml.scratch->ended_no_audio_ms = 0;
            }
        } else if (staged_matches_locked(rid, tid)) {
            /* Server ended this run without response.audio.started -> confirmed text-only reply */
            promote_staged_text_to_direct_locked();
            flush_bot = true;
        } else if (rid[0] && strcmp(s_ml.active_run_id, rid) != 0) {
            /* response.ended arrived before trailing output.transcript.done for a text-only run */
            snprintf(s_ml.scratch->ended_no_audio_run_id,
                     sizeof(s_ml.scratch->ended_no_audio_run_id), "%s", rid);
            s_ml.scratch->ended_no_audio_ms = now_ms;
        }
    }
    unlock_play();

    if (flush_bot) {
        MOSS_LOGI("t=+%ums response.ended run=%.12s turn=%s status=%s -> direct text display",
                  session_rel_ms(), rid, tid, status ? status : "");
        flush_bot_subtitle_publish();
    }

    /* Finalize & settle the matching emotion round once server ends the response,
     * so subsequent turns (including pre-audio set_emotion) start a fresh round. */
    bool need_final_fb = false;
    lock_cmd();
    if (s_ml.emo_round.active) {
        bool emo_matches =
            (!rid[0]) ||
            (s_ml.emo_round.run_id[0] != '\0' && strcmp(s_ml.emo_round.run_id, rid) == 0) ||
            (s_ml.emo_round.run_id[0] == '\0' &&
             ((tid[0] && s_ml.emo_round.turn_id[0] && strcmp(s_ml.emo_round.turn_id, tid) == 0) ||
              (!s_ml.emo_round.tool_called && !s_ml.emo_round.has_first_text)));
        if (emo_matches && !is_aborted && s_ml.emo_round.has_first_text &&
            !s_ml.emo_round.tool_called && !s_ml.emo_round.interrupted) {
            need_final_fb = true;
        }
    }
    unlock_cmd();

    if (need_final_fb) {
        run_emotion_fallback_if_due(now_ms, true, true);
    }

    bool had_settled = false;
    moss_emo_summary_t *sum = s_ml.scratch ? &s_ml.scratch->rx_emo_summary : NULL;
    lock_cmd();
    if (s_ml.emo_round.active) {
        bool emo_matches =
            (!rid[0]) ||
            (s_ml.emo_round.run_id[0] != '\0' && strcmp(s_ml.emo_round.run_id, rid) == 0) ||
            (s_ml.emo_round.run_id[0] == '\0' &&
             ((tid[0] && s_ml.emo_round.turn_id[0] && strcmp(s_ml.emo_round.turn_id, tid) == 0) ||
              (!s_ml.emo_round.tool_called && !s_ml.emo_round.has_first_text)));
        if (emo_matches) {
            had_settled = settle_emo_round_locked(sum);
        }
    }
    unlock_cmd();
    if (had_settled && sum) {
        log_settled_emo_round(sum);
    }
}

static void on_live_transcript_ex(svc_live_role_t role, const char *text,
                                  const char *stable_text, const char *run_id,
                                  const char *turn_id, bool is_final,
                                  bool rejected, void *ud)
{
    (void)stable_text;
    (void)ud;
    if (!text || text[0] == '\0') return;

    const char *rid = run_id ? run_id : "";
    const char *tid = turn_id ? turn_id : "";
    bool is_bot = (role == SVC_LIVE_ROLE_BOT);
    bool try_final_fallback = false;
    bool suppress_ui = false;
    bool push_thinking = false;
    uint32_t cgen = 0;
    svc_live_state_t lst = get_live_state_safe();

    bool play_audio_done = false;
    if (is_bot) {
        /* Strictly filter late bot transcripts belonging to a stopped or superseded run */
        bool drop_bot = false;
        lock_play();
        if (is_run_stopped_locked(rid, tid) || is_run_retired_locked(rid)) {
            drop_bot = true;
        } else {
            play_audio_done = s_ml.run_audio_done;
        }
        unlock_play();
        if (drop_bot) {
            MOSS_LOGI("t=+%ums transcript role=bot run=%.12s turn=%s final=%d IGNORED (stopped/stale run)",
                      session_rel_ms(), rid, tid, is_final ? 1 : 0);
            return;
        }
    }

    size_t full_bot_chars = 0;
    uint32_t full_bot_punct = 0;
    if (is_bot) {
        count_text_chars_and_punct(text, &full_bot_chars, &full_bot_punct);
    }

    bool settled_prev_emo = false;
    moss_emo_summary_t *sum = s_ml.scratch ? &s_ml.scratch->rx_emo_summary : NULL;
    cgen = get_conn_gen();
    lock_cmd();
    if (is_bot) {
        snprintf(s_ml.stats.last_bot_text, sizeof(s_ml.stats.last_bot_text), "%s", text);
        bool open_new_round = false;
        if (!s_ml.emo_round.active) {
            open_new_round = true;
        } else if (s_ml.emo_round.interrupted) {
            settled_prev_emo = settle_emo_round_locked(sum);
            open_new_round = true;
        } else if (rid[0] != '\0' && s_ml.emo_round.run_id[0] != '\0' &&
                   strcmp(s_ml.emo_round.run_id, rid) != 0) {
            settled_prev_emo = settle_emo_round_locked(sum);
            open_new_round = true;
        } else if (s_ml.emo_round.audio_started_seen && play_audio_done &&
                   s_ml.emo_round.bot_text_done) {
            settled_prev_emo = settle_emo_round_locked(sum);
            open_new_round = true;
        }
        if (open_new_round) {
            open_emo_round_locked(rid, tid, "speech", false);
        } else if (rid[0] != '\0' && s_ml.emo_round.run_id[0] == '\0') {
            snprintf(s_ml.emo_round.run_id, sizeof(s_ml.emo_round.run_id), "%s", rid);
            if (tid[0] != '\0' && s_ml.emo_round.turn_id[0] == '\0') {
                snprintf(s_ml.emo_round.turn_id, sizeof(s_ml.emo_round.turn_id), "%s", tid);
            }
        }
        if (!s_ml.emo_round.has_first_text) {
            s_ml.emo_round.has_first_text = true;
            s_ml.emo_round.first_text_ms  = orb_net_now_ms();
            if (s_ml.emo_round.user_text[0] == '\0' && s_ml.pending_user_text[0] != '\0') {
                snprintf(s_ml.emo_round.user_text, sizeof(s_ml.emo_round.user_text), "%s",
                         s_ml.pending_user_text);
            }
        }
        copy_utf8_tail(s_ml.emo_round.bot_text, sizeof(s_ml.emo_round.bot_text), text);
        s_ml.emo_round.bot_total_chars = full_bot_chars;
        s_ml.emo_round.bot_total_punct = full_bot_punct;
        if (is_final) {
            s_ml.emo_round.bot_text_done = true;
            if (!s_ml.emo_round.tool_called &&
                !s_ml.emo_round.interrupted && s_ml.emo_round.fallback_eval_done) {
                try_final_fallback = true;
            }
        }
    } else {
        bool is_rej = rejected || moss_check_or_bind_rejected_locked(tid, is_final, lst);
        if (is_rej) {
            /* Rejected concurrent speech tail: NEVER overwrite subtitle, pending_user_text,
             * or enter THINKING (even if playback finished and state returned to READY). */
            suppress_ui = true;
        } else if (s_ml.user_speech_during_speaking && !s_ml.speech_barge_in_accepted) {
            /* Concurrent speech still awaiting server decision (response.audio.stop or
             * input.completed): remember turn_id + stash text without touching
             * pending_user_text or entering THINKING yet. */
            if (tid[0]) {
                snprintf(s_ml.concurrent_speech_turn, sizeof(s_ml.concurrent_speech_turn),
                         "%s", tid);
            }
            snprintf(s_ml.concurrent_user_text, sizeof(s_ml.concurrent_user_text), "%s", text);
            if (is_final) {
                s_ml.speech_done_seen = true;
            }
        } else {
            snprintf(s_ml.stats.last_user_text, sizeof(s_ml.stats.last_user_text), "%s", text);
            snprintf(s_ml.pending_user_text, sizeof(s_ml.pending_user_text), "%s", text);
            if (is_final && lst == SVC_LIVE_STATE_READY) {
                push_thinking = true;
            }
        }
    }
    unlock_cmd();

    if (settled_prev_emo && sum) {
        log_settled_emo_round(sum);
    }

    if (suppress_ui) {
        MOSS_LOGI("t=+%ums transcript role=user turn=%s final=%d IGNORED (rejected) text=\"%s\"",
                  session_rel_ms(), tid, is_final ? 1 : 0, text);
        return;
    }

    MOSS_LOGI("t=+%ums transcript role=%s run=%.12s turn=%s final=%d text=\"%s\"",
              session_rel_ms(), is_bot ? "bot" : "user",
              rid, tid, is_final ? 1 : 0, text);

    if (is_bot) {
        bool flush_bot = false;
        uint64_t now_ms = orb_net_now_ms();
        lock_play();
        expire_staged_text_if_stale_locked(now_ms);
        if (s_ml.scratch && !is_run_stopped_locked(rid, tid) && !is_run_retired_locked(rid)) {
            size_t clen = orb_moss_sanitize_subtitle(text,
                                                     s_ml.scratch->align_clean_buf,
                                                     sizeof(s_ml.scratch->align_clean_buf));
            bool matches_active = false;
            if (s_ml.active_run_id[0] != '\0') {
                if (rid[0] != '\0') {
                    matches_active = (strcmp(s_ml.active_run_id, rid) == 0);
                } else if (!s_ml.scratch->align.frozen) {
                    matches_active = (tid[0] == '\0' || s_ml.active_turn_id[0] == '\0' ||
                                      strcmp(s_ml.active_turn_id, tid) == 0);
                }
            }

            if (matches_active) {
                if (s_ml.active_run_has_audio) {
                    if (!s_ml.scratch->align.frozen) {
                        orb_moss_align_on_text(&s_ml.scratch->align, s_ml.active_run_id,
                                               s_ml.scratch->align_clean_buf, is_final);
                        sub_pub_set_text_locked(s_ml.scratch->align_clean_buf, clen, is_final);
                        if (clen > 0 &&
                            s_ml.scratch->align.spoken_chars < s_ml.scratch->sub_state.bot_spoken_chars) {
                            sub_pub_set_progress_locked(s_ml.scratch->align.spoken_chars);
                        }
                        flush_bot = true;
                    }
                } else {
                    sub_pub_set_text_locked(s_ml.scratch->align_clean_buf, clen, is_final);
                    flush_bot = true;
                }
            } else {
                /* Text arrived before response.audio.started (or belongs to a text-only reply).
                 * Stage by run_id conservatively (hidden) with a 5s TTL: same-run audio.started
                 * binds playback alignment; explicit response.ended promotes text-only directly;
                 * abandoned snapshots expire and are discarded rather than promoted. */
                moss_staged_text_run_t *st = &s_ml.scratch->staged_text;
                if (st->valid && !staged_matches_locked(rid, tid)) {
                    if (st->run_id[0]) {
                        run_ring_push_locked(s_ml.scratch->retired_runs,
                                             &s_ml.scratch->retired_runs_pos, st->run_id);
                    }
                    memset(st, 0, sizeof(*st));
                }
                st->valid = true;
                snprintf(st->run_id, sizeof(st->run_id), "%s", rid);
                snprintf(st->turn_id, sizeof(st->turn_id), "%s", tid);
                st->is_final   = is_final;
                st->updated_ms = now_ms;
                st->clean_len  = clen;
                if (clen > 0) {
                    memcpy(st->clean_text, s_ml.scratch->align_clean_buf, clen);
                }
                st->clean_text[clen] = '\0';

                if (rid[0] && strcmp(s_ml.scratch->ended_no_audio_run_id, rid) == 0) {
                    s_ml.scratch->ended_no_audio_run_id[0] = '\0';
                    s_ml.scratch->ended_no_audio_ms = 0;
                    promote_staged_text_to_direct_locked();
                    flush_bot = true;
                }
            }
        }
        unlock_play();
        if (flush_bot) {
            flush_bot_subtitle_publish();
        }
    } else {
        (void)post_ui_text(s_ml.active_gen, cgen, false, text, is_final);
    }

    if (try_final_fallback) {
        run_emotion_fallback_if_due(orb_net_now_ms(), true, false);
    }

    if (push_thinking) {
        bool suppress_thinking = false;
        uint32_t think_round_seq = 0;
        lock_cmd();
        if (s_ml.emo_round.active && !s_ml.emo_round.interrupted &&
            (s_ml.emo_round.tool_called || s_ml.emo_round.has_first_text ||
             s_ml.emo_round.audio_started_seen)) {
            suppress_thinking = true;
        } else {
            s_ml.last_applied_emo = ORB_MOSS_EMO_THINKING;
            think_round_seq = s_ml.emo_round_seq + 1U;
        }
        unlock_cmd();
        if (!suppress_thinking) {
            post_ui_state(s_ml.active_gen, cgen, ORB_MOSS_STATE_THINKING);
            post_ui_emotion(s_ml.active_gen, cgen, think_round_seq,
                            MOSS_EMO_SRC_THINKING, ORB_MOSS_EMO_THINKING, 0.58f);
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
    bool settled_prev = false;
    moss_emo_summary_t *sum = s_ml.scratch ? &s_ml.scratch->rx_emo_summary : NULL;
    uint32_t round_seq = 0;
    uint32_t cgen = get_conn_gen();

    lock_cmd();
    s_ml.stats.emotion_events++;
    snprintf(s_ml.stats.last_emotion, sizeof(s_ml.stats.last_emotion),
             "%s", emo_str ? emo_str : "neutral");
    s_ml.stats.last_intensity = intensity;

    if (s_ml.emo_round.active && s_ml.emo_round.interrupted) {
        settled_prev = settle_emo_round_locked(sum);
    }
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
    s_ml.last_applied_emo         = ui_emo;
    round_seq = s_ml.emo_round.seq;
    unlock_cmd();

    if (settled_prev && sum) {
        log_settled_emo_round(sum);
    }

    MOSS_LOGI("t=+%ums set_emotion #%u emo=%s intensity=%.2f%s",
              session_rel_ms(), (unsigned)round_seq,
              emo_str ? emo_str : "neutral", (double)intensity,
              overrode_fallback ? " (overrides fallback)" : "");
    post_ui_emotion(s_ml.active_gen, cgen, round_seq, MOSS_EMO_SRC_TOOL, ui_emo, intensity);
}

static void on_live_watchdog_timeout(void *ud)
{
    (void)ud;
    uint32_t cgen = get_conn_gen();
    lock_cmd();
    s_ml.stats.watchdog_timeouts++;
    unlock_cmd();
    MOSS_LOGW("t=+%ums 10s reply watchdog timeout -> reset to LISTENING", session_rel_ms());
    post_ui_state(s_ml.active_gen, cgen, ORB_MOSS_STATE_LISTENING);
}

static void on_live_input_speech(bool started, void *ud)
{
    (void)ud;
    svc_live_state_t lst = get_live_state_safe();
    bool awaiting_decision = false;
    uint32_t cgen = get_conn_gen();

    /* Voice barge-in is server-driven: NEVER stop local playback on input.speech.started,
     * and NEVER mark speech rejected on input.speech.stopped. Wait for explicit
     * response.audio.stop / response.interrupted or input.completed(outcome=no_response),
     * keeping the listening halo active while the server decides (~0.45-0.65 s). */
    lock_cmd();
    if (started) {
        s_ml.stats.input_speech_started++;
        s_ml.in_user_speech = true;
        s_ml.speech_barge_in_accepted = false;
        s_ml.speech_done_seen = false;
        if (lst == SVC_LIVE_STATE_SPEAKING) {
            s_ml.user_speech_during_speaking = true;
            s_ml.concurrent_speech_turn[0]   = '\0';
            s_ml.concurrent_user_text[0]     = '\0';
        } else {
            s_ml.user_speech_during_speaking = false;
            s_ml.rejected_anon_pending       = 0;
        }
    } else {
        s_ml.stats.input_speech_stopped++;
        s_ml.in_user_speech = false;
        awaiting_decision = (s_ml.user_speech_during_speaking && !s_ml.speech_barge_in_accepted);
    }
    unlock_cmd();

    if (started) {
        bool trigger_duck = false;
        if (lst == SVC_LIVE_STATE_SPEAKING) {
            uint64_t now_ms = orb_net_now_ms();
            lock_uplink();
            if (!s_ml.barge_in_flag) {
                if (!s_ml.duck_active) {
                    s_ml.duck_active = true;
                    trigger_duck = true;
                }
                s_ml.duck_started_ms        = now_ms;
                s_ml.duck_speech_stopped    = false;
                s_ml.duck_speech_stopped_ms = 0;
            }
            unlock_uplink();
        }
        if (trigger_duck) {
            /* P0-4: Immediately duck playback (-14 dB, 40 ms smooth fade) on server SpeechStart
             * without stopping/flushing audio; keeps MIC3 AEC reference & played_samples exact. */
            orb_audio_play_set_duck(true);
            lock_cmd();
            s_ml.stats.local_duck_triggers++;
            unlock_cmd();
            MOSS_LOGI("t=+%ums speech_duck ON (input.speech.started -> -14dB)", session_rel_ms());
        }
        MOSS_LOGI("t=+%ums input.speech.started (live_state=%d)", session_rel_ms(), (int)lst);
        post_ui_user_speaking(s_ml.active_gen, cgen, true);
    } else if (awaiting_decision) {
        uint64_t now_ms = orb_net_now_ms();
        lock_uplink();
        if (s_ml.duck_active && !s_ml.duck_speech_stopped) {
            s_ml.duck_speech_stopped    = true;
            s_ml.duck_speech_stopped_ms = now_ms;
        }
        unlock_uplink();
        MOSS_LOGI("t=+%ums input.speech.stopped (live_state=%d, awaiting server decision)",
                  session_rel_ms(), (int)lst);
        /* Keep user_speaking ("listening") halo active until audio.stop/interrupted/input.completed */
    } else {
        uint64_t now_ms = orb_net_now_ms();
        lock_uplink();
        if (s_ml.duck_active && !s_ml.duck_speech_stopped) {
            s_ml.duck_speech_stopped    = true;
            s_ml.duck_speech_stopped_ms = now_ms;
        }
        unlock_uplink();
        MOSS_LOGI("t=+%ums input.speech.stopped (live_state=%d)", session_rel_ms(), (int)lst);
        post_ui_user_speaking(s_ml.active_gen, cgen, false);
    }
}

static void on_live_input_completed(const char *turn_id, const char *outcome,
                                    const char *run_id, void *ud)
{
    (void)run_id;
    (void)ud;
    const char *tid = turn_id ? turn_id : "";
    const char *out = outcome ? outcome : "";
    svc_live_state_t lst = get_live_state_safe();
    uint32_t cgen = get_conn_gen();

    bool is_no_resp   = (strcmp(out, "no_response") == 0);
    bool is_resp      = (strcmp(out, "response") == 0);
    bool was_rejected = false;
    bool clear_halo   = false;
    bool push_listen  = false;
    bool push_think   = false;

    lock_cmd();
    if (is_no_resp) {
        if (tid[0]) {
            moss_mark_turn_rejected_locked(tid);
        } else if (s_ml.concurrent_speech_turn[0] != '\0') {
            moss_mark_turn_rejected_locked(s_ml.concurrent_speech_turn);
        } else if (!s_ml.speech_done_seen) {
            s_ml.rejected_anon_pending++;
        }

        if (s_ml.user_speech_during_speaking && !s_ml.speech_barge_in_accepted) {
            s_ml.stats.barge_in_rejections++;
            was_rejected = true;
            clear_halo   = true;
        } else if (lst == SVC_LIVE_STATE_READY &&
                   s_ml.stats.ui_state == ORB_MOSS_STATE_THINKING) {
            /* Non-overlapping READY utterance got no_response: return from THINKING to LISTENING */
            push_listen = true;
        }
        s_ml.user_speech_during_speaking = false;
        s_ml.speech_done_seen            = false;
        s_ml.concurrent_speech_turn[0]   = '\0';
        s_ml.concurrent_user_text[0]     = '\0';
    } else if (is_resp) {
        bool had_concurrent = s_ml.user_speech_during_speaking && !s_ml.speech_barge_in_accepted;
        if (s_ml.concurrent_user_text[0] != '\0') {
            snprintf(s_ml.pending_user_text, sizeof(s_ml.pending_user_text), "%s",
                     s_ml.concurrent_user_text);
            snprintf(s_ml.stats.last_user_text, sizeof(s_ml.stats.last_user_text), "%s",
                     s_ml.concurrent_user_text);
        }
        if (had_concurrent) {
            clear_halo = true;
            if (lst == SVC_LIVE_STATE_READY) {
                push_think = true;
            }
        }
        s_ml.speech_barge_in_accepted    = true;
        s_ml.user_speech_during_speaking = false;
        s_ml.speech_done_seen            = false;
        s_ml.rejected_anon_pending       = 0;
        s_ml.concurrent_speech_turn[0]   = '\0';
        s_ml.concurrent_user_text[0]     = '\0';
    }
    unlock_cmd();

    bool duck_restored_reject = false;
    uint32_t duck_dur_ms = 0;
    if (is_no_resp) {
        lock_uplink();
        if (s_ml.duck_active) {
            uint64_t now_ms = orb_net_now_ms();
            duck_restored_reject        = true;
            duck_dur_ms                 = (now_ms >= s_ml.duck_started_ms)
                                        ? (uint32_t)(now_ms - s_ml.duck_started_ms) : 0U;
            s_ml.duck_active            = false;
            s_ml.duck_speech_stopped    = false;
            s_ml.duck_speech_stopped_ms = 0;
        }
        unlock_uplink();
        if (duck_restored_reject) {
            orb_audio_play_set_duck(false);
            lock_cmd();
            s_ml.stats.local_duck_restores_reject++;
            unlock_cmd();
        }
    }

    if (was_rejected) {
        MOSS_LOGI("t=+%ums input.completed outcome=no_response turn=%s -> server rejected (MOSS continues speaking%s)",
                  session_rel_ms(), tid, duck_restored_reject ? ", local_duck restored" : "");
    } else if (is_no_resp) {
        MOSS_LOGI("t=+%ums input.completed outcome=no_response turn=%s (ignored%s)",
                  session_rel_ms(), tid, duck_restored_reject ? ", local_duck restored" : "");
    } else if (is_resp) {
        MOSS_LOGI("t=+%ums input.completed outcome=response turn=%s",
                  session_rel_ms(), tid);
    }
    if (duck_restored_reject) {
        MOSS_LOGI("t=+%ums local_duck OFF (server no_response after %ums)",
                  session_rel_ms(), (unsigned)duck_dur_ms);
    }

    if (clear_halo) {
        post_ui_user_speaking(s_ml.active_gen, cgen, false);
    }
    if (push_think) {
        bool suppress_think = false;
        uint32_t think_round_seq = 0;
        lock_cmd();
        if (s_ml.emo_round.active && !s_ml.emo_round.interrupted &&
            (s_ml.emo_round.tool_called || s_ml.emo_round.has_first_text ||
             s_ml.emo_round.audio_started_seen)) {
            suppress_think = true;
        } else {
            s_ml.last_applied_emo = ORB_MOSS_EMO_THINKING;
            think_round_seq = s_ml.emo_round_seq + 1U;
        }
        unlock_cmd();
        if (!suppress_think) {
            post_ui_state(s_ml.active_gen, cgen, ORB_MOSS_STATE_THINKING);
            post_ui_emotion(s_ml.active_gen, cgen, think_round_seq,
                            MOSS_EMO_SRC_THINKING, ORB_MOSS_EMO_THINKING, 0.58f);
        }
    } else if (push_listen) {
        post_ui_state(s_ml.active_gen, cgen, ORB_MOSS_STATE_LISTENING);
    }
}

static void on_live_transcript_revised(const char *text, const char *stable_text,
                                       const char *turn_id, void *ud)
{
    (void)stable_text;
    (void)ud;
    if (!text || text[0] == '\0') return;

    svc_live_state_t lst = get_live_state_safe();
    bool suppress_ui = false;
    uint32_t cgen = get_conn_gen();

    lock_cmd();
    if (moss_check_or_bind_rejected_locked(turn_id, false, lst)) {
        suppress_ui = true;
    } else {
        s_ml.stats.transcript_revised++;
        if (s_ml.user_speech_during_speaking && !s_ml.speech_barge_in_accepted) {
            /* Keep pending_user_text clean during concurrent speech until barge-in is accepted */
            if (turn_id && turn_id[0]) {
                snprintf(s_ml.concurrent_speech_turn, sizeof(s_ml.concurrent_speech_turn),
                         "%s", turn_id);
            }
            snprintf(s_ml.concurrent_user_text, sizeof(s_ml.concurrent_user_text), "%s", text);
        } else {
            snprintf(s_ml.stats.last_user_text, sizeof(s_ml.stats.last_user_text), "%s", text);
            snprintf(s_ml.pending_user_text, sizeof(s_ml.pending_user_text), "%s", text);
        }
    }
    unlock_cmd();

    if (suppress_ui) {
        MOSS_LOGI("t=+%ums transcript.revised turn=%s IGNORED (rejected) text=\"%s\"",
                  session_rel_ms(), turn_id ? turn_id : "", text);
        return;
    }

    MOSS_LOGI("t=+%ums transcript.revised turn=%s text=\"%s\"",
              session_rel_ms(), turn_id ? turn_id : "", text);
    post_ui_text(s_ml.active_gen, cgen, false, text, false);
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
        strcmp(action, "voice_changed") != 0 &&
        strcmp(action, "error") != 0) {
        return;
    }
    if (!ensure_scratch()) return;
    char *buf = s_ml.scratch->rx_raw_log_buf;
    size_t cap = sizeof(s_ml.scratch->rx_raw_log_buf);
    size_t n = len < (cap - 1U) ? len : (cap - 1U);
    memcpy(buf, json, n);
    buf[n] = '\0';
    MOSS_LOGI("t=+%ums RAW_RX [%s] %s", session_rel_ms(), action, buf);
}

/* ---- Session Lifecycle (Worker Thread Only) ---- */

static void free_session_buffers(void)
{
    lock_uplink();
    orb_net_free(s_ml.uplink_ring);
    s_ml.uplink_ring  = NULL;
    s_ml.uplink_head  = 0;
    s_ml.uplink_tail  = 0;
    s_ml.uplink_count = 0;
    unlock_uplink();

    lock_play();
    orb_net_free(s_ml.downlink_stage);
    orb_net_free(s_ml.chunk_q);
    orb_net_free(s_ml.ack_q);
    s_ml.downlink_stage = NULL;
    s_ml.chunk_q        = NULL;
    s_ml.ack_q          = NULL;
    s_ml.stage_head     = 0;
    s_ml.stage_tail     = 0;
    s_ml.stage_count    = 0;
    s_ml.q_head         = 0;
    s_ml.q_tail         = 0;
    s_ml.ack_head       = 0;
    s_ml.ack_tail       = 0;
    s_ml.ack_count      = 0;
    unlock_play();
}

static void tick_local_duck(uint64_t now_ms)
{
    bool restore        = false;
    bool by_stop_grace  = false;
    uint32_t dur_ms     = 0;

    lock_uplink();
    if (s_ml.duck_active) {
        if (s_ml.duck_speech_stopped && now_ms >= s_ml.duck_speech_stopped_ms &&
            (now_ms - s_ml.duck_speech_stopped_ms) >= MOSS_DUCK_SPEECH_STOP_GRACE_MS) {
            restore       = true;
            by_stop_grace = true;
            dur_ms        = (now_ms >= s_ml.duck_started_ms)
                          ? (uint32_t)(now_ms - s_ml.duck_started_ms) : 0U;
            s_ml.duck_active            = false;
            s_ml.duck_speech_stopped    = false;
            s_ml.duck_speech_stopped_ms = 0;
        } else if (now_ms >= s_ml.duck_started_ms &&
                   (now_ms - s_ml.duck_started_ms) >= MOSS_DUCK_TIMEOUT_MS) {
            restore                     = true;
            dur_ms                      = (uint32_t)(now_ms - s_ml.duck_started_ms);
            s_ml.duck_active            = false;
            s_ml.duck_speech_stopped    = false;
            s_ml.duck_speech_stopped_ms = 0;
        }
    }
    unlock_uplink();

    if (restore) {
        orb_audio_play_set_duck(false);
        lock_cmd();
        s_ml.stats.local_duck_restores_timeout++;
        unlock_cmd();
        MOSS_LOGI("t=+%ums speech_duck OFF (%s after %ums -> restored)",
                  session_rel_ms(),
                  by_stop_grace ? "speech_stopped_grace" : "timeout",
                  (unsigned)dur_ms);
    }
}

static void emit_moss_diag_snapshot(const char *tag, bool reset_window)
{
    if (!s_ml.scratch) return;
    moss_live_scratch_t *sc = s_ml.scratch;

    uint32_t hist[6], max_dt, rx_chunks;
    uint16_t rx_pk;
    double   rx_sq;
    uint64_t rx_ns;
    lock_play();
    memcpy(hist, sc->diag_rx_hist, sizeof(hist));
    max_dt    = sc->diag_rx_max_dt_ms;
    rx_chunks = sc->diag_rx_chunks;
    rx_pk     = sc->diag_rx_peak;
    rx_sq     = sc->diag_rx_sq_sum;
    rx_ns     = sc->diag_rx_samples;
    if (reset_window) {
        memset(sc->diag_rx_hist, 0, sizeof(sc->diag_rx_hist));
        sc->diag_rx_max_dt_ms = 0;
        sc->diag_rx_chunks    = 0;
        sc->diag_rx_peak      = 0;
        sc->diag_rx_sq_sum    = 0.0;
        sc->diag_rx_samples   = 0;
    }
    unlock_play();

    float rx_pk_db  = (rx_pk > 0) ? (float)(20.0 * log10((double)rx_pk / 32768.0)) : -96.0f;
    float rx_rms_db = (rx_ns > 0 && rx_sq > 0.0)
                    ? (float)(10.0 * log10(rx_sq / (double)rx_ns))
                    : -96.0f;

    orb_audio_play_get_stats(&sc->diag_play_stats, reset_window);
    orb_audio_play_stats_t *ps = &sc->diag_play_stats;
    orb_audio_mic_get_stats(&sc->diag_mic_stats, reset_window);
    orb_audio_mic_stats_t *ms = &sc->diag_mic_stats;

    memset(&sc->diag_ws_stats, 0, sizeof(sc->diag_ws_stats));
    if (s_ml.live) {
        (void)svc_live_get_ws_stats(s_ml.live, &sc->diag_ws_stats);
    }
    orb_ws_tx_stats_t *ws = &sc->diag_ws_stats;

    int rssi = -127, wifi_ps = -1;
#ifdef ESP_PLATFORM
    (void)orb_net_get_wifi_diag(&rssi, &wifi_ps);
#endif

    lock_uplink();
    uint64_t ul_drop = s_ml.ul_ready_drop + s_ml.ul_spk_drop;
    uint32_t ul_gap  = s_ml.ul_spk_max_gap_ms > s_ml.ul_ready_max_gap_ms
                     ? s_ml.ul_spk_max_gap_ms : s_ml.ul_ready_max_gap_ms;
    uint32_t vad_spk_hits   = sc->diag_vad_spk_hits;
    uint32_t vad_spk_frames = sc->diag_vad_spk_frames;
    if (reset_window) {
        sc->diag_vad_spk_hits   = 0;
        sc->diag_vad_spk_frames = 0;
    }
    unlock_uplink();

    uint32_t dk_trig = 0, dk_rej = 0, dk_to = 0, dk_stop = 0;
    lock_cmd();
    dk_trig = s_ml.stats.local_duck_triggers;
    dk_rej  = s_ml.stats.local_duck_restores_reject;
    dk_to   = s_ml.stats.local_duck_restores_timeout;
    dk_stop = s_ml.stats.local_duck_stops;
    unlock_cmd();

    uint32_t sent_tot = ws->sent_audio + ws->sent_control;
    uint32_t avg_tx = sent_tot ? (ws->total_tx_ms / sent_tot) : 0u;
    const char *m12_mode = ms->m12_decided ? (ms->m12_sum_enabled ? "sum" : "single") : "pend";

    MOSS_LOGI("[MOSS_DIAG:%s] rssi=%d ps=%d | rx=%u hist=[%u,%u,%u,%u,%u,%u] max_dt=%ums rx_pk=%u(%.1fdBFS) rx_rms=%.1fdBFS | buf=%u(%u..%u)ms ur=%u(%ums) play_pk=%u play_rms=%.1fdBFS reg32=0x%02X vol=%u%% | mic_pre=%.1fdBFS(pk=%u) mic_post=%.1fdBFS(pk=%u lim=%u) | clip=%u/%u/%u m12=%s(rho=%.2f) erle_lin=%.1fdB dtd=%u/%u preduck=%u srvduck=%u aec_diverge=%u | res_g=%.1fdB res_echo=%.1fdBFS res_out=%.1fdBFS near_ms=%u far_ms=%u ul_open_far_only_ms=%u | ul_drop=%lluB ul_gap=%ums vad_spk=%u/%u duck=%u/%u/%u/%u ws_tx=%u(avg=%ums max=%ums qmax=%u qfull=%u sdrop=%u fail=%u)",
              tag ? tag : "5s", rssi, wifi_ps,
              (unsigned)rx_chunks,
              (unsigned)hist[0], (unsigned)hist[1], (unsigned)hist[2],
              (unsigned)hist[3], (unsigned)hist[4], (unsigned)hist[5],
              (unsigned)max_dt, (unsigned)rx_pk, rx_pk_db, rx_rms_db,
              (unsigned)ps->buffered_ms, (unsigned)ps->min_buf_ms, (unsigned)ps->max_buf_ms,
              (unsigned)ps->underrun_count, (unsigned)ps->underrun_ms,
              (unsigned)ps->pcm_peak, ps->pcm_rms_dbfs, (unsigned)ps->es8311_reg32, (unsigned)ps->vol_pct,
              ms->pre_rms_dbfs, (unsigned)ms->pre_peak,
              ms->post_rms_dbfs, (unsigned)ms->post_peak, (unsigned)ms->limited_samples,
              (unsigned)ms->clip_m1, (unsigned)ms->clip_m2, (unsigned)ms->clip_m3,
              m12_mode, (double)ms->m12_rho, (double)ms->erle_lin_db,
              (unsigned)ms->dtd_triggers, (unsigned)ms->dtd_false,
              (unsigned)ms->preduck_count, (unsigned)ms->srvduck_count,
              (unsigned)ms->aec_diverge,
              (double)ms->res_mean_gain_db, (double)ms->res_echo_est_dbfs, (double)ms->res_out_dbfs,
              (unsigned)ms->res_near_ms, (unsigned)ms->res_far_ms,
              (unsigned)ms->ul_open_far_only_ms,
              (unsigned long long)ul_drop, (unsigned)ul_gap,
              (unsigned)vad_spk_hits, (unsigned)vad_spk_frames,
              (unsigned)dk_trig, (unsigned)dk_rej, (unsigned)dk_to, (unsigned)dk_stop,
              (unsigned)sent_tot, (unsigned)avg_tx, (unsigned)ws->max_tx_ms,
              (unsigned)ws->max_q_depth, (unsigned)ws->rejected_queue_full,
              (unsigned)ws->dropped_audio_stale,
              (unsigned)(ws->failed_audio + ws->failed_control));
#ifdef ESP_PLATFORM
    orb_diag_log_task_cpu(tag ? tag : "moss");
#endif
}

static void worker_stop_session(uint32_t ui_gen, bool push_idle)
{
    uint32_t gen = ui_gen ? ui_gen : s_ml.active_gen;
    if (ui_gen != 0) {
        /* Advance active_gen BEFORE svc_live_disconnect() so any synchronous DISCONNECTED
         * callback stamps the new session_gen instead of the already-superseded generation. */
        s_ml.active_gen = ui_gen;
    }
    s_ml.session_active = false;
    s_ml.barge_in_flag  = true;

    if (s_ml.mic_started) {
        orb_audio_mic_stop();
        s_ml.mic_started = false;
    }
#if defined(ESP_PLATFORM) || !defined(ORB_MOSS_LIVE_TESTING)
    if (push_idle || s_ml.shutdown_req) {
        /* Leaving MOSS: release persistent linear AEC PSRAM; session restarts keep it warm */
        orb_audio_aec_release();
    }
#endif
    if (s_ml.rt_ps_held) {
        orb_net_set_realtime_ps(false);
        s_ml.rt_ps_held = false;
    }
    uplink_clear();

    bool had_live = (s_ml.live != NULL);
    if (s_ml.live) {
        emit_moss_diag_snapshot("stop", true);
        MOSS_LOGI("t=+%ums disconnecting MOSS Live (close 1000)", session_rel_ms());
        svc_live_disconnect(s_ml.live);
        svc_live_destroy(s_ml.live);
        s_ml.live = NULL;
    }

    /* Reclaim ~598 KiB PSRAM session buffers (512 KiB downlink + 32 KiB uplink + queues)
     * once mic & WS threads have fully stopped, preserving PSRAM for Frame imagegen. */
    free_session_buffers();

    /* Atomically advance single cutoff conn_gen, flush playback, reset align/run state,
     * and schedule explicit subtitle CLEAR (under new session_gen & conn_gen) when stopping
     * an active session while UI page may remain visible (sleep / idle auto-disconnect). */
    lock_play();
    uint32_t cgen = ++s_ml.conn_gen;
    if (cgen == 0) cgen = ++s_ml.conn_gen;
    if (gen != 0) s_ml.pub_gen = gen;
    uint64_t snap = orb_audio_play_flush();
    s_ml.enqueued_samples = snap;
    s_ml.run_start_sample = snap;
    s_ml.run_recv_samples = 0;
    s_ml.align_last_recv_ms = 0;
    s_ml.align_done_logged = false;
    s_ml.active_run_seq = 0;
    if (s_ml.scratch) {
        orb_moss_align_reset(&s_ml.scratch->align);
        sub_pub_schedule_clear_locked(push_idle);
    }
    reset_run_tracking_locked();
    unlock_play();

    moss_emo_summary_t last_round;
    bool had_last = false;
    moss_emo_stats_t est;

    lock_cmd();
    had_last = settle_emo_round_locked(&last_round);
    est = s_ml.emo_stats;
    memset(&s_ml.emo_stats, 0, sizeof(s_ml.emo_stats));
    s_ml.emo_round_seq    = 0;
    s_ml.last_applied_emo = ORB_MOSS_EMO_NEUTRAL;
    moss_reset_rejection_state_locked();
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

    if (push_idle && !s_ml.shutdown_req) {
        flush_bot_subtitle_publish();
        post_ui_user_speaking(gen, cgen, false);
        post_ui_level(gen, cgen, 0.0f, 0.0f);
        post_ui_state(gen, cgen, ORB_MOSS_STATE_IDLE);
    }
}

static void worker_start_session(uint32_t gen, const char *api_key, const char *key_src, bool muted)
{
    worker_stop_session(0, false);

    uint32_t cgen = get_conn_gen();
    if (!api_key || api_key[0] == '\0') {
        MOSS_LOGW("MOSS API key missing; entering ERROR");
        post_ui_state(gen, cgen, ORB_MOSS_STATE_ERROR);
        return;
    }

    if (!ensure_scratch()) {
        MOSS_LOGW("PSRAM allocation failed for MOSS Live scratch");
        post_ui_state(gen, cgen, ORB_MOSS_STATE_ERROR);
        return;
    }

    s_ml.uplink_ring    = (uint8_t *)orb_net_malloc(MOSS_UPLINK_RING_BYTES);
    s_ml.downlink_stage = (uint8_t *)orb_net_malloc(MOSS_DOWNLINK_STAGE_BYTES);
    s_ml.chunk_q        = (moss_play_chunk_t *)orb_net_calloc(MOSS_CHUNK_Q_CAP, sizeof(moss_play_chunk_t));
    s_ml.ack_q          = (moss_ack_item_t *)orb_net_calloc(MOSS_ACK_Q_CAP, sizeof(moss_ack_item_t));
    if (!s_ml.uplink_ring || !s_ml.downlink_stage || !s_ml.chunk_q || !s_ml.ack_q) {
        MOSS_LOGW("PSRAM allocation failed for MOSS Live buffers");
        free_session_buffers();
        post_ui_state(gen, cgen, ORB_MOSS_STATE_ERROR);
        return;
    }

    s_ml.active_gen    = gen;
    s_ml.session_t0_ms = orb_net_now_ms();
    s_ml.barge_in_flag = false;
    if (!s_ml.rt_ps_held) {
        orb_net_set_realtime_ps(true);
        s_ml.rt_ps_held = true;
    }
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
    s_ml.pub_gen = gen;
    cgen = ++s_ml.conn_gen;
    if (cgen == 0) cgen = ++s_ml.conn_gen;
    s_ml.stage_head  = 0;
    s_ml.stage_tail  = 0;
    s_ml.stage_count = 0;
    if (s_ml.scratch) {
        s_ml.scratch->diag_last_log_ms  = orb_net_now_ms();
        s_ml.scratch->diag_last_rx_ms   = 0;
        memset(s_ml.scratch->diag_rx_hist, 0, sizeof(s_ml.scratch->diag_rx_hist));
        s_ml.scratch->diag_rx_max_dt_ms = 0;
        s_ml.scratch->diag_rx_chunks    = 0;
        s_ml.scratch->diag_rx_peak      = 0;
        s_ml.scratch->diag_rx_sq_sum    = 0.0;
        s_ml.scratch->diag_rx_samples   = 0;
        s_ml.scratch->diag_vad_spk_frames = 0;
        s_ml.scratch->diag_vad_spk_hits   = 0;
    }
    orb_audio_play_set_stream_active(false);
    if (s_ml.scratch) {
        orb_audio_play_get_stats(&s_ml.scratch->diag_play_stats, true);
        orb_audio_mic_get_stats(&s_ml.scratch->diag_mic_stats, true);
    }
    uint64_t snap = orb_audio_play_flush();
    s_ml.q_head = 0;
    s_ml.q_tail = 0;
    s_ml.ack_head = 0;
    s_ml.ack_tail = 0;
    s_ml.ack_count = 0;
    s_ml.ack_dropped = 0;
    s_ml.enqueued_samples = snap;
    s_ml.run_start_sample = snap;
    s_ml.run_recv_samples = 0;
    s_ml.align_last_recv_ms = 0;
    s_ml.align_done_logged = false;
    s_ml.active_run_seq = 0;
    if (s_ml.scratch) {
        orb_moss_align_reset(&s_ml.scratch->align);
        sub_pub_schedule_clear_locked(true);
    }
    reset_run_tracking_locked();
    unlock_play();
    s_ml.last_align_push_ms = 0;
    s_ml.last_align_log_ms  = 0;

    lock_cmd();
    moss_reset_rejection_state_locked();
    s_ml.pending_user_text[0] = '\0';
    memset(&s_ml.stats, 0, sizeof(s_ml.stats));
    s_ml.stats.session_active = true;
    s_ml.stats.ui_state = ORB_MOSS_STATE_CONNECTING;
    unlock_cmd();

    flush_bot_subtitle_publish();
    post_ui_state(gen, cgen, ORB_MOSS_STATE_CONNECTING);

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.api_key                  = api_key;
    cfg.auto_reconnect           = true;
    cfg.mic_enabled_on_open      = !muted;
    cfg.connect_timeout_ms       = 10000;
    cfg.ping_interval_ms         = SVC_LIVE_DEFAULT_PING_MS;
    cfg.reply_watchdog_ms        = SVC_LIVE_DEFAULT_WATCHDOG_MS;
    cfg.cbs.on_state             = on_live_state;
    cfg.cbs.on_audio_started     = on_live_audio_started;
    cfg.cbs.on_audio_chunk       = on_live_audio_chunk;
    cfg.cbs.on_audio_done        = on_live_audio_done;
    cfg.cbs.on_audio_stop        = on_live_audio_stop;
    cfg.cbs.on_interrupted       = on_live_interrupted;
    cfg.cbs.on_transcript_ex     = on_live_transcript_ex;
    cfg.cbs.on_input_completed   = on_live_input_completed;
    cfg.cbs.on_response_ended    = on_live_response_ended;
    cfg.cbs.on_emotion           = on_live_emotion;
    cfg.cbs.on_watchdog_timeout  = on_live_watchdog_timeout;
    cfg.cbs.on_error             = on_live_error;
    cfg.cbs.on_input_speech      = on_live_input_speech;
    cfg.cbs.on_transcript_revised = on_live_transcript_revised;
    cfg.cbs.on_raw_event         = on_live_raw_event;
    cfg.user_data = &s_ml;

    MOSS_LOGI("connecting MOSS Live url=%s key=%s(%s)",
              SVC_LIVE_DEFAULT_URL,
              (api_key && api_key[0]) ? "present" : "missing",
              key_src ? key_src : "nvs");
    s_ml.live = svc_live_create(&cfg);
    if (!s_ml.live || svc_live_connect(s_ml.live) != ORB_NET_OK) {
        MOSS_LOGW("svc_live_connect failed");
        worker_stop_session(0, false);
        post_ui_state(gen, get_conn_gen(), ORB_MOSS_STATE_ERROR);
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

    MOSS_LOGI("t=+0ms session started (gen=%u, conn_gen=%u, mic=%d, muted=%d)",
              (unsigned)gen, (unsigned)cgen, s_ml.mic_started ? 1 : 0, muted ? 1 : 0);
}

static void worker_handle_user_interrupt(void)
{
    if (!s_ml.session_active || !s_ml.live) return;

    char run_id[80] = {0};
    char turn_id[80] = {0};
    /* User tap on face: immediately stop local playback & enqueue pre-stop chunk ACKs
     * followed by playback.stopped into the single bounded ACK queue. */
    size_t frozen_chars = 0;
    uint32_t played_ms = flush_playback_and_enqueue_acks(NULL, NULL, true,
                                                         run_id, sizeof(run_id),
                                                         turn_id, sizeof(turn_id),
                                                         &frozen_chars);

    uint32_t cgen = get_conn_gen();
    lock_cmd();
    s_ml.speech_barge_in_accepted    = true;
    s_ml.user_speech_during_speaking = false;
    s_ml.rejected_anon_pending = 0;
    s_ml.stats.barge_in_stops++;
    if (s_ml.emo_round.active &&
        (!run_id[0] || !s_ml.emo_round.run_id[0] ||
         strcmp(s_ml.emo_round.run_id, run_id) == 0)) {
        s_ml.emo_round.interrupted = true;
    }
    unlock_cmd();

    /* Transmit queued pre-stop chunk completions + playback.stopped immediately
     * (any item hitting WS backpressure remains at the head of ack_q for retry). */
    drain_ack_queue();

    lock_play();
    uint32_t rem_acks = s_ml.ack_count;
    unlock_play();
    MOSS_LOGI("t=+%ums user-tap interrupt -> playback.stopped (%s) run=%.12s turn=%s played_ms=%u frozen_chars=%zu",
              session_rel_ms(), rem_acks ? "queued_retry" : "sent",
              run_id, turn_id, (unsigned)played_ms, frozen_chars);

    flush_bot_subtitle_publish();
    post_ui_user_speaking(s_ml.active_gen, cgen, false);
    post_ui_level(s_ml.active_gen, cgen, orb_live_rms_to_level(orb_audio_mic_get_rms()), 0.0f);
    post_ui_state(s_ml.active_gen, cgen, ORB_MOSS_STATE_LISTENING);
}

static void tick_align_progress(uint64_t now_ms)
{
    if (!ensure_scratch()) return;

    uint32_t dt_ms = (s_ml.last_align_push_ms > 0 && now_ms >= s_ml.last_align_push_ms)
                     ? (uint32_t)(now_ms - s_ml.last_align_push_ms)
                     : MOSS_ALIGN_PUSH_INTERVAL_MS;
    if (dt_ms < MOSS_ALIGN_PUSH_INTERVAL_MS) {
        return;
    }
    if (dt_ms > 500U) dt_ms = 500U;
    s_ml.last_align_push_ms = now_ms;

    uint64_t played_now = orb_audio_play_get_played_samples();
    bool     do_log     = false;
    uint32_t run_played_ms = 0;
    uint32_t recv_ms       = 0;
    size_t   spoken        = 0;
    size_t   total_chars   = 0;
    float    rate_wps      = ORB_MOSS_ALIGN_DEFAULT_RATE_WPS;
    bool     audio_done    = false;

    lock_play();
    expire_staged_text_if_stale_locked(now_ms);
    orb_moss_align_t *al = &s_ml.scratch->align;
    if (al->active && !al->frozen && al->audio_started) {
        uint64_t run_samples = (played_now > s_ml.run_start_sample)
                               ? (played_now - s_ml.run_start_sample) : 0ULL;
        run_played_ms = (uint32_t)((run_samples * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
        spoken        = orb_moss_align_update(al, run_played_ms, dt_ms);
        total_chars   = al->char_count;
        recv_ms       = al->recv_audio_ms;
        rate_wps      = orb_moss_align_get_rate_wps(al);
        audio_done    = al->audio_done;

        if (total_chars > 0) {
            snprintf(s_ml.scratch->worker_align_run_id,
                     sizeof(s_ml.scratch->worker_align_run_id),
                     "%s", al->run_id);

            sub_pub_set_progress_locked(spoken);

            bool finished = (audio_done && al->text_done && spoken >= total_chars);
            if (finished && !s_ml.align_done_logged) {
                s_ml.align_done_logged = true;
                do_log = true;
                s_ml.last_align_log_ms = now_ms;
            } else if (!finished &&
                       (s_ml.last_align_log_ms == 0 ||
                        (now_ms >= s_ml.last_align_log_ms &&
                         now_ms - s_ml.last_align_log_ms >= MOSS_ALIGN_LOG_INTERVAL_MS))) {
                s_ml.last_align_log_ms = now_ms;
                do_log = true;
            }
        }
    }
    unlock_play();

    /* Flush any pending START/TEXT/FREEZE/PROGRESS/CLEAR (auto-retries prior LVGL lock/OOM failures) */
    flush_bot_subtitle_publish();

    if (do_log) {
        MOSS_LOGI("t=+%ums align run=%.12s played=%ums recv=%ums spoken=%zu/%zu rate=%.2f done=%d",
                  session_rel_ms(), s_ml.scratch->worker_align_run_id,
                  (unsigned)run_played_ms, (unsigned)recv_ms,
                  spoken, total_chars, (double)rate_wps, audio_done ? 1 : 0);
    }
}

static void drain_uplink_frames(bool muted)
{
    if (!s_ml.session_active || !s_ml.live || !ensure_scratch()) return;
    uint8_t *uplink_frame = s_ml.scratch->uplink_frame;
    svc_live_state_t lst = svc_live_get_state(s_ml.live);
    if (!muted && (lst == SVC_LIVE_STATE_READY || lst == SVC_LIVE_STATE_SPEAKING)) {
        uint32_t burst = 0;
        while (burst < MOSS_UPLINK_MAX_BURST && uplink_pop_frame(uplink_frame)) {
            int rc = svc_live_send_pcm(s_ml.live, uplink_frame, MOSS_UPLINK_FRAME_BYTES);
            uplink_note_sent(lst, MOSS_UPLINK_FRAME_BYTES, rc == ORB_NET_OK);
            burst++;
            if (rc != ORB_NET_OK) break;
        }
    } else {
        uplink_clear();
    }
}

static void moss_worker_loop(void)
{
    (void)ensure_scratch();

    while (true) {
        bool do_shutdown = false;
        bool do_start    = false;
        bool do_stop     = false;
        bool do_intr     = false;
        bool do_mute     = false;
        bool muted       = false;
        uint32_t gen     = 0;

        char *key_copy = ensure_scratch() ? s_ml.scratch->worker_key_copy : NULL;
        if (key_copy) key_copy[0] = '\0';

        const char *key_src = "nvs";
        lock_cmd();
        do_shutdown = s_ml.shutdown_req;
        do_start    = s_ml.start_req;
        do_stop     = s_ml.stop_req;
        do_intr     = s_ml.interrupt_req;
        do_mute     = s_ml.mic_mute_dirty;
        muted       = s_ml.mic_muted;
        gen         = s_ml.session_gen;
        if (do_start && key_copy) {
            snprintf(key_copy, sizeof(s_ml.scratch->worker_key_copy), "%s", s_ml.api_key);
            key_src = s_ml.api_key_src ? s_ml.api_key_src : "nvs";
        }
        s_ml.start_req      = false;
        s_ml.stop_req       = false;
        s_ml.interrupt_req  = false;
        s_ml.mic_mute_dirty = false;
        unlock_cmd();

        if (do_shutdown) {
            worker_stop_session(0, false);
            if (key_copy) memset(key_copy, 0, sizeof(s_ml.scratch->worker_key_copy));
            break;
        }
        if (do_stop) {
            worker_stop_session(gen, true);
        }
        if (do_start) {
            worker_start_session(gen, key_copy ? key_copy : "", key_src, muted);
            if (key_copy) memset(key_copy, 0, sizeof(s_ml.scratch->worker_key_copy));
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

            svc_live_state_t lst = svc_live_get_state(s_ml.live);
            bool live_ready = (lst == SVC_LIVE_STATE_READY || lst == SVC_LIVE_STATE_SPEAKING);

            if (live_ready) {
                /* Drain 40 ms PCM uplink frames BEFORE downlink work (non-blocking priority) */
                drain_uplink_frames(muted);

                /* Drain PSRAM downlink staging ring into playback ring, then bounded ACKs */
                drain_downlink_stage();
                collect_completed_chunks_to_ack_q();
                drain_ack_queue();

                /* Drain again AFTER downlink work so ACKs never delay newly arrived mic frames */
                drain_uplink_frames(muted);

                /* Check 600 ms emotion fallback timer & 2.5 s local-duck timeout */
                uint64_t now_tick = orb_net_now_ms();
                tick_local_duck(now_tick);
                run_emotion_fallback_if_due(now_tick, false, false);

                /* Advance speech-to-subtitle alignment and push progress every ~50 ms */
                tick_align_progress(now_tick);
            } else {
                /* Never drain stale downlink audio or ACKs while disconnected/reconnecting;
                 * still retry any pending UI CLEAR so disconnect cleanup always recovers. */
                uplink_clear();
                flush_bot_subtitle_publish();
            }

            /* Low-rate 5 s MOSS telemetry (RSSI/PS, WS RX hist, playback buf/underrun, uplink, CPU) */
            uint64_t now = orb_net_now_ms();
            if (s_ml.scratch && (now - s_ml.scratch->diag_last_log_ms) >= 5000ULL) {
                s_ml.scratch->diag_last_log_ms = now;
                emit_moss_diag_snapshot("5s", true);
            }

            /* ~25 Hz audio level updates to face mouth & outer listening ring */
            if (now - s_ml.last_level_push_ms >= 40) {
                s_ml.last_level_push_ms = now;
                float mic_lvl = (muted || !live_ready) ? 0.0f
                              : orb_live_rms_to_level(orb_audio_mic_get_rms());
                float spk_lvl = live_ready ? orb_live_rms_to_level(orb_audio_play_get_rms()) : 0.0f;
                post_ui_level(s_ml.active_gen, get_conn_gen(), mic_lvl, spk_lvl);
            }

            wait_worker_ms(10);
        } else {
            /* Retry any pending stop-clear if LVGL lock/async was momentarily busy */
            if (!s_ml.shutdown_req) {
                flush_bot_subtitle_publish();
            }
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
    if (!s_ml.fb_mu)     s_ml.fb_mu     = xSemaphoreCreateMutex();
    if (!s_ml.wake_sem)  s_ml.wake_sem  = xSemaphoreCreateBinary();
    if (!s_ml.cmd_mu || !s_ml.uplink_mu || !s_ml.play_mu || !s_ml.fb_mu || !s_ml.wake_sem) {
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
        pthread_mutex_init(&s_ml.fb_mu, NULL);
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
    const char *key_src = "nvs";
    (void)svc_live_resolve_api_key(key_buf, sizeof(key_buf), &key_src);

    lock_cmd();
    s_ml.session_gen++;
    snprintf(s_ml.api_key, sizeof(s_ml.api_key), "%s", key_buf);
    s_ml.api_key_src   = key_src;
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

#ifndef ESP_PLATFORM
static void save_sub_monotone_locked(const moss_sub_snapshot_t *p)
{
    if (p->pub_ver > s_sub_monotone.pub_ver) {
        s_sub_monotone.pub_ver = p->pub_ver;
    }
    if (p->clear_seq > s_sub_monotone.clear_seq) {
        s_sub_monotone.clear_seq = p->clear_seq;
    }
    if (p->user_rev > s_sub_monotone.user_rev) {
        s_sub_monotone.user_rev = p->user_rev;
    }
    if (p->bot_text_rev > s_sub_monotone.bot_text_rev) {
        s_sub_monotone.bot_text_rev = p->bot_text_rev;
    }
    if (p->bot_progress_rev > s_sub_monotone.bot_progress_rev) {
        s_sub_monotone.bot_progress_rev = p->bot_progress_rev;
    }
    if (p->bot_freeze_rev > s_sub_monotone.bot_freeze_rev) {
        s_sub_monotone.bot_freeze_rev = p->bot_freeze_rev;
    }
}
#endif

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

    free_session_buffers();
    lock_play();
    if (s_ml.scratch) {
        save_sub_monotone_locked(&s_ml.scratch->sub_state);
        orb_net_free(s_ml.scratch);
        s_ml.scratch = NULL;
    }
    unlock_play();
#else
    moss_live_stop(NULL);
#endif
}

#ifdef ORB_MOSS_LIVE_TESTING
void orb_moss_live_test_reset(void)
{
    free_session_buffers();
    orb_net_free(s_ml.scratch);
    memset(&s_ml, 0, sizeof(s_ml));
#ifndef ESP_PLATFORM
    memset(&s_sub_monotone, 0, sizeof(s_sub_monotone));
#endif
    s_ml.active_gen     = 1;
    s_ml.pub_gen        = 1;
    s_ml.session_gen    = 1;
    s_ml.conn_gen       = 1;
    s_ml.session_active = true;
    s_ml.cur_live_state = (int)SVC_LIVE_STATE_READY;
    s_ml.session_t0_ms  = orb_net_now_ms();
    s_ml.downlink_stage = (uint8_t *)orb_net_malloc(MOSS_DOWNLINK_STAGE_BYTES);
    s_ml.chunk_q        = (moss_play_chunk_t *)orb_net_calloc(MOSS_CHUNK_Q_CAP, sizeof(moss_play_chunk_t));
    s_ml.ack_q          = (moss_ack_item_t *)orb_net_calloc(MOSS_ACK_Q_CAP, sizeof(moss_ack_item_t));
    (void)ensure_scratch();
}

void orb_moss_live_test_set_live(svc_live_t *live_handle)
{
    s_ml.live = live_handle;
}

void orb_moss_live_test_inject_audio_started(const char *run_id, const char *turn_id,
                                            const char *kind)
{
    on_live_audio_started(run_id, turn_id, kind, &s_ml);
}

void orb_moss_live_test_inject_audio_chunk(const char *run_id, const char *turn_id,
                                           const char *chunk_id, const int16_t *pcm,
                                           size_t samples)
{
    svc_live_audio_chunk_t c;
    memset(&c, 0, sizeof(c));
    snprintf(c.run_id, sizeof(c.run_id), "%s", run_id ? run_id : "");
    snprintf(c.turn_id, sizeof(c.turn_id), "%s", turn_id ? turn_id : "");
    snprintf(c.chunk_id, sizeof(c.chunk_id), "%s", chunk_id ? chunk_id : "");
    c.sample_rate = ORB_AUDIO_SAMPLE_RATE;
    c.channels    = 1;
    c.pcm         = (const uint8_t *)pcm;
    c.pcm_len     = samples * sizeof(int16_t);
    c.duration_ms = (uint32_t)((samples * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
    on_live_audio_chunk(&c, &s_ml);
}

void orb_moss_live_test_inject_transcript(svc_live_role_t role, const char *text,
                                          bool is_final)
{
    on_live_transcript_ex(role, text, text, "", "", is_final, false, &s_ml);
}

void orb_moss_live_test_inject_transcript_ex(svc_live_role_t role, const char *text,
                                             const char *turn_id, bool is_final,
                                             bool rejected)
{
    on_live_transcript_ex(role, text, text, "", turn_id ? turn_id : "", is_final, rejected, &s_ml);
}

void orb_moss_live_test_inject_output_transcript(const char *run_id, const char *turn_id,
                                                 const char *text, bool is_final)
{
    on_live_transcript_ex(SVC_LIVE_ROLE_BOT, text, text,
                          run_id ? run_id : "", turn_id ? turn_id : "",
                          is_final, false, &s_ml);
}

void orb_moss_live_test_inject_response_ended(const char *run_id, const char *turn_id,
                                              const char *status)
{
    on_live_response_ended(run_id, turn_id, status, &s_ml);
}

void orb_moss_live_test_inject_audio_done(const char *run_id, const char *turn_id)
{
    on_live_audio_done(run_id, turn_id, &s_ml);
}

void orb_moss_live_test_tick_align(uint64_t now_ms)
{
    tick_align_progress(now_ms);
}

size_t orb_moss_live_test_align_char_count(void)
{
    return s_ml.scratch ? s_ml.scratch->align.char_count : 0U;
}

bool orb_moss_live_test_align_active(void)
{
    return s_ml.scratch ? s_ml.scratch->align.active : false;
}

bool orb_moss_live_test_staged_valid(void)
{
    return s_ml.scratch ? s_ml.scratch->staged_text.valid : false;
}

float orb_moss_live_test_align_rate_wps(void)
{
    return s_ml.scratch ? orb_moss_align_get_rate_wps(&s_ml.scratch->align)
                        : ORB_MOSS_ALIGN_DEFAULT_RATE_WPS;
}

uint32_t orb_moss_live_test_align_recv_ms(void)
{
    return s_ml.scratch ? s_ml.scratch->align.recv_audio_ms : 0U;
}

bool orb_moss_live_test_align_audio_dropped(void)
{
    return s_ml.scratch ? s_ml.scratch->align.audio_dropped : false;
}

void orb_moss_live_test_inject_emotion(const char *emo_str, float intensity)
{
    on_live_emotion(svc_live_parse_emotion(emo_str), emo_str, intensity, &s_ml);
}

void orb_moss_live_test_inject_audio_stop(const char *run_id, const char *turn_id)
{
    (void)on_live_audio_stop(run_id, turn_id, "barge-in", &s_ml);
}

int32_t orb_moss_live_test_inject_audio_stop_rc(const char *run_id, const char *turn_id)
{
    return on_live_audio_stop(run_id, turn_id, "barge-in", &s_ml);
}

void orb_moss_live_test_user_tap_interrupt(void)
{
    worker_handle_user_interrupt();
}

void orb_moss_live_test_drain_playback_and_acks(void)
{
    svc_live_state_t lst = get_live_state_safe();
    if (lst == SVC_LIVE_STATE_READY || lst == SVC_LIVE_STATE_SPEAKING) {
        drain_downlink_stage();
        collect_completed_chunks_to_ack_q();
        drain_ack_queue();
    }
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

void orb_moss_live_test_inject_input_completed(const char *turn_id, const char *outcome,
                                               const char *run_id)
{
    on_live_input_completed(turn_id, outcome, run_id, &s_ml);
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

void orb_moss_live_test_inject_mic_frame_ex(const int16_t *pcm, size_t samples,
                                            bool vad_speech, float rms, bool aec_active)
{
    if (!s_ml.uplink_ring) {
        s_ml.uplink_ring = (uint8_t *)orb_net_malloc(MOSS_UPLINK_RING_BYTES);
    }
    orb_audio_mic_frame_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.pcm        = pcm;
    frame.samples    = samples;
    frame.rms        = rms;
    frame.vad_speech = vad_speech;
    frame.aec_active = aec_active;
    moss_mic_cb(&frame, &s_ml);
}

void orb_moss_live_test_tick_duck(uint64_t now_ms)
{
    tick_local_duck(now_ms);
}

void orb_moss_live_test_drain_uplink(void)
{
    drain_uplink_frames(false);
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

size_t orb_moss_live_test_stage_bytes(void)
{
    return s_ml.stage_count;
}

uint32_t orb_moss_live_test_pending_acks(void)
{
    return s_ml.ack_count;
}

const char *orb_moss_live_test_pending_user_text(void)
{
    return s_ml.pending_user_text;
}

uint32_t orb_moss_live_test_conn_gen(void)
{
    return s_ml.conn_gen;
}

uint64_t orb_moss_live_test_sub_pub_ver(void)
{
    return s_ml.scratch ? s_ml.scratch->sub_state.pub_ver : 0ULL;
}

uint64_t orb_moss_live_test_sub_applied_ver(void)
{
    return s_ml.scratch ? s_ml.scratch->sub_state.applied_ver : 0ULL;
}

void orb_moss_live_test_inject_stale_sub_snapshot(uint64_t stale_pub_ver, size_t stale_spoken_chars)
{
    if (!s_ml.scratch) return;
    /* Temporarily craft an older pub_ver snapshot and invoke moss_sub_async_cb directly
     * to verify LVGL consumer strictly rejects any pub_ver <= ui_sub.applied_pub_ver. */
    moss_sub_snapshot_t saved = s_ml.scratch->sub_state;
    moss_sub_snapshot_t *st = &s_ml.scratch->sub_state;
    st->pub_ver          = stale_pub_ver;
    st->bot_spoken_chars = stale_spoken_chars;
    st->bot_progress_rev++;
    moss_sub_async_cb(NULL);
    s_ml.scratch->sub_state = saved;
}

void orb_moss_live_test_set_disconnect_window_hook(void (*cb)(void))
{
    s_test_disconnect_window_cb = cb;
}

void orb_moss_live_test_flush_subtitles(void)
{
    flush_bot_subtitle_publish();
}

void orb_moss_live_test_explicit_stop(void)
{
    lock_cmd();
    uint32_t gen = ++s_ml.session_gen;
    unlock_cmd();
    worker_stop_session(gen, true);
}

void orb_moss_live_test_start_new_session_gen(void)
{
    lock_cmd();
    uint32_t gen = ++s_ml.session_gen;
    unlock_cmd();
    s_ml.active_gen = gen;
    s_ml.session_active = true;
    lock_play();
    s_ml.pub_gen = gen;
    uint32_t cgen = ++s_ml.conn_gen;
    if (cgen == 0) cgen = ++s_ml.conn_gen;
    (void)cgen;
    sub_pub_schedule_clear_locked(true);
    unlock_play();
    flush_bot_subtitle_publish();
}

void orb_moss_live_test_tick(uint64_t now_ms)
{
    run_emotion_fallback_if_due(now_ms, false, false);
}

void orb_moss_live_test_end_session(uint32_t *out_total, uint32_t *out_tool,
                                    uint32_t *out_fallback, uint32_t *out_kept,
                                    uint32_t *out_overridden)
{
    moss_emo_summary_t last_round;
    bool had_last = settle_emo_round_locked(&last_round);
    if (had_last) {
        log_settled_emo_round(&last_round);
    }
    if (out_total)      *out_total      = s_ml.emo_stats.rounds_total;
    if (out_tool)       *out_tool       = s_ml.emo_stats.rounds_tool;
    if (out_fallback)   *out_fallback   = s_ml.emo_stats.rounds_fallback;
    if (out_kept)       *out_kept       = s_ml.emo_stats.rounds_kept;
    if (out_overridden) *out_overridden = s_ml.emo_stats.fallback_overridden;
    worker_stop_session(0, false);
}
#endif
