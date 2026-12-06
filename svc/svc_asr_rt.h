#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file svc_asr_rt.h
 * @brief Realtime diarized WebSocket ASR client
 *        (wss://api.mosi.cn/v1/audio/transcriptions/realtime).
 *
 * Buffers arbitrary 16kHz mono s16le PCM into 50ms (1600-byte) chunks,
 * Base64-encodes each into `input_audio_buffer.append` JSON frames, tracks
 * partial/done/speaker updates, and flushes + sends bare `{"type":"session.stop"}`
 * (strictly without `event_id` per docs/api-notes.md §2.2).
 */

#define SVC_ASR_RT_DEFAULT_BASE  "wss://api.mosi.cn/v1/audio/transcriptions/realtime"
#define SVC_ASR_RT_DEFAULT_MODEL "moss-transcribe-diarize-flash-2026-09-02"
#define SVC_ASR_RT_CHUNK_BYTES   1600 /* 50 ms @ 16kHz mono s16le */

typedef struct svc_asr_rt svc_asr_rt_t;

typedef enum {
    SVC_ASR_STOP_IDLE = 0,  /**< session.stop not yet requested */
    SVC_ASR_STOP_ENQUEUED,  /**< session.stop accepted into WS TX FIFO, wire write pending */
    SVC_ASR_STOP_SENT,      /**< session.stop confirmed written to underlying WS transport */
    SVC_ASR_STOP_FAILED,    /**< session.stop wire write failed or dropped before send */
} svc_asr_stop_state_t;

typedef struct {
    char   segment_id[32];
    int    revision;
    double start_s;
    double end_s;
    char   speaker[32];        /**< e.g. "S01" or "" if not yet assigned */
    char   speaker_status[32]; /**< e.g. "unresolved" or "" (may coexist with speaker!) */
    bool   is_final;           /**< false = partial, true = done */
    const char *text;          /**< UTF-8 text (valid during callback) */
} svc_asr_segment_t;

typedef struct {
    void (*on_ready)(const char *session_id, const char *task_id, void *user_data);
    void (*on_segment)(const svc_asr_segment_t *seg, void *user_data);
    void (*on_completed)(int segment_count, double duration_s, void *user_data);
    void (*on_error)(const char *code, const char *message, void *user_data);
    void (*on_closed)(uint16_t close_code, const char *reason, void *user_data);
    /**
     * Optional: invoked when already-accepted PCM bytes fail wire write, are
     * dropped from the WS TX FIFO on close, or remain unsent (queued or staged
     * in the 50 ms tail buffer) when the ASR handle is destroyed.
     */
    void (*on_audio_drop)(size_t dropped_pcm_bytes, void *user_data);
} svc_asr_rt_callbacks_t;

typedef struct {
    const char            *base_url;           /**< NULL -> SVC_ASR_RT_DEFAULT_BASE */
    const char            *model;              /**< NULL -> SVC_ASR_RT_DEFAULT_MODEL */
    const char            *api_key;            /**< NULL -> read via orb_net_get_api_key() */
    const char *const     *keyterms;           /**< Optional domain hotwords array */
    size_t                 keyterm_count;
    uint32_t               connect_timeout_ms; /**< Default 10000 */
    svc_asr_rt_callbacks_t cbs;
    void                  *user_data;
} svc_asr_rt_config_t;

/** Create and connect a realtime ASR session. */
svc_asr_rt_t *svc_asr_rt_start(const svc_asr_rt_config_t *cfg);

/**
 * Feed 16kHz mono s16le PCM bytes. Automatically slices into 50ms (1600B)
 * Base64 JSON frames. Returns ORB_NET_OK on success.
 */
int svc_asr_rt_feed_pcm(svc_asr_rt_t *asr, const uint8_t *pcm, size_t len);

/**
 * Flush any buffered tail PCM (< 1600B) and send bare `{"type":"session.stop"}`
 * (no `event_id`). Caller waits for `on_completed` / `on_closed`.
 */
int svc_asr_rt_stop(svc_asr_rt_t *asr);

/** Close WebSocket and free all resources. */
void svc_asr_rt_destroy(svc_asr_rt_t *asr);

/** Returns true once `session.created` has been received and socket is open. */
bool svc_asr_rt_is_ready(const svc_asr_rt_t *asr);

/** Returns true once `session.completed` has been received. */
bool svc_asr_rt_is_completed(const svc_asr_rt_t *asr);

/**
 * Query session.stop transmission state (thread-safe).
 * Distinguishes queued (`SVC_ASR_STOP_ENQUEUED`) from confirmed wire write
 * (`SVC_ASR_STOP_SENT`) and wire failure/drop (`SVC_ASR_STOP_FAILED`).
 */
svc_asr_stop_state_t svc_asr_rt_stop_state(const svc_asr_rt_t *asr);

/** Returns true once the underlying WebSocket connection has closed. */
bool svc_asr_rt_is_closed(const svc_asr_rt_t *asr);

/** Returns cumulative raw PCM bytes lost on WS TX failure/drop/teardown (thread-safe). */
size_t svc_asr_rt_dropped_audio_bytes(const svc_asr_rt_t *asr);

#ifdef __cplusplus
}
#endif
