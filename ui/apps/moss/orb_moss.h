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

/** Push partial or final MOSS bot reply subtitle (1 line, circular safe). */
void orb_moss_push_bot_text(const char *text, bool is_final);

/**
 * Push spoken character progress (UTF-8 codepoint count) for the active MOSS bot reply.
 * Reveals only the first `spoken_chars` characters of the bot subtitle ticker so the
 * latest visible character tracks actual audio playback. Passing a new `run_id` starts
 * progress tracking for the new reply.
 */
void orb_moss_push_bot_progress(const char *run_id, size_t spoken_chars);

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
