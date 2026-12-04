#include "svc_live.h"
#include "svc_live_internal.h"
#include "orb_platform_net.h"

#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#else
#include <pthread.h>
#endif

#define LIVE_MAX_RUNS         8
#define LIVE_MAX_HANDLED_CALL 16
#define LIVE_MAX_PEND_CALL    8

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
    char     turn_id[32];
    uint32_t chunks_received;
    uint32_t chunks_played;
    bool     audio_done;
    bool     stopped;
    bool     completed_sent;
} live_run_t;

typedef struct {
    bool     valid;
    char     run_id[80];
    char     turn_id[32];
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
    bool     auto_reconnect;
    bool     mic_enabled;
    uint32_t connect_timeout_ms;
    uint32_t ping_interval_ms;
    uint32_t reply_watchdog_ms;

    svc_live_state_t state;
    bool             manual_disconnect;
    bool             tried_saved_session;
    char             session_id[96];

    uint32_t out_sample_rate;
    uint16_t out_channels;

    /* Audio context pairing */
    live_audio_ctx_t pending_ctx;
    live_run_t       runs[LIVE_MAX_RUNS];
    char             active_run_id[80];
    char             active_turn_id[32];

    /* Tool call dedup & pending response.create tracking */
    char     handled_calls[LIVE_MAX_HANDLED_CALL][64];
    size_t   handled_call_pos;
    char     pending_calls[LIVE_MAX_PEND_CALL][64];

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
            if (live->runs[i].completed_sent || live->runs[i].stopped) {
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

static int send_attach_session(svc_live_t *live, bool use_saved_id)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "action", "attach_session");
    if (use_saved_id && live->session_id[0] != '\0') {
        cJSON_AddStringToObject(root, "session_id", live->session_id);
        live->tried_saved_session = true;
    } else {
        cJSON_AddNullToObject(root, "session_id");
        live->tried_saved_session = false;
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
    cJSON *persona = cJSON_CreateObject();
    cJSON_AddStringToObject(persona, "name", live->persona_name);
    cJSON_AddStringToObject(persona, "prompt", live->persona_prompt);
    cJSON_AddItemToObject(sess, "persona", persona);
    cJSON_AddStringToObject(sess, "instructions", live->instructions);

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

static int send_playback_completed(svc_live_t *live, const char *run_id, const char *turn_id)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "action", "playback.completed");
    cJSON_AddStringToObject(root, "run_id", run_id);
    cJSON_AddStringToObject(root, "turn_id", turn_id);
    int rc = send_cjson(live, root);
    cJSON_Delete(root);
    return rc;
}

static void handle_text_event(svc_live_t *live, const char *json_str, size_t len)
{
    cJSON *root = cJSON_ParseWithLength(json_str, len);
    if (!root) return;

    const cJSON *jact = cJSON_GetObjectItemCaseSensitive(root, "action");
    const char *action = (cJSON_IsString(jact) && jact->valuestring) ? jact->valuestring : "";
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");

    if (strcmp(action, "session_attached") == 0) {
        const cJSON *jsid = data ? cJSON_GetObjectItemCaseSensitive(data, "session_id") : NULL;
        if (cJSON_IsString(jsid) && jsid->valuestring) {
            snprintf(live->session_id, sizeof(live->session_id), "%s", jsid->valuestring);
        }
        live->backoff_ms = 1000;
        live->tried_saved_session = false;
        set_state(live, SVC_LIVE_STATE_CONFIGURING);
        send_session_update(live);
    } else if (strcmp(action, "session.updated") == 0) {
        send_media_configure(live);
    } else if (strcmp(action, "media.configured") == 0) {
        if (cJSON_IsObject(data)) {
            const cJSON *out_cfg = cJSON_GetObjectItemCaseSensitive(data, "output_audio");
            if (cJSON_IsObject(out_cfg)) {
                const cJSON *sr = cJSON_GetObjectItemCaseSensitive(out_cfg, "sample_rate");
                const cJSON *ch = cJSON_GetObjectItemCaseSensitive(out_cfg, "channels");
                if (cJSON_IsNumber(sr) && sr->valueint > 0) live->out_sample_rate = (uint32_t)sr->valueint;
                if (cJSON_IsNumber(ch) && ch->valueint > 0) live->out_channels = (uint16_t)ch->valueint;
            }
        }
        live->last_ping_ms = orb_net_now_ms();
        svc_live_set_mic(live, live->mic_enabled);
        set_state(live, SVC_LIVE_STATE_READY);
    } else if (strcmp(action, "response.audio.started") == 0) {
        live->watchdog_armed = false;
        const cJSON *jrid = data ? cJSON_GetObjectItemCaseSensitive(data, "run_id") : NULL;
        const cJSON *jtid = data ? cJSON_GetObjectItemCaseSensitive(data, "turn_id") : NULL;
        const cJSON *jknd = data ? cJSON_GetObjectItemCaseSensitive(data, "kind") : NULL;
        const char *rid = (cJSON_IsString(jrid) && jrid->valuestring) ? jrid->valuestring : "";
        const char *tid = (cJSON_IsString(jtid) && jtid->valuestring) ? jtid->valuestring : "";
        const char *kind = (cJSON_IsString(jknd) && jknd->valuestring) ? jknd->valuestring : "speech";
        if (rid[0]) {
            snprintf(live->active_run_id, sizeof(live->active_run_id), "%s", rid);
            snprintf(live->active_turn_id, sizeof(live->active_turn_id), "%s", tid);
            find_or_create_run(live, rid, tid);
        }
        set_state(live, SVC_LIVE_STATE_SPEAKING);
        if (live->cbs.on_audio_started) {
            live->cbs.on_audio_started(rid, tid, kind, live->user_data);
        }
    } else if (strcmp(action, "response.audio.context") == 0) {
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
    } else if (strcmp(action, "response.audio.done") == 0) {
        const cJSON *jrid = data ? cJSON_GetObjectItemCaseSensitive(data, "run_id") : NULL;
        const cJSON *jtid = data ? cJSON_GetObjectItemCaseSensitive(data, "turn_id") : NULL;
        const char *rid = (cJSON_IsString(jrid) && jrid->valuestring) ? jrid->valuestring : "";
        const char *tid = (cJSON_IsString(jtid) && jtid->valuestring) ? jtid->valuestring : "";
        live_run_t *r = find_or_create_run(live, rid, tid);
        if (r) {
            r->audio_done = true;
            if (!r->stopped && !r->completed_sent &&
                (r->chunks_received == 0 || r->chunks_played >= r->chunks_received)) {
                r->completed_sent = true;
                send_playback_completed(live, r->run_id, r->turn_id);
                if (live->state == SVC_LIVE_STATE_SPEAKING) {
                    set_state(live, SVC_LIVE_STATE_READY);
                }
            }
        }
        if (live->cbs.on_audio_done) {
            live->cbs.on_audio_done(rid, tid, live->user_data);
        }
    } else if (strcmp(action, "response.audio.stop") == 0) {
        const cJSON *jrid = data ? cJSON_GetObjectItemCaseSensitive(data, "run_id") : NULL;
        const cJSON *jtid = data ? cJSON_GetObjectItemCaseSensitive(data, "turn_id") : NULL;
        const cJSON *jrsn = data ? cJSON_GetObjectItemCaseSensitive(data, "reason") : NULL;
        const char *rid = (cJSON_IsString(jrid) && jrid->valuestring) ? jrid->valuestring : "";
        const char *tid = (cJSON_IsString(jtid) && jtid->valuestring) ? jtid->valuestring : "";
        const char *rsn = (cJSON_IsString(jrsn) && jrsn->valuestring) ? jrsn->valuestring : "barge-in";
        live_run_t *r = find_or_create_run(live, rid, tid);
        if (r) r->stopped = true;
        int32_t played_ms = 0;
        if (live->cbs.on_audio_stop) {
            played_ms = live->cbs.on_audio_stop(rid, tid, rsn, live->user_data);
        }
        if (played_ms >= 0 && rid[0]) {
            svc_live_playback_stopped(live, rid, tid, (uint32_t)played_ms);
        }
        if (live->state == SVC_LIVE_STATE_SPEAKING) {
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
        const char *txt = (cJSON_IsString(jtxt) && jtxt->valuestring) ? jtxt->valuestring : "";
        live_run_t *r = find_or_create_run(live, rid, tid);
        if (r) r->stopped = true;
        if (live->state == SVC_LIVE_STATE_SPEAKING) {
            set_state(live, SVC_LIVE_STATE_READY);
        }
        if (live->cbs.on_interrupted) {
            live->cbs.on_interrupted(rid, tid, rsn, txt, live->user_data);
        }
    } else if (strcmp(action, "input.transcript.updated") == 0 ||
               strcmp(action, "input.transcript.done") == 0) {
        bool is_final = (strcmp(action, "input.transcript.done") == 0);
        const cJSON *jtxt = data ? cJSON_GetObjectItemCaseSensitive(data, "text") : NULL;
        const cJSON *jstb = data ? cJSON_GetObjectItemCaseSensitive(data, "stable_text") : NULL;
        const char *txt = (cJSON_IsString(jtxt) && jtxt->valuestring) ? jtxt->valuestring : "";
        const char *stb = (cJSON_IsString(jstb) && jstb->valuestring) ? jstb->valuestring : txt;
        if (is_final) {
            /* Arm 10s reply watchdog (docs/api-notes.md §2.1 #5 & §7 #3) */
            live->watchdog_armed = true;
            live->watchdog_deadline_ms = orb_net_now_ms() + live->reply_watchdog_ms;
        }
        if (live->cbs.on_transcript) {
            live->cbs.on_transcript(SVC_LIVE_ROLE_USER, txt, stb, is_final, live->user_data);
        }
    } else if (strcmp(action, "output.transcript.updated") == 0 ||
               strcmp(action, "output.transcript.done") == 0) {
        live->watchdog_armed = false;
        bool is_final = (strcmp(action, "output.transcript.done") == 0);
        const cJSON *jtxt = data ? cJSON_GetObjectItemCaseSensitive(data, "text") : NULL;
        const char *txt = (cJSON_IsString(jtxt) && jtxt->valuestring) ? jtxt->valuestring : "";
        if (live->cbs.on_transcript) {
            live->cbs.on_transcript(SVC_LIVE_ROLE_BOT, txt, txt, is_final, live->user_data);
        }
    } else if (strcmp(action, "response.function_call_arguments.done") == 0) {
        live->watchdog_armed = false;
        const cJSON *jcid = data ? cJSON_GetObjectItemCaseSensitive(data, "call_id") : NULL;
        const cJSON *jname = data ? cJSON_GetObjectItemCaseSensitive(data, "name") : NULL;
        const cJSON *jargs = data ? cJSON_GetObjectItemCaseSensitive(data, "arguments") : NULL;
        const char *call_id = (cJSON_IsString(jcid) && jcid->valuestring) ? jcid->valuestring : NULL;
        const char *name = (cJSON_IsString(jname) && jname->valuestring) ? jname->valuestring : "";

        if (call_id && !call_already_handled(live, call_id)) {
            mark_call_handled(live, call_id);
            svc_live_emotion_t emo = SVC_EMO_NEUTRAL;
            char emo_str[32];
            float intensity = 0.5f;
            const char *args_raw = (cJSON_IsString(jargs) && jargs->valuestring)
                                   ? jargs->valuestring : NULL;
            svc_live_parse_emotion_args(args_raw, &emo, emo_str, sizeof(emo_str), &intensity);

            if (strcmp(name, "set_emotion") == 0 && live->cbs.on_emotion) {
                live->cbs.on_emotion(emo, emo_str, intensity, live->user_data);
            }

            /* Immediately reply with function_call_output (non-blocking for audio) */
            char out_str[128];
            snprintf(out_str, sizeof(out_str),
                     "{\"status\":\"applied\",\"emotion\":\"%s\",\"intensity\":%.2f}",
                     emo_str, (double)intensity);

            add_pending_call(live, call_id);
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
        if (call_id && pop_pending_call(live, call_id)) {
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
        const cJSON *jcode = data ? cJSON_GetObjectItemCaseSensitive(data, "code") : NULL;
        const cJSON *jmsg = data ? cJSON_GetObjectItemCaseSensitive(data, "message") : NULL;
        const char *code = (cJSON_IsString(jcode) && jcode->valuestring) ? jcode->valuestring : "error";
        const char *msg = (cJSON_IsString(jmsg) && jmsg->valuestring) ? jmsg->valuestring : "";

        /* If re-attaching a stale session_id failed, transparently start a fresh session */
        if (live->state == SVC_LIVE_STATE_ATTACHING && live->tried_saved_session) {
            live->session_id[0] = '\0';
            send_attach_session(live, false);
        } else if (live->cbs.on_error) {
            live->cbs.on_error(code, msg, live->user_data);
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

    switch (evt->type) {
        case ORB_WS_EVT_CONNECTED:
            set_state(live, SVC_LIVE_STATE_ATTACHING);
            send_attach_session(live, live->session_id[0] != '\0');
            break;

        case ORB_WS_EVT_TEXT:
            if (evt->data && evt->len > 0) {
                handle_text_event(live, (const char *)evt->data, evt->len);
            }
            break;

        case ORB_WS_EVT_BINARY: {
            if (!evt->data || evt->len == 0) break;
            live->watchdog_armed = false;

            svc_live_audio_chunk_t chunk;
            memset(&chunk, 0, sizeof(chunk));
            chunk.pcm = evt->data;
            chunk.pcm_len = evt->len;
            chunk.sample_rate = live->out_sample_rate ? live->out_sample_rate : 16000;
            chunk.channels = live->out_channels ? live->out_channels : 1;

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
            if (chunk.duration_ms == 0) {
                uint32_t bps = chunk.sample_rate * chunk.channels * 2U;
                chunk.duration_ms = bps ? (uint32_t)((evt->len * 1000ULL + bps / 2) / bps) : 0;
            }

            if (chunk.run_id[0]) {
                snprintf(live->active_run_id, sizeof(live->active_run_id), "%s", chunk.run_id);
                snprintf(live->active_turn_id, sizeof(live->active_turn_id), "%s", chunk.turn_id);
                live_run_t *r = find_or_create_run(live, chunk.run_id, chunk.turn_id);
                if (r) {
                    r->chunks_received++;
                }
            }
            if (live->cbs.on_audio_chunk) {
                live->cbs.on_audio_chunk(&chunk, live->user_data);
            }
            break;
        }

        case ORB_WS_EVT_ERROR:
            if (live->cbs.on_error) {
                live->cbs.on_error("ws_error", evt->err_msg ? evt->err_msg : "websocket error", live->user_data);
            }
            break;

        case ORB_WS_EVT_CLOSED:
            live->watchdog_armed = false;
            live->pending_ctx.valid = false;
            if (!live->manual_disconnect && live->auto_reconnect) {
                live->reconnect_pending = true;
                uint32_t delay = live->backoff_ms ? live->backoff_ms : 1000;
                live->reconnect_at_ms = orb_net_now_ms() + delay;
                live->backoff_ms = (delay < 30000) ? (delay * 2) : 30000;
                if (live->backoff_ms > 30000) live->backoff_ms = 30000;
                set_state(live, SVC_LIVE_STATE_RECONNECT_WAIT);
            } else {
                set_state(live, SVC_LIVE_STATE_DISCONNECTED);
            }
            break;
    }

    live_unlock(live);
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
    snprintf(live->persona_name, sizeof(live->persona_name), "%s",
             (cfg && cfg->persona_name) ? cfg->persona_name : DEFAULT_PERSONA_NAME);
    snprintf(live->persona_prompt, sizeof(live->persona_prompt), "%s",
             (cfg && cfg->persona_prompt) ? cfg->persona_prompt : DEFAULT_PERSONA_PROMPT);
    snprintf(live->instructions, sizeof(live->instructions), "%s",
             (cfg && cfg->instructions) ? cfg->instructions : DEFAULT_INSTRUCTIONS);

    live->auto_reconnect = cfg ? cfg->auto_reconnect : true;
    live->mic_enabled = cfg ? cfg->mic_enabled_on_open : true;
    live->connect_timeout_ms = (cfg && cfg->connect_timeout_ms) ? cfg->connect_timeout_ms : 10000;
    live->ping_interval_ms = (cfg && cfg->ping_interval_ms) ? cfg->ping_interval_ms : SVC_LIVE_DEFAULT_PING_MS;
    live->reply_watchdog_ms = (cfg && cfg->reply_watchdog_ms) ? cfg->reply_watchdog_ms : SVC_LIVE_DEFAULT_WATCHDOG_MS;
    if (cfg) {
        live->cbs = cfg->cbs;
        live->user_data = cfg->user_data;
    }
    live->out_sample_rate = 16000;
    live->out_channels = 1;
    live->backoff_ms = 1000;
    return live;
}

static void live_close_and_destroy_ws(orb_ws_t *ws, bool graceful)
{
    if (!ws) return;
    if (graceful && orb_ws_is_connected(ws)) {
        orb_ws_close(ws, 1000, "idle disconnect");
        uint64_t wait_end = orb_net_now_ms() + 120;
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
    memset(live->runs, 0, sizeof(live->runs));
    live->active_run_id[0] = '\0';
    live->active_turn_id[0] = '\0';
    memset(&live->pending_ctx, 0, sizeof(live->pending_ctx));
    live->watchdog_armed = false;
    live_unlock(live);

    live_close_and_destroy_ws(old_ws, false);

    char key_buf[256] = {0};
    const char *key = live->api_key_override[0] ? live->api_key_override : NULL;
    if (!key) {
        if (!orb_net_get_api_key(key_buf, sizeof(key_buf))) {
            return ORB_NET_ERR_INVALID;
        }
        key = key_buf;
    }

    char auth_val[300];
    snprintf(auth_val, sizeof(auth_val), "Bearer %s", key);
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
    wcfg.user_data = live;

    set_state(live, SVC_LIVE_STATE_CONNECTING);
    live_lock(live);
    live->ws = orb_ws_connect(&wcfg);
    bool ok = (live->ws != NULL);
    live_unlock(live);
    memset(key_buf, 0, sizeof(key_buf));
    memset(auth_val, 0, sizeof(auth_val));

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
    live->watchdog_armed = false;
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

void svc_live_poll(svc_live_t *live)
{
    if (!live) return;
    uint64_t now = orb_net_now_ms();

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
        live->last_ping_ms = now;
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
        cJSON_AddStringToObject(ping, "action", "ping");
        cJSON_AddNumberToObject(ping, "timestamp", (double)now);
        send_cjson(live, ping);
        cJSON_Delete(ping);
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
    char tid_buf[32];
    live_lock(live);
    if (!live->ws) {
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
    cJSON_AddStringToObject(msg, "action", "playback.chunk.completed");
    cJSON_AddStringToObject(msg, "run_id", rid_buf);
    cJSON_AddStringToObject(msg, "turn_id", tid_buf);
    cJSON_AddStringToObject(msg, "chunk_id", chunk_id);
    int rc = send_cjson(live, msg);
    cJSON_Delete(msg);

    bool emit_done = false;
    bool to_ready = false;
    live_lock(live);
    live_run_t *r = find_or_create_run(live, rid_buf, tid_buf);
    if (r && !r->stopped) {
        r->chunks_played++;
        if (r->audio_done && !r->completed_sent && r->chunks_played >= r->chunks_received) {
            r->completed_sent = true;
            emit_done = true;
            if (live->state == SVC_LIVE_STATE_SPEAKING) {
                to_ready = true;
            }
        }
    }
    live_unlock(live);

    if (emit_done) {
        send_playback_completed(live, rid_buf, tid_buf);
        if (to_ready) {
            set_state(live, SVC_LIVE_STATE_READY);
        }
    }
    return rc;
}

int svc_live_playback_stopped(svc_live_t *live, const char *run_id,
                              const char *turn_id, uint32_t played_audio_ms)
{
    if (!live) return ORB_NET_ERR_INVALID;

    char rid_buf[80];
    char tid_buf[32];
    live_lock(live);
    if (!live->ws) {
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
    if (r) r->stopped = true;
    live_unlock(live);

    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "action", "playback.stopped");
    cJSON_AddStringToObject(msg, "run_id", rid_buf);
    cJSON_AddStringToObject(msg, "turn_id", tid_buf);
    cJSON_AddNumberToObject(msg, "played_audio_ms", (double)played_audio_ms);
    int rc = send_cjson(live, msg);
    cJSON_Delete(msg);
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

const char *svc_live_get_session_id(const svc_live_t *live)
{
    return live ? live->session_id : "";
}
