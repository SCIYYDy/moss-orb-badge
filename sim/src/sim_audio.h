#pragma once

#include "orb_platform.h"
#include "orb_platform_audio.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file sim_audio.h
 * @brief macOS SDL2 simulator backend for `ui/orb_platform_audio.h`.
 *
 * Supports:
 *   - Real-time SDL2 microphone capture (resampled to 16 kHz mono s16le)
 *   - Real-time SDL2 speaker playback (resampled from 16 kHz mono s16le)
 *   - Additive mixing of `orb_platform_play_sound()` / `orb_platform_play_tone()`
 *   - `--mic-file <wav>` WAV file input mode (works in both interactive & headless)
 *   - 3-second record -> WAV save -> playback verification (`sim_audio_selftest_to_wav`)
 */

/** Configure optional WAV file input path BEFORE or AFTER sim_audio_init(). Pass NULL to use live mic. */
void sim_audio_set_mic_file(const char *wav_path);

/** Get configured mic WAV path (NULL if live mic mode). */
const char *sim_audio_get_mic_file(void);

/**
 * Enable or disable macOS VoiceProcessingIO AEC before sim_audio_init().
 * Enabled by default on macOS; call with false for `--no-aec` SDL2 fallback.
 */
void sim_audio_set_aec_enabled(bool enabled);

/** Return true if VoiceProcessingIO AEC is enabled (preference or active). */
bool sim_audio_is_aec_enabled(void);

/** Initialize simulator audio subsystem. If headless=true, runs without SDL audio devices. */
bool sim_audio_init(bool headless);

/** Cleanly stop capture/playback threads and close SDL audio devices. */
void sim_audio_shutdown(void);

/** Advance virtual audio clock in headless mode (fires 20 ms mic callbacks & drains playback). */
void sim_audio_headless_tick(uint32_t dt_ms);

/** Play a built-in UI feedback sound cue (mixed asynchronously into playback output). */
void sim_audio_play_sound(orb_sound_id_t sound);

/** Play a short synthesized tone (mixed asynchronously into playback output). */
void sim_audio_play_tone(uint32_t freq_hz, uint32_t duration_ms);

/**
 * @brief Record 3 seconds from current mic source (live SDL mic or --mic-file),
 *        optionally save to `save_wav_path`, then play back and print RMS metrics.
 */
bool sim_audio_selftest_to_wav(const char *save_wav_path);

/** Write a 16-bit mono PCM WAV file (16 kHz). */
bool sim_audio_write_wav_16k(const char *path, const int16_t *pcm, size_t samples);

/** Load a PCM WAV file and resample to 16 kHz mono s16le (caller frees *out_pcm). */
bool sim_audio_load_wav_16k(const char *path, int16_t **out_pcm, size_t *out_samples);

#ifdef __cplusplus
}
#endif
