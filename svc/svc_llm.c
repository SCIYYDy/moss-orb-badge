#include "svc_llm.h"
#include "orb_platform_net.h"

#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *MEETING_SYSTEM_PROMPT =
    "你是严谨的会议纪要助手。请根据带说话人标签的逐字稿生成结构清晰的 Markdown 会议纪要。"
    "必须包含以下部分：\n"
    "1. 标题（# 一级标题）\n"
    "2. 基本信息：时间、参会人（按逐字稿中的说话人标签如 S01、S02 列出，若能从对话推断角色可括号标注）\n"
    "3. 会议要点\n"
    "4. 关键决议\n"
    "5. 待办事项（Markdown 表格或列表，每条必须明确负责人和截止时间）";

typedef struct {
    svc_llm_content_cb_t on_content;
    void                *user_data;
    svc_llm_stats_t     *stats;
    uint64_t             t0_ms;
    bool                 done_seen;
    bool                 aborted;

    char  *line_buf;
    size_t line_len;
    size_t line_cap;
} sse_parser_t;

static bool sse_handle_line(sse_parser_t *p, const char *line, size_t len)
{
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n')) {
        len--;
    }
    if (len == 0) return true;
    if (len < 5 || strncmp(line, "data:", 5) != 0) {
        /* Ignore SSE comments, event:, id:, retry: */
        return true;
    }

    const char *raw = line + 5;
    size_t raw_len = len - 5;
    while (raw_len > 0 && (*raw == ' ' || *raw == '\t')) {
        raw++;
        raw_len--;
    }
    if (raw_len == 6 && strncmp(raw, "[DONE]", 6) == 0) {
        p->done_seen = true;
        return true;
    }

    cJSON *chunk = cJSON_ParseWithLength(raw, raw_len);
    if (!chunk) return true;

    uint32_t now_rel = (uint32_t)(orb_net_now_ms() - p->t0_ms);
    p->stats->chunk_count++;
    if (p->stats->ttft_any_ms == 0) {
        p->stats->ttft_any_ms = now_rel > 0 ? now_rel : 1;
    }

    const cJSON *jmodel = cJSON_GetObjectItemCaseSensitive(chunk, "model");
    if (cJSON_IsString(jmodel) && jmodel->valuestring && p->stats->model_used[0] == '\0') {
        snprintf(p->stats->model_used, sizeof(p->stats->model_used), "%s", jmodel->valuestring);
    }

    const cJSON *jusage = cJSON_GetObjectItemCaseSensitive(chunk, "usage");
    if (cJSON_IsObject(jusage)) {
        const cJSON *pt = cJSON_GetObjectItemCaseSensitive(jusage, "prompt_tokens");
        const cJSON *ct = cJSON_GetObjectItemCaseSensitive(jusage, "completion_tokens");
        const cJSON *tt = cJSON_GetObjectItemCaseSensitive(jusage, "total_tokens");
        if (cJSON_IsNumber(pt)) p->stats->prompt_tokens = pt->valueint;
        if (cJSON_IsNumber(ct)) p->stats->completion_tokens = ct->valueint;
        if (cJSON_IsNumber(tt)) p->stats->total_tokens = tt->valueint;
    }

    const cJSON *jchoices = cJSON_GetObjectItemCaseSensitive(chunk, "choices");
    bool keep_going = true;
    if (cJSON_IsArray(jchoices) && cJSON_GetArraySize(jchoices) > 0) {
        const cJSON *c0 = cJSON_GetArrayItem(jchoices, 0);
        const cJSON *jfin = cJSON_GetObjectItemCaseSensitive(c0, "finish_reason");
        if (cJSON_IsString(jfin) && jfin->valuestring) {
            snprintf(p->stats->finish_reason, sizeof(p->stats->finish_reason), "%s", jfin->valuestring);
        }
        const cJSON *jdelta = cJSON_GetObjectItemCaseSensitive(c0, "delta");
        if (cJSON_IsObject(jdelta)) {
            const cJSON *jreason = cJSON_GetObjectItemCaseSensitive(jdelta, "reasoning_content");
            if (cJSON_IsString(jreason) && jreason->valuestring) {
                p->stats->reasoning_chars += strlen(jreason->valuestring);
            }
            const cJSON *jcontent = cJSON_GetObjectItemCaseSensitive(jdelta, "content");
            if (cJSON_IsString(jcontent) && jcontent->valuestring && jcontent->valuestring[0] != '\0') {
                size_t clen = strlen(jcontent->valuestring);
                if (p->stats->ttft_content_ms == 0) {
                    p->stats->ttft_content_ms = now_rel > 0 ? now_rel : 1;
                }
                p->stats->content_chars += clen;
                if (p->on_content) {
                    keep_going = p->on_content(jcontent->valuestring, clen, p->user_data);
                }
            }
        }
    }

    cJSON_Delete(chunk);
    if (!keep_going) {
        p->aborted = true;
    }
    return keep_going;
}

#define LLM_SSE_LINE_MAX_CAP (128U * 1024U)

static void llm_secure_zero(void *ptr, size_t len)
{
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) {
        *p++ = 0;
    }
}

typedef struct {
    char            key_buf[256];
    char            auth_val[300];
    svc_llm_stats_t local_stats;
    sse_parser_t    parser;
} llm_stream_scratch_t;

static bool sse_chunk_cb(const uint8_t *chunk, size_t len, void *user_data)
{
    sse_parser_t *p = (sse_parser_t *)user_data;
    if (!chunk || len == 0) return true;

    for (size_t i = 0; i < len; i++) {
        char c = (char)chunk[i];
        if (c == '\n') {
            if (!sse_handle_line(p, p->line_buf ? p->line_buf : "", p->line_len)) {
                return false;
            }
            p->line_len = 0;
            continue;
        }
        if (p->line_len + 2 > p->line_cap) {
            size_t new_cap = p->line_cap ? p->line_cap * 2 : 4096;
            if (new_cap > LLM_SSE_LINE_MAX_CAP) new_cap = LLM_SSE_LINE_MAX_CAP;
            if (p->line_len + 2 > new_cap) return false;
            char *nb = (char *)orb_net_realloc(p->line_buf, new_cap);
            if (!nb) return false;
            p->line_buf = nb;
            p->line_cap = new_cap;
        }
        p->line_buf[p->line_len++] = c;
        p->line_buf[p->line_len] = '\0';
    }
    return true;
}

int svc_llm_chat_stream(
    const svc_llm_config_t *cfg,
    const char             *system_prompt,
    const char             *user_prompt,
    svc_llm_content_cb_t    on_content,
    void                   *user_data,
    svc_llm_stats_t        *out_stats)
{
    if (!user_prompt) return ORB_NET_ERR_INVALID;

    llm_stream_scratch_t *sc = (llm_stream_scratch_t *)orb_net_calloc(1, sizeof(*sc));
    if (!sc) {
        if (out_stats) {
            memset(out_stats, 0, sizeof(*out_stats));
            out_stats->err = ORB_NET_ERR_NOMEM;
        }
        return ORB_NET_ERR_NOMEM;
    }

    svc_llm_stats_t *st = out_stats ? out_stats : &sc->local_stats;
    memset(st, 0, sizeof(*st));

    const char *url = (cfg && cfg->url) ? cfg->url : SVC_LLM_DEFAULT_URL;
    const char *model = (cfg && cfg->model) ? cfg->model : SVC_LLM_DEFAULT_MODEL;
    const char *effort = (cfg && cfg->reasoning_effort) ? cfg->reasoning_effort : "low";
    int max_tokens = (cfg && cfg->max_tokens > 0) ? cfg->max_tokens : 4096;
    uint32_t conn_to = (cfg && cfg->connect_timeout_ms) ? cfg->connect_timeout_ms : 10000;
    uint32_t chunk_to = (cfg && cfg->chunk_timeout_ms) ? cfg->chunk_timeout_ms : 30000;
    uint32_t total_to = (cfg && cfg->total_timeout_ms) ? cfg->total_timeout_ms : 120000;

    const char *key = (cfg && cfg->api_key && cfg->api_key[0]) ? cfg->api_key : NULL;
    if (!key) {
        if (!orb_net_get_api_key(sc->key_buf, sizeof(sc->key_buf))) {
            st->err = ORB_NET_ERR_INVALID;
            llm_secure_zero(sc, sizeof(*sc));
            orb_net_free(sc);
            return ORB_NET_ERR_INVALID;
        }
        key = sc->key_buf;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *msgs = cJSON_CreateArray();
    cJSON *stream_opts = cJSON_CreateObject();
    if (!root || !msgs || !stream_opts) {
        cJSON_Delete(root);
        cJSON_Delete(msgs);
        cJSON_Delete(stream_opts);
        st->err = ORB_NET_ERR_NOMEM;
        llm_secure_zero(sc, sizeof(*sc));
        orb_net_free(sc);
        return ORB_NET_ERR_NOMEM;
    }

    if (system_prompt && system_prompt[0] != '\0') {
        cJSON *m = cJSON_CreateObject();
        if (m) {
            cJSON_AddStringToObject(m, "role", "system");
            cJSON_AddStringToObject(m, "content", system_prompt);
            cJSON_AddItemToArray(msgs, m);
        }
    }
    {
        cJSON *m = cJSON_CreateObject();
        if (m) {
            cJSON_AddStringToObject(m, "role", "user");
            cJSON_AddStringToObject(m, "content", user_prompt);
            cJSON_AddItemToArray(msgs, m);
        }
    }

    cJSON_AddStringToObject(root, "model", model);
    cJSON_AddItemToObject(root, "messages", msgs);
    cJSON_AddNumberToObject(root, "max_tokens", max_tokens);
    cJSON_AddStringToObject(root, "reasoning_effort", effort);
    cJSON_AddBoolToObject(root, "stream", 1);
    cJSON_AddBoolToObject(stream_opts, "include_usage", 1);
    cJSON_AddItemToObject(root, "stream_options", stream_opts);

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) {
        st->err = ORB_NET_ERR_NOMEM;
        llm_secure_zero(sc, sizeof(*sc));
        orb_net_free(sc);
        return ORB_NET_ERR_NOMEM;
    }

    snprintf(sc->auth_val, sizeof(sc->auth_val), "Bearer %s", key);
    orb_http_header_t hdrs[2] = {
        {.name = "Authorization", .value = sc->auth_val},
        {.name = "Content-Type",  .value = "application/json"},
    };

    sc->parser.on_content = on_content;
    sc->parser.user_data = user_data;
    sc->parser.stats = st;
    sc->parser.t0_ms = orb_net_now_ms();

    int status = 0;
    int rc = orb_http_post_json_stream(
        url, hdrs, 2,
        body, strlen(body),
        conn_to, chunk_to, total_to,
        sse_chunk_cb, &sc->parser, &status
    );

    if (sc->parser.line_len > 0 && !sc->parser.aborted) {
        sse_handle_line(&sc->parser, sc->parser.line_buf, sc->parser.line_len);
    }
    st->elapsed_ms = (uint32_t)(orb_net_now_ms() - sc->parser.t0_ms);
    st->http_status = status;
    if (rc == ORB_NET_OK && (status < 200 || status >= 300)) {
        rc = ORB_NET_ERR_IO;
    }
    st->err = rc;

    orb_net_free(sc->parser.line_buf);
    free(body);
    llm_secure_zero(sc, sizeof(*sc));
    orb_net_free(sc);
    return rc;
}

int svc_llm_summarize_meeting(
    const svc_llm_config_t *cfg,
    const char             *meeting_time_str,
    const char             *speakers_csv,
    const char             *transcript_text,
    svc_llm_content_cb_t    on_content,
    void                   *user_data,
    svc_llm_stats_t        *out_stats)
{
    if (!transcript_text) return ORB_NET_ERR_INVALID;
    const char *tstr = meeting_time_str ? meeting_time_str : "";
    const char *spk = speakers_csv ? speakers_csv : "";
    size_t need = strlen(tstr) + strlen(spk) + strlen(transcript_text) + 160;
    char *prompt = (char *)orb_net_malloc(need);
    if (!prompt) return ORB_NET_ERR_NOMEM;

    snprintf(prompt, need,
             "会议记录时间：%s\n"
             "识别到的说话人标签：%s\n\n"
             "会议逐字稿：\n%s",
             tstr, spk, transcript_text);

    int rc = svc_llm_chat_stream(cfg, MEETING_SYSTEM_PROMPT, prompt,
                                 on_content, user_data, out_stats);
    orb_net_free(prompt);
    return rc;
}
