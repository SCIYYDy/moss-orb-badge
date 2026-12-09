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
 * Clip-free small-cavity speaker loudness DSP constants (calibrated to Waveshare 1.75C
 * ES8311 AVDD=3.3V + NS4150B VDD=VCC3V3=3.3V, R26=R28=150k -> Av=1.6 V/V + 1511 8-ohm
 * micro-speaker and MOSS -25 dBFS downlink speech):
 *   1. Voice EQ (16 kHz): 2nd-order Butterworth HPF @ 350 Hz (eliminates sub-350 Hz
 *      cavity buzz/excursion) + 2nd-order peaking presence boost +5.0 dB @ 2500 Hz (Q=0.8)
 *   2. Fast-attack / smooth-release 4:1 speech DRC (+16.0 dB makeup, -18 dBFS threshold,
 *      -46 dBFS noise-floor gate) lifting active MOSS speech RMS from -25 dBFS -> ~-12 dBFS
 *   3. Smooth C1 soft limiter: transparent below knee -8.5 dBFS (12288),
 *      asymptotically bounded strictly below -6.02 dBFS (16384)
 *   4. ES8311 DAC digital gain at vol=100%: +6.0 dB (REG32 = 0xCB)
 *   -> Keeps ES8311 internal DAC <= 0.0 dBFS with zero digital clipping while tripling
 *      continuous speech power (~100 mW vs ~30 mW) and boosting 1.5-4 kHz vocal clarity.
 */
#define ORB_VOLUME_VOICE_MAKEUP_MILLE  2512  /* Legacy +8.0 dB helper (10^(8/20) * 1000) */
#define ORB_VOLUME_LIMITER_KNEE        12288 /* -8.5 dBFS linear passband */
#define ORB_VOLUME_LIMITER_CEILING     16384 /* -6.02 dBFS strict asymptotic ceiling */

/** Stateful 16 kHz mono voice EQ + 4:1 DRC processor (20 bytes, no heap). */
typedef struct {
    float hpf_z1;
    float hpf_z2;
    float pk_z1;
    float pk_z2;
    float env;
} orb_voice_dsp_t;

/** Zero filter & compressor envelope state (call at stream start / flush). */
void orb_voice_dsp_reset(orb_voice_dsp_t *dsp);

/**
 * Process one 16 kHz mono voice sample through HPF(350 Hz) -> Presence(+5 dB @ 2.5 kHz)
 * -> 4:1 speech DRC (+16 dB makeup, -18 dBFS threshold, -46 dBFS floor gate).
 * Feed result into mixer + orb_volume_soft_limit_i16().
 */
int32_t orb_voice_dsp_process(orb_voice_dsp_t *dsp, int16_t sample);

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
