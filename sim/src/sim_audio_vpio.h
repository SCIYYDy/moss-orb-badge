#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file sim_audio_vpio.h
 * @brief macOS CoreAudio VoiceProcessingIO (`kAudioUnitSubType_VoiceProcessingIO`)
 *        full-duplex capture + playback backend with OS-level acoustic echo cancellation (AEC).
 *
 * Used as the default live audio backend in the macOS simulator so MOSS Live can run
 * full-duplex over Mac speakers + built-in microphone without headphones.
 * Passing `--no-aec` (or setting `ORB_SIM_NO_AEC=1`) falls back to the SDL2 audio path.
 */

typedef void (*sim_vpio_render_cb_t)(int16_t *out_pcm, size_t samples, void *user_ctx);
typedef void (*sim_vpio_capture_cb_t)(const int16_t *in_pcm_320, size_t samples,
                                      bool aec_active, void *user_ctx);

/**
 * Initialize and start macOS VoiceProcessingIO full-duplex 16 kHz mono I/O.
 * Returns false if AudioUnit initialization fails (caller should fall back to SDL2).
 */
bool sim_audio_vpio_start(sim_vpio_render_cb_t render_cb,
                          sim_vpio_capture_cb_t capture_cb,
                          void *user_ctx);

/** Stop and dispose the VoiceProcessingIO AudioUnit. */
void sim_audio_vpio_stop(void);

/** Return true if VoiceProcessingIO is currently running. */
bool sim_audio_vpio_is_running(void);

/**
 * Enable or bypass Apple voice processing (AEC/NS/AGC) at runtime.
 * `bypass_vp = false` -> AEC active (MOSS Live); `bypass_vp = true` -> bypassed (Meeting/Frame).
 */
void sim_audio_vpio_set_bypass(bool bypass_vp);

/** Return true when VoiceProcessingIO is running with AEC active (not bypassed). */
bool sim_audio_vpio_is_aec_active(void);

#ifdef __cplusplus
}
#endif
