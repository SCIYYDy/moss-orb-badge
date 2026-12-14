#pragma once

#include "orb_platform_net.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file svc_live.h
 * @brief MOSS Live 1.0 full-duplex realtime voice + emotion tool + barge-in client
 *        (wss://poc-05.sotatts.online/playground/moss-live-platform/v1/realtime?model=moss-live-1.0).
 *
 * Implements all protocol details verified in docs/api-notes.md §2.1 & §7, plus
 * poc05 compatibility (skips session.update when using default prompt so poc05
 * prefix-warm KV cache stays intact, omits unsupported session.tools /
 * media.configure, optional change_voice handshake, and anti-aliasing 3:1 FIR
 * downsampling for 48 kHz downlink PCM16):
 *  - api.mosi.cn: attach_session -> session.update (persona, instructions, set_emotion)
 *    -> media.configure (16kHz pcm16) -> mic_state -> READY
 *  - poc05 default: attach_session -> change_voice("voice-female@r1") -> mic_state -> READY
 *  - poc05 custom prompt: attach_session -> session.update (no tools) -> change_voice -> mic_state -> READY
 *  - Binary PCM uplink; downlink binary frames paired with response.audio.context
 *  - Playback ACKs: chunk_played() -> playback.chunk.completed / playback.completed
 *    and playback_stopped() -> playback.stopped
 *  - Asynchronous set_emotion tool output + response.create without blocking audio
 *  - 10s reply watchdog after input.transcript.done (guards silent post-barge-in)
 *  - Ping keepalive (15s default), exponential backoff reconnect (1s..30s cap),
 *    and caller-controlled idle disconnect.
 */

#define SVC_LIVE_DEFAULT_URL          "wss://poc-05.sotatts.online/playground/moss-live-platform/v1/realtime?model=moss-live-1.0"
#define SVC_LIVE_POC05_DEFAULT_VOICE  "voice-female@r1"
#define SVC_LIVE_DEFAULT_PING_MS      15000
#define SVC_LIVE_DEFAULT_WATCHDOG_MS  10000

typedef struct svc_live svc_live_t;

typedef enum {
    SVC_LIVE_STATE_DISCONNECTED = 0,
    SVC_LIVE_STATE_CONNECTING,
    SVC_LIVE_STATE_ATTACHING,
    SVC_LIVE_STATE_CONFIGURING,
    SVC_LIVE_STATE_READY,
    SVC_LIVE_STATE_SPEAKING,
    SVC_LIVE_STATE_RECONNECT_WAIT,
} svc_live_state_t;

typedef enum {
    SVC_EMO_NEUTRAL = 0,
    SVC_EMO_HAPPY,
    SVC_EMO_SAD,
    SVC_EMO_ANGRY,
    SVC_EMO_SURPRISED,
    SVC_EMO_THINKING,
    SVC_EMO_SLEEPY,
    SVC_EMO_LOVE,
} svc_live_emotion_t;

typedef enum {
    SVC_LIVE_ROLE_USER = 0,
    SVC_LIVE_ROLE_BOT,
} svc_live_role_t;

typedef struct {
    char     run_id[80];
    char     turn_id[80];
    char     chunk_id[32];
    uint32_t duration_ms;
    uint32_t sample_rate;
    uint16_t channels;
    const uint8_t *pcm;
    size_t         pcm_len;
} svc_live_audio_chunk_t;

typedef struct {
    void (*on_state)(svc_live_state_t state, void *user_data);

    void (*on_audio_started)(const char *run_id, const char *turn_id,
                             const char *kind, void *user_data);

    void (*on_audio_chunk)(const svc_live_audio_chunk_t *chunk, void *user_data);

    void (*on_audio_done)(const char *run_id, const char *turn_id, void *user_data);

    /**
     * Called on `response.audio.stop` (barge-in).
     * Return >= 0 (played_audio_ms) to let svc_live immediately send `playback.stopped`;
     * return < 0 if the audio engine will call svc_live_playback_stopped() asynchronously.
     */
    int32_t (*on_audio_stop)(const char *run_id, const char *turn_id,
                             const char *reason, void *user_data);

    void (*on_interrupted)(const char *run_id, const char *turn_id,
                           const char *reason, const char *partial_text, void *user_data);

    void (*on_transcript)(svc_live_role_t role, const char *text,
                          const char *stable_text, bool is_final, void *user_data);

    void (*on_emotion)(svc_live_emotion_t emotion, const char *emotion_str,
                       float intensity, void *user_data);

    void (*on_watchdog_timeout)(void *user_data);

    void (*on_error)(const char *code, const char *message, void *user_data);

    /**
     * Full-duplex server VAD notification (`input.speech.started` / `input.speech.stopped`).
     * Informational only — client must NOT stop local playback until `on_audio_stop`.
     */
    void (*on_input_speech)(bool started, void *user_data);

    /**
     * Optional callback for `input.transcript.revised` (retroactive ASR revision).
     * If NULL, `svc_live` falls back to `on_transcript(SVC_LIVE_ROLE_USER, text, stable_text, false)`.
     */
    void (*on_transcript_revised)(const char *text, const char *stable_text,
                                  const char *turn_id, void *user_data);

    /** Optional raw server JSON event hook for diagnostics/redacted logging. */
    void (*on_raw_event)(const char *action, const char *json, size_t len, void *user_data);

    /**
     * Optional extended transcript callback with run ID (for BOT output transcripts),
     * turn ID, and server-rejection flag (for USER input transcripts).
     * If non-NULL, invoked instead of `on_transcript` for USER and BOT transcripts.
     * When `rejected == true`, the transcript belongs to an input turn explicitly
     * rejected by the server via `input.completed` (`outcome="no_response"`).
     */
    void (*on_transcript_ex)(svc_live_role_t role, const char *text,
                             const char *stable_text, const char *run_id,
                             const char *turn_id, bool is_final,
                             bool rejected, void *user_data);

    /**
     * Optional callback for `input.completed` (authoritative server decision on a user turn:
     * `outcome="response"` when the server will reply/barge-in, or `outcome="no_response"`
     * when the server rejected/ignored the utterance).
     */
    void (*on_input_completed)(const char *turn_id, const char *outcome,
                               const char *run_id, void *user_data);

    /**
     * Optional callback for `response.ended` (server end-of-response marker for `run_id`).
     * Allows consumers to confirm text-only replies that complete without `response.audio.started`.
     */
    void (*on_response_ended)(const char *run_id, const char *turn_id,
                              const char *status, void *user_data);
} svc_live_callbacks_t;

typedef enum {
    SVC_LIVE_COMPAT_AUTO = 0,  /**< Auto-detect poc05 vs standard api.mosi.cn from URL */
    SVC_LIVE_COMPAT_MOSI = 1,  /**< Standard api.mosi.cn: session.tools + media.configure */
    SVC_LIVE_COMPAT_POC05 = 2, /**< poc05: omit session.tools & media.configure, default 48kHz DL */
} svc_live_compat_mode_t;

typedef struct {
    const char            *url;                /**< NULL -> SVC_LIVE_DEFAULT_URL */
    const char            *api_key;            /**< NULL -> resolve via svc_live_resolve_api_key() */
    const char            *persona_name;       /**< NULL -> "小圆" */
    const char            *persona_prompt;     /**< NULL -> default cute desktop companion */
    const char            *instructions;       /**< NULL -> default short reply + set_emotion */
    const char            *voice_name;         /**< NULL -> SVC_LIVE_POC05_DEFAULT_VOICE on poc05; NULL on api.mosi.cn */
    svc_live_compat_mode_t compat_mode;        /**< Default SVC_LIVE_COMPAT_AUTO */
    bool                   auto_reconnect;     /**< Exponential backoff 1s..30s */
    bool                   mic_enabled_on_open;/**< Send mic_state=true when ready */
    uint32_t               connect_timeout_ms; /**< Default 10000 */
    uint32_t               ping_interval_ms;   /**< Default 15000 */
    uint32_t               reply_watchdog_ms;  /**< Default 10000 */
    svc_live_callbacks_t   cbs;
    void                  *user_data;
} svc_live_config_t;

/**
 * Returns true if a local compile-time MOSS Live API key override
 * (ORB_MOSS_LIVE_API_KEY_OVERRIDE) is compiled in and non-empty.
 */
bool svc_live_has_api_key_override(void);

/**
 * Resolve the Bearer API key for MOSS Live without modifying NVS:
 *  - If compiled with ORB_MOSS_LIVE_API_KEY_OVERRIDE, returns that key with *out_source="override".
 *  - Otherwise falls back to orb_net_get_api_key() with *out_source="nvs".
 * Never logs key contents.
 */
bool svc_live_resolve_api_key(char *buf, size_t buf_size, const char **out_source);

/** Create MOSS Live client instance (does not connect until svc_live_connect). */
svc_live_t *svc_live_create(const svc_live_config_t *cfg);

/** Initiate asynchronous WebSocket connection & handshake. */
int svc_live_connect(svc_live_t *live);

/**
 * Cleanly disconnect (close code 1000) and suppress auto-reconnect.
 * Use this for idle timeout or leaving the MOSS screen to control billing.
 */
void svc_live_disconnect(svc_live_t *live);

/** Disconnect and free all resources. */
void svc_live_destroy(svc_live_t *live);

/**
 * Periodic housekeeping (call every 50-200ms from caller loop):
 *  - 10s reply watchdog check
 *  - 15s ping keepalive
 *  - exponential backoff reconnect scheduling
 */
void svc_live_poll(svc_live_t *live);

/** Send raw 16kHz mono s16le PCM uplink frame (recommended 20ms=640B or 40ms=1280B). */
int svc_live_send_pcm(svc_live_t *live, const uint8_t *pcm, size_t len);

/** Toggle uplink microphone state (`mic_state`). */
int svc_live_set_mic(svc_live_t *live, bool enabled);

/**
 * Report that a downlink audio chunk has finished playing out of DAC/speaker.
 * Automatically sends `playback.completed` once `response.audio.done` has arrived
 * and all received chunks for that `(run_id, turn_id)` have been acknowledged.
 * `run_id` / `turn_id` may be NULL to reference the current active run.
 */
int svc_live_chunk_played(svc_live_t *live, const char *run_id,
                          const char *turn_id, const char *chunk_id);

/**
 * Report that playback of `(run_id, turn_id)` was stopped (e.g. on barge-in)
 * after `played_audio_ms` milliseconds of the in-flight chunk reached the speaker.
 */
int svc_live_playback_stopped(svc_live_t *live, const char *run_id,
                              const char *turn_id, uint32_t played_audio_ms);

/** Query current state, connection generation, and active session ID. */
svc_live_state_t svc_live_get_state(const svc_live_t *live);
uint32_t         svc_live_get_conn_gen(const svc_live_t *live);
const char      *svc_live_get_session_id(const svc_live_t *live);
svc_live_emotion_t svc_live_parse_emotion(const char *str);
const char      *svc_live_emotion_name(svc_live_emotion_t emo);
bool             svc_live_get_ws_stats(const svc_live_t *live, orb_ws_tx_stats_t *out);

#ifdef __cplusplus
}
#endif
