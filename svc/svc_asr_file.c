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

static char *dup_net_str(const char *s)
{
    if (!s) return NULL;
    size_t n = strlen(s);
    char *out = (char *)orb_net_malloc(n + 1);
    if (out) memcpy(out, s, n + 1);
    return out;
}

void svc_asr_file_result_free(svc_asr_file_result_t *res)
{
    if (!res) return;
    orb_net_free(res->text);
    orb_net_free(res->error_msg);
    res->text = NULL;
    res->error_msg = NULL;
}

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

    char key_buf[256] = {0};
    const char *key = (cfg && cfg->api_key && cfg->api_key[0]) ? cfg->api_key : NULL;
    if (!key) {
        if (!orb_net_get_api_key(key_buf, sizeof(key_buf))) {
            out_res->err = ORB_NET_ERR_INVALID;
            out_res->error_msg = dup_net_str("MOSS API key not configured");
            return out_res->err;
        }
        key = key_buf;
    }

    char auth_val[300];
    snprintf(auth_val, sizeof(auth_val), "Bearer %s", key);
    orb_http_header_t hdrs[1] = {
        {.name = "Authorization", .value = auth_val},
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
    memset(key_buf, 0, sizeof(key_buf));
    memset(auth_val, 0, sizeof(auth_val));

    if (rc != ORB_NET_OK) {
        out_res->err = rc;
        out_res->error_msg = dup_net_str("HTTP multipart upload failed");
        orb_http_response_free(&resp);
        return rc;
    }

    if (resp.status_code < 200 || resp.status_code >= 300) {
        out_res->err = ORB_NET_ERR_IO;
        out_res->error_msg = dup_net_str(resp.body ? (const char *)resp.body : "HTTP error");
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
        out_res->text = dup_net_str(jtext->valuestring);
    } else {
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
