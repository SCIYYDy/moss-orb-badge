#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_meeting.h
 * @brief Backend abstraction contract for the Meeting Notes app.
 *
 * UI sends requests through orb_meeting_backend_t (start / stop).
 * Backend pushes updates to the UI via orb_meeting_push_*() on the LVGL thread
 * (callers on other threads must marshal via lv_async_call).
 */

#define ORB_MEETING_MAX_BULLETS 3

typedef enum {
    ORB_MEETING_STATE_IDLE = 0,     /**< Standby screen with big record button */
    ORB_MEETING_STATE_RECORDING,    /**< Live transcription & speaker diarization */
    ORB_MEETING_STATE_GENERATING,   /**< Summarizing meeting via LLM (~20-30s) */
    ORB_MEETING_STATE_SUMMARY,      /**< Title, 3 bullets, and scannable QR code */
    ORB_MEETING_STATE_RECONNECTING, /**< Network drop; retained text stays visible */
    ORB_MEETING_STATE_ERROR,        /**< Unrecovered >30s or fatal; prompt to save */
} orb_meeting_state_t;

/** Requests sent from Meeting UI to the active backend. */
typedef struct {
    void (*start)(void *ctx);
    void (*stop)(void *ctx);
    void (*abort)(void *ctx); /**< Optional: abort active/reconnecting session without summarizing */
    void *ctx;
} orb_meeting_backend_t;

/** Register a backend implementation (defaults to orb_meeting_fake_backend if unset). */
void orb_meeting_set_backend(const orb_meeting_backend_t *backend);

/** Query the currently active backend (returns &orb_meeting_fake_backend if none set). */
const orb_meeting_backend_t *orb_meeting_get_backend(void);

/** Built-in deterministic fake backend replaying docs/probe-logs/asr_probe.jsonl. */
extern const orb_meeting_backend_t orb_meeting_fake_backend;

/* ---- Backend -> UI Pushes (must be called on the LVGL thread) ---- */

/** Push a meeting session/UI state transition. */
void orb_meeting_push_state(orb_meeting_state_t state);

/**
 * Push a live ASR transcript segment (partial or finalized).
 * Partial updates with the same segment_id overwrite text in place;
 * once is_final is true, the segment is locked.
 */
void orb_meeting_push_segment(const char *segment_id,
                              const char *text,
                              const char *speaker,
                              bool is_final,
                              float start_s,
                              float end_s);

/**
 * Push a speaker diarization correction for an existing segment
 * (triggers smooth speaker badge color transition).
 */
void orb_meeting_push_speaker_update(const char *segment_id, const char *speaker);

/**
 * Push the generated meeting summary (title, up to 3 bullets, and board webpage URL).
 * Automatically transitions the UI to ORB_MEETING_STATE_SUMMARY and persists last meeting.
 */
void orb_meeting_push_summary(const char *title,
                              const char *const *bullets,
                              size_t bullet_count,
                              const char *url);

/**
 * Push a network or backend error.
 * @param message     Optional UTF-8 detail string (may be NULL)
 * @param recoverable true -> enter RECONNECTING ("重连中", keeping recognized text);
 *                    false -> enter ERROR ("保存已有内容") immediately.
 */
void orb_meeting_push_error(const char *message, bool recoverable);

/** Push normalized microphone input level in [0.0, 1.0]. */
void orb_meeting_push_mic_level(float level);

/**
 * Push a restrained live-recording audio drop notice when the local uplink ring
 * reaches capacity under sustained backpressure. Pass 0 to clear/hide.
 */
void orb_meeting_push_audio_drop(uint32_t dropped_frames, uint32_t dropped_ms);

/* ---- Simulator / Demo Controls for Fake Backend ---- */

/** Simulate network disconnect / recovery / buffer drop in fake backend (for testing/demo). */
void orb_meeting_fake_trigger_disconnect(bool recoverable);
void orb_meeting_fake_recover(void);
void orb_meeting_fake_trigger_drop(uint32_t dropped_frames, uint32_t dropped_ms);
void orb_meeting_fake_reset(void);

#ifdef __cplusplus
}
#endif
