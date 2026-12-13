#pragma once

#include <stdbool.h>
#include <stddef.h>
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
 * Clip-free small-cavity speaker loudness DSP constants (hardware-calibrated on
 * Waveshare 1.75C ES8311 AVDD=3.3V + NS4150B VDD=VCC3V3=3.3V + 1511 8-ohm micro-speaker):
 *   1. Voice EQ (16 kHz):
 *      - 4th-order Butterworth HPF @ 450 Hz (two cascaded BW2 biquads, -24 dB/oct) eliminating
 *        sub-450 Hz 1511 excursion/THD and preserving >20-35 dB echo-free 90-350 Hz low-band
 *        window for Stage 3 pre-NLP DTD;
 *      - 2nd-order anti-resonance peaking notch -6.0 dB @ 930 Hz (Q=1.8) taming the measured
 *        +20 dB 1.75C watch cavity resonance (900-970 Hz) for cleaner voice, lower speaker THD,
 *        and +5 dB ES7210 mic anti-clipping headroom;
 *      - 2nd-order peaking presence boost +3.5 dB @ 2500 Hz (Q=0.8).
 *   2. Fast-attack / smooth-release 4:1 speech DRC (+13.5 dB makeup, -18 dBFS threshold,
 *      -46 dBFS noise-floor gate) keeping 1511 speaker strictly in its linear THD zone.
 *   3. Smooth C1 soft limiter: transparent below knee -8.5 dBFS (12288),
 *      asymptotically bounded strictly below -6.02 dBFS (16384).
 *   4. ES8311 DAC digital gain at vol=100%: +6.0 dB non-duplex / -1.5 dB (REG32=0xBC)
 *      during full-duplex AEC sessions (vol=70% -> -4.5 dB / REG32=0xB6), staying strictly
 *      below the measured 1.75C acoustic nonlinearity knee for >=26 dB linear ERLE.
 */
#define ORB_VOLUME_VOICE_MAKEUP_MILLE  2512  /* Legacy +8.0 dB helper (10^(8/20) * 1000) */
#define ORB_VOLUME_LIMITER_KNEE        12288 /* -8.5 dBFS linear passband */
#define ORB_VOLUME_LIMITER_CEILING     16384 /* -6.02 dBFS strict asymptotic ceiling */

/** Stateful 16 kHz mono voice EQ (4th-order HPF + Presence) + 4:1 DRC + post-DRC 910 Hz notch (36 B). */
typedef struct {
    float hpf1_z1;
    float hpf1_z2;
    float hpf2_z1;
    float hpf2_z2;
    float notch_z1;
    float notch_z2;
    float pk_z1;
    float pk_z2;
    float env;
} orb_voice_dsp_t;

/** Zero filter & compressor envelope state (call at stream start / flush). */
void orb_voice_dsp_reset(orb_voice_dsp_t *dsp);

/**
 * Process one 16 kHz mono voice sample through 4th-order HPF(450 Hz) -> Presence(+3.5 dB @ 2.5 kHz)
 * -> 4:1 speech DRC (+13.5 dB makeup, -18 dBFS threshold, -46 dBFS floor gate).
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

/* ---- P0-2: Adaptive Playback Jitter Prebuffer Controller (16 kHz) ---- */

#define ORB_JBUF_PREBUF_MS         95U   /* Initial per-turn prebuffer (<100 ms = 1-chunk startup) */
#define ORB_JBUF_REBUF_MS          160U  /* First mid-turn underrun rebuffer target */
#define ORB_JBUF_REBUF_MAX_MS      180U  /* Subsequent mid-turn underrun rebuffer cap */
#define ORB_JBUF_PREBUF_SAMPLES    ((16000U * ORB_JBUF_PREBUF_MS) / 1000U)
#define ORB_JBUF_REBUF_SAMPLES     ((16000U * ORB_JBUF_REBUF_MS) / 1000U)
#define ORB_JBUF_REBUF_MAX_SAMPLES ((16000U * ORB_JBUF_REBUF_MAX_MS) / 1000U)

typedef struct {
    bool     buffering;
    size_t   target_samples;
    uint32_t enter_ms;
    uint32_t turn_underruns;
} orb_jbuf_ctrl_t;

/** Start a new response turn: reset adaptive threshold back to ORB_JBUF_PREBUF_SAMPLES (95 ms). */
void orb_jbuf_ctrl_start_turn(orb_jbuf_ctrl_t *jb, uint32_t now_ms);

/** Stop/flush current response turn: clear buffering gate and reset adaptive underrun count. */
void orb_jbuf_ctrl_stop(orb_jbuf_ctrl_t *jb);

/** Advance buffering gate; returns true when playback is allowed to drain. */
bool orb_jbuf_ctrl_ready(orb_jbuf_ctrl_t *jb, size_t buffered_samples,
                         bool stream_active, uint32_t now_ms, uint32_t max_wait_ms);

/** Trigger adaptive mid-turn rebuffer on underrun (95 ms -> 160 ms -> 180 ms within same turn). */
void orb_jbuf_ctrl_on_underrun(orb_jbuf_ctrl_t *jb, uint32_t now_ms);

/* ---- Stage 2: Dual-Mic LTI Polarity-Checked In-Phase Combiner (16 kHz) ---- */

#define ORB_M12_CALIB_BLOCKS      8U      /* 8 valid 32 ms blocks (256 ms) for polarity self-check */
#define ORB_M12_RHO_THRESHOLD     0.55f   /* Zero-lag correlation threshold for LTI sum */
#define ORB_M12_MIN_RMS_PWR       1e-5f   /* -50.0 dBFS mean-square power gate for valid block */

typedef struct {
    double   sum_00;
    double   sum_22;
    double   sum_02;
    uint8_t  valid_blocks;
    bool     decided;
    bool     use_sum;
    float    rho_12;
} orb_m12_combiner_t;

/** Reset dual-mic LTI polarity self-check state (call on fresh AEC session creation). */
void orb_m12_combiner_reset(orb_m12_combiner_t *c);

/**
 * Combine MIC1 (Slot 0) and MIC2 (Slot 2) into a single LTI channel for linear AEC.
 * Accumulates zero-lag correlation over the first 8 valid blocks (either ch RMS > -50 dBFS):
 *   - rho_12 >= +0.55 -> locks onto (s0 + s2 + 1) >> 1 (strictly LTI, +3 dB noise reduction)
 *   - rho_12 <  +0.55 -> locks onto single MIC1 (sets *just_decided = true on decision block)
 * Returns true when dual-mic LTI sum is active.
 */
bool orb_m12_combiner_process(orb_m12_combiner_t *c, const int16_t *mic1, const int16_t *mic2,
                              int16_t *out, size_t samples, bool *just_decided);

/* ---- Stage 3: Dual-Path Pre-NLP Coherent Post-Filter + G.168 Pink TPDF CNG (16 kHz) ---- */

#define ORB_AEC_POST_BLOCK_SAMPLES     512U   /* 32 ms linear AEC frame */
#define ORB_AEC_POST_SUBBLOCK_SAMPLES  128U   /* 8 ms subblock (4 per 512-sample block) */
#define ORB_AEC_POST_SUBBLOCKS         4U
#define ORB_AEC_POST_DTD_HOLD_SUBS     50U    /* 50 x 8 ms = 400 ms double-talk hangover */
#define ORB_AEC_POST_TIER1_SUBS        13U    /* 13 x 8 ms = 104 ms sustained DT for Tier-1 pre-duck */
#define ORB_AEC_POST_COLD_SUBS         188U   /* 188 x 8 ms = 1504 ms active far-end cold-start window */
#define ORB_AEC_POST_COLD_ERLE_SUBS    20U    /* 20 x 8 ms = 160 ms ERLE>=12 dB early cold-start exit */
#define ORB_AEC_POST_DIVERGE_SUBS      38U    /* 38 x 8 ms = 304 ms (>300 ms) ERLE<8 dB divergence */

#define ORB_AEC_POST_FAR_FLOOR_NORM    0.1778279f /* -15.0 dB converged far-only suppression */
#define ORB_AEC_POST_FAR_FLOOR_COLD    0.125f     /* -18.0 dB cold-start / divergence suppression */
#define ORB_AEC_POST_KAPPA2            0.035f     /* Quadratic nonlinear residual cushion */

typedef struct {
    /* Reference 4-subblock (32 ms) peak-hold envelope */
    float    ref_pwr_hist[4];
    uint8_t  ref_hist_idx;
    float    p_ref_env;

    /* Path A: Coherent linear residual excess trackers */
    float    p_noise;        /* Ambient noise floor power, clamped [-68, -50] dBFS */
    float    kappa1;         /* Linear residual coupling ratio, clamped [-28, -10] dB */

    /* Path B: 90-320 Hz low-band BPF (BW2 HPF @ 90 Hz + cascaded BW4 LPF @ 320 Hz) state */
    float    bp_z1;
    float    bp_z2;
    float    lp_z1;
    float    lp_z2;
    float    lp2_z1;
    float    lp2_z2;
    float    p_low_noise;    /* Low-band noise floor power, clamped [-74, -52] dBFS */
    float    kappa_low;      /* Low-band far-end leakage ratio, clamped [-48, -29] dB */

    /* DTD onset confirm, hold, Tier-1 streak, cold-start & divergence protection */
    uint8_t  dt_confirm_subs;
    uint16_t dtd_hold_subs;
    uint16_t tier1_streak;
    bool     cold_start;
    uint16_t cold_active_subs;
    uint16_t cold_good_erle_subs;
    uint16_t diverge_subs;
    bool     diverged;
    bool     prev_dtd_active;
    bool     use_ext_near;
    bool     ext_near_active;
    uint32_t diverge_count;
    uint32_t dtd_trigger_count;

    /* Smooth scalar gain + 1st-order pink TPDF CNG generator */
    float    cur_gain;
    uint32_t prng_state;
    float    pink_z1;
} orb_aec_post_t;

typedef struct {
    bool     dtd_near_active;    /* True when DTD active or in 400 ms hold during block */
    bool     tier1_preduck_req;  /* True when >= 13 consecutive DT subblocks (104 ms) */
    bool     diverged;           /* True when divergence threshold crossed in this block */
    bool     cold_start;         /* True while cold-start -18 dB protection is active */
    bool     far_only_active;    /* True when active far-end playback with !dtd_near_active */
    float    erle_lin_db;        /* Mean instantaneous linear ERLE (dB) on far-end subblocks */
    float    snr_near_db;        /* Peak Path-A SNR_near (dB) observed in block */
    float    snr_low_db;         /* Peak Path-B SNR_low (dB) observed in block */
    float    cur_gain;           /* Scalar gain at end of block */
    uint8_t  dtd_subblock_hits;  /* Count of 8 ms subblocks (0..4) where Path A or B fired */
} orb_aec_post_info_t;

/** Full initialization/reset of coherent post-filter & dual-path pre-NLP DTD. */
void orb_aec_post_init(orb_aec_post_t *st);

/**
 * Notify post-filter that the linear AEC instance was recreated (e.g., divergence recovery):
 * re-enters cold-start protection (-18 dB clamp) and clears ref envelope/history while
 * preserving learned noise floor & counters.
 */
void orb_aec_post_notify_aec_reset(orb_aec_post_t *st);

/**
 * Clear transient envelope/hold/streak bits when reusing a warm persistent linear AEC
 * instance across a WebSocket reconnect, while preserving learned noise floor, kappa1,
 * kappa_low, cold-start convergence status, and cumulative diagnostic counters.
 */
void orb_aec_post_reset_transients(orb_aec_post_t *st);

/**
 * Supply external near-end presence (from 22-band Wiener RES `orb_res_t`) so
 * divergence detection (`far_unconv`) is decoupled from DTD hold state and cannot
 * be masked by residual echo.
 */
void orb_aec_post_set_ext_near(orb_aec_post_t *st, bool near_present);

/**
 * Process one 512-sample (32 ms) block as 4 x 128-sample (8 ms) subblocks.
 * IMPORTANT: `mic_512`, `ref_512`, and `lin_512` MUST be time-aligned! For ESP-SR
 * `aec_linear_process(AEC_MODE_FD_HIGH_PERF)` (which has a 1-block / +512-sample pipeline
 * delay), callers MUST delay `mic_512` and `ref_512` by 1 block (512 samples) before calling.
 * `out_512` may be NULL (pure info mode: computes DTD/Tier-1/cold-start/divergence/ERLE
 * without applying any broadband scalar gain or CNG; used when 22-band Wiener RES owns
 * residual suppression), or may alias `lin_512` for legacy in-place processing.
 * `playback_active`: true when speaker PA is enabled and streaming audio (gates Tier-1 pre-duck).
 * `tier1_thresh_boost_db`: adaptive Tier-1 SNR boost (+0.0 dB nominal, +2.0 dB under false-trigger penalty).
 */
void orb_aec_post_process_512(orb_aec_post_t *st,
                              const int16_t *mic_512,
                              const int16_t *ref_512,
                              const int16_t *lin_512,
                              int16_t *out_512,
                              bool playback_active,
                              float tier1_thresh_boost_db,
                              orb_aec_post_info_t *out_info);

/* ---- Stage 4: Two-Tier Playback Ducking Controller (Tier-1 Local -10 dB + Tier-2 Server -14 dB) ---- */

#define ORB_PREDUCK_LOCAL_GAIN       0.3162278f /* -10.0 dB local coherent early pre-duck */
#define ORB_PREDUCK_SERVER_GAIN      0.20f  /* -14.0 dB server-confirmed deep duck */
#define ORB_PREDUCK_TIMEOUT_MS       650U   /* Unconfirmed local pre-duck timeout before restore */
#define ORB_PREDUCK_HARD_CAP_MS      1500U  /* Absolute cap if local DTD stays high without server confirm */
#define ORB_PREDUCK_FALSE_WINDOW_MS  15000U /* 15 s rolling window for 3x unconfirmed penalty */
#define ORB_PREDUCK_FALSE_LIMIT      3U     /* 3 unconfirmed triggers in 15 s -> +2 dB boost */
#define ORB_PREDUCK_BOOST_DUR_MS     30000U /* 30 s adaptive Tier-1 threshold boost duration */
#define ORB_PREDUCK_BOOST_DB         2.0f   /* +2.0 dB Tier-1 SNR threshold penalty */

typedef struct {
    bool     local_active;
    bool     server_confirmed;
    uint32_t start_ms;
    uint32_t unconfirmed_ts[ORB_PREDUCK_FALSE_LIMIT];
    uint8_t  unconfirmed_count;
    bool     boost_active;
    uint32_t boost_until_ms;
    uint32_t trigger_count;
    uint32_t false_count;
} orb_preduck_ctrl_t;

/** Reset Tier-1 local pre-duck controller state. */
void orb_preduck_ctrl_reset(orb_preduck_ctrl_t *ctrl);

/** Return current adaptive Tier-1 SNR threshold boost in dB (0.0f or +2.0f). */
float orb_preduck_ctrl_get_boost_db(orb_preduck_ctrl_t *ctrl, uint32_t now_ms);

/**
 * Step Tier-1 local pre-duck state machine once per 32 ms AEC block.
 * Returns target local pre-duck gain (0.3162278f / -10 dB when active, 1.0f otherwise).
 */
float orb_preduck_ctrl_step(orb_preduck_ctrl_t *ctrl,
                            bool playback_active,
                            bool tier1_req,
                            bool dtd_near_active,
                            uint32_t now_ms,
                            bool *out_triggered,
                            bool *out_false_expired);

/** Notify controller that cloud `input.speech.started` confirmed barge-in (clears false streak). */
void orb_preduck_ctrl_on_server_confirm(orb_preduck_ctrl_t *ctrl);

/**
 * Notify controller that cloud Tier-2 ducking was released during an ongoing playback turn
 * (e.g., `no_response` / `speech.stopped` recovery) so subsequent barge-ins in the same turn
 * can engage Tier-1 local pre-duck again.
 */
void orb_preduck_ctrl_on_server_release(orb_preduck_ctrl_t *ctrl);

/** Clear active Tier-1/server confirmation on playback flush or stream end (does not count false). */
void orb_preduck_ctrl_on_playback_stop(orb_preduck_ctrl_t *ctrl);

/* ---- Stage 5: Statement-Level 360 ms Hold Constant-Gain Uplink Leveler + Soft Limiter (16 kHz) ---- */

/*
 * Replaces legacy sample-wise 3:1 downward expander with a 20 ms true-RMS Schmitt gate
 * + 360 ms (18-frame) statement-level constant-gain hold (+15.0 dB = 5.6234133x) + C1 soft limiter:
 *   - Pure playback residual (-55.5 dBFS) and 2.5-3 m distant colleagues (-51..-47 dBFS)
 *     stay strictly below -43.0 dBFS -> unity (0 dB), zero S02/B_jaec false trigger.
 *   - Natural desk speech (-44..-40 dBFS @ MIC1/2=21 dB) opens cleanly (-39.5 dBFS 1-frame fast
 *     open, -43.0 dBFS 2-frame open, or immediate open on `dtd_near_active && rms_db >= -46.0 dBFS`)
 *     and holds constant +15.0 dB for 360 ms across inter-word pauses and soft tails (0.0 dB gain
 *     fluctuation -> zero S02 split), delivering -29..-25 dBFS optimal cloud ASR level.
 *   - C1 rational soft limiter strictly bounds close-talk peaks < 29204 (-1.00 dBFS).
 */
#ifndef ORB_RES_ENABLE
#define ORB_RES_ENABLE 1
#endif

#if ORB_RES_ENABLE
#define ORB_UPLINK_OPEN_RMS_DBFS     (-43.0f)   /* Idle 20 ms true RMS open threshold (2 consecutive frames) */
#define ORB_UPLINK_FAST_OPEN_DBFS    (-39.5f)   /* Idle 20 ms true RMS single-frame immediate open threshold */
#define ORB_UPLINK_CLOSE_RMS_DBFS    (-46.0f)   /* Idle 3.0 dB Schmitt hysteresis close threshold */
#define ORB_UPLINK_DTD_MIN_RMS_DBFS  (-50.0f)   /* RES near_present double-talk open floor (-50 dBFS) */
#define ORB_UPLINK_HOLD_FRAMES       18U        /* 18 x 20 ms = 360 ms idle statement-level constant-gain hold */
#define ORB_UPLINK_OPEN_CONFIRM      2U         /* Consecutive soft frames (40 ms) to open idle gate */
#define ORB_UPLINK_ACTIVE_GAIN_LIN   5.6234133f /* +15.0 dB constant linear gain */
#else
/* Rollback mode (ORB_RES_ENABLE=0): safe b764cca uplink parameters (never 3521a74 leaky params) */
#define ORB_UPLINK_OPEN_RMS_DBFS     (-41.0f)
#define ORB_UPLINK_FAST_OPEN_DBFS    (-37.5f)
#define ORB_UPLINK_CLOSE_RMS_DBFS    (-44.0f)
#define ORB_UPLINK_DTD_MIN_RMS_DBFS  (-40.0f)
#define ORB_UPLINK_HOLD_FRAMES       14U        /* 14 x 20 ms = 280 ms */
#define ORB_UPLINK_OPEN_CONFIRM      2U
#define ORB_UPLINK_ACTIVE_GAIN_LIN   4.7315126f /* +13.5 dB */
#endif
#define ORB_UPLINK_LIMITER_KNEE      22000     /* -3.46 dBFS transparent linear knee */
#define ORB_UPLINK_LIMITER_CEILING   29204     /* -1.00 dBFS strict asymptotic ceiling */

typedef struct {
    float    cur_gain;       /* Per-sample smoothed linear gain [1.0f .. ORB_UPLINK_ACTIVE_GAIN_LIN] */
    uint16_t hold_frames;    /* Remaining hold frames (each 20 ms) */
    uint8_t  confirm_frames; /* Consecutive soft-speech confirmation count */
    bool     gate_open;      /* True while statement-level gate is open */
} orb_uplink_dsp_t;

/** Reset statement-level uplink leveler state (call on mic_start). */
void orb_uplink_dsp_reset(orb_uplink_dsp_t *dsp);

/** Smooth C1 uplink soft limiter strictly bounded within (-29204, +29204) (<-1.0 dBFS). */
int16_t orb_uplink_soft_limit_i16(int32_t sample);

/**
 * Process a post-AEC/RES 16 kHz mono frame (in 20 ms / 320-sample sub-frames) in-place:
 *   - `far_active && !near_present` -> target gain 1.0f (NEVER opens gate or renews hold!)
 *   - `near_present && rms >= -50 dBFS` -> opens immediately to +15.0 dB
 *   - `!far_active` -> idle rules (-39.5 dBFS 1-frame / -43.0 dBFS 2-frame, 360 ms constant hold)
 */
void orb_uplink_dsp_process_frame_ex(orb_uplink_dsp_t *dsp, int16_t *pcm, size_t samples,
                                     bool near_present, bool far_active, uint32_t *out_limited);

/** Backward-compatible wrapper (`near_present = false, far_active = false`). */
void orb_uplink_dsp_process_frame(orb_uplink_dsp_t *dsp, int16_t *pcm, size_t samples,
                                  uint32_t *out_limited);

#ifdef __cplusplus
}
#endif
