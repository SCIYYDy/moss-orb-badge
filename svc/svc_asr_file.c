#include "svc_asr_file.h"
#include "orb_platform_net.h"

#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void write_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}

static void write_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static void secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) {
        *p++ = 0;
    }
}

static char *dup_net_str(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s);
    char *out = (char *)orb_net_malloc(n + 1);
    if (out) memcpy(out, s, n + 1);
    return out;
}

static bool is_ascii_space(char c)
{
    return (c == ' ' || c == '\t' || c == '\r' || c == '\n');
}

static bool is_tag_char(char c)
{
    return ((c >= '0' && c <= '9') ||
            (c >= 'a' && c <= 'z') ||
            (c >= 'A' && c <= 'Z') ||
            c == '.' || c == ':' || c == '_' || c == '-');
}

/* Strip leading diarization/timestamp markers such as "[0.00][S01]" and trim ASCII whitespace. */
static char *sanitize_asr_text(const char *raw)
{
    if (!raw) return dup_net_str("");
    const char *p = raw;

    while (*p) {
        while (*p && is_ascii_space(*p)) p++;
        if (*p == '[') {
            const char *q = p + 1;
            size_t tag_len = 0;
            while (*q && *q != ']' && tag_len < 24U && is_tag_char(*q)) {
                q++;
                tag_len++;
            }
            if (*q == ']' && tag_len > 0U) {
                p = q + 1;
                continue;
            }
        }
        break;
    }

    size_t len = strlen(p);
    while (len > 0U && is_ascii_space(p[len - 1U])) {
        len--;
    }

    char *out = (char *)orb_net_malloc(len + 1U);
    if (!out) return NULL;
    if (len > 0U) memcpy(out, p, len);
    out[len] = '\0';
    return out;
}

static char *extract_segments_text(const cJSON *root)
{
    const cJSON *segs = cJSON_GetObjectItemCaseSensitive(root, "segments");
    if (!cJSON_IsArray(segs)) return NULL;

    size_t total_len = 0;
    int n = cJSON_GetArraySize(segs);
    for (int i = 0; i < n; i++) {
        const cJSON *seg = cJSON_GetArrayItem(segs, i);
        const cJSON *jt = cJSON_IsObject(seg) ? cJSON_GetObjectItemCaseSensitive(seg, "text") : NULL;
        if (cJSON_IsString(jt) && jt->valuestring && jt->valuestring[0]) {
            total_len += strlen(jt->valuestring) + 1U;
        }
    }
    if (total_len == 0U) return NULL;

    char *joined = (char *)orb_net_malloc(total_len + 1U);
    if (!joined) return NULL;
    size_t off = 0;
    for (int i = 0; i < n; i++) {
        const cJSON *seg = cJSON_GetArrayItem(segs, i);
        const cJSON *jt = cJSON_IsObject(seg) ? cJSON_GetObjectItemCaseSensitive(seg, "text") : NULL;
        if (cJSON_IsString(jt) && jt->valuestring && jt->valuestring[0]) {
            size_t sl = strlen(jt->valuestring);
            if (off > 0U) joined[off++] = ' ';
            memcpy(joined + off, jt->valuestring, sl);
            off += sl;
        }
    }
    joined[off] = '\0';

    char *clean = sanitize_asr_text(joined);
    orb_net_free(joined);
    return clean;
}

static char *extract_api_error_msg(const uint8_t *body, size_t body_len, const char *fallback)
{
    if (body && body_len > 0) {
        cJSON *root = cJSON_ParseWithLength((const char *)body, body_len);
        if (root) {
            const char *msg = NULL;
            const cJSON *jerr = cJSON_GetObjectItemCaseSensitive(root, "error");
            if (cJSON_IsObject(jerr)) {
                const cJSON *jm = cJSON_GetObjectItemCaseSensitive(jerr, "message");
                if (cJSON_IsString(jm) && jm->valuestring && jm->valuestring[0]) {
                    msg = jm->valuestring;
                }
            } else if (cJSON_IsString(jerr) && jerr->valuestring && jerr->valuestring[0]) {
                msg = jerr->valuestring;
            }
            if (!msg) {
                const cJSON *jm = cJSON_GetObjectItemCaseSensitive(root, "message");
                if (cJSON_IsString(jm) && jm->valuestring && jm->valuestring[0]) {
                    msg = jm->valuestring;
                }
            }
            if (!msg) {
                const cJSON *jd = cJSON_GetObjectItemCaseSensitive(root, "detail");
                if (cJSON_IsString(jd) && jd->valuestring && jd->valuestring[0]) {
                    msg = jd->valuestring;
                }
            }
            if (msg) {
                size_t len = strlen(msg);
                if (len > 160U) len = 160U;
                char *out = (char *)orb_net_malloc(len + 1U);
                if (out) {
                    for (size_t i = 0; i < len; i++) {
                        char c = msg[i];
                        out[i] = (c == '\r' || c == '\n') ? ' ' : c;
                    }
                    out[len] = '\0';
                }
                cJSON_Delete(root);
                return out;
            }
            cJSON_Delete(root);
        }
    }
    return dup_net_str(fallback);
}

void svc_asr_file_result_free(svc_asr_file_result_t *res)
{
    if (!res) return;
    orb_net_free(res->text);
    orb_net_free(res->error_msg);
    res->text = NULL;
    res->error_msg = NULL;
}

typedef struct {
    char key_buf[256];
    char auth_val[300];
} asr_file_scratch_t;

int svc_asr_file_transcribe_wav(
    const svc_asr_file_config_t *cfg,
    const uint8_t               *wav_data,
    size_t                       wav_len,
    svc_asr_file_result_t       *out_res)
{
    if (!wav_data || wav_len < 44 || !out_res) return ORB_NET_ERR_INVALID;
    memset(out_res, 0, sizeof(*out_res));

    const char *url = (cfg && cfg->url) ? cfg->url : SVC_ASR_FILE_DEFAULT_URL;
    const char *model = (cfg && cfg->model) ? cfg->model : SVC_ASR_FILE_DEFAULT_MODEL;
    uint32_t conn_to = (cfg && cfg->connect_timeout_ms) ? cfg->connect_timeout_ms : 10000;
    uint32_t read_to = (cfg && cfg->read_timeout_ms) ? cfg->read_timeout_ms : 60000;

    asr_file_scratch_t *sc = (asr_file_scratch_t *)orb_net_calloc(1, sizeof(*sc));
    if (!sc) {
        out_res->err = ORB_NET_ERR_NOMEM;
        out_res->error_msg = dup_net_str("Out of memory preparing ASR request");
        return ORB_NET_ERR_NOMEM;
    }

    const char *key = (cfg && cfg->api_key && cfg->api_key[0]) ? cfg->api_key : NULL;
    if (!key) {
        if (!orb_net_get_api_key(sc->key_buf, sizeof(sc->key_buf))) {
            secure_zero(sc, sizeof(*sc));
            orb_net_free(sc);
            out_res->err = ORB_NET_ERR_INVALID;
            out_res->error_msg = dup_net_str("MOSS API key not configured");
            return out_res->err;
        }
        key = sc->key_buf;
    }

    snprintf(sc->auth_val, sizeof(sc->auth_val), "Bearer %s", key);
    orb_http_header_t hdrs[1] = {
        {.name = "Authorization", .value = sc->auth_val},
    };

    static const char *resp_fmt = "diarized_json";
    orb_http_multipart_part_t parts[3] = {
        {
            .name = "file",
            .filename = "speech.wav",
            .content_type = "audio/wav",
            .data = wav_data,
            .len = wav_len,
        },
        {
            .name = "model",
            .filename = NULL,
            .content_type = NULL,
            .data = (const uint8_t *)model,
            .len = strlen(model),
        },
        {
            .name = "response_format",
            .filename = NULL,
            .content_type = NULL,
            .data = (const uint8_t *)resp_fmt,
            .len = strlen(resp_fmt),
        },
    };

    uint64_t t0 = orb_net_now_ms();
    orb_http_response_t resp = {0};
    int rc = orb_http_post_multipart(url, hdrs, 1, parts, 3, conn_to, read_to, &resp);
    out_res->elapsed_ms = (uint32_t)(orb_net_now_ms() - t0);
    out_res->http_status = resp.status_code;
    secure_zero(sc, sizeof(*sc));
    orb_net_free(sc);

    if (rc != ORB_NET_OK) {
        out_res->err = rc;
        out_res->error_msg = dup_net_str("HTTP multipart upload failed");
        orb_http_response_free(&resp);
        return rc;
    }

    if (resp.status_code < 200 || resp.status_code >= 300) {
        out_res->err = ORB_NET_ERR_IO;
        out_res->error_msg = extract_api_error_msg(resp.body, resp.body_len, "HTTP error");
        orb_http_response_free(&resp);
        return out_res->err;
    }

    cJSON *root = resp.body ? cJSON_ParseWithLength((const char *)resp.body, resp.body_len) : NULL;
    orb_http_response_free(&resp);
    if (!root) {
        out_res->err = ORB_NET_ERR_IO;
        out_res->error_msg = dup_net_str("Invalid JSON response");
        return out_res->err;
    }

    const cJSON *jtext = cJSON_GetObjectItemCaseSensitive(root, "text");
    if (cJSON_IsString(jtext) && jtext->valuestring) {
        out_res->text = sanitize_asr_text(jtext->valuestring);
    }
    if (!out_res->text || out_res->text[0] == '\0') {
        char *seg_txt = extract_segments_text(root);
        if (seg_txt) {
            orb_net_free(out_res->text);
            out_res->text = seg_txt;
        }
    }
    if (!out_res->text) {
        out_res->text = dup_net_str("");
    }
    const cJSON *jdur = cJSON_GetObjectItemCaseSensitive(root, "duration");
    if (cJSON_IsNumber(jdur)) {
        out_res->audio_duration_s = jdur->valuedouble;
    }
    cJSON_Delete(root);
    out_res->err = ORB_NET_OK;
    return ORB_NET_OK;
}

int svc_asr_file_transcribe_pcm(
    const svc_asr_file_config_t *cfg,
    const uint8_t               *pcm_data,
    size_t                       pcm_len,
    svc_asr_file_result_t       *out_res)
{
    if (!pcm_data || pcm_len == 0 || !out_res) return ORB_NET_ERR_INVALID;

    uint32_t sr = (cfg && cfg->sample_rate) ? cfg->sample_rate : 16000;
    uint16_t ch = (cfg && cfg->channels) ? cfg->channels : 1;
    uint16_t bits = 16;
    uint32_t byte_rate = sr * ch * (bits / 8);
    uint16_t block_align = (uint16_t)(ch * (bits / 8));

    size_t wav_len = 44 + pcm_len;
    uint8_t *wav = (uint8_t *)orb_net_malloc(wav_len);
    if (!wav) {
        memset(out_res, 0, sizeof(*out_res));
        out_res->err = ORB_NET_ERR_NOMEM;
        return ORB_NET_ERR_NOMEM;
    }

    memcpy(wav + 0, "RIFF", 4);
    write_le32(wav + 4, (uint32_t)(36 + pcm_len));
    memcpy(wav + 8, "WAVE", 4);
    memcpy(wav + 12, "fmt ", 4);
    write_le32(wav + 16, 16);
    write_le16(wav + 20, 1); /* PCM */
    write_le16(wav + 22, ch);
    write_le32(wav + 24, sr);
    write_le32(wav + 28, byte_rate);
    write_le16(wav + 32, block_align);
    write_le16(wav + 34, bits);
    memcpy(wav + 36, "data", 4);
    write_le32(wav + 40, (uint32_t)pcm_len);
    memcpy(wav + 44, pcm_data, pcm_len);

    int rc = svc_asr_file_transcribe_wav(cfg, wav, wav_len, out_res);
    orb_net_free(wav);
    return rc;
}
