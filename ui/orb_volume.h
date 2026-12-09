#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_volume.h
 * @brief Persistent master speaker volume control (0..100, step 10, 0 = mute).
 *
 * Stored in KV under `"aud_vol"` (default 70) and applied at boot via
 * `orb_audio_play_set_volume()` before any audio plays.
 */

#define ORB_VOLUME_KV_KEY   "aud_vol"
#define ORB_VOLUME_DEFAULT  70u
#define ORB_VOLUME_MIN      0u
#define ORB_VOLUME_MAX      100u
#define ORB_VOLUME_STEP     10u

/** Load saved volume from KV (default 70) and apply to audio backend. */
void orb_volume_init(void);

/** Return current master volume (0..100, 0 = mute). */
uint8_t orb_volume_get(void);

/**
 * Clamp `percent` to 0..100, apply immediately to audio backend, and persist
 * in KV `"aud_vol"`. Returns the applied volume.
 */
uint8_t orb_volume_set(uint8_t percent);

/**
 * Adjust volume by `delta` (e.g. -10 or +10), snapped to ORB_VOLUME_STEP (10),
 * clamped to 0..100, applied immediately, and persisted.
 */
uint8_t orb_volume_step(int delta);

/** Reset volume to ORB_VOLUME_DEFAULT (70) and erase KV `"aud_vol"`. Returns true if erased cleanly. */
bool orb_volume_reset(void);

#ifdef __cplusplus
}
#endif
