#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_res.h
 * @brief 22-band frequency-domain Wiener Residual Echo Suppressor (RES) for 16 kHz full-duplex AEC.
 *
 * Replaces the legacy broadband scalar gate in `orb_aec_post` to break the SER ~ 0 dB
 * double-talk / echo-leakage tradeoff:
 *   - Analysis/synthesis: N=512 (32 ms), HOP=256 (16 ms), sqrt-Hann WOLA perfect reconstruction
 *     (+16 ms / 256-sample algorithmic delay).
 *   - 22 ERB-like frequency bands (0..8000 Hz):
 *       0, 100, 200, 300, 400, 510, 630, 770, 920, 1080, 1270, 1480,
 *       1720, 2000, 2320, 2700, 3150, 3700, 4400, 5300, 6400, 7700, 8000 Hz.
 *   - Per-band residual echo PSD model:
 *       S_hat[b] = eta[b] * P_tilde_Y[b] + nu[b] * P_tilde_X[b]
 *     where Y = mic - lin is the linear AEC's own echo estimate (carrying exact path & delay),
 *     X = ref is the speaker loopback reference, and P_tilde_* are T60 reverberation envelopes.
 *   - All large buffers live inside `orb_res_t` (~9 KB, PSRAM on firmware) so `orb_res_process_512`
 *     keeps its Xtensa stack frame strictly <= 256 B.
 */

#ifndef ORB_RES_ENABLE
#define ORB_RES_ENABLE 1
#endif

#if defined(ESP_PLATFORM) && !defined(ORB_RES_USE_DL_FFT)
#define ORB_RES_USE_DL_FFT 1
#endif

#define ORB_RES_N       512U
#define ORB_RES_HOP     256U
#define ORB_RES_BINS    (ORB_RES_N / 2U + 1U) /* 257 bins: DC..Nyquist */
#define ORB_RES_BANDS   22U

/* Default tuned parameters (calibrated on real 1.75C voice-female@r1 + distinct-speaker DT) */
#define ORB_RES_DEFAULT_DELTA            0.58f       /* Tail decay / 16 ms hop (~230 ms T60) */
#define ORB_RES_DEFAULT_BETA             2.8f        /* Residual echo over-subtraction factor [2.5..4.5] */
#define ORB_RES_DEFAULT_GMIN             0.03162278f /* -30.0 dB steady-state suppression floor */
#define ORB_RES_DEFAULT_GMIN_COLD        0.01584893f /* -36.0 dB cold-start suppression floor (-6 dB) */
#define ORB_RES_DEFAULT_FAR_PWR_THRESH   2.5118864e-6f /* -56.0 dBFS far-end active threshold */
#define ORB_RES_DEFAULT_NEAR_PHI_THRESH  1.9952623e-5f /* -47.0 dBFS excess near-end speech power (rejects -47 dBFS colleagues) */
#define ORB_RES_DEFAULT_NEAR_MIN_BANDS   3U          /* Min contributing bands for near_present */
#define ORB_RES_TIER1_NEAR_HOPS          6U          /* 2-hop confirm + 5 more = 7 raw hops (112 ms > 104 ms) */

typedef struct {
    /*
     * Scratch FFT & per-hop spectral workspace (4 KB, placed at offset 0 so 16-byte-aligned
     * PSRAM allocations keep &st->fft_buf[0] 16-byte aligned, NEVER allocated on stack).
     * On ESP_PLATFORM, `fft_io` provides a dedicated 16-byte-aligned 512-float buffer (internal
     * SRAM preferred, 16B-aligned PSRAM fallback) and `res_rfft_512`/`res_irfft_512` guard
     * PIE SIMD `dl_rfft_f32_run` with an explicit 16-byte pointer alignment check:
     *   [0..511]   : in-place 512-point real FFT/IFFT fallback buffer
     *   [512..768] : interpolated per-bin gains (257 floats)
     *   [769..790] : P_L[22]
     *   [791..812] : P_Y[22]
     *   [813..834] : P_X[22]
     *   [835..856] : S_hat[22]
     *   [857..878] : G_band[22]
     *   [879..900] : cng_per_bin[22]
     */
    float    fft_buf[2U * ORB_RES_N];

    /* WOLA analysis tails & overlap-add synthesis state (4 KB) */
    float    mic_tail[ORB_RES_HOP];
    float    lin_tail[ORB_RES_HOP];
    float    ref_tail[ORB_RES_HOP];
    float    ola[ORB_RES_HOP];

    /* Persistent per-band adaptive trackers & smoothing state (528 B) */
    float    eta[ORB_RES_BANDS];
    float    nu[ORB_RES_BANDS];
    float    py_env[ORB_RES_BANDS];
    float    px_env[ORB_RES_BANDS];
    float    noise[ORB_RES_BANDS];
    float    g_prev[ORB_RES_BANDS];

    /* Tunable algorithm parameters */
    float    delta;
    float    beta;
    float    g_min;
    float    g_min_cold;
    float    far_pwr_thresh;
    float    near_phi_thresh;
    uint8_t  near_min_bands;
    bool     cold_start;
    uint8_t  near_confirm_hops;
    uint8_t  near_streak_hops;

    /* CNG PRNG & cumulative diagnostic accumulators */
    uint32_t prng;
    float    cng_z;
    uint32_t hops;
    uint32_t far_hops;
    uint32_t dt_hops;
    uint32_t near_hops;
    float    stat_gain_db_sum;
    float    stat_echo_db_sum;
    float    stat_out_db_sum;

    /* Optional ESP32-S3 dl_rfft_f32 handle & 16B-aligned internal SRAM FFT scratch (NULL on host) */
    void    *fft_backend;
    float   *fft_io;
} orb_res_t;

typedef struct {
    bool     near_present;    /* True if either 16 ms hop detected near-end speech */
    bool     hop_near[2];     /* Per-hop near_present (hop 0 = samples 0..255, hop 1 = 256..511) */
    bool     far_active;      /* True if either 16 ms hop had active far-end playback */
    bool     hop_far[2];      /* Per-hop far_active */
    bool     tier1_near_req;  /* True when sustained near_present >= 7 hops (112 ms) */
    float    mean_gain_db;    /* Mean per-band suppression gain (dB) on far-active hops in block */
    float    echo_est_dbfs;   /* Sum_b S_hat[b] residual echo power estimate (dBFS) */
    float    out_dbfs;        /* Synthesized output RMS level (dBFS) */
} orb_res_info_t;

/**
 * First-time initialization of 22-band Wiener RES state on arbitrary (possibly uninitialized)
 * memory. Zeroes the entire struct before allocating any optional ESP32-S3 dl_rfft backend.
 */
void orb_res_init(orb_res_t *st);

/**
 * Full adaptive & transient state reset of an ALREADY initialized live instance (e.g., on
 * AEC divergence recovery or test re-entry), preserving any allocated backend handles without
 * reallocation. Never call on uninitialized memory; use `orb_res_init()` first.
 */
void orb_res_reset(orb_res_t *st);

/** Release any optional backend handle (safe to call even if NULL). */
void orb_res_deinit(orb_res_t *st);

/**
 * Clear transient WOLA tails, envelopes, and gain history when reusing a warm
 * persistent linear AEC across a WebSocket reconnect, while preserving learned
 * per-band `eta`, `nu`, and `noise` floor models.
 */
void orb_res_reset_transients(orb_res_t *st);

/** Update cold-start flag (mirrors `orb_aec_post_info_t.cold_start`: -6 dB deeper G_min). */
void orb_res_set_cold_start(orb_res_t *st, bool cold_start);

/**
 * Process one 512-sample (32 ms) aligned block `(mic_512, ref_512, lin_512)` as two
 * 256-sample (16 ms) WOLA hops. `out_512` may alias `lin_512` for in-place processing.
 * `dtd_hint`: optional double-talk hint from `orb_aec_post` (freezes `eta/nu` learning).
 */
void orb_res_process_512(orb_res_t *st,
                         const int16_t *mic_512,
                         const int16_t *ref_512,
                         const int16_t *lin_512,
                         int16_t *out_512,
                         bool dtd_hint,
                         orb_res_info_t *info);

/**
 * Extended processing entry point for exact echo/speech decomposition in tests & calibration:
 *   - `cold_start`: overrides `st->cold_start` for this block
 *   - `out_hop_gains_2x257`: optional `[2 * ORB_RES_BINS]` float buffer receiving the exact
 *     per-bin gains applied to hop 0 and hop 1 (pass NULL in production).
 */
void orb_res_process_512_ex(orb_res_t *st,
                            const int16_t *mic_512,
                            const int16_t *ref_512,
                            const int16_t *lin_512,
                            int16_t *out_512,
                            bool dtd_hint,
                            bool cold_start,
                            float *out_hop_gains_2x257,
                            orb_res_info_t *info);

/**
 * Offline/calibration exact-decomposition helper: apply recorded per-bin gains
 * (`hop_gains_2x257`, length `2 * ORB_RES_BINS`) to a separate signal component
 * (e.g. pure `echo_res` or pure `near_speech`) through the EXACT same WOLA analysis/synthesis
 * with zero CNG, using caller-provided `in_tail[256]`, `ola[256]`, and `fft_scratch[512]`.
 */
void orb_res_apply_gains_512(const int16_t *in_512,
                             int16_t *out_512,
                             const float *hop_gains_2x257,
                             float *in_tail_256,
                             float *ola_256,
                             float *fft_scratch_512);

#ifdef __cplusplus
}
#endif
