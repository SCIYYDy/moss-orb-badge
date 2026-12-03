#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file svc_llm.h
 * @brief Nex-N2.6 Streaming SSE Chat Completions client (POST /v1/chat/completions).
 *
 * Skips `delta.reasoning_content` (counting reasoning chars in metrics) and
 * streams only final `delta.content` chunks to the caller.
 */

#define SVC_LLM_DEFAULT_URL   "https://api.mosi.cn/v1/chat/completions"
#define SVC_LLM_DEFAULT_MODEL "nex-n2.6"

typedef struct {
    const char *url;                /**< NULL -> SVC_LLM_DEFAULT_URL */
    const char *model;              /**< NULL -> SVC_LLM_DEFAULT_MODEL */
    const char *api_key;            /**< NULL -> read via orb_net_get_api_key() */
    const char *reasoning_effort;   /**< NULL -> "low" */
    int         max_tokens;         /**< Default 4096 */
    uint32_t    connect_timeout_ms; /**< Default 10000 */
    uint32_t    chunk_timeout_ms;   /**< Default 30000 (per api-notes.md) */
    uint32_t    total_timeout_ms;   /**< Default 120000 (per api-notes.md) */
} svc_llm_config_t;

typedef struct {
    int      http_status;
    int      err;
    uint32_t elapsed_ms;
    uint32_t ttft_any_ms;       /**< First SSE chunk (including reasoning) */
    uint32_t ttft_content_ms;   /**< First visible delta.content chunk */
    uint32_t chunk_count;
    size_t   reasoning_chars;
    size_t   content_chars;
    int      prompt_tokens;
    int      completion_tokens;
    int      total_tokens;
    char     model_used[64];
    char     finish_reason[32];
} svc_llm_stats_t;

/**
 * Called for each streamed `delta.content` UTF-8 slice (reasoning skipped).
 * Return true to continue streaming, false to abort early.
 */
typedef bool (*svc_llm_content_cb_t)(const char *delta, size_t len, void *user_data);

/** Execute a streaming Chat Completions request with system + user prompts. */
int svc_llm_chat_stream(
    const svc_llm_config_t *cfg,
    const char             *system_prompt,
    const char             *user_prompt,
    svc_llm_content_cb_t    on_content,
    void                   *user_data,
    svc_llm_stats_t        *out_stats
);

/**
 * Convenience helper for meeting summary generation using the verified
 * Markdown meeting-minutes system prompt from tools/probe/summary_probe.py.
 */
int svc_llm_summarize_meeting(
    const svc_llm_config_t *cfg,
    const char             *meeting_time_str,
    const char             *speakers_csv,
    const char             *transcript_text,
    svc_llm_content_cb_t    on_content,
    void                   *user_data,
    svc_llm_stats_t        *out_stats
);

#ifdef __cplusplus
}
#endif
