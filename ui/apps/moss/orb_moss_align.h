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
 * MOSS Live streams `output.transcript.updated` snapshots alongside downlink
 * 16 kHz PCM chunks without per-character timestamps. This module records
 * `(A_recv_ms, W_text)` anchors as text arrives, interpolates weighted character
 * progress against the hardware/SDL speaker's played sample clock, smoothly
 * blends to `P / T * W_full` after `response.audio.done`, rate-limits bursts,
 * pauses on buffer underrun, and freezes cleanly on barge-in or tap interrupt.
 */

#define ORB_MOSS_ALIGN_MAX_ANCHORS   128U
#define ORB_MOSS_ALIGN_MAX_CHARS     256U
#define ORB_MOSS_ALIGN_MAX_RATE_WPS  8.0f

typedef struct {
    uint32_t audio_ms;
    float    w_text;
} orb_moss_align_anchor_t;

typedef struct {
    bool     active;
    bool     audio_done;
    bool     text_done;
    bool     frozen;
    char     run_id[80];

    /* Cumulative weighted lengths per UTF-8 codepoint:
     * cum_w[0] = 0.0f, cum_w[char_count] = total_w. */
    float    cum_w[ORB_MOSS_ALIGN_MAX_CHARS + 1U];
    size_t   char_count;
    float    total_w;

    /* Anchors: (received audio ms, weighted text length at receipt). */
    orb_moss_align_anchor_t anchors[ORB_MOSS_ALIGN_MAX_ANCHORS];
    size_t   anchor_count;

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

/** Clear all state and anchors (disconnect, session stop, etc.). */
void orb_moss_align_reset(orb_moss_align_t *a);

/** Begin tracking a new run (resets any prior run's anchors). */
void orb_moss_align_start_run(orb_moss_align_t *a, const char *run_id);

/** Record receipt of a downlink audio chunk (`duration_ms`) for `run_id`. */
void orb_moss_align_on_audio_chunk(orb_moss_align_t *a, const char *run_id,
                                   uint32_t duration_ms);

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

/** Return speech-duration weight for a single Unicode codepoint. */
float orb_moss_align_codepoint_weight(uint32_t cp);

/** Compute weighted length and UTF-8 codepoint count for `utf8_text`. */
float orb_moss_align_measure_text(const char *utf8_text, size_t *out_chars);

#ifdef __cplusplus
}
#endif
