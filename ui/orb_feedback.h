#pragma once

#include "lvgl.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_feedback.h
 * @brief Unified tactile-replacement feedback (short sound + subtle micro-motion).
 *
 * Because the Waveshare ESP32-S3-Touch-AMOLED-1.75C has no vibration motor,
 * state transitions combine a brief restrained acoustic cue (10-40ms via speaker)
 * with a lightweight 120-200ms visual micro-animation on `target`.
 *
 * Restraint rule: invoke ONLY on meaningful state changes (carousel snap settle,
 * tap-to-enter, timer completion, collision, voice listen start) — never on every
 * raw touch-down or continuous drag event.
 */

typedef enum {
    ORB_FB_TICK    = 0, /**< Crisp ~22ms soft click + 140ms subtle micro-bounce */
    ORB_FB_SUCCESS = 1, /**< Gentle ~38ms harmonic chime + 180ms glow/lift pulse */
    ORB_FB_WARN    = 2, /**< Warm ~38ms damped thud + 160ms horizontal micro-shake */
} orb_feedback_type_t;

/** Load persisted mute preference from platform KV storage ("fb_mute"). */
void orb_feedback_init(void);

/** Trigger coordinated sound + visual micro-feedback on `target` (may be NULL). */
void orb_feedback(orb_feedback_type_t type, lv_obj_t *target);

/** Query global feedback mute state (visual micro-motion still plays when muted). */
bool orb_feedback_is_muted(void);

/** Update and persist global feedback mute state via KV ("fb_mute"). */
void orb_feedback_set_muted(bool muted);

#ifdef __cplusplus
}
#endif
