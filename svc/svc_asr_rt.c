#include "svc_asr_rt.h"
#include "svc_asr_rt_internal.h"
#include "svc_base64.h"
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

#define ASR_RT_MAX_TRACKED_SEGS 32
#define ASR_RT_CTRL_FIFO_CAP    8U
#define ASR_RT_AUDIO_FIFO_CAP   64U

typedef enum {
    ASR_CTRL_KIND_NONE = 0,
    ASR_CTRL_KIND_STOP = 1,
} asr_ctrl_kind_t;

typedef struct {
    uint32_t        seq;
    asr_ctrl_kind_t kind;
    size_t          len;
} asr_ctrl_tx_t;

typedef struct {
    uint32_t seq;
    size_t   pcm_bytes;
    size_t   wire_len;
} asr_audio_tx_t;

typedef struct {
    bool     used;
    bool     finalized;
    int      last_revision;
    uint32_t touch_seq;
    char     segment_id[32];
} asr_seg_track_t;

struct svc_asr_rt {
    orb_ws_t              *ws;
    svc_asr_rt_callbacks_t cbs;
    void                  *user_data;

    /* Strict leaf lock protecting cross-thread control & lifecycle state
     * (ready, completed, closed, stop_state, ctrl_fifo). NEVER held across
     * orb_ws_* calls or user callbacks. */
#ifdef ESP_PLATFORM
    SemaphoreHandle_t mu;
#else
    pthread_mutex_t   mu;
    bool              mu_inited;
#endif

    bool                 ready;
    bool                 completed;
    bool                 closed;
    svc_asr_stop_state_t stop_state;
    uint32_t             stop_active_seq;
    int                  stop_last_err;
    uint32_t             ctrl_next_seq;
    asr_ctrl_tx_t        ctrl_fifo[ASR_RT_CTRL_FIFO_CAP];
    size_t               ctrl_head;
    size_t               ctrl_count;
    uint32_t             audio_next_seq;
    asr_audio_tx_t       audio_fifo[ASR_RT_AUDIO_FIFO_CAP];
    size_t               audio_head;
    size_t               audio_count;
    size_t               audio_dropped_bytes;
    uint32_t             event_seq;

    char   session_id[96];
    char   task_id[96];
    int    done_seg_count;
    double done_duration_s;

    /* Per-segment revision & finalization tracker (allocated in PSRAM with struct) */
    asr_seg_track_t segs[ASR_RT_MAX_TRACKED_SEGS];
    uint32_t        seg_touch_seq;

    /* 50ms PCM staging buffer */
    uint8_t pcm_buf[SVC_ASR_RT_CHUNK_BYTES];
    size_t  pcm_len;
};

static void asr_lock(svc_asr_rt_t *asr)
{
    if (!asr) return;
#ifdef ESP_PLATFORM
    if (asr->mu) xSemaphoreTake(asr->mu, portMAX_DELAY);
#else
    if (asr->mu_inited) pthread_mutex_lock(&asr->mu);
#endif
}

static void asr_unlock(svc_asr_rt_t *asr)
{
    if (!asr) return;
#ifdef ESP_PLATFORM
    if (asr->mu) xSemaphoreGive(asr->mu);
#else
    if (asr->mu_inited) pthread_mutex_unlock(&asr->mu);
#endif
}

static void asr_ctrl_remove_seq_locked(svc_asr_rt_t *asr, uint32_t seq)
{
    if (!asr || asr->ctrl_count == 0) return;
    size_t found = asr->ctrl_count;
    for (size_t i = 0; i < asr->ctrl_count; i++) {
        size_t idx = (asr->ctrl_head + i) % ASR_RT_CTRL_FIFO_CAP;
        if (asr->ctrl_fifo[idx].seq == seq) {
            found = i;
            break;
        }
    }
    if (found >= asr->ctrl_count) return;
    for (size_t i = found; i + 1U < asr->ctrl_count; i++) {
        size_t dst = (asr->ctrl_head + i) % ASR_RT_CTRL_FIFO_CAP;
        size_t src = (asr->ctrl_head + i + 1U) % ASR_RT_CTRL_FIFO_CAP;
        asr->ctrl_fifo[dst] = asr->ctrl_fifo[src];
    }
    asr->ctrl_count--;
}

static void asr_audio_remove_seq_locked(svc_asr_rt_t *asr, uint32_t seq)
{
    if (!asr || asr->audio_count == 0) return;
    size_t found = asr->audio_count;
    for (size_t i = 0; i < asr->audio_count; i++) {
        size_t idx = (asr->audio_head + i) % ASR_RT_AUDIO_FIFO_CAP;
        if (asr->audio_fifo[idx].seq == seq) {
            found = i;
            break;
        }
    }
    if (found >= asr->audio_count) return;
    for (size_t i = found; i + 1U < asr->audio_count; i++) {
        size_t dst = (asr->audio_head + i) % ASR_RT_AUDIO_FIFO_CAP;
        size_t src = (asr->audio_head + i + 1U) % ASR_RT_AUDIO_FIFO_CAP;
        asr->audio_fifo[dst] = asr->audio_fifo[src];
    }
    asr->audio_count--;
}

static asr_seg_track_t *asr_find_or_alloc_seg(svc_asr_rt_t *asr, const char *segment_id)
{
    if (!asr || !segment_id || !segment_id[0]) return NULL;

    int free_idx = -1;
    for (int i = 0; i < ASR_RT_MAX_TRACKED_SEGS; i++) {
        if (asr->segs[i].used) {
            if (strcmp(asr->segs[i].segment_id, segment_id) == 0) {
                asr->segs[i].touch_seq = ++asr->seg_touch_seq;
                return &asr->segs[i];
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }

    int slot = free_idx;
    if (slot < 0) {
        /* Evict oldest finalized segment first; fall back to oldest slot overall */
        int best_fin = -1;
        int best_any = 0;
        for (int i = 0; i < ASR_RT_MAX_TRACKED_SEGS; i++) {
            if (asr->segs[i].touch_seq < asr->segs[best_any].touch_seq) {
                best_any = i;
            }
            if (asr->segs[i].finalized &&
                (best_fin < 0 || asr->segs[i].touch_seq < asr->segs[best_fin].touch_seq)) {
                best_fin = i;
            }
        }
        slot = (best_fin >= 0) ? best_fin : best_any;
    }

    asr_seg_track_t *tr = &asr->segs[slot];
    memset(tr, 0, sizeof(*tr));
    tr->used = true;
    tr->finalized = false;
    tr->last_revision = -1;
    tr->touch_seq = ++asr->seg_touch_seq;
    snprintf(tr->segment_id, sizeof(tr->segment_id), "%s", segment_id);
    return tr;
}

const char *svc_asr_rt_stop_payload(void)
{
    /* CRITICAL (docs/api-notes.md §2.2): session.stop MUST NOT include event_id! */
    return "{\"type\":\"session.stop\"}";
}

static int send_audio_chunk(svc_asr_rt_t *asr, const uint8_t *pcm, size_t len)
{
    if (!asr || !asr->ws || len == 0) return ORB_NET_ERR_INVALID;

    size_t b64_cap = svc_base64_encoded_size(len);
    size_t json_cap = b64_cap + 128;
    char *b64 = (char *)orb_net_malloc(b64_cap);
    char *json = (char *)orb_net_malloc(json_cap);
    if (!b64 || !json) {
        orb_net_free(b64);
        orb_net_free(json);
        return ORB_NET_ERR_NOMEM;
    }

    svc_base64_encode(pcm, len, b64, b64_cap);
    uint32_t next_seq = asr->event_seq + 1U;
    int n = snprintf(json, json_cap,
                     "{\"type\":\"input_audio_buffer.append\",\"event_id\":\"evt_%06u\",\"audio\":\"%s\"}",
                     (unsigned)next_seq, b64);
    int rc = ORB_NET_ERR_IO;
    if (n > 0 && (size_t)n < json_cap) {
        size_t wire_len = (size_t)n;

        /* Register audio receipt slot BEFORE orb_ws_send_text_ex so synchronous or
         * preemptive TX callbacks always find the exact raw PCM byte count. */
        asr_lock(asr);
        if (asr->closed || !asr->ws) {
            asr_unlock(asr);
            orb_net_free(b64);
            orb_net_free(json);
            return ORB_NET_ERR_CLOSED;
        }
        if (asr->audio_count >= ASR_RT_AUDIO_FIFO_CAP) {
            asr_unlock(asr);
            orb_net_free(b64);
            orb_net_free(json);
            return ORB_NET_ERR_QUEUE_FULL;
        }
        uint32_t aseq = ++asr->audio_next_seq;
        size_t slot = (asr->audio_head + asr->audio_count) % ASR_RT_AUDIO_FIFO_CAP;
        asr->audio_fifo[slot].seq = aseq;
        asr->audio_fifo[slot].pcm_bytes = len;
        asr->audio_fifo[slot].wire_len = wire_len;
        asr->audio_count++;
        asr_unlock(asr);

        /* Base64 ASR audio is a TEXT wire frame, but MUST use ORB_WS_TX_AUDIO so it
         * cannot consume the FIFO quota reserved for ORB_WS_TX_CONTROL (session.stop). */
        rc = orb_ws_send_text_ex(asr->ws, json, wire_len, ORB_WS_TX_AUDIO);

        asr_lock(asr);
        if (rc == ORB_NET_OK) {
            asr->event_seq = next_seq;
        } else {
            /* Enqueue rejected (e.g. QUEUE_FULL/CLOSED): roll back pending receipt slot
             * so caller retains the frame without false drop accounting. */
            asr_audio_remove_seq_locked(asr, aseq);
        }
        asr_unlock(asr);
    }

    orb_net_free(b64);
    orb_net_free(json);
    return rc;
}

void svc_asr_rt_handle_text_event(svc_asr_rt_t *asr, const char *json, size_t len)
{
    if (!asr || !json || len == 0) return;

    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) return;

    const cJSON *jtype = cJSON_GetObjectItemCaseSensitive(root, "type");
    const char *kind = (cJSON_IsString(jtype) && jtype->valuestring) ? jtype->valuestring : "";

    if (strcmp(kind, "session.created") == 0) {
        const cJSON *jsid = cJSON_GetObjectItemCaseSensitive(root, "session_id");
        const cJSON *jtid = cJSON_GetObjectItemCaseSensitive(root, "task_id");
        if (cJSON_IsString(jsid) && jsid->valuestring) {
            snprintf(asr->session_id, sizeof(asr->session_id), "%s", jsid->valuestring);
        }
        if (cJSON_IsString(jtid) && jtid->valuestring) {
            snprintf(asr->task_id, sizeof(asr->task_id), "%s", jtid->valuestring);
        }
        asr_lock(asr);
        asr->ready = true;
        asr_unlock(asr);
        if (asr->cbs.on_ready) {
            asr->cbs.on_ready(asr->session_id, asr->task_id, asr->user_data);
        }
    } else if (strcmp(kind, "transcript.segment.partial") == 0 ||
               strcmp(kind, "transcript.segment.done") == 0) {
        svc_asr_segment_t seg;
        memset(&seg, 0, sizeof(seg));
        seg.is_final = (strcmp(kind, "transcript.segment.done") == 0);

        const cJSON *jsid = cJSON_GetObjectItemCaseSensitive(root, "segment_id");
        const cJSON *jrev = cJSON_GetObjectItemCaseSensitive(root, "revision");
        const cJSON *jstart = cJSON_GetObjectItemCaseSensitive(root, "start");
        const cJSON *jend = cJSON_GetObjectItemCaseSensitive(root, "end");
        const cJSON *jspk = cJSON_GetObjectItemCaseSensitive(root, "speaker");
        const cJSON *jspk_st = cJSON_GetObjectItemCaseSensitive(root, "speaker_status");
        const cJSON *jtxt = cJSON_GetObjectItemCaseSensitive(root, "text");

        if (cJSON_IsString(jsid) && jsid->valuestring) {
            snprintf(seg.segment_id, sizeof(seg.segment_id), "%s", jsid->valuestring);
        }
        bool has_rev = cJSON_IsNumber(jrev);
        if (has_rev) seg.revision = jrev->valueint;
        if (cJSON_IsNumber(jstart)) seg.start_s = jstart->valuedouble;
        if (cJSON_IsNumber(jend)) seg.end_s = jend->valuedouble;
        if (cJSON_IsString(jspk) && jspk->valuestring) {
            snprintf(seg.speaker, sizeof(seg.speaker), "%s", jspk->valuestring);
        }
        if (cJSON_IsString(jspk_st) && jspk_st->valuestring) {
            snprintf(seg.speaker_status, sizeof(seg.speaker_status), "%s", jspk_st->valuestring);
        }
        seg.text = (cJSON_IsString(jtxt) && jtxt->valuestring) ? jtxt->valuestring : "";

        bool accept = true;
        asr_seg_track_t *tr = asr_find_or_alloc_seg(asr, seg.segment_id);
        if (tr) {
            if (!seg.is_final) {
                /* Partial updates must be strictly newer and never follow done */
                if (tr->finalized || (has_rev && seg.revision <= tr->last_revision)) {
                    accept = false;
                } else if (has_rev) {
                    tr->last_revision = seg.revision;
                }
            } else {
                /* Done always overwrites prior partials and locks the segment */
                tr->finalized = true;
                if (has_rev && seg.revision > tr->last_revision) {
                    tr->last_revision = seg.revision;
                }
            }
        }

        if (accept && asr->cbs.on_segment) {
            asr->cbs.on_segment(&seg, asr->user_data);
        }
    } else if (strcmp(kind, "transcript.done") == 0) {
        const cJSON *jcnt = cJSON_GetObjectItemCaseSensitive(root, "segment_count");
        const cJSON *jdur = cJSON_GetObjectItemCaseSensitive(root, "duration_seconds");
        if (cJSON_IsNumber(jcnt)) asr->done_seg_count = jcnt->valueint;
        if (cJSON_IsNumber(jdur)) asr->done_duration_s = jdur->valuedouble;
    } else if (strcmp(kind, "session.completed") == 0) {
        asr_lock(asr);
        asr->completed = true;
        asr_unlock(asr);
        if (asr->cbs.on_completed) {
            asr->cbs.on_completed(asr->done_seg_count, asr->done_duration_s, asr->user_data);
        }
    } else if (strcmp(kind, "error") == 0) {
        const cJSON *jcode = cJSON_GetObjectItemCaseSensitive(root, "code");
        const cJSON *jmsg = cJSON_GetObjectItemCaseSensitive(root, "message");
        const char *code = (cJSON_IsString(jcode) && jcode->valuestring) ? jcode->valuestring : "error";
        const char *msg = (cJSON_IsString(jmsg) && jmsg->valuestring) ? jmsg->valuestring : "";
        if (asr->cbs.on_error) {
            asr->cbs.on_error(code, msg, asr->user_data);
        }
    }
    cJSON_Delete(root);
}

static void asr_ws_event_cb(orb_ws_t *ws, const orb_ws_event_t *evt, void *user_data)
{
    (void)ws;
    svc_asr_rt_t *asr = (svc_asr_rt_t *)user_data;
    if (!asr || !evt) return;

    switch (evt->type) {
        case ORB_WS_EVT_TEXT:
            if (evt->data && evt->len > 0) {
                svc_asr_rt_handle_text_event(asr, (const char *)evt->data, evt->len);
            }
            break;

        case ORB_WS_EVT_ERROR:
            if (asr->cbs.on_error) {
                asr->cbs.on_error("ws_error", evt->err_msg ? evt->err_msg : "websocket error", asr->user_data);
            }
            break;

        case ORB_WS_EVT_CLOSED:
            asr_lock(asr);
            asr->ready = false;
            asr->closed = true;
            asr_unlock(asr);
            if (asr->cbs.on_closed) {
                asr->cbs.on_closed(evt->close_code, evt->close_reason ? evt->close_reason : "", asr->user_data);
            }
            break;

        default:
            break;
    }
}

void svc_asr_rt_handle_tx_result(svc_asr_rt_t *asr, const orb_ws_tx_result_t *res)
{
    if (!asr || !res) return;

    if (res->tx_class == ORB_WS_TX_AUDIO) {
        size_t drop_pcm_bytes = 0;
        void (*drop_cb)(size_t, void *) = NULL;
        void *drop_ud = NULL;

        asr_lock(asr);
        if (asr->audio_count > 0) {
            asr_audio_tx_t head = asr->audio_fifo[asr->audio_head];
            if (!res->binary && res->len == head.wire_len) {
                asr->audio_head = (asr->audio_head + 1U) % ASR_RT_AUDIO_FIFO_CAP;
                asr->audio_count--;
                if (res->outcome != ORB_WS_TX_OUTCOME_SENT) {
                    drop_pcm_bytes = head.pcm_bytes;
                    asr->audio_dropped_bytes += drop_pcm_bytes;
                    drop_cb = asr->cbs.on_audio_drop;
                    drop_ud = asr->user_data;
                }
            }
        }
        asr_unlock(asr);

        if (drop_pcm_bytes > 0 && drop_cb) {
            drop_cb(drop_pcm_bytes, drop_ud);
        }
        return;
    }

    if (res->tx_class != ORB_WS_TX_CONTROL) return;

    bool notify_err = false;
    const char *err_code_str = NULL;
    const char *err_msg = NULL;
    void (*err_cb)(const char *, const char *, void *) = NULL;
    void *err_ud = NULL;

    asr_lock(asr);
    if (asr->ctrl_count > 0) {
        asr_ctrl_tx_t head = asr->ctrl_fifo[asr->ctrl_head];
        if (!res->binary && res->len == head.len) {
            asr->ctrl_head = (asr->ctrl_head + 1U) % ASR_RT_CTRL_FIFO_CAP;
            asr->ctrl_count--;
            if (head.kind == ASR_CTRL_KIND_STOP && head.seq == asr->stop_active_seq) {
                if (res->outcome == ORB_WS_TX_OUTCOME_SENT) {
                    asr->stop_state = SVC_ASR_STOP_SENT;
                    asr->stop_last_err = ORB_NET_OK;
                } else {
                    asr->stop_state = SVC_ASR_STOP_FAILED;
                    asr->stop_last_err = (res->err_code != ORB_NET_OK)
                                             ? res->err_code
                                             : ORB_NET_ERR_IO;
                    notify_err = true;
                    if (res->outcome == ORB_WS_TX_OUTCOME_DROPPED) {
                        err_code_str = "ws_tx_dropped";
                        err_msg = "websocket control dropped on close";
                    } else {
                        err_code_str = "ws_tx_failed";
                        err_msg = "websocket control write failed";
                    }
                    err_cb = asr->cbs.on_error;
                    err_ud = asr->user_data;
                }
            }
        }
    }
    asr_unlock(asr);

    if (notify_err && err_cb) {
        err_cb(err_code_str, err_msg, err_ud);
    }
}

static void asr_ws_tx_result_cb(orb_ws_t *ws, const orb_ws_tx_result_t *res, void *user_data)
{
    (void)ws;
    svc_asr_rt_handle_tx_result((svc_asr_rt_t *)user_data, res);
}

static void asr_secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) {
        *p++ = 0;
    }
}

typedef struct {
    char key_buf[256];
    char url[1024];
    char model_enc[160];
    char kt_enc[512];
    char auth_val[300];
} asr_rt_start_scratch_t;

svc_asr_rt_t *svc_asr_rt_start(const svc_asr_rt_config_t *cfg)
{
    const char *base = (cfg && cfg->base_url) ? cfg->base_url : SVC_ASR_RT_DEFAULT_BASE;
    const char *model = (cfg && cfg->model) ? cfg->model : SVC_ASR_RT_DEFAULT_MODEL;

    asr_rt_start_scratch_t *sc = (asr_rt_start_scratch_t *)orb_net_calloc(1, sizeof(*sc));
    if (!sc) {
        return NULL;
    }

    const char *key = (cfg && cfg->api_key && cfg->api_key[0]) ? cfg->api_key : NULL;
    if (!key) {
        if (!orb_net_get_api_key(sc->key_buf, sizeof(sc->key_buf))) {
            asr_secure_zero(sc, sizeof(*sc));
            orb_net_free(sc);
            return NULL;
        }
        key = sc->key_buf;
    }

    svc_url_encode(model, sc->model_enc, sizeof(sc->model_enc));

    if (cfg && cfg->keyterms && cfg->keyterm_count > 0) {
        cJSON *arr = cJSON_CreateArray();
        if (arr) {
            for (size_t i = 0; i < cfg->keyterm_count; i++) {
                if (cfg->keyterms[i]) {
                    cJSON_AddItemToArray(arr, cJSON_CreateString(cfg->keyterms[i]));
                }
            }
            char *kt_json = cJSON_PrintUnformatted(arr);
            cJSON_Delete(arr);
            if (kt_json) {
                svc_url_encode(kt_json, sc->kt_enc, sizeof(sc->kt_enc));
                free(kt_json);
            }
        }
        snprintf(sc->url, sizeof(sc->url), "%s?model=%s&keyterms=%s",
                 base, sc->model_enc, sc->kt_enc);
    } else {
        snprintf(sc->url, sizeof(sc->url), "%s?model=%s", base, sc->model_enc);
    }

    svc_asr_rt_t *asr = (svc_asr_rt_t *)orb_net_calloc(1, sizeof(svc_asr_rt_t));
    if (!asr) {
        asr_secure_zero(sc, sizeof(*sc));
        orb_net_free(sc);
        return NULL;
    }
#ifdef ESP_PLATFORM
    asr->mu = xSemaphoreCreateMutex();
    if (!asr->mu) {
        asr_secure_zero(sc, sizeof(*sc));
        orb_net_free(sc);
        orb_net_free(asr);
        return NULL;
    }
#else
    if (pthread_mutex_init(&asr->mu, NULL) != 0) {
        asr_secure_zero(sc, sizeof(*sc));
        orb_net_free(sc);
        orb_net_free(asr);
        return NULL;
    }
    asr->mu_inited = true;
#endif
    if (cfg) {
        asr->cbs = cfg->cbs;
        asr->user_data = cfg->user_data;
    }

    snprintf(sc->auth_val, sizeof(sc->auth_val), "Bearer %s", key);
    orb_http_header_t hdrs[1] = {
        {.name = "Authorization", .value = sc->auth_val},
    };

    orb_ws_config_t wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    wcfg.url = sc->url;
    wcfg.headers = hdrs;
    wcfg.header_count = 1;
    wcfg.connect_timeout_ms = (cfg && cfg->connect_timeout_ms) ? cfg->connect_timeout_ms : 10000;
    wcfg.rx_buf_size = 32 * 1024;
    wcfg.on_event = asr_ws_event_cb;
    wcfg.on_tx_result = asr_ws_tx_result_cb;
    wcfg.user_data = asr;
    /* Meeting ASR requires lossless backpressure (no stale eviction) and strict FIFO wire order
     * so session.stop never overtakes queued tail input_audio_buffer.append frames. */
    wcfg.lossless_audio_tx = true;

    asr->ws = orb_ws_connect(&wcfg);
    asr_secure_zero(sc, sizeof(*sc));
    orb_net_free(sc);

    if (!asr->ws) {
#ifdef ESP_PLATFORM
        if (asr->mu) vSemaphoreDelete(asr->mu);
#else
        if (asr->mu_inited) pthread_mutex_destroy(&asr->mu);
#endif
        orb_net_free(asr);
        return NULL;
    }
    return asr;
}

int svc_asr_rt_feed_pcm(svc_asr_rt_t *asr, const uint8_t *pcm, size_t len)
{
    if (!asr || (!pcm && len > 0)) return ORB_NET_ERR_INVALID;

    asr_lock(asr);
    bool disallow = asr->closed ||
                    asr->stop_state == SVC_ASR_STOP_ENQUEUED ||
                    asr->stop_state == SVC_ASR_STOP_SENT ||
                    !asr->ws;
    asr_unlock(asr);
    if (disallow) return ORB_NET_ERR_CLOSED;

    size_t off = 0;
    while (off < len) {
        size_t take = SVC_ASR_RT_CHUNK_BYTES - asr->pcm_len;
        if (take > len - off) take = len - off;
        if (asr->pcm_len == 0 && take == SVC_ASR_RT_CHUNK_BYTES) {
            int rc = send_audio_chunk(asr, pcm + off, SVC_ASR_RT_CHUNK_BYTES);
            if (rc != ORB_NET_OK) return rc;
            off += take;
            continue;
        }
        memcpy(asr->pcm_buf + asr->pcm_len, pcm + off, take);
        if (asr->pcm_len + take == SVC_ASR_RT_CHUNK_BYTES) {
            int rc = send_audio_chunk(asr, asr->pcm_buf, SVC_ASR_RT_CHUNK_BYTES);
            if (rc != ORB_NET_OK) {
                /* Preserve prior pcm_len intact so caller can atomically retry this call */
                return rc;
            }
            asr->pcm_len = 0;
        } else {
            asr->pcm_len += take;
        }
        off += take;
    }
    return ORB_NET_OK;
}

int svc_asr_rt_stop(svc_asr_rt_t *asr)
{
    if (!asr || !asr->ws) return ORB_NET_ERR_INVALID;

    asr_lock(asr);
    svc_asr_stop_state_t cur_st = asr->stop_state;
    bool closed = asr->closed;
    asr_unlock(asr);

    if (cur_st == SVC_ASR_STOP_ENQUEUED || cur_st == SVC_ASR_STOP_SENT) {
        return ORB_NET_OK;
    }
    if (closed) {
        return ORB_NET_ERR_CLOSED;
    }

    if (asr->pcm_len > 0) {
        int rc = send_audio_chunk(asr, asr->pcm_buf, asr->pcm_len);
        if (rc != ORB_NET_OK) {
            /* Keep tail PCM in pcm_buf and leave stop_state retryable */
            return rc;
        }
        asr->pcm_len = 0;
    }

    const char *stop_msg = svc_asr_rt_stop_payload();
    size_t stop_len = strlen(stop_msg);

    asr_lock(asr);
    if (asr->stop_state == SVC_ASR_STOP_ENQUEUED || asr->stop_state == SVC_ASR_STOP_SENT) {
        asr_unlock(asr);
        return ORB_NET_OK;
    }
    if (asr->closed) {
        asr_unlock(asr);
        return ORB_NET_ERR_CLOSED;
    }
    if (asr->ctrl_count >= ASR_RT_CTRL_FIFO_CAP) {
        asr_unlock(asr);
        return ORB_NET_ERR_QUEUE_FULL;
    }
    uint32_t seq = ++asr->ctrl_next_seq;
    size_t slot = (asr->ctrl_head + asr->ctrl_count) % ASR_RT_CTRL_FIFO_CAP;
    asr->ctrl_fifo[slot].seq = seq;
    asr->ctrl_fifo[slot].kind = ASR_CTRL_KIND_STOP;
    asr->ctrl_fifo[slot].len = stop_len;
    asr->ctrl_count++;
    asr->stop_active_seq = seq;
    asr->stop_state = SVC_ASR_STOP_ENQUEUED;
    asr->stop_last_err = ORB_NET_OK;
    asr_unlock(asr);

    int rc = orb_ws_send_text(asr->ws, stop_msg, stop_len);

    asr_lock(asr);
    if (rc != ORB_NET_OK) {
        /* Enqueue failed before WS accepted frame: roll back pending receipt slot */
        asr_ctrl_remove_seq_locked(asr, seq);
        if (asr->stop_active_seq == seq) {
            asr->stop_state = (rc == ORB_NET_ERR_CLOSED)
                                  ? SVC_ASR_STOP_FAILED
                                  : SVC_ASR_STOP_IDLE;
            asr->stop_last_err = rc;
        }
        asr_unlock(asr);
        return rc;
    }
    /* Frame was accepted into WS TX FIFO; TX callback may already have run
     * synchronously or preemptively and transitioned stop_state to SENT/FAILED. */
    int out_rc = ORB_NET_OK;
    if (asr->stop_active_seq == seq && asr->stop_state == SVC_ASR_STOP_FAILED) {
        out_rc = (asr->stop_last_err != ORB_NET_OK) ? asr->stop_last_err : ORB_NET_ERR_IO;
    }
    asr_unlock(asr);
    return out_rc;
}

void svc_asr_rt_destroy(svc_asr_rt_t *asr)
{
    if (!asr) return;
    if (asr->ws) {
        if (orb_ws_is_connected(asr->ws)) {
            orb_ws_close(asr->ws, 1000, "done");
            uint64_t wait_end = orb_net_now_ms() + 250;
            while (orb_ws_is_connected(asr->ws) && orb_net_now_ms() < wait_end) {
                orb_net_sleep_ms(10);
            }
        }
        orb_ws_destroy(asr->ws);
        asr->ws = NULL;
    }

    /* After orb_ws_destroy() joins all WS TX/RX tasks, no further TX receipts can arrive.
     * Settle any remaining unconfirmed audio frames in audio_fifo plus any unflushed tail
     * PCM still staged in pcm_buf so close/reconnect teardown never drops audio silently. */
    size_t unsent_pcm = 0;
    void (*drop_cb)(size_t, void *) = NULL;
    void *drop_ud = NULL;
    asr_lock(asr);
    while (asr->audio_count > 0) {
        unsent_pcm += asr->audio_fifo[asr->audio_head].pcm_bytes;
        asr->audio_head = (asr->audio_head + 1U) % ASR_RT_AUDIO_FIFO_CAP;
        asr->audio_count--;
    }
    if (asr->pcm_len > 0) {
        unsent_pcm += asr->pcm_len;
        asr->pcm_len = 0;
    }
    if (unsent_pcm > 0) {
        asr->audio_dropped_bytes += unsent_pcm;
        drop_cb = asr->cbs.on_audio_drop;
        drop_ud = asr->user_data;
    }
    asr_unlock(asr);

    if (unsent_pcm > 0 && drop_cb) {
        drop_cb(unsent_pcm, drop_ud);
    }

#ifdef ESP_PLATFORM
    if (asr->mu) {
        vSemaphoreDelete(asr->mu);
        asr->mu = NULL;
    }
#else
    if (asr->mu_inited) {
        pthread_mutex_destroy(&asr->mu);
        asr->mu_inited = false;
    }
#endif
    orb_net_free(asr);
}

bool svc_asr_rt_is_ready(const svc_asr_rt_t *asr)
{
    if (!asr) return false;
    svc_asr_rt_t *m = (svc_asr_rt_t *)asr;
    asr_lock(m);
    bool r = m->ready && !m->closed;
    orb_ws_t *ws = m->ws;
    asr_unlock(m);
    return r && orb_ws_is_connected(ws);
}

bool svc_asr_rt_is_completed(const svc_asr_rt_t *asr)
{
    if (!asr) return false;
    svc_asr_rt_t *m = (svc_asr_rt_t *)asr;
    asr_lock(m);
    bool c = m->completed;
    asr_unlock(m);
    return c;
}

svc_asr_stop_state_t svc_asr_rt_stop_state(const svc_asr_rt_t *asr)
{
    if (!asr) return SVC_ASR_STOP_IDLE;
    svc_asr_rt_t *m = (svc_asr_rt_t *)asr;
    asr_lock(m);
    svc_asr_stop_state_t st = m->stop_state;
    asr_unlock(m);
    return st;
}

bool svc_asr_rt_is_closed(const svc_asr_rt_t *asr)
{
    if (!asr) return true;
    svc_asr_rt_t *m = (svc_asr_rt_t *)asr;
    asr_lock(m);
    bool cl = m->closed;
    asr_unlock(m);
    return cl;
}

size_t svc_asr_rt_dropped_audio_bytes(const svc_asr_rt_t *asr)
{
    if (!asr) return 0;
    svc_asr_rt_t *m = (svc_asr_rt_t *)asr;
    asr_lock(m);
    size_t dropped = m->audio_dropped_bytes;
    asr_unlock(m);
    return dropped;
}
