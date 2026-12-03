#include "orb_platform_net.h"
#include "sim_platform.h"
#include "svc_asr_file.h"
#include "svc_asr_rt.h"
#include "svc_base64.h"
#include "svc_imagegen.h"
#include "svc_live.h"
#include "svc_llm.h"

#include "cJSON.h"
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* ---- Helpers: Read 16kHz mono s16le WAV ---- */

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint8_t *load_wav_pcm16(const char *path, size_t *out_len)
{
    *out_len = 0;
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 44) {
        fclose(fp);
        return NULL;
    }
    uint8_t *raw = (uint8_t *)malloc((size_t)sz);
    if (!raw) {
        fclose(fp);
        return NULL;
    }
    if (fread(raw, 1, (size_t)sz, fp) != (size_t)sz) {
        free(raw);
        fclose(fp);
        return NULL;
    }
    fclose(fp);

    if (memcmp(raw, "RIFF", 4) != 0 || memcmp(raw + 8, "WAVE", 4) != 0) {
        free(raw);
        return NULL;
    }

    size_t off = 12;
    while (off + 8 <= (size_t)sz) {
        uint32_t csz = read_le32(raw + off + 4);
        if (memcmp(raw + off, "data", 4) == 0) {
            size_t avail = (size_t)sz - (off + 8);
            size_t plen = csz < avail ? csz : avail;
            uint8_t *pcm = (uint8_t *)malloc(plen);
            if (pcm) {
                memcpy(pcm, raw + off + 8, plen);
                *out_len = plen;
            }
            free(raw);
            return pcm;
        }
        off += 8 + csz + (csz & 1);
    }
    free(raw);
    return NULL;
}

static bool file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void mkdir_p(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

/* ============================================================================
 * 1. MOSS Live Smoke Test (1 round + emotion tool + barge-in interruption)
 * ========================================================================== */

#define LIVE_Q_CAP 512

typedef struct {
    char     run_id[80];
    char     turn_id[32];
    char     chunk_id[32];
    uint32_t duration_ms;
    size_t   pcm_len;
} live_q_item_t;

typedef struct {
    pthread_mutex_t mu;
    svc_live_t     *live;
    uint64_t        t0_ms;

    svc_live_state_t state;
    uint64_t         ready_ms;
    bool             ready_seen;

    /* Turn 1 metrics */
    uint64_t t1_speech_end_ms;
    uint64_t t1_first_audio_ms;
    uint64_t t1_first_text_ms;
    uint64_t t1_emotion_ms;
    int      emotion_count;
    char     last_emotion[32];
    float    last_intensity;

    /* Run tracking */
    char     t1_run_id[80];
    bool     t1_audio_done;
    bool     t2_started;
    char     t2_run_id[80];
    bool     stop_observed;
    bool     interrupt_observed;
    bool     watchdog_fired;

    /* Downlink stats */
    uint32_t dl_chunks;
    size_t   dl_bytes;
    size_t   dl_min_bytes;
    size_t   dl_max_bytes;

    /* Simple FIFO for simulated playback ACK pacing */
    live_q_item_t q[LIVE_Q_CAP];
    int           q_head;
    int           q_tail;
    char          stopped_run[80];
    uint32_t      current_played_ms;

    char last_user_text[256];
    char last_bot_text[512];
} live_smoke_ctx_t;

static void live_on_state(svc_live_state_t st, void *ud)
{
    live_smoke_ctx_t *c = (live_smoke_ctx_t *)ud;
    pthread_mutex_lock(&c->mu);
    c->state = st;
    if (st == SVC_LIVE_STATE_READY && !c->ready_seen) {
        c->ready_seen = true;
        c->ready_ms = orb_net_now_ms() - c->t0_ms;
    }
    pthread_mutex_unlock(&c->mu);
}

static void live_on_audio_started(const char *run_id, const char *turn_id, const char *kind, void *ud)
{
    (void)turn_id;
    live_smoke_ctx_t *c = (live_smoke_ctx_t *)ud;
    pthread_mutex_lock(&c->mu);
    if (c->t1_speech_end_ms > 0 && c->t1_run_id[0] == '\0' && strcmp(kind, "speech") == 0) {
        snprintf(c->t1_run_id, sizeof(c->t1_run_id), "%s", run_id);
    } else if (c->t1_audio_done && !c->t2_started && strcmp(kind, "speech") == 0) {
        c->t2_started = true;
        snprintf(c->t2_run_id, sizeof(c->t2_run_id), "%s", run_id);
    }
    pthread_mutex_unlock(&c->mu);
}

static void live_on_audio_chunk(const svc_live_audio_chunk_t *chunk, void *ud)
{
    live_smoke_ctx_t *c = (live_smoke_ctx_t *)ud;
    uint64_t now = orb_net_now_ms();
    pthread_mutex_lock(&c->mu);
    c->dl_chunks++;
    c->dl_bytes += chunk->pcm_len;
    if (c->dl_min_bytes == 0 || chunk->pcm_len < c->dl_min_bytes) c->dl_min_bytes = chunk->pcm_len;
    if (chunk->pcm_len > c->dl_max_bytes) c->dl_max_bytes = chunk->pcm_len;

    if (c->t1_speech_end_ms > 0 && c->t1_first_audio_ms == 0 && now >= c->t1_speech_end_ms) {
        c->t1_first_audio_ms = now;
    }
    if (c->t1_speech_end_ms > 0 && c->t1_run_id[0] == '\0' && chunk->run_id[0]) {
        snprintf(c->t1_run_id, sizeof(c->t1_run_id), "%s", chunk->run_id);
    }

    int next = (c->q_tail + 1) % LIVE_Q_CAP;
    if (next != c->q_head) {
        live_q_item_t *it = &c->q[c->q_tail];
        snprintf(it->run_id, sizeof(it->run_id), "%s", chunk->run_id);
        snprintf(it->turn_id, sizeof(it->turn_id), "%s", chunk->turn_id);
        snprintf(it->chunk_id, sizeof(it->chunk_id), "%s", chunk->chunk_id);
        it->duration_ms = chunk->duration_ms;
        it->pcm_len = chunk->pcm_len;
        c->q_tail = next;
    }
    pthread_mutex_unlock(&c->mu);
}

static void live_on_audio_done(const char *run_id, const char *turn_id, void *ud)
{
    (void)turn_id;
    live_smoke_ctx_t *c = (live_smoke_ctx_t *)ud;
    pthread_mutex_lock(&c->mu);
    if (c->t1_run_id[0] && strcmp(run_id, c->t1_run_id) == 0) {
        c->t1_audio_done = true;
    }
    pthread_mutex_unlock(&c->mu);
}

static int32_t live_on_audio_stop(const char *run_id, const char *turn_id, const char *reason, void *ud)
{
    (void)turn_id;
    live_smoke_ctx_t *c = (live_smoke_ctx_t *)ud;
    pthread_mutex_lock(&c->mu);
    c->stop_observed = true;
    snprintf(c->stopped_run, sizeof(c->stopped_run), "%s", run_id);
    int32_t played = (int32_t)c->current_played_ms;
    /* Drop queued chunks for stopped run */
    c->q_head = c->q_tail = 0;
    pthread_mutex_unlock(&c->mu);
    printf("  [live] audio.stop received (reason=%s, reporting played_ms=%d)\n", reason, played);
    return played;
}

static void live_on_interrupted(const char *run_id, const char *turn_id,
                                const char *reason, const char *partial_text, void *ud)
{
    (void)run_id; (void)turn_id;
    live_smoke_ctx_t *c = (live_smoke_ctx_t *)ud;
    pthread_mutex_lock(&c->mu);
    c->interrupt_observed = true;
    pthread_mutex_unlock(&c->mu);
    printf("  [live] response.interrupted (reason=%s, text=\"%s\")\n", reason, partial_text);
}

static void live_on_transcript(svc_live_role_t role, const char *text,
                               const char *stable_text, bool is_final, void *ud)
{
    (void)stable_text;
    live_smoke_ctx_t *c = (live_smoke_ctx_t *)ud;
    uint64_t now = orb_net_now_ms();
    pthread_mutex_lock(&c->mu);
    if (role == SVC_LIVE_ROLE_USER) {
        snprintf(c->last_user_text, sizeof(c->last_user_text), "%s", text);
    } else {
        if (c->t1_speech_end_ms > 0 && c->t1_first_text_ms == 0 && now >= c->t1_speech_end_ms) {
            c->t1_first_text_ms = now;
        }
        snprintf(c->last_bot_text, sizeof(c->last_bot_text), "%s", text);
    }
    pthread_mutex_unlock(&c->mu);
    if (is_final) {
        printf("  [live] %s final: %s\n", role == SVC_LIVE_ROLE_USER ? "USER" : "BOT", text);
    }
}

static void live_on_emotion(svc_live_emotion_t emo, const char *emo_str, float intensity, void *ud)
{
    (void)emo;
    live_smoke_ctx_t *c = (live_smoke_ctx_t *)ud;
    uint64_t now = orb_net_now_ms();
    pthread_mutex_lock(&c->mu);
    c->emotion_count++;
    snprintf(c->last_emotion, sizeof(c->last_emotion), "%s", emo_str);
    c->last_intensity = intensity;
    if (c->t1_speech_end_ms > 0 && c->t1_emotion_ms == 0 && now >= c->t1_speech_end_ms) {
        c->t1_emotion_ms = now;
    }
    pthread_mutex_unlock(&c->mu);
    printf("  [live] set_emotion -> %s (intensity=%.2f)\n", emo_str, (double)intensity);
}

static void live_on_watchdog(void *ud)
{
    live_smoke_ctx_t *c = (live_smoke_ctx_t *)ud;
    pthread_mutex_lock(&c->mu);
    c->watchdog_fired = true;
    pthread_mutex_unlock(&c->mu);
    printf("  [live] 10s reply watchdog triggered cleanly (post-barge-in silent guard)\n");
}

static void live_on_error(const char *code, const char *msg, void *ud)
{
    (void)ud;
    fprintf(stderr, "  [live] error: %s: %s\n", code, msg);
}

static void live_drain_playback_step(live_smoke_ctx_t *c, uint32_t dt_ms)
{
    live_q_item_t done_item;
    bool emit_ack = false;

    pthread_mutex_lock(&c->mu);
    if (c->q_head != c->q_tail) {
        live_q_item_t *head = &c->q[c->q_head];
        c->current_played_ms += dt_ms;
        if (c->current_played_ms >= head->duration_ms) {
            done_item = *head;
            c->q_head = (c->q_head + 1) % LIVE_Q_CAP;
            c->current_played_ms = 0;
            if (c->stopped_run[0] == '\0' || strcmp(done_item.run_id, c->stopped_run) != 0) {
                emit_ack = true;
            }
        }
    }
    pthread_mutex_unlock(&c->mu);

    if (emit_ack) {
        svc_live_chunk_played(c->live, done_item.run_id, done_item.turn_id, done_item.chunk_id);
    }
}

static void live_stream_pcm_realtime(live_smoke_ctx_t *c, const uint8_t *pcm, size_t len)
{
    const size_t chunk_bytes = 1280; /* 40ms @ 16kHz mono s16le */
    uint8_t padded[1280];
    for (size_t off = 0; off < len; off += chunk_bytes) {
        size_t take = (len - off >= chunk_bytes) ? chunk_bytes : (len - off);
        memset(padded, 0, sizeof(padded));
        memcpy(padded, pcm + off, take);
        svc_live_send_pcm(c->live, padded, chunk_bytes);
        orb_net_sleep_ms(40);
        live_drain_playback_step(c, 40);
        svc_live_poll(c->live);
    }
}

static cJSON *run_live_smoke(const char *audio_dir)
{
    printf("\n=== [1/5] MOSS Live Smoke Test ===\n");
    char q_path[512], i_path[512];
    snprintf(q_path, sizeof(q_path), "%s/question.wav", audio_dir);
    snprintf(i_path, sizeof(i_path), "%s/interrupt.wav", audio_dir);

    size_t q_len = 0, i_len = 0;
    uint8_t *q_pcm = load_wav_pcm16(q_path, &q_len);
    uint8_t *i_pcm = load_wav_pcm16(i_path, &i_len);
    cJSON *res = cJSON_CreateObject();
    if (!q_pcm || !i_pcm) {
        fprintf(stderr, "  [live] Missing WAV files in %s\n", audio_dir);
        cJSON_AddBoolToObject(res, "ok", 0);
        cJSON_AddStringToObject(res, "error", "missing audio files");
        free(q_pcm);
        free(i_pcm);
        return res;
    }

    live_smoke_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    pthread_mutex_init(&ctx.mu, NULL);
    ctx.t0_ms = orb_net_now_ms();

    svc_live_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.auto_reconnect = false;
    cfg.mic_enabled_on_open = true;
    cfg.connect_timeout_ms = 15000;
    cfg.ping_interval_ms = 15000;
    cfg.reply_watchdog_ms = 10000;
    cfg.cbs.on_state = live_on_state;
    cfg.cbs.on_audio_started = live_on_audio_started;
    cfg.cbs.on_audio_chunk = live_on_audio_chunk;
    cfg.cbs.on_audio_done = live_on_audio_done;
    cfg.cbs.on_audio_stop = live_on_audio_stop;
    cfg.cbs.on_interrupted = live_on_interrupted;
    cfg.cbs.on_transcript = live_on_transcript;
    cfg.cbs.on_emotion = live_on_emotion;
    cfg.cbs.on_watchdog_timeout = live_on_watchdog;
    cfg.cbs.on_error = live_on_error;
    cfg.user_data = &ctx;

    ctx.live = svc_live_create(&cfg);
    svc_live_connect(ctx.live);

    /* Wait for handshake ready (max 15s) */
    uint64_t deadline = orb_net_now_ms() + 15000;
    while (orb_net_now_ms() < deadline) {
        pthread_mutex_lock(&ctx.mu);
        bool ready = ctx.ready_seen;
        pthread_mutex_unlock(&ctx.mu);
        if (ready) break;
        svc_live_poll(ctx.live);
        orb_net_sleep_ms(20);
    }

    if (!ctx.ready_seen) {
        fprintf(stderr, "  [live] Handshake timed out\n");
        svc_live_destroy(ctx.live);
        pthread_mutex_destroy(&ctx.mu);
        free(q_pcm);
        free(i_pcm);
        cJSON_AddBoolToObject(res, "ok", 0);
        cJSON_AddStringToObject(res, "error", "handshake timeout");
        return res;
    }

    printf("  [live] Ready in %llu ms (session=%s)\n",
           (unsigned long long)ctx.ready_ms, svc_live_get_session_id(ctx.live));

    uint8_t silence[1280];
    memset(silence, 0, sizeof(silence));

    /* 400ms pre-roll silence */
    for (int k = 0; k < 10; k++) {
        svc_live_send_pcm(ctx.live, silence, sizeof(silence));
        orb_net_sleep_ms(40);
    }

    /* Turn 1: send question.wav */
    printf("  [live] Turn 1: streaming question.wav (%.2fs)...\n", (double)q_len / 32000.0);
    live_stream_pcm_realtime(&ctx, q_pcm, q_len);
    pthread_mutex_lock(&ctx.mu);
    ctx.t1_speech_end_ms = orb_net_now_ms();
    pthread_mutex_unlock(&ctx.mu);

    /* Stream silence while waiting for Turn 1 playback to finish (max 22s) */
    uint64_t t1_wait_end = orb_net_now_ms() + 22000;
    while (orb_net_now_ms() < t1_wait_end) {
        svc_live_send_pcm(ctx.live, silence, sizeof(silence));
        orb_net_sleep_ms(40);
        live_drain_playback_step(&ctx, 40);
        svc_live_poll(ctx.live);
        pthread_mutex_lock(&ctx.mu);
        bool done = ctx.t1_audio_done && (ctx.q_head == ctx.q_tail);
        pthread_mutex_unlock(&ctx.mu);
        if (done) break;
    }
    /* Brief pause */
    for (int k = 0; k < 15; k++) {
        svc_live_send_pcm(ctx.live, silence, sizeof(silence));
        orb_net_sleep_ms(40);
        svc_live_poll(ctx.live);
    }

    /* Turn 2: send question.wav again, let bot speak ~1.4s, then barge in with interrupt.wav */
    printf("  [live] Turn 2: streaming question.wav to trigger speech for barge-in...\n");
    live_stream_pcm_realtime(&ctx, q_pcm, q_len);

    uint64_t t2_wait_start = orb_net_now_ms() + 14000;
    uint64_t t2_spoke_ms = 0;
    while (orb_net_now_ms() < t2_wait_start) {
        svc_live_send_pcm(ctx.live, silence, sizeof(silence));
        orb_net_sleep_ms(40);
        live_drain_playback_step(&ctx, 40);
        svc_live_poll(ctx.live);
        pthread_mutex_lock(&ctx.mu);
        bool speaking = (ctx.t2_started || (ctx.q_head != ctx.q_tail));
        pthread_mutex_unlock(&ctx.mu);
        if (speaking) {
            t2_spoke_ms += 40;
            if (t2_spoke_ms >= 1400) break;
        }
    }

    printf("  [live] Barge-in! streaming interrupt.wav (%.2fs)...\n", (double)i_len / 32000.0);
    live_stream_pcm_realtime(&ctx, i_pcm, i_len);

    /* Wait up to 12s for interrupt confirmation + either new reply or 10s watchdog */
    uint64_t barge_wait = orb_net_now_ms() + 12000;
    while (orb_net_now_ms() < barge_wait) {
        svc_live_send_pcm(ctx.live, silence, sizeof(silence));
        orb_net_sleep_ms(40);
        live_drain_playback_step(&ctx, 40);
        svc_live_poll(ctx.live);
        pthread_mutex_lock(&ctx.mu);
        bool wd = ctx.watchdog_fired;
        pthread_mutex_unlock(&ctx.mu);
        if (wd) break;
    }

    uint64_t total_ms = orb_net_now_ms() - ctx.t0_ms;
    svc_live_disconnect(ctx.live);
    svc_live_destroy(ctx.live);

    cJSON_AddBoolToObject(res, "ok", (ctx.dl_chunks > 0 && ctx.emotion_count > 0 && (ctx.stop_observed || ctx.interrupt_observed)) ? 1 : 0);
    cJSON_AddNumberToObject(res, "handshake_ready_ms", (double)ctx.ready_ms);
    cJSON_AddNumberToObject(res, "total_duration_ms", (double)total_ms);
    cJSON_AddNumberToObject(res, "turn1_speech_end_to_first_audio_ms",
                            ctx.t1_first_audio_ms > ctx.t1_speech_end_ms ? (double)(ctx.t1_first_audio_ms - ctx.t1_speech_end_ms) : -1);
    cJSON_AddNumberToObject(res, "turn1_speech_end_to_emotion_ms",
                            ctx.t1_emotion_ms > ctx.t1_speech_end_ms ? (double)(ctx.t1_emotion_ms - ctx.t1_speech_end_ms) : -1);
    cJSON_AddNumberToObject(res, "turn1_speech_end_to_first_text_ms",
                            ctx.t1_first_text_ms > ctx.t1_speech_end_ms ? (double)(ctx.t1_first_text_ms - ctx.t1_speech_end_ms) : -1);
    cJSON_AddNumberToObject(res, "emotion_events", ctx.emotion_count);
    cJSON_AddStringToObject(res, "last_emotion", ctx.last_emotion);
    cJSON_AddNumberToObject(res, "last_intensity", (double)ctx.last_intensity);
    cJSON_AddBoolToObject(res, "barge_in_stop_observed", ctx.stop_observed ? 1 : 0);
    cJSON_AddBoolToObject(res, "barge_in_interrupted_observed", ctx.interrupt_observed ? 1 : 0);
    cJSON_AddBoolToObject(res, "watchdog_triggered", ctx.watchdog_fired ? 1 : 0);
    cJSON_AddNumberToObject(res, "downlink_chunks", ctx.dl_chunks);
    cJSON_AddNumberToObject(res, "downlink_bytes", (double)ctx.dl_bytes);
    cJSON_AddNumberToObject(res, "downlink_min_bytes", (double)ctx.dl_min_bytes);
    cJSON_AddNumberToObject(res, "downlink_max_bytes", (double)ctx.dl_max_bytes);

    pthread_mutex_destroy(&ctx.mu);
    free(q_pcm);
    free(i_pcm);
    return res;
}

/* ============================================================================
 * 2. Realtime Diarized ASR Smoke Test (meeting_60s.wav slice)
 * ========================================================================== */

typedef struct {
    pthread_mutex_t mu;
    uint64_t        t0_ms;
    uint64_t        t_ready_ms;
    uint64_t        t_first_audio_ms;
    uint64_t        t_first_partial_ms;
    uint64_t        t_first_done_ms;
    uint64_t        t_stop_sent_ms;
    uint64_t        t_completed_ms;
    bool            ready;
    bool            completed;
    bool            closed;
    uint16_t        close_code;
    int             partial_count;
    int             done_count;
    int             server_seg_count;
    double          server_dur_s;
    char            transcript[8192];
    size_t          transcript_len;
    char            speakers[128];
} asr_smoke_ctx_t;

static void asr_on_ready(const char *sid, const char *tid, void *ud)
{
    (void)sid; (void)tid;
    asr_smoke_ctx_t *c = (asr_smoke_ctx_t *)ud;
    pthread_mutex_lock(&c->mu);
    c->ready = true;
    c->t_ready_ms = orb_net_now_ms() - c->t0_ms;
    pthread_mutex_unlock(&c->mu);
}

static void asr_on_segment(const svc_asr_segment_t *seg, void *ud)
{
    asr_smoke_ctx_t *c = (asr_smoke_ctx_t *)ud;
    uint64_t now = orb_net_now_ms();
    pthread_mutex_lock(&c->mu);
    if (!seg->is_final) {
        c->partial_count++;
        if (c->t_first_partial_ms == 0) c->t_first_partial_ms = now;
    } else {
        c->done_count++;
        if (c->t_first_done_ms == 0) c->t_first_done_ms = now;
        const char *spk = seg->speaker[0] ? seg->speaker : "UNKNOWN";
        if (strstr(c->speakers, spk) == NULL) {
            if (c->speakers[0]) strncat(c->speakers, ", ", sizeof(c->speakers) - strlen(c->speakers) - 1);
            strncat(c->speakers, spk, sizeof(c->speakers) - strlen(c->speakers) - 1);
        }
        int n = snprintf(c->transcript + c->transcript_len,
                         sizeof(c->transcript) - c->transcript_len,
                         "[%s %.2f-%.2fs] %s\n", spk, seg->start_s, seg->end_s, seg->text);
        if (n > 0 && c->transcript_len + (size_t)n < sizeof(c->transcript)) {
            c->transcript_len += (size_t)n;
        }
        printf("  [asr_rt] DONE %s [%s%s] %.2f-%.2fs: %s\n",
               seg->segment_id, spk,
               seg->speaker_status[0] ? "/unresolved" : "",
               seg->start_s, seg->end_s, seg->text);
    }
    pthread_mutex_unlock(&c->mu);
}

static void asr_on_completed(int seg_count, double dur_s, void *ud)
{
    asr_smoke_ctx_t *c = (asr_smoke_ctx_t *)ud;
    pthread_mutex_lock(&c->mu);
    c->completed = true;
    c->server_seg_count = seg_count;
    c->server_dur_s = dur_s;
    c->t_completed_ms = orb_net_now_ms();
    pthread_mutex_unlock(&c->mu);
}

static void asr_on_error(const char *code, const char *msg, void *ud)
{
    (void)ud;
    fprintf(stderr, "  [asr_rt] error: %s: %s\n", code, msg);
}

static void asr_on_closed(uint16_t code, const char *reason, void *ud)
{
    asr_smoke_ctx_t *c = (asr_smoke_ctx_t *)ud;
    pthread_mutex_lock(&c->mu);
    c->closed = true;
    c->close_code = code;
    pthread_mutex_unlock(&c->mu);
    printf("  [asr_rt] closed code=%u reason=\"%s\"\n", code, reason);
}

static cJSON *run_asr_rt_smoke(const char *audio_dir, int max_sec,
                               char *out_transcript, size_t out_tr_cap,
                               char *out_speakers, size_t out_spk_cap)
{
    printf("\n=== [2/5] Realtime Diarized ASR Smoke Test ===\n");
    char path[512];
    snprintf(path, sizeof(path), "%s/meeting_60s.wav", audio_dir);
    size_t pcm_len = 0;
    uint8_t *pcm = load_wav_pcm16(path, &pcm_len);
    cJSON *res = cJSON_CreateObject();
    if (!pcm) {
        cJSON_AddBoolToObject(res, "ok", 0);
        cJSON_AddStringToObject(res, "error", "missing meeting_60s.wav");
        return res;
    }

    size_t max_bytes = (size_t)max_sec * 32000;
    if (max_sec > 0 && pcm_len > max_bytes) {
        pcm_len = max_bytes;
    }

    asr_smoke_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    pthread_mutex_init(&ctx.mu, NULL);
    ctx.t0_ms = orb_net_now_ms();

    static const char *keyterms[] = {"Orb Badge", "ESP32-S3", "PCM", "Markdown"};
    svc_asr_rt_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.keyterms = keyterms;
    cfg.keyterm_count = 4;
    cfg.connect_timeout_ms = 15000;
    cfg.cbs.on_ready = asr_on_ready;
    cfg.cbs.on_segment = asr_on_segment;
    cfg.cbs.on_completed = asr_on_completed;
    cfg.cbs.on_error = asr_on_error;
    cfg.cbs.on_closed = asr_on_closed;
    cfg.user_data = &ctx;

    svc_asr_rt_t *asr = svc_asr_rt_start(&cfg);
    uint64_t deadline = orb_net_now_ms() + 15000;
    while (orb_net_now_ms() < deadline) {
        pthread_mutex_lock(&ctx.mu);
        bool r = ctx.ready || ctx.closed;
        pthread_mutex_unlock(&ctx.mu);
        if (r) break;
        orb_net_sleep_ms(20);
    }

    if (!ctx.ready) {
        svc_asr_rt_destroy(asr);
        pthread_mutex_destroy(&ctx.mu);
        free(pcm);
        cJSON_AddBoolToObject(res, "ok", 0);
        cJSON_AddStringToObject(res, "error", "session.created timeout");
        return res;
    }

    printf("  [asr_rt] session.created in %llu ms; streaming %.1fs audio in 50ms chunks...\n",
           (unsigned long long)ctx.t_ready_ms, (double)pcm_len / 32000.0);

    const size_t chunk_sz = SVC_ASR_RT_CHUNK_BYTES; /* 1600B = 50ms */
    ctx.t_first_audio_ms = orb_net_now_ms();
    uint64_t next_tick = ctx.t_first_audio_ms;
    for (size_t off = 0; off < pcm_len; off += chunk_sz) {
        size_t take = (pcm_len - off >= chunk_sz) ? chunk_sz : (pcm_len - off);
        svc_asr_rt_feed_pcm(asr, pcm + off, take);
        next_tick += 50;
        uint64_t now = orb_net_now_ms();
        if (next_tick > now) orb_net_sleep_ms((uint32_t)(next_tick - now));
    }

    ctx.t_stop_sent_ms = orb_net_now_ms();
    svc_asr_rt_stop(asr);

    uint64_t wait_done = orb_net_now_ms() + 20000;
    while (orb_net_now_ms() < wait_done) {
        pthread_mutex_lock(&ctx.mu);
        bool done = ctx.completed || ctx.closed;
        pthread_mutex_unlock(&ctx.mu);
        if (done) break;
        orb_net_sleep_ms(25);
    }
    /* Wait briefly for clean 1000 close */
    orb_net_sleep_ms(200);
    svc_asr_rt_destroy(asr);

    if (out_transcript && out_tr_cap > 0) {
        snprintf(out_transcript, out_tr_cap, "%s", ctx.transcript);
    }
    if (out_speakers && out_spk_cap > 0) {
        snprintf(out_speakers, out_spk_cap, "%s", ctx.speakers);
    }

    cJSON_AddBoolToObject(res, "ok", (ctx.completed && ctx.done_count > 0) ? 1 : 0);
    cJSON_AddNumberToObject(res, "audio_duration_s", (double)pcm_len / 32000.0);
    cJSON_AddNumberToObject(res, "session_created_ms", (double)ctx.t_ready_ms);
    cJSON_AddNumberToObject(res, "first_audio_to_first_partial_ms",
                            ctx.t_first_partial_ms >= ctx.t_first_audio_ms ? (double)(ctx.t_first_partial_ms - ctx.t_first_audio_ms) : -1);
    cJSON_AddNumberToObject(res, "first_audio_to_first_done_ms",
                            ctx.t_first_done_ms >= ctx.t_first_audio_ms ? (double)(ctx.t_first_done_ms - ctx.t_first_audio_ms) : -1);
    cJSON_AddNumberToObject(res, "stop_to_session_completed_ms",
                            ctx.t_completed_ms >= ctx.t_stop_sent_ms ? (double)(ctx.t_completed_ms - ctx.t_stop_sent_ms) : -1);
    cJSON_AddNumberToObject(res, "partial_events", ctx.partial_count);
    cJSON_AddNumberToObject(res, "done_segments", ctx.done_count);
    cJSON_AddStringToObject(res, "speakers", ctx.speakers);
    cJSON_AddNumberToObject(res, "close_code", ctx.close_code);

    pthread_mutex_destroy(&ctx.mu);
    free(pcm);
    return res;
}

/* ============================================================================
 * 3. Short File ASR Smoke Test (interrupt.wav PCM -> WAV -> multipart POST)
 * ========================================================================== */

static cJSON *run_asr_file_smoke(const char *audio_dir)
{
    printf("\n=== [3/5] Short File ASR Smoke Test ===\n");
    char path[512];
    snprintf(path, sizeof(path), "%s/interrupt.wav", audio_dir);
    size_t pcm_len = 0;
    uint8_t *pcm = load_wav_pcm16(path, &pcm_len);
    cJSON *res = cJSON_CreateObject();
    if (!pcm) {
        cJSON_AddBoolToObject(res, "ok", 0);
        cJSON_AddStringToObject(res, "error", "missing interrupt.wav");
        return res;
    }

    svc_asr_file_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.sample_rate = 16000;
    cfg.channels = 1;

    svc_asr_file_result_t r;
    int rc = svc_asr_file_transcribe_pcm(&cfg, pcm, pcm_len, &r);
    free(pcm);

    printf("  [asr_file] rc=%d http=%d elapsed=%ums text=\"%s\"\n",
           rc, r.http_status, r.elapsed_ms, r.text ? r.text : "");

    cJSON_AddBoolToObject(res, "ok", (rc == ORB_NET_OK && r.http_status == 200 && r.text && r.text[0]) ? 1 : 0);
    cJSON_AddNumberToObject(res, "http_status", r.http_status);
    cJSON_AddNumberToObject(res, "elapsed_ms", r.elapsed_ms);
    cJSON_AddNumberToObject(res, "duration_s", r.audio_duration_s);
    cJSON_AddStringToObject(res, "text", r.text ? r.text : "");
    svc_asr_file_result_free(&r);
    return res;
}

/* ============================================================================
 * 4. Nex-N2.6 Streaming Meeting Summary Smoke Test
 * ========================================================================== */

typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
} llm_buf_t;

static bool llm_content_cb(const char *delta, size_t len, void *ud)
{
    llm_buf_t *b = (llm_buf_t *)ud;
    if (b->len + len + 1 > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 4096;
        while (ncap < b->len + len + 1) ncap *= 2;
        char *nb = (char *)realloc(b->buf, ncap);
        if (!nb) return false;
        b->buf = nb;
        b->cap = ncap;
    }
    memcpy(b->buf + b->len, delta, len);
    b->len += len;
    b->buf[b->len] = '\0';
    return true;
}

static cJSON *run_llm_smoke(const char *transcript, const char *speakers)
{
    printf("\n=== [4/5] Nex-N2.6 Streaming Meeting Summary Smoke Test ===\n");
    const char *tr = (transcript && transcript[0]) ? transcript :
        "[S01 0.00-5.36s] 大家好，今天同步一下Orb Badge桌面小圆屏项目第一阶段的进展。\n"
        "[S02 5.40-12.10s] 目前ESP32-S3固件和模拟器共用UI层，网络模块本周五前完成联调并交付。\n";
    const char *spk = (speakers && speakers[0]) ? speakers : "S01, S02";

    svc_llm_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.reasoning_effort = "low";
    cfg.max_tokens = 2048;
    cfg.connect_timeout_ms = 10000;
    cfg.chunk_timeout_ms = 30000;
    cfg.total_timeout_ms = 120000;

    llm_buf_t out = {0};
    svc_llm_stats_t st;
    int rc = svc_llm_summarize_meeting(&cfg, "2026-12-03 16:00", spk, tr, llm_content_cb, &out, &st);

    printf("  [llm] rc=%d http=%d model=%s ttft_any=%ums ttft_content=%ums total=%ums "
           "reasoning_chars=%zu content_chars=%zu tokens=%d/%d/%d\n",
           rc, st.http_status, st.model_used, st.ttft_any_ms, st.ttft_content_ms, st.elapsed_ms,
           st.reasoning_chars, st.content_chars, st.prompt_tokens, st.completion_tokens, st.total_tokens);
    if (out.buf) {
        printf("  [llm] preview (first 220 bytes): %.220s...\n", out.buf);
    }

    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", (rc == ORB_NET_OK && st.http_status == 200 && st.content_chars > 50) ? 1 : 0);
    cJSON_AddNumberToObject(res, "http_status", st.http_status);
    cJSON_AddStringToObject(res, "model", st.model_used);
    cJSON_AddNumberToObject(res, "ttft_any_ms", st.ttft_any_ms);
    cJSON_AddNumberToObject(res, "ttft_content_ms", st.ttft_content_ms);
    cJSON_AddNumberToObject(res, "elapsed_ms", st.elapsed_ms);
    cJSON_AddNumberToObject(res, "chunk_count", st.chunk_count);
    cJSON_AddNumberToObject(res, "reasoning_chars_skipped", (double)st.reasoning_chars);
    cJSON_AddNumberToObject(res, "content_chars", (double)st.content_chars);
    cJSON_AddNumberToObject(res, "prompt_tokens", st.prompt_tokens);
    cJSON_AddNumberToObject(res, "completion_tokens", st.completion_tokens);
    cJSON_AddNumberToObject(res, "total_tokens", st.total_tokens);
    free(out.buf);
    return res;
}

/* ============================================================================
 * 5. ImageGen 512x512 -> PNG Download -> Baseline JPEG -> ORBM v1 Smoke Test
 * ========================================================================== */

static bool verify_orbm_file(const char *path, uint32_t *out_w, uint32_t *out_h, uint32_t *out_jpeg_sz)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 36) {
        fclose(fp);
        return false;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(fp);
        return false;
    }
    bool ok = (fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
    fclose(fp);
    if (!ok) {
        free(buf);
        return false;
    }

    uint32_t calc_crc = svc_crc32(buf, (size_t)sz - 4);
    uint32_t file_crc = read_le32(buf + sz - 4);
    bool magic_ok = (memcmp(buf, "ORBM", 4) == 0);
    uint16_t ver = read_le16(buf + 4);
    uint16_t nframes = read_le16(buf + 6);
    uint16_t w = read_le16(buf + 8);
    uint16_t h = read_le16(buf + 10);
    uint32_t meta_len = read_le32(buf + 16);
    uint32_t f_off = read_le32(buf + 20 + meta_len);
    uint32_t f_sz = read_le32(buf + 20 + meta_len + 4);
    bool jpeg_ok = (f_off + f_sz <= (size_t)sz - 4) &&
                   f_sz > 4 &&
                   buf[f_off] == 0xFF && buf[f_off + 1] == 0xD8 &&
                   buf[f_off + f_sz - 2] == 0xFF && buf[f_off + f_sz - 1] == 0xD9;

    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_jpeg_sz) *out_jpeg_sz = f_sz;
    free(buf);
    return magic_ok && ver == 1 && nframes == 1 && w == 512 && h == 512 &&
           calc_crc == file_crc && jpeg_ok;
}

static cJSON *run_imagegen_smoke(const char *orbm_path)
{
    printf("\n=== [5/5] ImageGen 512x512 -> JPEG -> ORBM v1 Smoke Test (1 image) ===\n");
    svc_imagegen_req_t req;
    memset(&req, 0, sizeof(req));
    req.preset = SVC_IMG_PRESET_XIANXIA;
    req.user_text = "月下竹林中白衣剑客独立吹奏玉笛，袖袍与发带轻扬";
    req.prompt_enhance = false;
    req.seed = 42026;
    req.jpeg_quality = 88;
    req.created_iso = "2026-12-03T16:00:00+08:00";
    req.out_orbm_path = orbm_path;

    svc_imagegen_result_t r;
    int rc = svc_imagegen_generate(&req, &r);

    uint32_t vw = 0, vh = 0, vjsz = 0;
    bool orbm_valid = (rc == ORB_NET_OK && orbm_path) ? verify_orbm_file(orbm_path, &vw, &vh, &vjsz) : false;

    printf("  [imagegen] rc=%d http=%d api=%ums dl=%ums transcode=%ums png=%zuB jpeg=%zuB orbm=%zuB crc_valid=%s\n",
           rc, r.http_status, r.api_ms, r.download_ms, r.transcode_ms,
           r.png_bytes, r.jpeg_len, r.orbm_bytes, orbm_valid ? "YES" : "NO");

    cJSON *res = cJSON_CreateObject();
    cJSON_AddBoolToObject(res, "ok", (rc == ORB_NET_OK && orbm_valid && r.jpeg_len <= SVC_IMG_MAX_JPEG_BYTES) ? 1 : 0);
    cJSON_AddNumberToObject(res, "http_status", r.http_status);
    cJSON_AddStringToObject(res, "preset", "xianxia");
    cJSON_AddStringToObject(res, "size", "512x512");
    cJSON_AddNumberToObject(res, "api_ms", r.api_ms);
    cJSON_AddNumberToObject(res, "download_ms", r.download_ms);
    cJSON_AddNumberToObject(res, "transcode_ms", r.transcode_ms);
    cJSON_AddNumberToObject(res, "png_bytes", (double)r.png_bytes);
    cJSON_AddNumberToObject(res, "jpeg_bytes", (double)r.jpeg_len);
    cJSON_AddNumberToObject(res, "orbm_bytes", (double)r.orbm_bytes);
    cJSON_AddBoolToObject(res, "orbm_crc32_and_jpeg_valid", orbm_valid ? 1 : 0);
    svc_imagegen_result_free(&r);
    return res;
}

int main(int argc, char **argv)
{
    const char *audio_dir = NULL;
    const char *only = "all";
    const char *out_json = "docs/probe-logs/svc_smoke_summary.json";
    const char *orbm_out = "sim/build/smoke_out/current.orbm";
    int asr_max_sec = 22;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--audio-dir") == 0 && i + 1 < argc) audio_dir = argv[++i];
        else if (strcmp(argv[i], "--only") == 0 && i + 1 < argc) only = argv[++i];
        else if (strcmp(argv[i], "--out-json") == 0 && i + 1 < argc) out_json = argv[++i];
        else if (strcmp(argv[i], "--orbm-out") == 0 && i + 1 < argc) orbm_out = argv[++i];
        else if (strcmp(argv[i], "--asr-max-sec") == 0 && i + 1 < argc) asr_max_sec = atoi(argv[++i]);
    }

    if (!audio_dir) {
        if (file_exists("tools/probe/audio/question.wav")) {
            audio_dir = "tools/probe/audio";
        } else if (getenv("ORB_PROBE_AUDIO_DIR")) {
            audio_dir = getenv("ORB_PROBE_AUDIO_DIR");
        } else {
            audio_dir = "tools/probe/audio";
        }
    }

    sim_platform_init(true);
    orb_net_init();

    if (!orb_net_has_api_key()) {
        fprintf(stderr, "svc_smoke: MOSS_API_KEY not found in KV, env, or ~/.config/orb-badge/secrets.env\n");
        return 1;
    }

    /* Ensure parent directories exist for output files */
    const char *sl = strrchr(orbm_out, '/');
    if (sl) {
        char d[512];
        snprintf(d, sizeof(d), "%.*s", (int)(sl - orbm_out), orbm_out);
        mkdir_p(d);
    }

    cJSON *summary = cJSON_CreateObject();
    cJSON_AddStringToObject(summary, "runner", "svc_smoke (C client via orb_platform_net + libwebsockets/libcurl)");
    cJSON_AddStringToObject(summary, "audio_source", "redacted_local_probe_audio");

    char tr_buf[8192] = {0};
    char spk_buf[128] = {0};
    bool all_ok = true;

    bool run_all = (strcmp(only, "all") == 0);
    if (run_all || strcmp(only, "live") == 0) {
        cJSON *r = run_live_smoke(audio_dir);
        if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "ok"))) all_ok = false;
        cJSON_AddItemToObject(summary, "live", r);
    }
    if (run_all || strcmp(only, "asr_rt") == 0) {
        cJSON *r = run_asr_rt_smoke(audio_dir, asr_max_sec, tr_buf, sizeof(tr_buf), spk_buf, sizeof(spk_buf));
        if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "ok"))) all_ok = false;
        cJSON_AddItemToObject(summary, "asr_rt", r);
    }
    if (run_all || strcmp(only, "asr_file") == 0) {
        cJSON *r = run_asr_file_smoke(audio_dir);
        if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "ok"))) all_ok = false;
        cJSON_AddItemToObject(summary, "asr_file", r);
    }
    if (run_all || strcmp(only, "llm") == 0) {
        cJSON *r = run_llm_smoke(tr_buf, spk_buf);
        if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "ok"))) all_ok = false;
        cJSON_AddItemToObject(summary, "llm", r);
    }
    if (run_all || strcmp(only, "imagegen") == 0) {
        cJSON *r = run_imagegen_smoke(orbm_out);
        if (!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "ok"))) all_ok = false;
        cJSON_AddItemToObject(summary, "imagegen", r);
    }

    cJSON_AddBoolToObject(summary, "all_passed", all_ok ? 1 : 0);

    char *pretty = cJSON_Print(summary);
    if (pretty) {
        printf("\n=== SVC SMOKE SUMMARY (REDACTED) ===\n%s\n", pretty);
        if (out_json && out_json[0]) {
            const char *jsl = strrchr(out_json, '/');
            if (jsl) {
                char d[512];
                snprintf(d, sizeof(d), "%.*s", (int)(jsl - out_json), out_json);
                mkdir_p(d);
            }
            FILE *fp = fopen(out_json, "w");
            if (fp) {
                fputs(pretty, fp);
                fputc('\n', fp);
                fclose(fp);
            }
        }
        free(pretty);
    }

    cJSON_Delete(summary);
    orb_net_deinit();
    sim_platform_shutdown();
    return all_ok ? 0 : 1;
}
