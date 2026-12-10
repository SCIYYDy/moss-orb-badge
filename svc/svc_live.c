#include "svc_live.h"
#include "svc_live_internal.h"
#include "orb_platform_net.h"

#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
static const char *TAG = "svc_live";
#define LIVE_LOGI(fmt, ...) ESP_LOGI(TAG, fmt, ##__VA_ARGS__)
#define LIVE_LOGW(fmt, ...) ESP_LOGW(TAG, fmt, ##__VA_ARGS__)
#else
#include <pthread.h>
#define LIVE_LOGI(fmt, ...) do { printf("[svc_live] " fmt "\n", ##__VA_ARGS__); fflush(stdout); } while (0)
#define LIVE_LOGW(fmt, ...) do { fprintf(stderr, "[svc_live] WARN: " fmt "\n", ##__VA_ARGS__); fflush(stderr); } while (0)
#endif

#define LIVE_MAX_RUNS           8
#define LIVE_MAX_HANDLED_CALL   16
#define LIVE_MAX_PEND_CALL      8
#define LIVE_MAX_REJECTED_TURNS 8

static const char *DEFAULT_PERSONA_NAME = "小圆";
static const char *DEFAULT_PERSONA_PROMPT =
    "你是一个可爱的桌面小机器人，性格软萌活泼，回答简短有趣。";
static const char *DEFAULT_INSTRUCTIONS =
    "你是一个可爱的桌面小机器人，说话温柔俏皮、每次回答尽量简短（2到4句话以内）。"
    "重要规则：每次回复用户之前，必须先调用一次 set_emotion 工具来设置你当前的情绪和强度，"
    "然后再继续用语音回答用户。";

typedef struct {
    bool     used;
    char     run_id[80];
    char     turn_id[80];
    uint32_t chunks_received;
    uint32_t chunks_played;
    bool     audio_done;
    bool     stopped;
    bool     stopped_sent;
    bool     stopped_pending;
    uint32_t stopped_played_ms;
    bool     completed_sent;
    bool     completed_pending;
} live_run_t;

typedef struct {
    bool     valid;
    char     run_id[80];
    char     turn_id[80];
    char     chunk_id[32];
    uint32_t duration_ms;
} live_audio_ctx_t;

struct svc_live {
    orb_ws_t            *ws;
    svc_live_callbacks_t cbs;
    void                *user_data;

    char     url[256];
    char     api_key_override[256];
    char     persona_name[64];
    char     persona_prompt[512];
    char     instructions[1024];
    char     voice_name[64];
    bool     auto_reconnect;
    bool     mic_enabled;
    bool     poc05_mode;
    bool     skip_session_update;
    bool     has_custom_persona_prompt;
    bool     has_custom_instructions;
    bool     awaiting_voice_change;
    uint32_t connect_timeout_ms;
    uint32_t ping_interval_ms;
    uint32_t reply_watchdog_ms;

    svc_live_state_t state;
    uint32_t         conn_gen;
    bool             manual_disconnect;
    bool             tried_saved_session;
    char             session_id[96];

    bool              media_sr_configured;
    uint32_t          out_sample_rate;
    uint16_t          out_channels;
    svc_live_decim3_t decim3;
    int16_t          *resample_buf;
    size_t            resample_cap;

    /* Audio context pairing */
    live_audio_ctx_t pending_ctx;
    live_run_t       runs[LIVE_MAX_RUNS];
    char             active_run_id[80];
    char             active_turn_id[80];

    /* Tool call dedup & pending response.create tracking */
    char     handled_calls[LIVE_MAX_HANDLED_CALL][64];
    size_t   handled_call_pos;
    char     pending_calls[LIVE_MAX_PEND_CALL][64];

    /* Turn-correlated concurrent speech & server-rejection tracking */
    bool     in_user_speech;
    bool     speech_during_speaking;
    bool     speech_barge_in_accepted;
    bool     speech_done_seen;
    char     cur_speech_turn[80];
    char     rejected_turns[LIVE_MAX_REJECTED_TURNS][80];
    size_t   rejected_turn_pos;
    uint32_t rejected_anon_pending;

    /* Timers (monotonic ms) */
    uint64_t last_ping_ms;
    bool     watchdog_armed;
    uint64_t watchdog_deadline_ms;

    /* Reconnect backoff */
    bool     reconnect_pending;
    uint32_t backoff_ms;
    uint64_t reconnect_at_ms;

#ifdef ESP_PLATFORM
    SemaphoreHandle_t mu;
#else
    pthread_mutex_t   mu;
#endif
};

static void live_lock(svc_live_t *live)
{
    if (!live) return;
#ifdef ESP_PLATFORM
    if (live->mu) xSemaphoreTakeRecursive(live->mu, portMAX_DELAY);
#else
    pthread_mutex_lock(&live->mu);
#endif
}

static void live_unlock(svc_live_t *live)
{
    if (!live) return;
#ifdef ESP_PLATFORM
    if (live->mu) xSemaphoreGiveRecursive(live->mu);
#else
    pthread_mutex_unlock(&live->mu);
#endif
}

svc_live_emotion_t svc_live_parse_emotion(const char *str)
{
    if (!str) return SVC_EMO_NEUTRAL;
    if (strcmp(str, "happy") == 0)     return SVC_EMO_HAPPY;
    if (strcmp(str, "sad") == 0)       return SVC_EMO_SAD;
    if (strcmp(str, "angry") == 0)     return SVC_EMO_ANGRY;
    if (strcmp(str, "surprised") == 0) return SVC_EMO_SURPRISED;
    if (strcmp(str, "thinking") == 0)  return SVC_EMO_THINKING;
    if (strcmp(str, "sleepy") == 0)    return SVC_EMO_SLEEPY;
    if (strcmp(str, "love") == 0)      return SVC_EMO_LOVE;
    return SVC_EMO_NEUTRAL;
}

const char *svc_live_emotion_name(svc_live_emotion_t emo)
{
    switch (emo) {
        case SVC_EMO_HAPPY:     return "happy";
        case SVC_EMO_SAD:       return "sad";
        case SVC_EMO_ANGRY:     return "angry";
        case SVC_EMO_SURPRISED: return "surprised";
        case SVC_EMO_THINKING:  return "thinking";
        case SVC_EMO_SLEEPY:    return "sleepy";
        case SVC_EMO_LOVE:      return "love";
        default:                return "neutral";
    }
}

void svc_live_parse_emotion_args(const char *args_json,
                                 svc_live_emotion_t *out_emo,
                                 char *out_emo_str,
                                 size_t out_emo_str_cap,
                                 float *out_intensity)
{
    const char *emo_str = "neutral";
    float intensity = 0.5f;

    cJSON *args_obj = (args_json && args_json[0]) ? cJSON_Parse(args_json) : NULL;
    if (args_obj) {
        const cJSON *je = cJSON_GetObjectItemCaseSensitive(args_obj, "emotion");
        const cJSON *ji = cJSON_GetObjectItemCaseSensitive(args_obj, "intensity");
        if (cJSON_IsString(je) && je->valuestring && je->valuestring[0]) {
            emo_str = je->valuestring;
        }
        if (cJSON_IsNumber(ji)) {
            intensity = (float)ji->valuedouble;
        }
    }
    if (intensity < 0.0f) intensity = 0.0f;
    if (intensity > 1.0f) intensity = 1.0f;

    if (out_emo) {
        *out_emo = svc_live_parse_emotion(emo_str);
    }
    if (out_emo_str && out_emo_str_cap > 0) {
        snprintf(out_emo_str, out_emo_str_cap, "%s", emo_str);
    }
    if (out_intensity) {
        *out_intensity = intensity;
    }

    if (args_obj) {
        cJSON_Delete(args_obj);
    }
}

static const char *live_compile_time_key_override(void)
{
#ifdef ORB_MOSS_LIVE_API_KEY_OVERRIDE
    static const char s_override[] = ORB_MOSS_LIVE_API_KEY_OVERRIDE;
    if (s_override[0] != '\0') {
        return s_override;
    }
#endif
    return NULL;
}

bool svc_live_has_api_key_override(void)
{
    return live_compile_time_key_override() != NULL;
}

bool svc_live_resolve_api_key(char *buf, size_t buf_size, const char **out_source)
{
    if (out_source) *out_source = "nvs";
    if (!buf || buf_size < 2U) return false;
    buf[0] = '\0';

    const char *ovr = live_compile_time_key_override();
    if (ovr) {
        size_t len = strlen(ovr);
        if (len >= buf_size) return false;
        memcpy(buf, ovr, len + 1U);
        if (out_source) *out_source = "override";
        return true;
    }
    return orb_net_get_api_key(buf, buf_size);
}

bool svc_live_url_is_poc05(const char *url)
{
    if (!url || !url[0]) return false;
    return strstr(url, "poc-05.sotatts.online") != NULL ||
           strstr(url, "/playground/moss-live-platform/") != NULL;
}

uint32_t svc_live_infer_sample_rate(size_t pcm_bytes, uint16_t channels, uint32_t duration_ms)
{
    if (duration_ms == 0U || channels == 0U || pcm_bytes < sizeof(int16_t)) {
        return 0U;
    }
    size_t samples = pcm_bytes / ((size_t)channels * sizeof(int16_t));
    if (samples == 0U) return 0U;
    uint64_t est = ((uint64_t)samples * 1000ULL + (uint64_t)(duration_ms / 2U)) / (uint64_t)duration_ms;
    if (est >= 45600ULL && est <= 50400ULL) return 48000U;
    if (est >= 22800ULL && est <= 25200ULL) return 24000U;
    if (est >= 15200ULL && est <= 16800ULL) return 16000U;
    return 0U;
}

/* 21-tap symmetric Hamming-windowed sinc low-pass FIR (fs=48 kHz, fc=7 kHz, Q15, sum=32768).
 * Passband: 0..3 kHz ~0.0 dB, 5 kHz -1.1 dB, 7 kHz -6.1 dB.
 * Stopband: <= -50.2 dB across 11..24 kHz (-67.4 dB @ 16 kHz).
 * Worst-case |acc| <= 42728 * 32768 = 1.40e9 < INT32_MAX (zero overflow). */
static const int16_t s_decim3_taps[SVC_LIVE_DECIM3_TAPS] = {
       22,   110,   189,    52,  -488, -1114,  -888,  1076,  4585,  8072,
     9536,
     8072,  4585,  1076,  -888, -1114,  -488,    52,   189,   110,    22
};

void svc_live_decim3_reset(svc_live_decim3_t *st)
{
    if (!st) return;
    memset(st->hist, 0, sizeof(st->hist));
    st->phase = 2U;
}

static inline int16_t decim3_sample(const int16_t *hist, const int16_t *in, ptrdiff_t idx)
{
    return (idx >= 0) ? in[idx] : hist[(ptrdiff_t)SVC_LIVE_DECIM3_HIST_LEN + idx];
}

size_t svc_live_decim3_process(svc_live_decim3_t *st,
                               const int16_t *in_samples,
                               size_t in_count,
                               int16_t *out_samples,
                               size_t out_cap)
{
    if (!st || !in_samples || in_count == 0U) return 0U;

    size_t out_n = 0U;
    if (out_samples && out_cap > 0U) {
        for (size_t i = st->phase; i < in_count && out_n < out_cap; i += 3U) {
            int32_t acc;
            if (i >= SVC_LIVE_DECIM3_HIST_LEN) {
                const int16_t *p = &in_samples[i];
                acc = (int32_t)s_decim3_taps[10] * (int32_t)p[-10];
                for (size_t k = 0U; k < 10U; k++) {
                    acc += (int32_t)s_decim3_taps[k] *
                           ((int32_t)p[-(ptrdiff_t)k] + (int32_t)p[-(ptrdiff_t)(20U - k)]);
                }
            } else {
                ptrdiff_t pi = (ptrdiff_t)i;
                acc = (int32_t)s_decim3_taps[10] * (int32_t)decim3_sample(st->hist, in_samples, pi - 10);
                for (size_t k = 0U; k < 10U; k++) {
                    int32_t a = (int32_t)decim3_sample(st->hist, in_samples, pi - (ptrdiff_t)k);
                    int32_t b = (int32_t)decim3_sample(st->hist, in_samples, pi - (ptrdiff_t)(20U - k));
                    acc += (int32_t)s_decim3_taps[k] * (a + b);
                }
            }
            int32_t y = (acc + 16384) >> 15;
            if (y > 32767) y = 32767;
            else if (y < -32768) y = -32768;
            out_samples[out_n++] = (int16_t)y;
        }
    }

    if (in_count <= (size_t)st->phase) {
        st->phase = (uint8_t)((size_t)st->phase - in_count);
    } else {
        size_t rem = (in_count - 1U - (size_t)st->phase) % 3U;
        st->phase = (uint8_t)(2U - rem);
    }

    if (in_count >= SVC_LIVE_DECIM3_HIST_LEN) {
        memcpy(st->hist,
               in_samples + (in_count - SVC_LIVE_DECIM3_HIST_LEN),
               SVC_LIVE_DECIM3_HIST_LEN * sizeof(int16_t));
    } else {
        size_t keep = SVC_LIVE_DECIM3_HIST_LEN - in_count;
        memmove(st->hist, st->hist + in_count, keep * sizeof(int16_t));
        memcpy(st->hist + keep, in_samples, in_count * sizeof(int16_t));
    }

    return out_n;
}

static void set_state(svc_live_t *live, svc_live_state_t st)
{
    live_lock(live);
    bool changed = (live->state != st);
    live->state = st;
    void (*cb)(svc_live_state_t, void *) = changed ? live->cbs.on_state : NULL;
    void *ud = live->user_data;
    live_unlock(live);
    if (cb) {
        cb(st, ud);
    }
}

static int send_cjson(svc_live_t *live, cJSON *obj)
{
    if (!live || !obj) return ORB_NET_ERR_INVALID;
    live_lock(live);
    orb_ws_t *ws = live->ws;
    live_unlock(live);
    if (!ws) return ORB_NET_ERR_CLOSED;
    char *s = cJSON_PrintUnformatted(obj);
    if (!s) return ORB_NET_ERR_NOMEM;
    int rc = orb_ws_send_text(ws, s, strlen(s));
    free(s);
    return rc;
}

static live_run_t *find_or_create_run(svc_live_t *live, const char *run_id, const char *turn_id)
{
    if (!run_id || !run_id[0]) return NULL;
    const char *tid = turn_id ? turn_id : "";
    for (int i = 0; i < LIVE_MAX_RUNS; i++) {
        if (live->runs[i].used &&
            strcmp(live->runs[i].run_id, run_id) == 0 &&
            strcmp(live->runs[i].turn_id, tid) == 0) {
            return &live->runs[i];
        }
    }
    int slot = -1;
    for (int i = 0; i < LIVE_MAX_RUNS; i++) {
        if (!live->runs[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        /* Evict completed/stopped run first, else slot 0 */
        slot = 0;
        for (int i = 0; i < LIVE_MAX_RUNS; i++) {
            if ((live->runs[i].completed_sent || live->runs[i].stopped) &&
                !live->runs[i].completed_pending && !live->runs[i].stopped_pending) {
                slot = i;
                break;
            }
        }
    }
    live_run_t *r = &live->runs[slot];
    memset(r, 0, sizeof(*r));
    r->used = true;
    snprintf(r->run_id, sizeof(r->run_id), "%s", run_id);
    snprintf(r->turn_id, sizeof(r->turn_id), "%s", tid);
    return r;
}

static bool call_already_handled(const svc_live_t *live, const char *call_id)
{
    for (size_t i = 0; i < LIVE_MAX_HANDLED_CALL; i++) {
        if (live->handled_calls[i][0] && strcmp(live->handled_calls[i], call_id) == 0) {
            return true;
        }
    }
    return false;
}

static void mark_call_handled(svc_live_t *live, const char *call_id)
{
    snprintf(live->handled_calls[live->handled_call_pos],
             sizeof(live->handled_calls[0]), "%s", call_id);
    live->handled_call_pos = (live->handled_call_pos + 1) % LIVE_MAX_HANDLED_CALL;
}

static void add_pending_call(svc_live_t *live, const char *call_id)
{
    for (size_t i = 0; i < LIVE_MAX_PEND_CALL; i++) {
        if (live->pending_calls[i][0] == '\0') {
            snprintf(live->pending_calls[i], sizeof(live->pending_calls[0]), "%s", call_id);
            return;
        }
    }
    snprintf(live->pending_calls[0], sizeof(live->pending_calls[0]), "%s", call_id);
}

static bool pop_pending_call(svc_live_t *live, const char *call_id)
{
    for (size_t i = 0; i < LIVE_MAX_PEND_CALL; i++) {
        if (live->pending_calls[i][0] && strcmp(live->pending_calls[i], call_id) == 0) {
            live->pending_calls[i][0] = '\0';
            return true;
        }
    }
    return false;
}

static const char *extract_turn_id(const cJSON *data)
{
    if (!cJSON_IsObject(data)) return "";
    const cJSON *jtrn = cJSON_GetObjectItemCaseSensitive(data, "turn");
    if (!cJSON_IsString(jtrn)) {
        jtrn = cJSON_GetObjectItemCaseSensitive(data, "turn_id");
    }
    return (cJSON_IsString(jtrn) && jtrn->valuestring) ? jtrn->valuestring : "";
}

static bool is_turn_rejected_locked(const svc_live_t *live, const char *turn_id)
{
    if (!turn_id || !turn_id[0]) return false;
    for (size_t i = 0; i < LIVE_MAX_REJECTED_TURNS; i++) {
        if (live->rejected_turns[i][0] && strcmp(live->rejected_turns[i], turn_id) == 0) {
            return true;
        }
    }
    return false;
}

static void mark_turn_rejected_locked(svc_live_t *live, const char *turn_id)
{
    if (!turn_id || !turn_id[0]) return;
    if (is_turn_rejected_locked(live, turn_id)) return;
    snprintf(live->rejected_turns[live->rejected_turn_pos],
             sizeof(live->rejected_turns[0]), "%s", turn_id);
    live->rejected_turn_pos = (live->rejected_turn_pos + 1U) % LIVE_MAX_REJECTED_TURNS;
}

static void reset_conn_protocol_state_locked(svc_live_t *live)
{
    memset(live->runs, 0, sizeof(live->runs));
    live->active_run_id[0] = '\0';
    live->active_turn_id[0] = '\0';
    memset(&live->pending_ctx, 0, sizeof(live->pending_ctx));
    memset(live->pending_calls, 0, sizeof(live->pending_calls));
    live->watchdog_armed = false;
    live->in_user_speech = false;
    live->speech_during_speaking = false;
    live->speech_barge_in_accepted = false;
    live->speech_done_seen = false;
    live->cur_speech_turn[0] = '\0';
    memset(live->rejected_turns, 0, sizeof(live->rejected_turns));
    live->rejected_turn_pos = 0;
    live->rejected_anon_pending = 0;
    live->awaiting_voice_change = false;
    live->media_sr_configured = false;
    live->out_sample_rate = live->poc05_mode ? 48000U : 16000U;
    live->out_channels = 1U;
    svc_live_decim3_reset(&live->decim3);
}

static int send_attach_session(svc_live_t *live, bool use_saved_id)
{
    char sid_copy[96] = {0};
    live_lock(live);
    if (use_saved_id && live->session_id[0] != '\0') {
        snprintf(sid_copy, sizeof(sid_copy), "%s", live->session_id);
        live->tried_saved_session = true;
    } else {
        live->tried_saved_session = false;
    }
    live_unlock(live);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "action", "attach_session");
    if (sid_copy[0] != '\0') {
        cJSON_AddStringToObject(root, "session_id", sid_copy);
    } else {
        cJSON_AddNullToObject(root, "session_id");
    }
    int rc = send_cjson(live, root);
    cJSON_Delete(root);
    return rc;
}

static int send_session_update(svc_live_t *live)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "action", "session.update");

    cJSON *sess = cJSON_CreateObject();
    if (!live->poc05_mode || live->has_custom_persona_prompt) {
        cJSON *persona = cJSON_CreateObject();
        cJSON_AddStringToObject(persona, "name", live->persona_name);
        cJSON_AddStringToObject(persona, "prompt", live->persona_prompt);
        cJSON_AddItemToObject(sess, "persona", persona);
    }
    if (!live->poc05_mode || live->has_custom_instructions) {
        cJSON_AddStringToObject(sess, "instructions", live->instructions);
    }

    /* poc05 rejects session.tools ("client tools are defined in the agent tool catalog");
     * keep set_emotion tool registration intact on standard api.mosi.cn endpoints. */
    if (!live->poc05_mode) {
        /* set_emotion function tool (matches tools/probe/live_probe.py) */
        cJSON *tools = cJSON_CreateArray();
        cJSON *tool = cJSON_CreateObject();
        cJSON_AddStringToObject(tool, "type", "function");
        cJSON_AddStringToObject(tool, "name", "set_emotion");
        cJSON_AddStringToObject(tool, "description",
                                "设置桌面小机器人当前屏幕展示的表情情绪与强度。每次回复前必须调用。");

        cJSON *params = cJSON_CreateObject();
        cJSON_AddStringToObject(params, "type", "object");
        cJSON *props = cJSON_CreateObject();

        cJSON *emo_prop = cJSON_CreateObject();
        cJSON_AddStringToObject(emo_prop, "type", "string");
        static const char *emo_vals[] = {
            "happy", "sad", "angry", "surprised", "thinking", "sleepy", "love", "neutral"
        };
        cJSON *emo_enum = cJSON_CreateStringArray(emo_vals, 8);
        cJSON_AddItemToObject(emo_prop, "enum", emo_enum);
        cJSON_AddStringToObject(emo_prop, "description", "当前情绪类型");
        cJSON_AddItemToObject(props, "emotion", emo_prop);

        cJSON *int_prop = cJSON_CreateObject();
        cJSON_AddStringToObject(int_prop, "type", "number");
        cJSON_AddNumberToObject(int_prop, "minimum", 0.0);
        cJSON_AddNumberToObject(int_prop, "maximum", 1.0);
        cJSON_AddStringToObject(int_prop, "description", "情绪强度，0到1之间的小数");
        cJSON_AddItemToObject(props, "intensity", int_prop);

        cJSON_AddItemToObject(params, "properties", props);
        static const char *req_vals[] = {"emotion", "intensity"};
        cJSON_AddItemToObject(params, "required", cJSON_CreateStringArray(req_vals, 2));
        cJSON_AddItemToObject(tool, "parameters", params);
        cJSON_AddStringToObject(tool, "execution_mode", "sync");
        cJSON_AddItemToArray(tools, tool);

        cJSON_AddItemToObject(sess, "tools", tools);
    }
    cJSON_AddItemToObject(root, "session", sess);

    int rc = send_cjson(live, root);
    cJSON_Delete(root);
    return rc;
}

static int send_media_configure(svc_live_t *live)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "action", "media.configure");

    cJSON *out_audio = cJSON_CreateObject();
    cJSON_AddStringToObject(out_audio, "format", "pcm16");
    cJSON_AddNumberToObject(out_audio, "sample_rate", 16000);
    cJSON_AddItemToObject(root, "output_audio", out_audio);

    cJSON *in_audio = cJSON_CreateObject();
    cJSON_AddStringToObject(in_audio, "format", "pcm16");
    cJSON_AddItemToObject(root, "input_audio", in_audio);

    cJSON_AddStringToObject(root, "playback", "client");
    int rc = send_cjson(live, root);
    cJSON_Delete(root);
    return rc;
}

static int send_change_voice(svc_live_t *live)
{
    char vname[64] = {0};
    live_lock(live);
    snprintf(vname, sizeof(vname), "%s", live->voice_name);
    live_unlock(live);

    cJSON *root = cJSON_CreateObject();
    if (!root) return ORB_NET_ERR_NOMEM;
    cJSON_AddStringToObject(root, "action", "change_voice");
    cJSON_AddStringToObject(root, "voice_name", vname);
    int rc = send_cjson(live, root);
    cJSON_Delete(root);
    return rc;
}

static void finish_handshake_ready(svc_live_t *live)
{
    live_lock(live);
    live->awaiting_voice_change = false;
    live->last_ping_ms = orb_net_now_ms();
    bool mic_en = live->mic_enabled;
    live_unlock(live);
    svc_live_set_mic(live, mic_en);
    set_state(live, SVC_LIVE_STATE_READY);
}

static void continue_handshake_after_session_cfg(svc_live_t *live)
{
    live_lock(live);
    bool skip_media_cfg = live->poc05_mode;
    bool need_voice = (live->poc05_mode && live->voice_name[0] != '\0');
    if (need_voice) {
        live->awaiting_voice_change = true;
    }
    live_unlock(live);

    if (need_voice) {
        if (send_change_voice(live) != ORB_NET_OK) {
            LIVE_LOGW("change_voice send failed; degrading gracefully to default voice");
            finish_handshake_ready(live);
        }
    } else if (skip_media_cfg) {
        /* poc05 without voice override: skip media.configure and enter READY directly */
        finish_handshake_ready(live);
    } else {
        send_media_configure(live);
    }
}

static int send_playback_completed(svc_live_t *live, const char *run_id, const char *turn_id)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return ORB_NET_ERR_NOMEM;
    cJSON_AddStringToObject(root, "action", "playback.completed");
    cJSON_AddStringToObject(root, "run_id", run_id);
    cJSON_AddStringToObject(root, "turn_id", turn_id);
    int rc = send_cjson(live, root);
    cJSON_Delete(root);
    return rc;
}

static int try_send_playback_completed(svc_live_t *live, const char *run_id, const char *turn_id)
{
    int rc = send_playback_completed(live, run_id, turn_id);
    if (rc != ORB_NET_OK) {
        return rc;
    }

    bool to_ready = false;
    live_lock(live);
    if (live->ws) {
        live_run_t *r = find_or_create_run(live, run_id, turn_id);
        if (r && !r->stopped && !r->completed_sent) {
            r->completed_sent = true;
            r->completed_pending = false;
            if (live->state == SVC_LIVE_STATE_SPEAKING) {
                to_ready = true;
            }
        }
    }
    live_unlock(live);

    if (to_ready) {
        set_state(live, SVC_LIVE_STATE_READY);
    }
    return ORB_NET_OK;
}

static void handle_text_event(svc_live_t *live, const char *json_str, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(json_str, len);
    if (!root) return;

    const cJSON *jact = cJSON_GetObjectItemCaseSensitive(root, "action");
    const char *action = (cJSON_IsString(jact) && jact->valuestring) ? jact->valuestring : "";
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");

    void (*raw_cb)(const char *, const char *, size_t, void *) = NULL;
    void *raw_ud = NULL;
    live_lock(live);
    raw_cb = live->cbs.on_raw_event;
    raw_ud = live->user_data;
    live_unlock(live);
    if (raw_cb) {
        raw_cb(action, json_str, len, raw_ud);
    }

    if (strcmp(action, "session_attached") == 0) {
        const cJSON *jsid = data ? cJSON_GetObjectItemCaseSensitive(data, "session_id") : NULL;
        bool skip_su = false;
        live_lock(live);
        if (cJSON_IsString(jsid) && jsid->valuestring) {
            snprintf(live->session_id, sizeof(live->session_id), "%s", jsid->valuestring);
        }
        live->backoff_ms = 1000;
        live->tried_saved_session = false;
        skip_su = live->skip_session_update;
        live_unlock(live);
        set_state(live, SVC_LIVE_STATE_CONFIGURING);
        if (skip_su) {
            /* poc05 default config: skip session.update to preserve server prefix-warm KV cache
             * and avoid injecting unsupported set_emotion instructions. */
            continue_handshake_after_session_cfg(live);
        } else {
            send_session_update(live);
        }
    } else if (strcmp(action, "session.updated") == 0) {
        continue_handshake_after_session_cfg(live);
    } else if (strcmp(action, "voice_changed") == 0) {
        const cJSON *jname = data ? cJSON_GetObjectItemCaseSensitive(data, "name") : NULL;
        const char *vname = (cJSON_IsString(jname) && jname->valuestring) ? jname->valuestring : "";
        bool was_awaiting = false;
        live_lock(live);
        was_awaiting = live->awaiting_voice_change;
        live->awaiting_voice_change = false;
        live_unlock(live);
        LIVE_LOGI("voice_changed name=%s", vname[0] ? vname : "(empty)");
        if (was_awaiting) {
            finish_handshake_ready(live);
        }
    } else if (strcmp(action, "media.configured") == 0) {
        live_lock(live);
        if (cJSON_IsObject(data)) {
            const cJSON *out_cfg = cJSON_GetObjectItemCaseSensitive(data, "output_audio");
            if (cJSON_IsObject(out_cfg)) {
                const cJSON *sr = cJSON_GetObjectItemCaseSensitive(out_cfg, "sample_rate");
                const cJSON *ch = cJSON_GetObjectItemCaseSensitive(out_cfg, "channels");
                if (cJSON_IsNumber(sr) && sr->valueint > 0) {
                    live->out_sample_rate = (uint32_t)sr->valueint;
                    live->media_sr_configured = true;
                }
                if (cJSON_IsNumber(ch) && ch->valueint > 0) live->out_channels = (uint16_t)ch->valueint;
            }
        }
        live_unlock(live);
        finish_handshake_ready(live);
    } else if (strcmp(action, "input.speech.started") == 0 ||
               strcmp(action, "input.speech.stopped") == 0) {
        bool started = (strcmp(action, "input.speech.started") == 0);
        const char *trn = extract_turn_id(data);
        void (*cb)(bool, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        if (started) {
            live->in_user_speech = true;
            live->speech_barge_in_accepted = false;
            live->speech_done_seen = false;
            live->speech_during_speaking = (live->state == SVC_LIVE_STATE_SPEAKING);
            snprintf(live->cur_speech_turn, sizeof(live->cur_speech_turn), "%s", trn);
            if (!live->speech_during_speaking) {
                /* Fresh speech in READY supersedes any prior anonymous no_response */
                live->rejected_anon_pending = 0;
            }
        } else {
            /*
             * input.speech.stopped ONLY marks end of user speech; the server
             * takes ~0.45-0.65 s more to emit response.audio.stop (barge-in) or
             * input.completed (outcome="response" | "no_response"). Never
             * preemptively mark the turn rejected here.
             */
            if (trn[0] && !live->cur_speech_turn[0]) {
                snprintf(live->cur_speech_turn, sizeof(live->cur_speech_turn), "%s", trn);
            }
            live->in_user_speech = false;
        }
        cb = live->cbs.on_input_speech;
        ud = live->user_data;
        live_unlock(live);
        if (cb) {
            cb(started, ud);
        }
    } else if (strcmp(action, "input.completed") == 0) {
        const char *trn = extract_turn_id(data);
        const cJSON *jout = data ? cJSON_GetObjectItemCaseSensitive(data, "outcome") : NULL;
        const cJSON *jrid = data ? cJSON_GetObjectItemCaseSensitive(data, "run_id") : NULL;
        const char *outcome = (cJSON_IsString(jout) && jout->valuestring) ? jout->valuestring : "";
        const char *rid = (cJSON_IsString(jrid) && jrid->valuestring) ? jrid->valuestring : "";
        void (*cb)(const char *, const char *, const char *, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        if (strcmp(outcome, "no_response") == 0) {
            if (trn[0]) {
                mark_turn_rejected_locked(live, trn);
            } else if (live->cur_speech_turn[0]) {
                mark_turn_rejected_locked(live, live->cur_speech_turn);
            } else if (!live->speech_done_seen) {
                live->rejected_anon_pending++;
            }
            live->speech_during_speaking = false;
            live->speech_done_seen = false;
            live->cur_speech_turn[0] = '\0';
            live->watchdog_armed = false;
        } else if (strcmp(outcome, "response") == 0) {
            live->speech_barge_in_accepted = true;
            live->speech_during_speaking = false;
            live->speech_done_seen = false;
            live->rejected_anon_pending = 0;
            live->cur_speech_turn[0] = '\0';
            if (live->state == SVC_LIVE_STATE_READY) {
                live->watchdog_armed = true;
                live->watchdog_deadline_ms = orb_net_now_ms() + live->reply_watchdog_ms;
            }
        }
        cb = live->cbs.on_input_completed;
        ud = live->user_data;
        live_unlock(live);
        if (cb) {
            cb(trn, outcome, rid, ud);
        }
    } else if (strcmp(action, "response.audio.started") == 0) {
        const cJSON *jrid = data ? cJSON_GetObjectItemCaseSensitive(data, "run_id") : NULL;
        const cJSON *jtid = data ? cJSON_GetObjectItemCaseSensitive(data, "turn_id") : NULL;
        const cJSON *jknd = data ? cJSON_GetObjectItemCaseSensitive(data, "kind") : NULL;
        const char *rid = (cJSON_IsString(jrid) && jrid->valuestring) ? jrid->valuestring : "";
        const char *tid = (cJSON_IsString(jtid) && jtid->valuestring) ? jtid->valuestring : "";
        const char *kind = (cJSON_IsString(jknd) && jknd->valuestring) ? jknd->valuestring : "speech";
        void (*cb)(const char *, const char *, const char *, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        live->watchdog_armed = false;
        svc_live_decim3_reset(&live->decim3);
        if (rid[0]) {
            snprintf(live->active_run_id, sizeof(live->active_run_id), "%s", rid);
            snprintf(live->active_turn_id, sizeof(live->active_turn_id), "%s", tid);
            find_or_create_run(live, rid, tid);
        }
        cb = live->cbs.on_audio_started;
        ud = live->user_data;
        live_unlock(live);
        set_state(live, SVC_LIVE_STATE_SPEAKING);
        if (cb) {
            cb(rid, tid, kind, ud);
        }
    } else if (strcmp(action, "response.audio.context") == 0) {
        live_lock(live);
        memset(&live->pending_ctx, 0, sizeof(live->pending_ctx));
        if (cJSON_IsObject(data)) {
            const cJSON *jrid = cJSON_GetObjectItemCaseSensitive(data, "run_id");
            const cJSON *jtid = cJSON_GetObjectItemCaseSensitive(data, "turn_id");
            const cJSON *jcid = cJSON_GetObjectItemCaseSensitive(data, "chunk_id");
            const cJSON *jdur = cJSON_GetObjectItemCaseSensitive(data, "duration_ms");
            if (cJSON_IsString(jrid) && jrid->valuestring) {
                snprintf(live->pending_ctx.run_id, sizeof(live->pending_ctx.run_id), "%s", jrid->valuestring);
            }
            if (cJSON_IsString(jtid) && jtid->valuestring) {
                snprintf(live->pending_ctx.turn_id, sizeof(live->pending_ctx.turn_id), "%s", jtid->valuestring);
            }
            if (cJSON_IsString(jcid) && jcid->valuestring) {
                snprintf(live->pending_ctx.chunk_id, sizeof(live->pending_ctx.chunk_id), "%s", jcid->valuestring);
            }
            if (cJSON_IsNumber(jdur) && jdur->valuedouble > 0) {
                live->pending_ctx.duration_ms = (uint32_t)(jdur->valuedouble + 0.5);
            }
            live->pending_ctx.valid = true;
        }
        live_unlock(live);
    } else if (strcmp(action, "response.audio.done") == 0) {
        const cJSON *jrid = data ? cJSON_GetObjectItemCaseSensitive(data, "run_id") : NULL;
        const cJSON *jtid = data ? cJSON_GetObjectItemCaseSensitive(data, "turn_id") : NULL;
        const char *rid = (cJSON_IsString(jrid) && jrid->valuestring) ? jrid->valuestring : "";
        const char *tid = (cJSON_IsString(jtid) && jtid->valuestring) ? jtid->valuestring : "";
        bool emit_done = false;
        char done_rid[80] = {0};
        char done_tid[80] = {0};
        void (*cb)(const char *, const char *, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        live_run_t *r = find_or_create_run(live, rid, tid);
        if (r) {
            r->audio_done = true;
            if (!r->stopped && !r->completed_sent &&
                (r->chunks_received == 0 || r->chunks_played >= r->chunks_received)) {
                r->completed_pending = true;
                emit_done = true;
                snprintf(done_rid, sizeof(done_rid), "%s", r->run_id);
                snprintf(done_tid, sizeof(done_tid), "%s", r->turn_id);
            }
        }
        cb = live->cbs.on_audio_done;
        ud = live->user_data;
        live_unlock(live);
        if (emit_done) {
            (void)try_send_playback_completed(live, done_rid, done_tid);
        }
        if (cb) {
            cb(rid, tid, ud);
        }
    } else if (strcmp(action, "response.audio.stop") == 0) {
        const cJSON *jrid = data ? cJSON_GetObjectItemCaseSensitive(data, "run_id") : NULL;
        const cJSON *jtid = data ? cJSON_GetObjectItemCaseSensitive(data, "turn_id") : NULL;
        const cJSON *jrsn = data ? cJSON_GetObjectItemCaseSensitive(data, "reason") : NULL;
        const char *rid = (cJSON_IsString(jrid) && jrid->valuestring) ? jrid->valuestring : "";
        const char *tid = (cJSON_IsString(jtid) && jtid->valuestring) ? jtid->valuestring : "";
        const char *rsn = (cJSON_IsString(jrsn) && jrsn->valuestring) ? jrsn->valuestring : "barge-in";
        int32_t (*cb)(const char *, const char *, const char *, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        svc_live_decim3_reset(&live->decim3);
        live_run_t *r = find_or_create_run(live, rid, tid);
        if (r) r->stopped = true;
        live->speech_barge_in_accepted = true;
        live->speech_during_speaking = false;
        live->rejected_anon_pending = 0;
        live->cur_speech_turn[0] = '\0';
        if (live->speech_done_seen) {
            live->speech_done_seen = false;
            live->watchdog_armed = true;
            live->watchdog_deadline_ms = orb_net_now_ms() + live->reply_watchdog_ms;
        }
        cb = live->cbs.on_audio_stop;
        ud = live->user_data;
        live_unlock(live);
        int32_t played_ms = 0;
        if (cb) {
            played_ms = cb(rid, tid, rsn, ud);
        }
        if (played_ms >= 0 && rid[0]) {
            int src = svc_live_playback_stopped(live, rid, tid, (uint32_t)played_ms);
            if (src == ORB_NET_ERR_QUEUE_FULL || src == ORB_NET_ERR_TIMEOUT || src == ORB_NET_ERR_NOMEM) {
                live_lock(live);
                if (live->ws) {
                    live_run_t *r2 = find_or_create_run(live, rid, tid);
                    if (r2 && !r2->stopped_sent) {
                        r2->stopped_pending = true;
                        r2->stopped_played_ms = (uint32_t)played_ms;
                    }
                }
                live_unlock(live);
            }
        }
        if (svc_live_get_state(live) == SVC_LIVE_STATE_SPEAKING) {
            set_state(live, SVC_LIVE_STATE_READY);
        }
    } else if (strcmp(action, "response.interrupted") == 0) {
        const cJSON *jrid = data ? cJSON_GetObjectItemCaseSensitive(data, "run_id") : NULL;
        const cJSON *jtid = data ? cJSON_GetObjectItemCaseSensitive(data, "turn_id") : NULL;
        const cJSON *jrsn = data ? cJSON_GetObjectItemCaseSensitive(data, "reason") : NULL;
        const cJSON *jtxt = data ? cJSON_GetObjectItemCaseSensitive(data, "text") : NULL;
        const char *rid = (cJSON_IsString(jrid) && jrid->valuestring) ? jrid->valuestring : "";
        const char *tid = (cJSON_IsString(jtid) && jtid->valuestring) ? jtid->valuestring : "";
        const char *rsn = (cJSON_IsString(jrsn) && jrsn->valuestring) ? jrsn->valuestring : "barge-in";
        /* Preserve NULL when `text` is absent/non-string so consumers distinguish
         * "no calibration text" from a real spoken prefix. */
        const char *txt = (cJSON_IsString(jtxt) && jtxt->valuestring) ? jtxt->valuestring : NULL;
        void (*cb)(const char *, const char *, const char *, const char *, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        svc_live_decim3_reset(&live->decim3);
        live_run_t *r = find_or_create_run(live, rid, tid);
        if (r) r->stopped = true;
        live->speech_barge_in_accepted = true;
        live->speech_during_speaking = false;
        live->rejected_anon_pending = 0;
        cb = live->cbs.on_interrupted;
        ud = live->user_data;
        live_unlock(live);
        if (svc_live_get_state(live) == SVC_LIVE_STATE_SPEAKING) {
            set_state(live, SVC_LIVE_STATE_READY);
        }
        if (cb) {
            cb(rid, tid, rsn, txt, ud);
        }
    } else if (strcmp(action, "input.transcript.revised") == 0) {
        const cJSON *jtxt = data ? cJSON_GetObjectItemCaseSensitive(data, "text") : NULL;
        if (!cJSON_IsString(jtxt) && data) {
            jtxt = cJSON_GetObjectItemCaseSensitive(data, "revised_text");
        }
        const cJSON *jstb = data ? cJSON_GetObjectItemCaseSensitive(data, "stable_text") : NULL;
        const char *txt = (cJSON_IsString(jtxt) && jtxt->valuestring) ? jtxt->valuestring : "";
        const char *stb = (cJSON_IsString(jstb) && jstb->valuestring) ? jstb->valuestring : txt;
        const char *trn = extract_turn_id(data);
        bool rejected = false;
        void (*rev_cb)(const char *, const char *, const char *, void *) = NULL;
        void (*tr_ex_cb)(svc_live_role_t, const char *, const char *, const char *, const char *, bool, bool, void *) = NULL;
        void (*tr_cb)(svc_live_role_t, const char *, const char *, bool, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        if (trn[0] && is_turn_rejected_locked(live, trn)) {
            rejected = true;
        } else if (!live->in_user_speech && live->rejected_anon_pending > 0) {
            rejected = true;
            if (trn[0]) {
                mark_turn_rejected_locked(live, trn);
                live->rejected_anon_pending--;
            }
        } else if (live->in_user_speech && live->speech_during_speaking && trn[0]) {
            snprintf(live->cur_speech_turn, sizeof(live->cur_speech_turn), "%s", trn);
        }
        rev_cb = live->cbs.on_transcript_revised;
        tr_ex_cb = live->cbs.on_transcript_ex;
        tr_cb = live->cbs.on_transcript;
        ud = live->user_data;
        live_unlock(live);
        if (!rejected) {
            if (rev_cb) {
                rev_cb(txt, stb, trn, ud);
            } else if (tr_ex_cb) {
                tr_ex_cb(SVC_LIVE_ROLE_USER, txt, stb, "", trn, false, false, ud);
            } else if (tr_cb) {
                tr_cb(SVC_LIVE_ROLE_USER, txt, stb, false, ud);
            }
        } else if (tr_ex_cb) {
            tr_ex_cb(SVC_LIVE_ROLE_USER, txt, stb, "", trn, false, true, ud);
        }
    } else if (strcmp(action, "input.transcript.updated") == 0 ||
               strcmp(action, "input.transcript.done") == 0) {
        bool is_final = (strcmp(action, "input.transcript.done") == 0);
        const cJSON *jtxt = data ? cJSON_GetObjectItemCaseSensitive(data, "text") : NULL;
        const cJSON *jstb = data ? cJSON_GetObjectItemCaseSensitive(data, "stable_text") : NULL;
        const char *txt = (cJSON_IsString(jtxt) && jtxt->valuestring) ? jtxt->valuestring : "";
        const char *stb = (cJSON_IsString(jstb) && jstb->valuestring) ? jstb->valuestring : txt;
        const char *trn = extract_turn_id(data);
        bool rejected = false;
        void (*ex_cb)(svc_live_role_t, const char *, const char *, const char *, const char *, bool, bool, void *) = NULL;
        void (*cb)(svc_live_role_t, const char *, const char *, bool, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        if (trn[0] && is_turn_rejected_locked(live, trn)) {
            rejected = true;
        } else if (!live->in_user_speech && live->rejected_anon_pending > 0) {
            rejected = true;
            if (trn[0]) {
                mark_turn_rejected_locked(live, trn);
                live->rejected_anon_pending--;
            } else if (is_final) {
                live->rejected_anon_pending--;
            }
        } else if (live->speech_during_speaking && !live->speech_barge_in_accepted) {
            /*
             * Overlapping speech still awaiting server decision (response.audio.stop
             * or input.completed): preserve turn_id without prematurely rejecting.
             */
            if (trn[0]) {
                snprintf(live->cur_speech_turn, sizeof(live->cur_speech_turn), "%s", trn);
            }
            if (is_final) {
                live->speech_done_seen = true;
            }
        }

        if (is_final && !rejected && live->state == SVC_LIVE_STATE_READY &&
            !live->speech_during_speaking) {
            /* Arm 10s reply watchdog ONLY for non-pending user turns in READY */
            live->watchdog_armed = true;
            live->watchdog_deadline_ms = orb_net_now_ms() + live->reply_watchdog_ms;
        }
        ex_cb = live->cbs.on_transcript_ex;
        cb = live->cbs.on_transcript;
        ud = live->user_data;
        live_unlock(live);
        if (ex_cb) {
            ex_cb(SVC_LIVE_ROLE_USER, txt, stb, "", trn, is_final, rejected, ud);
        } else if (cb && !rejected) {
            cb(SVC_LIVE_ROLE_USER, txt, stb, is_final, ud);
        }
    } else if (strcmp(action, "output.transcript.updated") == 0 ||
               strcmp(action, "output.transcript.done") == 0) {
        bool is_final = (strcmp(action, "output.transcript.done") == 0);
        const cJSON *jtxt = data ? cJSON_GetObjectItemCaseSensitive(data, "text") : NULL;
        const cJSON *jrid = data ? cJSON_GetObjectItemCaseSensitive(data, "run_id") : NULL;
        const char *txt = (cJSON_IsString(jtxt) && jtxt->valuestring) ? jtxt->valuestring : "";
        const char *rid = (cJSON_IsString(jrid) && jrid->valuestring) ? jrid->valuestring : "";
        const char *trn = extract_turn_id(data);
        void (*ex_cb)(svc_live_role_t, const char *, const char *, const char *, const char *, bool, bool, void *) = NULL;
        void (*cb)(svc_live_role_t, const char *, const char *, bool, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        live->watchdog_armed = false;
        ex_cb = live->cbs.on_transcript_ex;
        cb = live->cbs.on_transcript;
        ud = live->user_data;
        live_unlock(live);
        if (ex_cb) {
            ex_cb(SVC_LIVE_ROLE_BOT, txt, txt, rid, trn, is_final, false, ud);
        } else if (cb) {
            cb(SVC_LIVE_ROLE_BOT, txt, txt, is_final, ud);
        }
    } else if (strcmp(action, "response.ended") == 0) {
        const cJSON *jrid = data ? cJSON_GetObjectItemCaseSensitive(data, "run_id") : NULL;
        const cJSON *jtid = data ? cJSON_GetObjectItemCaseSensitive(data, "turn_id") : NULL;
        const cJSON *jsts = data ? cJSON_GetObjectItemCaseSensitive(data, "status") : NULL;
        const char *rid = (cJSON_IsString(jrid) && jrid->valuestring) ? jrid->valuestring : "";
        const char *tid = (cJSON_IsString(jtid) && jtid->valuestring) ? jtid->valuestring : "";
        const char *sts = (cJSON_IsString(jsts) && jsts->valuestring) ? jsts->valuestring : "";
        void (*cb)(const char *, const char *, const char *, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        cb = live->cbs.on_response_ended;
        ud = live->user_data;
        live_unlock(live);
        if (cb) {
            cb(rid, tid, sts, ud);
        }
    } else if (strcmp(action, "response.function_call_arguments.done") == 0) {
        const cJSON *jcid = data ? cJSON_GetObjectItemCaseSensitive(data, "call_id") : NULL;
        const cJSON *jname = data ? cJSON_GetObjectItemCaseSensitive(data, "name") : NULL;
        const cJSON *jargs = data ? cJSON_GetObjectItemCaseSensitive(data, "arguments") : NULL;
        const char *call_id = (cJSON_IsString(jcid) && jcid->valuestring) ? jcid->valuestring : NULL;
        const char *name = (cJSON_IsString(jname) && jname->valuestring) ? jname->valuestring : "";

        bool should_handle = false;
        void (*emo_cb)(svc_live_emotion_t, const char *, float, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        live->watchdog_armed = false;
        if (call_id && !call_already_handled(live, call_id)) {
            mark_call_handled(live, call_id);
            add_pending_call(live, call_id);
            should_handle = true;
            emo_cb = live->cbs.on_emotion;
            ud = live->user_data;
        }
        live_unlock(live);

        if (should_handle) {
            svc_live_emotion_t emo = SVC_EMO_NEUTRAL;
            char emo_str[32];
            float intensity = 0.5f;
            const char *args_raw = (cJSON_IsString(jargs) && jargs->valuestring)
                                   ? jargs->valuestring : NULL;
            svc_live_parse_emotion_args(args_raw, &emo, emo_str, sizeof(emo_str), &intensity);

            if (strcmp(name, "set_emotion") == 0 && emo_cb) {
                emo_cb(emo, emo_str, intensity, ud);
            }

            /* Immediately reply with function_call_output (non-blocking for audio) */
            char out_str[128];
            snprintf(out_str, sizeof(out_str),
                     "{\"status\":\"applied\",\"emotion\":\"%s\",\"intensity\":%.2f}",
                     emo_str, (double)intensity);

            cJSON *reply = cJSON_CreateObject();
            cJSON_AddStringToObject(reply, "action", "conversation.item.create");
            cJSON *item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "type", "function_call_output");
            cJSON_AddStringToObject(item, "call_id", call_id);
            cJSON_AddStringToObject(item, "output", out_str);
            cJSON_AddItemToObject(reply, "item", item);
            send_cjson(live, reply);
            cJSON_Delete(reply);
        }
    } else if (strcmp(action, "conversation.item.created") == 0) {
        const cJSON *item = data ? cJSON_GetObjectItemCaseSensitive(data, "item") : NULL;
        const cJSON *jcid = item ? cJSON_GetObjectItemCaseSensitive(item, "call_id") : NULL;
        const char *call_id = (cJSON_IsString(jcid) && jcid->valuestring) ? jcid->valuestring : NULL;
        bool popped = false;
        live_lock(live);
        if (call_id && pop_pending_call(live, call_id)) {
            popped = true;
        }
        live_unlock(live);
        if (popped) {
            cJSON *req = cJSON_CreateObject();
            cJSON_AddStringToObject(req, "action", "response.create");
            cJSON *resp = cJSON_CreateObject();
            cJSON *cids = cJSON_CreateArray();
            cJSON_AddItemToArray(cids, cJSON_CreateString(call_id));
            cJSON_AddItemToObject(resp, "call_ids", cids);
            cJSON_AddItemToObject(req, "response", resp);
            send_cjson(live, req);
            cJSON_Delete(req);
        }
    } else if (strcmp(action, "error") == 0) {
        const cJSON *err_obj = data ? cJSON_GetObjectItemCaseSensitive(data, "error") : NULL;
        const cJSON *jcode = data ? cJSON_GetObjectItemCaseSensitive(data, "code") : NULL;
        const cJSON *jmsg = data ? cJSON_GetObjectItemCaseSensitive(data, "message") : NULL;
        if (!cJSON_IsString(jcode) && cJSON_IsObject(err_obj)) {
            jcode = cJSON_GetObjectItemCaseSensitive(err_obj, "code");
        }
        if (!cJSON_IsString(jmsg) && cJSON_IsObject(err_obj)) {
            jmsg = cJSON_GetObjectItemCaseSensitive(err_obj, "message");
        }
        const char *code = (cJSON_IsString(jcode) && jcode->valuestring) ? jcode->valuestring : "error";
        const char *msg = (cJSON_IsString(jmsg) && jmsg->valuestring) ? jmsg->valuestring : "";

        bool retry_fresh = false;
        bool voice_fallback = false;
        char vname_copy[64] = {0};
        void (*err_cb)(const char *, const char *, void *) = NULL;
        void *ud = NULL;
        live_lock(live);
        /* If re-attaching a stale session_id failed, transparently start a fresh session */
        if (live->state == SVC_LIVE_STATE_ATTACHING && live->tried_saved_session) {
            live->session_id[0] = '\0';
            retry_fresh = true;
        } else if (live->state == SVC_LIVE_STATE_CONFIGURING && live->awaiting_voice_change) {
            live->awaiting_voice_change = false;
            voice_fallback = true;
            snprintf(vname_copy, sizeof(vname_copy), "%s", live->voice_name);
            err_cb = live->cbs.on_error;
            ud = live->user_data;
        } else {
            err_cb = live->cbs.on_error;
            ud = live->user_data;
        }
        live_unlock(live);

        if (retry_fresh) {
            send_attach_session(live, false);
        } else if (voice_fallback) {
            LIVE_LOGW("change_voice('%s') failed (code=%s msg=%s); degrading gracefully",
                      vname_copy, code, msg);
            if (err_cb) {
                err_cb(code, msg, ud);
            }
            finish_handshake_ready(live);
        } else if (err_cb) {
            err_cb(code, msg, ud);
        }
    }

    cJSON_Delete(root);
}

static void live_ws_event_cb(orb_ws_t *ws, const orb_ws_event_t *evt, void *user_data)
{
    svc_live_t *live = (svc_live_t *)user_data;
    if (!live || !evt) return;

    live_lock(live);
    /* Ignore trailing events from a detached/closing socket */
    if (live->ws != ws) {
        live_unlock(live);
        return;
    }
    live_unlock(live);

    switch (evt->type) {
        case ORB_WS_EVT_CONNECTED: {
            live_lock(live);
            bool has_saved = (live->session_id[0] != '\0');
            live_unlock(live);
            set_state(live, SVC_LIVE_STATE_ATTACHING);
            send_attach_session(live, has_saved);
            break;
        }

        case ORB_WS_EVT_TEXT:
            if (evt->data && evt->len > 0) {
                handle_text_event(live, (const char *)evt->data, evt->len);
            }
            break;

        case ORB_WS_EVT_BINARY: {
            if (!evt->data || evt->len == 0) break;

            svc_live_audio_chunk_t chunk;
            memset(&chunk, 0, sizeof(chunk));

            bool emit_chunk = true;
            void (*cb)(const svc_live_audio_chunk_t *, void *) = NULL;
            void *ud = NULL;
            live_lock(live);
            live->watchdog_armed = false;
            uint16_t ch = live->out_channels ? live->out_channels : 1U;
            chunk.channels = ch;

            if (live->pending_ctx.valid) {
                snprintf(chunk.run_id, sizeof(chunk.run_id), "%s", live->pending_ctx.run_id);
                snprintf(chunk.turn_id, sizeof(chunk.turn_id), "%s", live->pending_ctx.turn_id);
                snprintf(chunk.chunk_id, sizeof(chunk.chunk_id), "%s", live->pending_ctx.chunk_id);
                chunk.duration_ms = live->pending_ctx.duration_ms;
                live->pending_ctx.valid = false;
            } else {
                snprintf(chunk.run_id, sizeof(chunk.run_id), "%s", live->active_run_id);
                snprintf(chunk.turn_id, sizeof(chunk.turn_id), "%s", live->active_turn_id);
            }

            /* Resolve downlink raw sample rate:
             * 1. Explicit media.configured sample_rate takes top priority.
             * 2. Otherwise infer from response.audio.context duration_ms & byte length.
             * 3. Fallback to poc05 default (48 kHz) or standard default (16 kHz). */
            uint32_t raw_sr;
            if (live->media_sr_configured && live->out_sample_rate > 0U) {
                raw_sr = live->out_sample_rate;
            } else {
                uint32_t inferred = svc_live_infer_sample_rate(evt->len, ch, chunk.duration_ms);
                if (inferred > 0U) {
                    live->out_sample_rate = inferred;
                    raw_sr = inferred;
                } else {
                    raw_sr = live->out_sample_rate ? live->out_sample_rate
                                                   : (live->poc05_mode ? 48000U : 16000U);
                }
            }

            if (raw_sr == 48000U && ch == 1U) {
                size_t in_samples = evt->len / sizeof(int16_t);
                size_t need_out = (in_samples + 2U) / 3U;
                if (need_out == 0U) {
                    emit_chunk = false;
                } else {
                    if (need_out > live->resample_cap) {
                        size_t new_cap = live->resample_cap ? live->resample_cap * 2U : 2048U;
                        while (new_cap < need_out) new_cap *= 2U;
                        int16_t *nb = (int16_t *)orb_net_realloc(live->resample_buf,
                                                                 new_cap * sizeof(int16_t));
                        if (!nb) {
                            emit_chunk = false;
                        } else {
                            live->resample_buf = nb;
                            live->resample_cap = new_cap;
                        }
                    }
                    if (emit_chunk) {
                        size_t out_n = svc_live_decim3_process(&live->decim3,
                                                               (const int16_t *)evt->data,
                                                               in_samples,
                                                               live->resample_buf,
                                                               live->resample_cap);
                        if (out_n == 0U) {
                            emit_chunk = false;
                        } else {
                            chunk.pcm = (const uint8_t *)live->resample_buf;
                            chunk.pcm_len = out_n * sizeof(int16_t);
                            chunk.sample_rate = 16000U;
                        }
                    }
                }
            } else {
                chunk.pcm = evt->data;
                chunk.pcm_len = evt->len;
                chunk.sample_rate = raw_sr;
            }

            if (emit_chunk) {
                if (chunk.duration_ms == 0U) {
                    uint32_t bps = chunk.sample_rate * chunk.channels * 2U;
                    chunk.duration_ms = bps ? (uint32_t)((chunk.pcm_len * 1000ULL + bps / 2U) / bps) : 0U;
                }
                if (chunk.run_id[0]) {
                    snprintf(live->active_run_id, sizeof(live->active_run_id), "%s", chunk.run_id);
                    snprintf(live->active_turn_id, sizeof(live->active_turn_id), "%s", chunk.turn_id);
                    live_run_t *r = find_or_create_run(live, chunk.run_id, chunk.turn_id);
                    if (r) {
                        r->chunks_received++;
                    }
                }
                cb = live->cbs.on_audio_chunk;
                ud = live->user_data;
            }
            live_unlock(live);

            if (emit_chunk && cb) {
                cb(&chunk, ud);
            }
            break;
        }

        case ORB_WS_EVT_ERROR: {
            void (*cb)(const char *, const char *, void *) = NULL;
            void *ud = NULL;
            live_lock(live);
            cb = live->cbs.on_error;
            ud = live->user_data;
            live_unlock(live);
            if (cb) {
                cb("ws_error", evt->err_msg ? evt->err_msg : "websocket error", ud);
            }
            break;
        }

        case ORB_WS_EVT_CLOSED: {
            svc_live_state_t next_st = SVC_LIVE_STATE_DISCONNECTED;
            live_lock(live);
            live->conn_gen++;
            reset_conn_protocol_state_locked(live);
            if (!live->manual_disconnect && live->auto_reconnect) {
                live->reconnect_pending = true;
                uint32_t delay = live->backoff_ms ? live->backoff_ms : 1000;
                live->reconnect_at_ms = orb_net_now_ms() + delay;
                live->backoff_ms = (delay < 30000) ? (delay * 2) : 30000;
                if (live->backoff_ms > 30000) live->backoff_ms = 30000;
                next_st = SVC_LIVE_STATE_RECONNECT_WAIT;
            }
            live_unlock(live);
            set_state(live, next_st);
            break;
        }
    }
}

svc_live_t *svc_live_create(const svc_live_config_t *cfg)
{
    svc_live_t *live = (svc_live_t *)orb_net_calloc(1, sizeof(svc_live_t));
    if (!live) return NULL;

#ifdef ESP_PLATFORM
    live->mu = xSemaphoreCreateRecursiveMutex();
    if (!live->mu) {
        orb_net_free(live);
        return NULL;
    }
#else
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&live->mu, &attr);
    pthread_mutexattr_destroy(&attr);
#endif

    snprintf(live->url, sizeof(live->url), "%s",
             (cfg && cfg->url) ? cfg->url : SVC_LIVE_DEFAULT_URL);
    if (cfg && cfg->api_key && cfg->api_key[0]) {
        snprintf(live->api_key_override, sizeof(live->api_key_override), "%s", cfg->api_key);
    }
    live->has_custom_persona_prompt = (cfg && cfg->persona_prompt && cfg->persona_prompt[0] != '\0');
    live->has_custom_instructions   = (cfg && cfg->instructions && cfg->instructions[0] != '\0');
    snprintf(live->persona_name, sizeof(live->persona_name), "%s",
             (cfg && cfg->persona_name) ? cfg->persona_name : DEFAULT_PERSONA_NAME);
    snprintf(live->persona_prompt, sizeof(live->persona_prompt), "%s",
             live->has_custom_persona_prompt ? cfg->persona_prompt : DEFAULT_PERSONA_PROMPT);
    snprintf(live->instructions, sizeof(live->instructions), "%s",
             live->has_custom_instructions ? cfg->instructions : DEFAULT_INSTRUCTIONS);

    live->auto_reconnect = cfg ? cfg->auto_reconnect : true;
    live->mic_enabled = cfg ? cfg->mic_enabled_on_open : true;
    svc_live_compat_mode_t cmode = cfg ? cfg->compat_mode : SVC_LIVE_COMPAT_AUTO;
    if (cmode == SVC_LIVE_COMPAT_POC05) {
        live->poc05_mode = true;
    } else if (cmode == SVC_LIVE_COMPAT_MOSI) {
        live->poc05_mode = false;
    } else {
        live->poc05_mode = svc_live_url_is_poc05(live->url);
    }
    /* On poc05, skip session.update when caller did not supply custom persona_prompt/instructions
     * so poc05's prefix-warm LLM KV cache remains valid and no set_emotion tool prompt is injected. */
    live->skip_session_update = live->poc05_mode &&
                                !live->has_custom_persona_prompt &&
                                !live->has_custom_instructions;
    if (live->poc05_mode) {
        const char *vname = (cfg && cfg->voice_name) ? cfg->voice_name : SVC_LIVE_POC05_DEFAULT_VOICE;
        snprintf(live->voice_name, sizeof(live->voice_name), "%s", vname);
    }
    live->connect_timeout_ms = (cfg && cfg->connect_timeout_ms) ? cfg->connect_timeout_ms : 10000;
    live->ping_interval_ms = (cfg && cfg->ping_interval_ms) ? cfg->ping_interval_ms : SVC_LIVE_DEFAULT_PING_MS;
    live->reply_watchdog_ms = (cfg && cfg->reply_watchdog_ms) ? cfg->reply_watchdog_ms : SVC_LIVE_DEFAULT_WATCHDOG_MS;
    if (cfg) {
        live->cbs = cfg->cbs;
        live->user_data = cfg->user_data;
    }
    live->media_sr_configured = false;
    live->out_sample_rate = live->poc05_mode ? 48000U : 16000U;
    live->out_channels = 1U;
    svc_live_decim3_reset(&live->decim3);
    live->backoff_ms = 1000;
    return live;
}

static void live_ws_tx_result_cb(orb_ws_t *ws, const orb_ws_tx_result_t *res, void *user_data)
{
    svc_live_t *live = (svc_live_t *)user_data;
    if (!live || !res || res->outcome != ORB_WS_TX_OUTCOME_FAILED) return;
    if (res->tx_class != ORB_WS_TX_CONTROL) return;

    void (*err_cb)(const char *, const char *, void *) = NULL;
    void *ud = NULL;
    live_lock(live);
    if (live->ws == ws) {
        err_cb = live->cbs.on_error;
        ud = live->user_data;
    }
    live_unlock(live);
    if (err_cb) {
        err_cb("ws_tx_failed", "websocket control write failed", ud);
    }
}

static void live_close_and_destroy_ws(orb_ws_t *ws, bool graceful)
{
    if (!ws) return;
    if (graceful && orb_ws_is_connected(ws)) {
        orb_ws_close(ws, 1000, "idle disconnect");
        uint64_t wait_end = orb_net_now_ms() + 250;
        while (orb_ws_is_connected(ws) && orb_net_now_ms() < wait_end) {
            orb_net_sleep_ms(10);
        }
    }
    orb_ws_destroy(ws);
}

static int live_open_ws(svc_live_t *live)
{
    live_lock(live);
    orb_ws_t *old_ws = live->ws;
    live->ws = NULL;
    live->conn_gen++;
    reset_conn_protocol_state_locked(live);
    live_unlock(live);

    live_close_and_destroy_ws(old_ws, false);

    /* Keep credential/header buffers off the worker stack (esp. 6 KiB PSRAM stack). */
    char *key_buf = NULL;
    const char *key = live->api_key_override[0] ? live->api_key_override : NULL;
    if (!key) {
        key_buf = (char *)orb_net_calloc(1, 256);
        if (!key_buf) return ORB_NET_ERR_NOMEM;
        if (!svc_live_resolve_api_key(key_buf, 256, NULL)) {
            orb_net_free(key_buf);
            return ORB_NET_ERR_INVALID;
        }
        key = key_buf;
    }

    size_t auth_cap = strlen(key) + 16U;
    char *auth_val = (char *)orb_net_malloc(auth_cap);
    if (!auth_val) {
        if (key_buf) {
            memset(key_buf, 0, 256);
            orb_net_free(key_buf);
        }
        return ORB_NET_ERR_NOMEM;
    }
    snprintf(auth_val, auth_cap, "Bearer %s", key);
    orb_http_header_t hdrs[1] = {
        {.name = "Authorization", .value = auth_val},
    };

    orb_ws_config_t wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    wcfg.url = live->url;
    wcfg.headers = hdrs;
    wcfg.header_count = 1;
    wcfg.connect_timeout_ms = live->connect_timeout_ms;
    wcfg.rx_buf_size = 32 * 1024;
    wcfg.on_event = live_ws_event_cb;
    wcfg.on_tx_result = live_ws_tx_result_cb;
    wcfg.user_data = live;

    set_state(live, SVC_LIVE_STATE_CONNECTING);
    live_lock(live);
    live->ws = orb_ws_connect(&wcfg);
    bool ok = (live->ws != NULL);
    live_unlock(live);

    memset(auth_val, 0, auth_cap);
    orb_net_free(auth_val);
    if (key_buf) {
        memset(key_buf, 0, 256);
        orb_net_free(key_buf);
    }

    if (!ok) {
        set_state(live, SVC_LIVE_STATE_DISCONNECTED);
        return ORB_NET_ERR_IO;
    }
    return ORB_NET_OK;
}

int svc_live_connect(svc_live_t *live)
{
    if (!live) return ORB_NET_ERR_INVALID;
    live_lock(live);
    live->manual_disconnect = false;
    live->reconnect_pending = false;
    live->backoff_ms = 1000;
    live_unlock(live);
    return live_open_ws(live);
}

void svc_live_disconnect(svc_live_t *live)
{
    if (!live) return;
    live_lock(live);
    live->manual_disconnect = true;
    live->reconnect_pending = false;
    live->conn_gen++;
    reset_conn_protocol_state_locked(live);
    orb_ws_t *old_ws = live->ws;
    live->ws = NULL;
    live_unlock(live);

    live_close_and_destroy_ws(old_ws, true);
    set_state(live, SVC_LIVE_STATE_DISCONNECTED);
}

void svc_live_destroy(svc_live_t *live)
{
    if (!live) return;
    svc_live_disconnect(live);
    memset(live->api_key_override, 0, sizeof(live->api_key_override));
    if (live->resample_buf) {
        orb_net_free(live->resample_buf);
        live->resample_buf = NULL;
        live->resample_cap = 0;
    }
#ifdef ESP_PLATFORM
    if (live->mu) {
        vSemaphoreDelete(live->mu);
        live->mu = NULL;
    }
#else
    pthread_mutex_destroy(&live->mu);
#endif
    orb_net_free(live);
}

static void poll_retry_pending_playback_acks(svc_live_t *live)
{
    for (int i = 0; i < LIVE_MAX_RUNS; i++) {
        bool do_stop = false;
        bool do_comp = false;
        char rid[80] = {0};
        char tid[80] = {0};
        uint32_t played_ms = 0;

        live_lock(live);
        bool active = (live->ws != NULL &&
                       (live->state == SVC_LIVE_STATE_READY || live->state == SVC_LIVE_STATE_SPEAKING));
        if (active && live->runs[i].used) {
            if (live->runs[i].stopped_pending && !live->runs[i].stopped_sent) {
                do_stop = true;
                played_ms = live->runs[i].stopped_played_ms;
                snprintf(rid, sizeof(rid), "%s", live->runs[i].run_id);
                snprintf(tid, sizeof(tid), "%s", live->runs[i].turn_id);
            } else if (live->runs[i].completed_pending &&
                       !live->runs[i].stopped && !live->runs[i].completed_sent) {
                do_comp = true;
                snprintf(rid, sizeof(rid), "%s", live->runs[i].run_id);
                snprintf(tid, sizeof(tid), "%s", live->runs[i].turn_id);
            }
        }
        live_unlock(live);

        if (do_stop) {
            int rc = svc_live_playback_stopped(live, rid, tid, played_ms);
            if (rc == ORB_NET_ERR_QUEUE_FULL || rc == ORB_NET_ERR_CLOSED) {
                return;
            }
        } else if (do_comp) {
            int rc = try_send_playback_completed(live, rid, tid);
            if (rc == ORB_NET_ERR_QUEUE_FULL || rc == ORB_NET_ERR_CLOSED) {
                return;
            }
        }
    }
}

void svc_live_poll(svc_live_t *live)
{
    if (!live) return;
    uint64_t now = orb_net_now_ms();

    /* 0. Retry any playback.stopped / playback.completed deferred by WS backpressure */
    poll_retry_pending_playback_acks(live);

    /* 1. 10-second reply watchdog (guards post-barge-in silent server) */
    bool fire_wd = false;
    bool state_to_ready = false;
    void (*wd_cb)(void *) = NULL;
    void *ud = NULL;

    live_lock(live);
    if (live->watchdog_armed && now >= live->watchdog_deadline_ms) {
        live->watchdog_armed = false;
        fire_wd = true;
        if (live->state == SVC_LIVE_STATE_SPEAKING) {
            state_to_ready = true;
        }
        wd_cb = live->cbs.on_watchdog_timeout;
        ud = live->user_data;
    }

    /* 2. Keepalive ping */
    bool send_ping = false;
    if ((live->state == SVC_LIVE_STATE_READY || live->state == SVC_LIVE_STATE_SPEAKING) &&
        live->ws && orb_ws_is_connected(live->ws) &&
        live->ping_interval_ms > 0 &&
        (now - live->last_ping_ms) >= live->ping_interval_ms) {
        send_ping = true;
    }

    /* 3. Exponential backoff reconnect */
    bool do_reconnect = false;
    if (live->reconnect_pending && !live->manual_disconnect && now >= live->reconnect_at_ms) {
        live->reconnect_pending = false;
        do_reconnect = true;
    }
    live_unlock(live);

    if (state_to_ready) {
        set_state(live, SVC_LIVE_STATE_READY);
    }
    if (fire_wd && wd_cb) {
        wd_cb(ud);
    }
    if (send_ping) {
        cJSON *ping = cJSON_CreateObject();
        if (ping) {
            cJSON_AddStringToObject(ping, "action", "ping");
            cJSON_AddNumberToObject(ping, "timestamp", (double)now);
            int prc = send_cjson(live, ping);
            cJSON_Delete(ping);
            if (prc == ORB_NET_OK) {
                live_lock(live);
                live->last_ping_ms = now;
                live_unlock(live);
            }
        }
    }
    if (do_reconnect) {
        if (live_open_ws(live) != ORB_NET_OK) {
            live_lock(live);
            if (live->auto_reconnect && !live->manual_disconnect) {
                uint32_t delay = live->backoff_ms ? live->backoff_ms : 1000;
                live->reconnect_pending = true;
                live->reconnect_at_ms = orb_net_now_ms() + delay;
                live->backoff_ms = (delay < 30000) ? (delay * 2) : 30000;
                if (live->backoff_ms > 30000) live->backoff_ms = 30000;
                live_unlock(live);
                set_state(live, SVC_LIVE_STATE_RECONNECT_WAIT);
            } else {
                live_unlock(live);
            }
        }
    }
}

int svc_live_send_pcm(svc_live_t *live, const uint8_t *pcm, size_t len)
{
    if (!live || !pcm || len == 0) return ORB_NET_ERR_INVALID;
    live_lock(live);
    orb_ws_t *ws = live->ws;
    svc_live_state_t st = live->state;
    live_unlock(live);
    if (!ws || (st != SVC_LIVE_STATE_READY && st != SVC_LIVE_STATE_SPEAKING)) {
        return ORB_NET_ERR_CLOSED;
    }
    return orb_ws_send_binary(ws, pcm, len);
}

int svc_live_set_mic(svc_live_t *live, bool enabled)
{
    if (!live) return ORB_NET_ERR_INVALID;
    live_lock(live);
    live->mic_enabled = enabled;
    orb_ws_t *ws = live->ws;
    live_unlock(live);
    if (!ws || !orb_ws_is_connected(ws)) {
        return ORB_NET_OK;
    }
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "action", "mic_state");
    cJSON_AddBoolToObject(msg, "enabled", enabled ? 1 : 0);
    int rc = send_cjson(live, msg);
    cJSON_Delete(msg);
    return rc;
}

int svc_live_chunk_played(svc_live_t *live, const char *run_id,
                          const char *turn_id, const char *chunk_id)
{
    if (!live || !chunk_id || !chunk_id[0]) return ORB_NET_ERR_INVALID;

    char rid_buf[80];
    char tid_buf[80];
    live_lock(live);
    if (!live->ws || (live->state != SVC_LIVE_STATE_READY && live->state != SVC_LIVE_STATE_SPEAKING)) {
        live_unlock(live);
        return ORB_NET_ERR_CLOSED;
    }
    const char *rid = (run_id && run_id[0]) ? run_id : live->active_run_id;
    const char *tid = (turn_id && turn_id[0]) ? turn_id : live->active_turn_id;
    if (!rid || !rid[0]) {
        live_unlock(live);
        return ORB_NET_ERR_INVALID;
    }
    snprintf(rid_buf, sizeof(rid_buf), "%s", rid);
    snprintf(tid_buf, sizeof(tid_buf), "%s", tid ? tid : "");
    live_unlock(live);

    cJSON *msg = cJSON_CreateObject();
    if (!msg) return ORB_NET_ERR_NOMEM;
    cJSON_AddStringToObject(msg, "action", "playback.chunk.completed");
    cJSON_AddStringToObject(msg, "run_id", rid_buf);
    cJSON_AddStringToObject(msg, "turn_id", tid_buf);
    cJSON_AddStringToObject(msg, "chunk_id", chunk_id);
    int rc = send_cjson(live, msg);
    cJSON_Delete(msg);

    if (rc != ORB_NET_OK) {
        /* Only advance chunks_played / completed_sent after WS enqueue succeeds */
        return rc;
    }

    bool emit_done = false;
    live_lock(live);
    if (live->ws) {
        live_run_t *r = find_or_create_run(live, rid_buf, tid_buf);
        if (r && !r->stopped) {
            r->chunks_played++;
            if (r->audio_done && !r->completed_sent && r->chunks_played >= r->chunks_received) {
                r->completed_pending = true;
                emit_done = true;
            }
        }
    }
    live_unlock(live);

    if (emit_done) {
        (void)try_send_playback_completed(live, rid_buf, tid_buf);
    }
    return ORB_NET_OK;
}

int svc_live_playback_stopped(svc_live_t *live, const char *run_id,
                              const char *turn_id, uint32_t played_audio_ms)
{
    if (!live) return ORB_NET_ERR_INVALID;

    char rid_buf[80];
    char tid_buf[80];
    live_lock(live);
    if (!live->ws || (live->state != SVC_LIVE_STATE_READY && live->state != SVC_LIVE_STATE_SPEAKING)) {
        live_unlock(live);
        return ORB_NET_ERR_CLOSED;
    }
    const char *rid = (run_id && run_id[0]) ? run_id : live->active_run_id;
    const char *tid = (turn_id && turn_id[0]) ? turn_id : live->active_turn_id;
    if (!rid || !rid[0]) {
        live_unlock(live);
        return ORB_NET_ERR_INVALID;
    }
    snprintf(rid_buf, sizeof(rid_buf), "%s", rid);
    snprintf(tid_buf, sizeof(tid_buf), "%s", tid ? tid : "");
    live_run_t *r = find_or_create_run(live, rid_buf, tid_buf);
    if (r) {
        r->stopped = true;
        r->completed_pending = false;
    }
    live_unlock(live);

    cJSON *msg = cJSON_CreateObject();
    if (!msg) return ORB_NET_ERR_NOMEM;
    cJSON_AddStringToObject(msg, "action", "playback.stopped");
    cJSON_AddStringToObject(msg, "run_id", rid_buf);
    cJSON_AddStringToObject(msg, "turn_id", tid_buf);
    cJSON_AddNumberToObject(msg, "played_audio_ms", (double)played_audio_ms);
    int rc = send_cjson(live, msg);
    cJSON_Delete(msg);

    if (rc == ORB_NET_OK) {
        live_lock(live);
        if (live->ws) {
            live_run_t *r2 = find_or_create_run(live, rid_buf, tid_buf);
            if (r2) {
                r2->stopped_sent = true;
                r2->stopped_pending = false;
            }
        }
        live_unlock(live);
    }
    return rc;
}

svc_live_state_t svc_live_get_state(const svc_live_t *live)
{
    if (!live) return SVC_LIVE_STATE_DISCONNECTED;
    svc_live_t *m = (svc_live_t *)live;
    live_lock(m);
    svc_live_state_t st = m->state;
    live_unlock(m);
    return st;
}

uint32_t svc_live_get_conn_gen(const svc_live_t *live)
{
    if (!live) return 0;
    svc_live_t *m = (svc_live_t *)live;
    live_lock(m);
    uint32_t gen = m->conn_gen;
    live_unlock(m);
    return gen;
}

const char *svc_live_get_session_id(const svc_live_t *live)
{
    return live ? live->session_id : "";
}

bool svc_live_get_ws_stats(const svc_live_t *live, orb_ws_tx_stats_t *out)
{
    if (!live || !out) return false;
    svc_live_t *m = (svc_live_t *)live;
    live_lock(m);
    orb_ws_t *ws = m->ws;
    live_unlock(m);
    return ws ? orb_ws_get_tx_stats(ws, out) : false;
}
