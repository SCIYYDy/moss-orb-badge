#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_moss_align.h
 * @brief Pure-C speech-to-subtitle alignment for MOSS Live output.
 *
 * MOSS Live streams `output.transcript.updated` snapshots ~0.5-1.0 s behind
 * downlink audio generation, without per-character timestamps. To avoid the
 * systematic ~1 s lag of raw arrival-time anchors, the primary position estimate
 * is driven by session-adapted weighted speech rate:
 *
 *     w_est = rate_wps * (played_ms / 1000)
 *
 * Initial `rate_wps` defaults to `5.15` weighted chars/sec (~4.60 raw Chinese
 * chars/sec * ~1.12 average punctuation pause factor, grounded on real MOSS Live
 * long replies: 5.29 and 4.98 w/s), and is EMA-updated after each naturally
 * completed run using `W_full / T`. Arrived text serves as a strict upper bound.
 * Once `response.audio.done` and final text arrive, position smoothly converges
 * to `(played_ms / T) * W_full` while staying monotonic and rate-limited (<= 8 w/s).
 */

/* Covers every valid UTF-8 codepoint that fits in ORB_MOSS_TICKER_TEXT_CAP (512 B => <= 511 codepoints). */
#define ORB_MOSS_ALIGN_MAX_CHARS           511U
#define ORB_MOSS_ALIGN_DEFAULT_RATE_WPS    5.15f  /* ~4.60 raw chars/s * 1.12 punct weight */
#define ORB_MOSS_ALIGN_MIN_RATE_WPS        2.5f
#define ORB_MOSS_ALIGN_MAX_EST_RATE_WPS    7.5f
#define ORB_MOSS_ALIGN_RATE_EMA_ALPHA      0.35f
#define ORB_MOSS_ALIGN_MIN_RATE_SAMPLE_MS  1500U
#define ORB_MOSS_ALIGN_MAX_RATE_WPS        8.0f

typedef struct {
    /* Session-persistent EMA weighted speech rate (preserved across runs, reset on disconnect). */
    float    rate_wps;
    bool     rate_inited;

    /* Per-run state. */
    bool     active;
    bool     audio_started;
    bool     audio_done;
    bool     text_done;
    bool     playback_completed;
    bool     audio_dropped;
    bool     frozen;
    bool     rate_updated_for_run;
    float    run_rate_wps;  /* Snapshot of session rate_wps taken at run start */
    char     run_id[80];

    /* Cumulative weighted lengths per UTF-8 codepoint:
     * cum_w[0] = 0.0f, cum_w[char_count] = total_w. */
    float    cum_w[ORB_MOSS_ALIGN_MAX_CHARS + 1U];
    size_t   char_count;
    float    total_w;

    uint32_t recv_audio_ms;
    uint32_t total_audio_ms;
    uint32_t played_at_audio_done_ms;
    bool     has_played_at_audio_done;

    /* Playback tracking state. */
    uint32_t last_played_ms;
    bool     has_last_played;
    float    cur_w;
    size_t   spoken_chars;
} orb_moss_align_t;

/** Clear all state and reset session speech rate to default (disconnect/session stop). */
void orb_moss_align_reset(orb_moss_align_t *a);

/** Begin tracking a new audio-backed run within the current session (preserves EMA `rate_wps`). */
void orb_moss_align_start_run(orb_moss_align_t *a, const char *run_id);

/**
 * Bind `response.audio.started` for `run_id`.
 * If text for the same `run_id` already arrived before audio started, preserves
 * the arrived text and weights while activating audio tracking; otherwise starts a fresh run.
 */
void orb_moss_align_bind_audio_start(orb_moss_align_t *a, const char *run_id);

/** Record receipt of a downlink audio chunk (`duration_ms` actually buffered) for `run_id`. */
void orb_moss_align_on_audio_chunk(orb_moss_align_t *a, const char *run_id,
                                   uint32_t duration_ms);

/** Mark that downlink audio for `run_id` was dropped/truncated (excludes run from EMA learning). */
void orb_moss_align_mark_audio_dropped(orb_moss_align_t *a, const char *run_id);

/** Record `response.audio.done` for `run_id`; fixes total audio duration T. */
void orb_moss_align_on_audio_done(orb_moss_align_t *a, const char *run_id);

/** Record `output.transcript.updated` / `done` snapshot for `run_id`. */
void orb_moss_align_on_text(orb_moss_align_t *a, const char *run_id,
                            const char *utf8_text, bool is_final);

/**
 * Advance alignment for current run playback time `played_ms` over delta `dt_ms`.
 * Returns the spoken UTF-8 character index (prefix length to display).
 */
size_t orb_moss_align_update(orb_moss_align_t *a, uint32_t played_ms, uint32_t dt_ms);

/**
 * Freeze spoken position on `response.audio.stop` or tap-on-face interrupt at `played_ms`.
 * Returns the frozen spoken UTF-8 character index.
 */
size_t orb_moss_align_freeze(orb_moss_align_t *a, const char *run_id, uint32_t played_ms);

/**
 * Calibrate frozen position against `response.interrupted.text`.
 * Strictly an upper-bound clamp: never jumps ahead to unspoken text.
 */
size_t orb_moss_align_on_interrupted_text(orb_moss_align_t *a, const char *run_id,
                                          const char *interrupted_text);

/** Query current session-adapted weighted speech rate (weighted chars/sec). */
float orb_moss_align_get_rate_wps(const orb_moss_align_t *a);

/** Return speech-duration weight for a single Unicode codepoint. */
float orb_moss_align_codepoint_weight(uint32_t cp);

/** Compute weighted length and UTF-8 codepoint count for `utf8_text`. */
float orb_moss_align_measure_text(const char *utf8_text, size_t *out_chars);

#ifdef __cplusplus
}
#endif
