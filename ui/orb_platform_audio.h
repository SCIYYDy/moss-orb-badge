#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_platform_audio.h
 * @brief Platform-independent streaming audio contract (capture, playback, AEC).
 *
 * Audio Stream Format (fixed for both capture and playback):
 *   - Sample rate : 16,000 Hz
 *   - Channels    : 1 (mono)
 *   - Sample type : signed 16-bit little-endian PCM (`int16_t`, s16le)
 *   - Mic frame   : 20 ms = 320 samples = 640 bytes per callback
 *
 * Implementations:
 *   - Firmware (`firmware/components/orb_hal/orb_hal_audio.c`):
 *       ES8311 DAC playback + PA (GPIO46) + ES7210 4-slot TDM capture
 *       (MIC1 + MIC2 + MIC3 speaker loopback reference) + ESP-SR AFE
 *       (AEC + NS + VAD) running in dedicated FreeRTOS tasks with PSRAM buffers.
 *   - Simulator (`sim/src/sim_audio.c`):
 *       macOS SDL2 capture & playback with resampling to/from 16 kHz mono s16le,
 *       plus `--mic-file <wav>` file input mode for deterministic testing.
 *       The simulator has NO acoustic echo cancellation (wear headphones when
 *       testing live voice conversation).
 *
 * Coexistence with `orb_platform_play_sound()` / `orb_platform_play_tone()`:
 *   - Policy: **Additive mixing with soft clipping (混音共存)**.
 *   - Short tactile-replacement UI cues (22-38 ms) are mixed into the active
 *     16 kHz output stream asynchronously without blocking the LVGL UI thread.
 *   - While a UI cue is sounding, the playback stream is gently attenuated
 *     (approx. -3 dB / 0.7x) and summed with saturating int16 clamping so the
 *     cue stays crisp without interrupting or stalling the voice stream.
 *   - UI feedback cues do NOT advance `orb_audio_play_get_played_samples()` and
 *     are NOT discarded by `orb_audio_play_flush()`.
 *
 * Power Amplifier (PA, GPIO46 on 1.75C):
 *   - Managed automatically by the playback engine: enabled only when either
 *     the playback stream or a UI feedback cue has audio to render, and turned
 *     off after a short silence tail (~200 ms) to eliminate speaker floor noise
 *     while avoiding pop-clicks between consecutive 100 ms cloud audio chunks.
 */

#define ORB_AUDIO_SAMPLE_RATE      16000U
#define ORB_AUDIO_CHANNELS         1U
#define ORB_AUDIO_BITS_PER_SAMPLE  16U
#define ORB_AUDIO_FRAME_MS         20U
#define ORB_AUDIO_FRAME_SAMPLES    ((ORB_AUDIO_SAMPLE_RATE * ORB_AUDIO_FRAME_MS) / 1000U) /* 320 */
#define ORB_AUDIO_FRAME_BYTES      (ORB_AUDIO_FRAME_SAMPLES * sizeof(int16_t))             /* 640 */

/** One 20 ms microphone frame delivered to the capture callback. */
typedef struct {
    const int16_t *pcm;          /**< 16 kHz mono s16le PCM (post-AEC/NS when aec_active is true) */
    size_t         samples;      /**< Number of samples (normally ORB_AUDIO_FRAME_SAMPLES = 320) */
    float          rms;          /**< Normalized frame RMS in [0.0f, 1.0f] (sqrt(mean(x^2))/32768) */
    bool           vad_speech;   /**< True when VAD detects voice activity in this frame */
    bool           aec_active;   /**< True when processed through hardware-reference AEC */
    uint32_t       timestamp_ms; /**< Monotonic capture timestamp (orb_platform_uptime_ms) */
} orb_audio_mic_frame_t;

/**
 * @brief Microphone 20 ms frame callback.
 *
 * Invoked from the audio capture / AFE fetch thread (NOT the LVGL thread).
 * Keep callback work short and non-blocking; use `lv_async_call()` if pushing
 * UI state updates.
 */
typedef void (*orb_audio_mic_cb_t)(const orb_audio_mic_frame_t *frame, void *user_ctx);

/** Microphone capture pipeline options. */
typedef struct {
    bool enable_aec; /**< Enable ESP-SR AFE acoustic echo cancellation (firmware only) */
    bool enable_ns;  /**< Enable noise suppression (firmware AFE NS) */
    bool enable_vad; /**< Enable voice activity detection */
} orb_audio_mic_cfg_t;

#define ORB_AUDIO_MIC_CFG_DEFAULT() \
    { .enable_aec = true, .enable_ns = true, .enable_vad = true }

/* ---- Lifecycle ---- */

/**
 * @brief Ensure the audio platform subsystem is initialized (idempotent).
 *
 * On firmware this is already called during `orb_hal_init()`.
 * @return true if at least playback or capture is ready.
 */
bool orb_audio_init(void);

/** Returns true if the audio platform subsystem is initialized. */
bool orb_audio_is_ready(void);

/* ---- Microphone Stream (16 kHz mono s16le, 20 ms callback) ---- */

/**
 * @brief Start microphone streaming.
 *
 * @param cfg      Optional pipeline configuration (NULL uses ORB_AUDIO_MIC_CFG_DEFAULT).
 * @param cb       Callback invoked every 20 ms with 320 mono s16le samples and RMS.
 * @param user_ctx Opaque pointer passed to `cb`.
 * @return true on success.
 */
bool orb_audio_mic_start(const orb_audio_mic_cfg_t *cfg, orb_audio_mic_cb_t cb, void *user_ctx);

/** Stop microphone streaming and release capture/AFE active state (keeps persistent AEC cached for MOSS reconnects). */
void orb_audio_mic_stop(void);

/** Release any cached persistent linear AEC instance (call when leaving MOSS or reclaiming PSRAM). */
void orb_audio_aec_release(void);

/** Returns true if microphone streaming is currently active. */
bool orb_audio_mic_is_running(void);

/** Thread-safe getter for the most recent microphone frame RMS in [0.0f, 1.0f]. */
float orb_audio_mic_get_rms(void);

/* ---- Playback Stream (16 kHz mono s16le) ---- */

/**
 * @brief Write 16 kHz mono s16le PCM samples into the playback stream ring buffer.
 *
 * Automatically powers on the speaker PA (GPIO46 on firmware) while audio plays.
 *
 * @param pcm        Pointer to int16_t mono 16 kHz samples.
 * @param samples    Number of samples to write.
 * @param timeout_ms Max wait time in ms if buffer is full (0 = non-blocking).
 * @return Number of samples actually accepted into the buffer.
 */
size_t orb_audio_play_write(const int16_t *pcm, size_t samples, uint32_t timeout_ms);

/**
 * @brief Immediately clear all queued playback stream audio (for barge-in / interrupt).
 *
 * Discards unplayed stream samples and silences the active output frame cleanly.
 * Does not reset the played sample counter so callers can compute `played_audio_ms`
 * accurately either from the return value or via `orb_audio_play_get_played_samples()`.
 *
 * @return Snapshot of total played stream samples up to the moment of flush.
 */
uint64_t orb_audio_play_flush(void);

/**
 * @brief Query total playback stream samples rendered to the DAC since boot or last reset.
 *
 * Only counts samples from `orb_audio_play_write()` (excludes UI feedback SFX).
 * Intended for MOSS Live `playback.chunk.completed` and `played_audio_ms` accounting.
 */
uint64_t orb_audio_play_get_played_samples(void);

/** Convenience helper returning `(played_samples * 1000) / ORB_AUDIO_SAMPLE_RATE`. */
uint32_t orb_audio_play_get_played_ms(void);

/** Reset the played stream sample counter to 0 (e.g. when starting a new Live turn). */
void orb_audio_play_reset_played_samples(void);

/** Query number of stream samples currently buffered and waiting to play. */
size_t orb_audio_play_get_buffered_samples(void);

/** Returns true if playback stream or UI feedback audio is actively playing. */
bool orb_audio_play_is_active(void);

/**
 * @brief Thread-safe getter for current playback output RMS in [0.0f, 1.0f].
 *
 * Suitable for driving MOSS mouth / orb speaking animations at 20-30 fps.
 * Decays to 0.0f promptly when playback finishes or is flushed.
 */
float orb_audio_play_get_rms(void);

/** Set speaker playback volume (0..100). */
void orb_audio_play_set_volume(uint8_t percent);

/** Get current speaker playback volume (0..100). */
uint8_t orb_audio_play_get_volume(void);

/** Returns true when the speaker PA (GPIO46 on firmware) is currently powered on. */
bool orb_audio_pa_is_enabled(void);

/** Streaming playback telemetry snapshot (for MOSS choppiness & loudness diagnostics). */
typedef struct {
    uint32_t buffered_ms;     /**< Current playback ring depth in ms */
    uint32_t min_buf_ms;      /**< Min ring depth observed while stream active */
    uint32_t max_buf_ms;      /**< Max ring depth observed */
    uint32_t underrun_count;  /**< Number of starvation episodes while stream active */
    uint32_t underrun_ms;     /**< Total ms of zero-fill gaps while stream active */
    uint16_t pcm_peak;        /**< Peak |sample| (0..32767) sent to DAC */
    float    pcm_rms_dbfs;    /**< Active playback RMS in dBFS (-96.0 when silent) */
    uint8_t  vol_pct;         /**< Current user volume 0..100 */
    uint8_t  es8311_reg32;    /**< Hardware ES8311 DAC volume reg 0x32 (0 on sim) */
} orb_audio_play_stats_t;

/** Mark whether an active cloud speech response is currently streaming (for exact underrun stats). */
void orb_audio_play_set_stream_active(bool active);

/**
 * @brief Smoothly duck or restore playback stream gain (Tier-2 server-confirmed -14.0 dB
 *        on cloud `input.speech.started`, independently composed via `min()` with Tier-1
 *        local -8.0 dB pre-duck).
 *
 * Applies a click-free fade to the voice stream BEFORE the DAC (preserving hardware MIC3
 * AEC reference matching and real-time played_samples / subtitle alignment). Calling with
 * `duck == true` also notifies HAL of cloud speech confirmation (clearing local Tier-1
 * unconfirmed false-trigger streaks). UI SFX cues remain unducked. Auto-cleared on
 * orb_audio_play_flush() or stream end.
 */
void orb_audio_play_set_duck(bool duck);

/**
 * @brief Smoothly apply or release Tier-1 local coherent pre-duck (-8.0 dB / 0.40x, ~30 ms
 *        fade-down, 180 ms fade-up), independently composed with server Tier-2 duck via `min()`.
 */
void orb_audio_play_set_local_preduck(bool active);

/** Returns true when playback stream ducking (Tier-1 local or Tier-2 server) is active. */
bool orb_audio_play_is_ducked(void);

/** Snapshot playback buffer/underrun/loudness telemetry (optionally resetting window counters). */
void orb_audio_play_get_stats(orb_audio_play_stats_t *out, bool reset);

/** Post-AEC uplink capture level & full-duplex barge-in telemetry. */
typedef struct {
    float    pre_rms_dbfs;    /**< Post-AEC pre-gain RMS in dBFS (-96.0 when silent) */
    uint16_t pre_peak;        /**< Post-AEC pre-gain peak |sample| (0..32767) */
    float    post_rms_dbfs;   /**< Post-gain/limiter uplink RMS in dBFS (-96.0 when silent) */
    uint16_t post_peak;       /**< Post-gain/limiter peak |sample| (bounded < -1 dBFS) */
    uint32_t limited_samples; /**< Samples compressed by the uplink soft limiter */
    /* Stage 2/3/4/6 full-duplex diagnostics */
    uint32_t clip_m1;         /**< Raw TDM MIC1 |x| >= 32700 clipping samples in window */
    uint32_t clip_m2;         /**< Raw TDM MIC2 |x| >= 32700 clipping samples in window */
    uint32_t clip_m3;         /**< Raw TDM MIC3_REF |x| >= 32700 clipping samples in window */
    bool     m12_decided;     /**< True once dual-mic polarity self-check finished */
    bool     m12_sum_enabled; /**< True when LTI (MIC1+MIC2+1)>>1 sum is active */
    float    m12_rho;         /**< Measured zero-lag MIC1/MIC2 correlation rho_12 */
    float    erle_lin_db;     /**< Mean instantaneous linear ERLE (dB) on far-end blocks in window */
    uint32_t dtd_triggers;    /**< Pre-NLP dual-path DTD trigger count in window */
    uint32_t dtd_false;       /**< Unconfirmed Tier-1 pre-duck false-trigger count in window */
    uint32_t preduck_count;   /**< Tier-1 local -8 dB pre-duck activations in window */
    uint32_t srvduck_count;   /**< Tier-2 server -14 dB duck activations in window */
    uint32_t aec_diverge;     /**< Linear AEC divergence & recovery count in window */
    /* 22-band Wiener RES diagnostics */
    float    res_mean_gain_db;    /**< Mean RES suppression gain (dB) over far-active hops in window */
    float    res_echo_est_dbfs;   /**< Mean RES residual echo power estimate (dBFS) in window */
    float    res_out_dbfs;        /**< Mean RES output RMS (dBFS) over far-active hops in window */
    uint32_t res_near_ms;         /**< Total ms with RES near_present == true in window */
    uint32_t res_far_ms;          /**< Total ms with RES far_active == true in window */
    uint32_t ul_open_far_only_ms; /**< Total ms with uplink gate open while far_active && !near_present (MUST be 0) */
} orb_audio_mic_stats_t;

/** Snapshot post-AFE uplink level telemetry (optionally resetting window counters). */
void orb_audio_mic_get_stats(orb_audio_mic_stats_t *out, bool reset);

/* ---- Bring-Up Diagnostics ---- */

/**
 * @brief Blocking hardware/simulator bring-up self-test.
 *
 * Records 3 seconds of 16 kHz mono audio, logs per-second and overall RMS
 * (plus raw ES7210 per-channel RMS on firmware to verify TDM slot mapping),
 * then plays the 3-second recording back through the speaker and logs playback
 * RMS and played sample count.
 *
 * On firmware, intended to be triggered via serial/console command once the
 * physical board arrives.
 *
 * @return true if capture and playback both succeeded.
 */
bool orb_audio_selftest(void);

#ifdef __cplusplus
}
#endif
