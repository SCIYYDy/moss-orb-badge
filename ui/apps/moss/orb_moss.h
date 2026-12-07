#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_moss.h
 * @brief MOSS Live UI <-> Backend decoupling contract.
 *
 * The MOSS UI app never calls networking or audio stacks directly. Instead:
 *   - UI invokes requests on the registered `orb_moss_backend_t` vtable.
 *   - Backend pushes state, emotion, transcript, and audio levels via
 *     `orb_moss_push_*` functions (MUST be invoked on the LVGL thread;
 *     other threads should marshal via `lv_async_call()`).
 *
 * When no real backend is registered, the app uses `orb_moss_fake_backend()`,
 * a built-in deterministic scripted backend covering all 8 emotions and an
 * interruption flow for simulator demos and headless screenshots.
 */

/** 8 canonical MOSS Live emotions (aligned with `set_emotion` tool schema). */
typedef enum {
    ORB_MOSS_EMO_NEUTRAL = 0,
    ORB_MOSS_EMO_HAPPY,
    ORB_MOSS_EMO_SAD,
    ORB_MOSS_EMO_ANGRY,
    ORB_MOSS_EMO_SURPRISED,
    ORB_MOSS_EMO_THINKING,
    ORB_MOSS_EMO_SLEEPY,
    ORB_MOSS_EMO_LOVE,
    ORB_MOSS_EMO_COUNT
} orb_moss_emotion_t;

/** MOSS Live conversation states. */
typedef enum {
    ORB_MOSS_STATE_IDLE = 0,
    ORB_MOSS_STATE_CONNECTING,
    ORB_MOSS_STATE_LISTENING,
    ORB_MOSS_STATE_THINKING,
    ORB_MOSS_STATE_SPEAKING,
    ORB_MOSS_STATE_ERROR,
} orb_moss_state_t;

/** Backend request vtable called by the MOSS UI application. */
typedef struct {
    /** Start or reconnect a MOSS Live voice session. */
    void (*start)(void *ctx);
    /** Stop and disconnect the MOSS Live session (saves per-minute billing). */
    void (*stop)(void *ctx);
    /** Interrupt active bot playback (barge-in) and return to listening. */
    void (*interrupt)(void *ctx);
    /** Mute/unmute uplink microphone (e.g., face-down sleep). */
    void (*set_mic_muted)(void *ctx, bool muted);
    /** Opaque backend instance context passed to each callback. */
    void *ctx;
} orb_moss_backend_t;

/**
 * Register a backend implementation for the MOSS app.
 * Pass NULL to restore the default built-in scripted fake backend.
 */
void orb_moss_set_backend(const orb_moss_backend_t *backend);

/** Get the currently active backend (never NULL; defaults to fake backend). */
const orb_moss_backend_t *orb_moss_get_backend(void);

/** Get the built-in scripted fake backend (`orb_moss_fake_backend`). */
const orb_moss_backend_t *orb_moss_fake_backend(void);

/** Parse lowercase emotion string ("happy", "sad", ...) -> enum (default NEUTRAL). */
orb_moss_emotion_t orb_moss_emotion_from_str(const char *name);

/** Convert emotion enum -> canonical lowercase string. */
const char *orb_moss_emotion_to_str(orb_moss_emotion_t emotion);

/* ---- Backend -> UI Push Functions (call on LVGL thread) ---- */

/** Update conversation state (idle/connecting/listening/thinking/speaking/error). */
void orb_moss_push_state(orb_moss_state_t state);

/**
 * Push a new target emotion and intensity [0.0, 1.0].
 * Triggers a smooth 250-400 ms parametric interpolation on the face.
 */
void orb_moss_push_emotion(orb_moss_emotion_t emotion, float intensity);

/** Push partial or final recognized user speech subtitle (1 line, circular safe). */
void orb_moss_push_user_text(const char *text, bool is_final);

/**
 * Push direct (unmanaged) MOSS bot reply subtitle (1 line, circular safe).
 * Used by standalone diagnostics/font verification where no run lifecycle is active.
 */
void orb_moss_push_bot_text(const char *text, bool is_final);

/**
 * Establish a new MOSS bot subtitle run slot with strictly monotonic `run_seq` (> 0).
 * Only this START event can create/replace a bot subtitle slot; stale `run_seq` is ignored.
 *   - `progressive == true`: speech-locked reveal starting at 0 visible codepoints.
 *   - `progressive == false`: direct-display run (confirmed no-audio reply).
 */
void orb_moss_push_bot_start(uint32_t run_seq, const char *run_id, bool progressive);

/**
 * Push partial or final MOSS bot text snapshot for active, non-frozen `run_seq`.
 * If sanitized text is empty (e.g. pure-emoji snapshot), clears only displayed text while
 * preserving `run_seq`, `run_id`, and progressive reveal constraints.
 */
void orb_moss_push_bot_run_text(uint32_t run_seq, const char *text, bool is_final);

/**
 * Advance spoken UTF-8 codepoint progress for the active, non-frozen progressive `run_seq`.
 * Stale `run_seq` or progress arriving after `orb_moss_push_bot_freeze()` is rejected.
 */
void orb_moss_push_bot_progress(uint32_t run_seq, size_t spoken_chars);

/**
 * Freeze spoken position for active `run_seq` (barge-in stop / interrupted calibration).
 * Subsequent normal progress and text updates for this `run_seq` are ignored; repeated
 * freeze calls for the same `run_seq` may only clamp down, never advance.
 */
void orb_moss_push_bot_freeze(uint32_t run_seq, size_t frozen_chars);

/** Explicitly clear bot subtitle text and reset run identity/constraints (disconnect/session end). */
void orb_moss_push_bot_clear(void);

/** Read-only diagnostic snapshot of a MOSS subtitle slot (for simulator verification & unit tests). */
typedef struct {
    bool     active;
    bool     has_ticker;
    bool     has_text;
    bool     is_final;
    bool     has_run;
    bool     progress_active;
    bool     frozen;
    uint32_t run_seq;
    size_t   total_chars;
    size_t   visible_chars;
    size_t   spoken_chars;
    int32_t  drawn_x;
    uint8_t  fade_opa;
    uint8_t  opa;
    char     run_id[80];
    char     visible_text[512];
} orb_moss_subtitle_info_t;

/** Populate read-only snapshot for the user (`is_bot=false`) or MOSS (`is_bot=true`) subtitle line. */
bool orb_moss_get_subtitle_info(bool is_bot, orb_moss_subtitle_info_t *out);

/**
 * Push normalized live audio levels [0.0, 1.0]:
 *   - `mic`: drives outer listening ring pulse.
 *   - `speaker`: drives speaking mouth opening/closing and voice wave.
 */
void orb_moss_push_level(float mic, float speaker);

/**
 * Push server-detected user speech activity (`input.speech.started` / `stopped`).
 * While MOSS is speaking, shows a subtle mic-reactive outer listening halo without
 * interrupting the speaking face/mouth animation; fades out cleanly if rejected.
 */
void orb_moss_push_user_speaking(bool active);

#ifdef __cplusplus
}
#endif
