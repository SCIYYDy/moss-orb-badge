#include "svc_asr_rt.h"
#include "svc_asr_rt_internal.h"
#include "svc_base64.h"
#include "orb_platform_net.h"

#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASR_RT_MAX_TRACKED_SEGS 32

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

    bool     ready;
    bool     completed;
    bool     stop_sent;
    uint32_t event_seq;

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
        /* Base64 ASR audio is a TEXT wire frame, but MUST use ORB_WS_TX_AUDIO so it
         * cannot consume the FIFO quota reserved for ORB_WS_TX_CONTROL (session.stop). */
        rc = orb_ws_send_text_ex(asr->ws, json, (size_t)n, ORB_WS_TX_AUDIO);
    }
    if (rc == ORB_NET_OK) {
        asr->event_seq = next_seq;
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
        asr->ready = true;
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
        asr->completed = true;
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
            asr->ready = false;
            if (asr->cbs.on_closed) {
                asr->cbs.on_closed(evt->close_code, evt->close_reason ? evt->close_reason : "", asr->user_data);
            }
            break;

        default:
            break;
    }
}

static void asr_ws_tx_result_cb(orb_ws_t *ws, const orb_ws_tx_result_t *res, void *user_data)
{
    (void)ws;
    svc_asr_rt_t *asr = (svc_asr_rt_t *)user_data;
    if (!asr || !res || res->outcome != ORB_WS_TX_OUTCOME_FAILED) return;
    if (res->tx_class == ORB_WS_TX_CONTROL) {
        /* If session.stop failed to write out on wire, allow retry if still open */
        asr->stop_sent = false;
        if (asr->cbs.on_error) {
            asr->cbs.on_error("ws_tx_failed", "websocket control write failed", asr->user_data);
        }
    }
}

svc_asr_rt_t *svc_asr_rt_start(const svc_asr_rt_config_t *cfg)
{
    const char *base = (cfg && cfg->base_url) ? cfg->base_url : SVC_ASR_RT_DEFAULT_BASE;
    const char *model = (cfg && cfg->model) ? cfg->model : SVC_ASR_RT_DEFAULT_MODEL;

    char key_buf[256] = {0};
    const char *key = (cfg && cfg->api_key && cfg->api_key[0]) ? cfg->api_key : NULL;
    if (!key) {
        if (!orb_net_get_api_key(key_buf, sizeof(key_buf))) {
            return NULL;
        }
        key = key_buf;
    }

    char url[1024];
    char model_enc[160];
    svc_url_encode(model, model_enc, sizeof(model_enc));

    if (cfg && cfg->keyterms && cfg->keyterm_count > 0) {
        cJSON *arr = cJSON_CreateArray();
        for (size_t i = 0; i < cfg->keyterm_count; i++) {
            if (cfg->keyterms[i]) {
                cJSON_AddItemToArray(arr, cJSON_CreateString(cfg->keyterms[i]));
            }
        }
        char *kt_json = cJSON_PrintUnformatted(arr);
        cJSON_Delete(arr);
        char kt_enc[512] = {0};
        if (kt_json) {
            svc_url_encode(kt_json, kt_enc, sizeof(kt_enc));
            free(kt_json);
        }
        snprintf(url, sizeof(url), "%s?model=%s&keyterms=%s", base, model_enc, kt_enc);
    } else {
        snprintf(url, sizeof(url), "%s?model=%s", base, model_enc);
    }

    svc_asr_rt_t *asr = (svc_asr_rt_t *)orb_net_calloc(1, sizeof(svc_asr_rt_t));
    if (!asr) {
        memset(key_buf, 0, sizeof(key_buf));
        return NULL;
    }
    if (cfg) {
        asr->cbs = cfg->cbs;
        asr->user_data = cfg->user_data;
    }

    char auth_val[300];
    snprintf(auth_val, sizeof(auth_val), "Bearer %s", key);
    orb_http_header_t hdrs[1] = {
        {.name = "Authorization", .value = auth_val},
    };

    orb_ws_config_t wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    wcfg.url = url;
    wcfg.headers = hdrs;
    wcfg.header_count = 1;
    wcfg.connect_timeout_ms = (cfg && cfg->connect_timeout_ms) ? cfg->connect_timeout_ms : 10000;
    wcfg.rx_buf_size = 32 * 1024;
    wcfg.on_event = asr_ws_event_cb;
    wcfg.on_tx_result = asr_ws_tx_result_cb;
    wcfg.user_data = asr;

    asr->ws = orb_ws_connect(&wcfg);
    memset(key_buf, 0, sizeof(key_buf));
    memset(auth_val, 0, sizeof(auth_val));

    if (!asr->ws) {
        orb_net_free(asr);
        return NULL;
    }
    return asr;
}

int svc_asr_rt_feed_pcm(svc_asr_rt_t *asr, const uint8_t *pcm, size_t len)
{
    if (!asr || (!pcm && len > 0)) return ORB_NET_ERR_INVALID;
    if (asr->stop_sent || !asr->ws) return ORB_NET_ERR_CLOSED;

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
    if (asr->stop_sent) return ORB_NET_OK;

    if (asr->pcm_len > 0) {
        int rc = send_audio_chunk(asr, asr->pcm_buf, asr->pcm_len);
        if (rc != ORB_NET_OK) {
            /* Keep tail PCM in pcm_buf and leave stop_sent false so caller can retry */
            return rc;
        }
        asr->pcm_len = 0;
    }

    const char *stop_msg = svc_asr_rt_stop_payload();
    int rc = orb_ws_send_text(asr->ws, stop_msg, strlen(stop_msg));
    if (rc != ORB_NET_OK) {
        /* Tail was already enqueued (pcm_len == 0); retry will send only session.stop */
        return rc;
    }
    asr->stop_sent = true;
    return ORB_NET_OK;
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
    orb_net_free(asr);
}

bool svc_asr_rt_is_ready(const svc_asr_rt_t *asr)
{
    return asr && asr->ready && orb_ws_is_connected(asr->ws);
}

bool svc_asr_rt_is_completed(const svc_asr_rt_t *asr)
{
    return asr && asr->completed;
}
