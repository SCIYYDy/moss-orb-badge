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
 * Clamp `percent` to 0..100 and apply immediately to the audio backend WITHOUT
 * writing KV/NVS flash (for smooth arc dragging without SPI flash cache stalls).
 * Pair with `orb_volume_commit()` on release/exit.
 */
uint8_t orb_volume_set_live(uint8_t percent);

/** Persist the current master volume to KV `"aud_vol"` if changed since last write. */
void orb_volume_commit(void);

/**
 * Adjust volume by `delta` (e.g. -10 or +10), snapped to ORB_VOLUME_STEP (10),
 * clamped to 0..100, applied immediately, and persisted.
 */
uint8_t orb_volume_step(int delta);

/** Reset volume to ORB_VOLUME_DEFAULT (70) and erase KV `"aud_vol"`. Returns true if erased cleanly. */
bool orb_volume_reset(void);

/*
 * Two-stage clip-free speaker loudness constants (calibrated to Waveshare 1.75C
 * ES8311 + NS4150B + 8-ohm small-cavity speaker and MOSS -25 dBFS downlink speech):
 *   1. Voice stream makeup gain: +8.0 dB (2.512x linear)
 *   2. Smooth C1 soft limiter: transparent below knee -10.0 dBFS (10362),
 *      asymptotically bounded strictly below -6.02 dBFS (16384)
 *   3. ES8311 DAC digital gain at vol=100%: +6.0 dB (REG32 = 0xCB)
 *   -> Total +14.0 dB voice loudness while keeping ES8311 internal DAC <= 0.0 dBFS.
 */
#define ORB_VOLUME_VOICE_MAKEUP_MILLE  2512  /* +8.0 dB (10^(8/20) * 1000) */
#define ORB_VOLUME_LIMITER_KNEE        10362 /* -10.0 dBFS linear passband */
#define ORB_VOLUME_LIMITER_CEILING     16384 /* -6.02 dBFS strict asymptotic ceiling */

/** Apply +8.0 dB voice makeup gain prior to mixing and soft limiting. */
int32_t orb_volume_boost_voice_sample(int16_t sample);

/**
 * Smooth C1 soft limiter: linear up to +-ORB_VOLUME_LIMITER_KNEE, then
 * hyperbolic compression strictly bounded within (-ORB_VOLUME_LIMITER_CEILING, +CEILING).
 */
int16_t orb_volume_soft_limit_i16(int32_t sample);

#ifdef __cplusplus
}
#endif
