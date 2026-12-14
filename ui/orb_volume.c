#include "orb_volume.h"
#include "orb_platform.h"
#include "orb_platform_audio.h"
#include <math.h>
#include <string.h>

static uint8_t s_vol           = ORB_VOLUME_DEFAULT;
static int16_t s_persisted_vol = -1;
static bool    s_inited        = false;

static uint8_t clamp_vol(int v)
{
    if (v < (int)ORB_VOLUME_MIN) return ORB_VOLUME_MIN;
    if (v > (int)ORB_VOLUME_MAX) return ORB_VOLUME_MAX;
    return (uint8_t)v;
}

void orb_volume_init(void)
{
    int32_t saved = (int32_t)ORB_VOLUME_DEFAULT;
    if (orb_platform_kv_get_i32_ex(ORB_VOLUME_KV_KEY, &saved) == ORB_KV_OK &&
        saved >= (int32_t)ORB_VOLUME_MIN && saved <= (int32_t)ORB_VOLUME_MAX) {
        s_vol           = (uint8_t)saved;
        s_persisted_vol = (int16_t)s_vol;
    } else {
        s_vol           = ORB_VOLUME_DEFAULT;
        s_persisted_vol = -1;
    }
    s_inited = true;
    orb_audio_play_set_volume(s_vol);
}

uint8_t orb_volume_get(void)
{
    if (!s_inited) {
        orb_volume_init();
    }
    return s_vol;
}

uint8_t orb_volume_set_live(uint8_t percent)
{
    s_vol    = clamp_vol((int)percent);
    s_inited = true;
    orb_audio_play_set_volume(s_vol);
    return s_vol;
}

void orb_volume_commit(void)
{
    if (!s_inited) {
        return;
    }
    if (s_persisted_vol == (int16_t)s_vol) {
        return;
    }
    if (orb_platform_kv_set_i32_ex(ORB_VOLUME_KV_KEY, (int32_t)s_vol) == ORB_KV_OK) {
        s_persisted_vol = (int16_t)s_vol;
    }
}

uint8_t orb_volume_set(uint8_t percent)
{
    (void)orb_volume_set_live(percent);
    orb_volume_commit();
    return s_vol;
}

uint8_t orb_volume_step(int delta)
{
    int cur = (int)orb_volume_get();
    /* Snap to step grid before stepping if not already aligned */
    int snapped = ((cur + (int)(ORB_VOLUME_STEP / 2u)) / (int)ORB_VOLUME_STEP) * (int)ORB_VOLUME_STEP;
    int next = snapped + delta;
    return orb_volume_set(clamp_vol(next));
}

bool orb_volume_reset(void)
{
    s_vol           = ORB_VOLUME_DEFAULT;
    s_persisted_vol = -1;
    s_inited        = true;
    orb_audio_play_set_volume(s_vol);

    orb_kv_err_t er = orb_platform_kv_erase_ex(ORB_VOLUME_KV_KEY);
    if (er != ORB_KV_OK && er != ORB_KV_NOT_FOUND) {
        return false;
    }
    int32_t dummy = 0;
    return orb_platform_kv_get_i32_ex(ORB_VOLUME_KV_KEY, &dummy) == ORB_KV_NOT_FOUND;
}

void orb_voice_dsp_reset(orb_voice_dsp_t *dsp)
{
    if (!dsp) return;
    memset(dsp, 0, sizeof(*dsp));
}

int32_t orb_voice_dsp_process(orb_voice_dsp_t *dsp, int16_t sample)
{
    if (!dsp) {
        return orb_volume_boost_voice_sample(sample);
    }

    /*
     * 1. 4th-order Butterworth HPF @ 450 Hz (two cascaded 2nd-order BW2 biquads,
     *    fs=16 kHz, Q=0.7071): -24 dB/oct cuts sub-450 Hz 1511 excursion/THD and
     *    opens a >20-35 dB echo-free 90-350 Hz window for Stage 3 low-band DTD.
     */
    static const float k_hpf_b0 =  0.8825112f;
    static const float k_hpf_b1 = -1.7650224f;
    static const float k_hpf_b2 =  0.8825112f;
    static const float k_hpf_a1 = -1.7511708f;
    static const float k_hpf_a2 =  0.7788740f;

    /* 2. 2nd-order Peaking Presence EQ @ 2500 Hz (+3.5 dB, Q=0.8, fs=16 kHz) */
    static const float k_pk_b0  =  1.1479612f;
    static const float k_pk_b1  = -0.7798347f;
    static const float k_pk_b2  =  0.2557042f;
    static const float k_pk_a1  = -0.7798347f;
    static const float k_pk_a2  =  0.4036654f;

    /* 3. Fast-attack (4 ms) / smooth-release (100 ms) 4:1 speech DRC (+13.5 dB makeup) */
    static const float k_env_att     = 0.9844964f; /* exp(-1 / (0.004 * 16000)) */
    static const float k_env_rel     = 0.9993752f; /* exp(-1 / (0.100 * 16000)) */
    static const float k_drc_thresh  = 4125.0f;    /* -18.0 dBFS peak envelope */
    static const float k_noise_floor = 164.0f;     /* -46.0 dBFS silence gate */
    static const float k_makeup      = 4.7315126f; /* +13.5 dB */

    /* 4. Post-DRC 2nd-order Anti-Resonance Peaking Notch @ 910 Hz (-8.0 dB, Q=1.5, fs=16 kHz)
     *    Placed AFTER DRC so the 4:1 compressor does not boost non-resonant 500-700 Hz bands
     *    to compensate. Tames the Waveshare 1.75C +20 dB watch cavity resonance (800-1050 Hz),
     *    cuts 1511 excursion THD, and recovers +6 dB ES7210 mic clip headroom. */
    static const float k_nt_b0 =  0.9061203f;
    static const float k_nt_b1 = -1.5814089f;
    static const float k_nt_b2 =  0.7819314f;
    static const float k_nt_a1 = -1.5814089f;
    static const float k_nt_a2 =  0.6880517f;

    float xf = (float)sample;
    /* Cascaded HPF stage 1 */
    float yh1 = k_hpf_b0 * xf + dsp->hpf1_z1;
    dsp->hpf1_z1 = k_hpf_b1 * xf - k_hpf_a1 * yh1 + dsp->hpf1_z2;
    dsp->hpf1_z2 = k_hpf_b2 * xf - k_hpf_a2 * yh1;

    /* Cascaded HPF stage 2 (independent z1/z2 state) */
    float yh2 = k_hpf_b0 * yh1 + dsp->hpf2_z1;
    dsp->hpf2_z1 = k_hpf_b1 * yh1 - k_hpf_a1 * yh2 + dsp->hpf2_z2;
    dsp->hpf2_z2 = k_hpf_b2 * yh1 - k_hpf_a2 * yh2;

    float yp = k_pk_b0 * yh2 + dsp->pk_z1;
    dsp->pk_z1 = k_pk_b1 * yh2 - k_pk_a1 * yp + dsp->pk_z2;
    dsp->pk_z2 = k_pk_b2 * yh2 - k_pk_a2 * yp;

    float ax = (yp < 0.0f) ? -yp : yp;
    float env = dsp->env;
    env = (ax > env) ? (k_env_att * env + (1.0f - k_env_att) * ax)
                     : (k_env_rel * env + (1.0f - k_env_rel) * ax);
    dsp->env = env;

    float gain;
    if (env > k_drc_thresh) {
        /* Exact 4:1 compression ratio: gain = makeup * (thresh / env)^(3/4) */
        float r = k_drc_thresh / env;
        float sr = sqrtf(r);
        gain = k_makeup * sqrtf(r * sr);
    } else if (env < k_noise_floor) {
        /* Smoothly taper makeup toward unity in silence to avoid lifting noise floor */
        float t = env / k_noise_floor;
        gain = 1.0f + (k_makeup - 1.0f) * t;
    } else {
        gain = k_makeup;
    }

    float yd = yp * gain;
    /* Post-DRC 910 Hz cavity anti-resonance notch (-8.0 dB, Q=1.5) */
    float y = k_nt_b0 * yd + dsp->notch_z1;
    dsp->notch_z1 = k_nt_b1 * yd - k_nt_a1 * y + dsp->notch_z2;
    dsp->notch_z2 = k_nt_b2 * yd - k_nt_a2 * y;

    if (y > 200000.0f)  y = 200000.0f;
    if (y < -200000.0f) y = -200000.0f;
    return (int32_t)((y >= 0.0f) ? (y + 0.5f) : (y - 0.5f));
}

int32_t orb_volume_boost_voice_sample(int16_t sample)
{
    return ((int32_t)sample * (int32_t)ORB_VOLUME_VOICE_MAKEUP_MILLE) / 1000;
}

int16_t orb_volume_soft_limit_i16(int32_t sample)
{
    const int32_t knee     = ORB_VOLUME_LIMITER_KNEE;
    const int32_t headroom = ORB_VOLUME_LIMITER_CEILING - ORB_VOLUME_LIMITER_KNEE; /* 6022 */
    int32_t sign = (sample < 0) ? -1 : 1;
    int64_t mag  = (sample < 0) ? -(int64_t)sample : (int64_t)sample;

    if (mag <= knee) {
        return (int16_t)sample;
    }

    int64_t excess = mag - knee;
    /* C1-continuous rational soft knee: slope=1 at knee, strictly < CEILING for all inputs */
    int64_t compressed = (int64_t)knee + ((int64_t)headroom * excess) / ((int64_t)headroom + excess);
    if (compressed >= ORB_VOLUME_LIMITER_CEILING) {
        compressed = ORB_VOLUME_LIMITER_CEILING - 1;
    }
    return (int16_t)(sign * (int32_t)compressed);
}

/* ---- P0-2: Adaptive Playback Jitter Prebuffer Controller ---- */

void orb_jbuf_ctrl_start_turn(orb_jbuf_ctrl_t *jb, uint32_t now_ms)
{
    if (!jb) return;
    jb->buffering      = true;
    jb->target_samples = ORB_JBUF_PREBUF_SAMPLES;
    jb->enter_ms       = now_ms;
    jb->turn_underruns = 0U;
}

void orb_jbuf_ctrl_stop(orb_jbuf_ctrl_t *jb)
{
    if (!jb) return;
    jb->buffering      = false;
    jb->target_samples = ORB_JBUF_PREBUF_SAMPLES;
    jb->enter_ms       = 0U;
    jb->turn_underruns = 0U;
}

bool orb_jbuf_ctrl_ready(orb_jbuf_ctrl_t *jb, size_t buffered_samples,
                         bool stream_active, uint32_t now_ms, uint32_t max_wait_ms)
{
    if (!jb) return true;
    if (!jb->buffering) return true;
    bool ready = (buffered_samples >= jb->target_samples) ||
                 !stream_active ||
                 (buffered_samples > 0U && (now_ms - jb->enter_ms) >= max_wait_ms);
    if (ready) {
        jb->buffering = false;
    }
    return !jb->buffering;
}

void orb_jbuf_ctrl_on_underrun(orb_jbuf_ctrl_t *jb, uint32_t now_ms)
{
    if (!jb) return;
    jb->turn_underruns++;
    jb->buffering = true;
    jb->target_samples = (jb->turn_underruns <= 1U)
                         ? ORB_JBUF_REBUF_SAMPLES
                         : ORB_JBUF_REBUF_MAX_SAMPLES;
    jb->enter_ms = now_ms;
}

/* ---- Stage 2: Dual-Mic LTI Polarity-Checked In-Phase Combiner (16 kHz) ---- */

void orb_m12_combiner_reset(orb_m12_combiner_t *c)
{
    if (!c) return;
    memset(c, 0, sizeof(*c));
}

bool orb_m12_combiner_process(orb_m12_combiner_t *c, const int16_t *mic1, const int16_t *mic2,
                              int16_t *out, size_t samples, bool *just_decided)
{
    if (just_decided) *just_decided = false;
    if (!mic1 || !out || samples == 0U) return false;
    if (!c || !mic2) {
        if (out != mic1) {
            memcpy(out, mic1, samples * sizeof(int16_t));
        }
        return false;
    }

    if (!c->decided) {
        static const double k_inv_sq = 1.0 / (32768.0 * 32768.0);
        double s00 = 0.0, s22 = 0.0, s02 = 0.0;
        for (size_t i = 0; i < samples; i++) {
            double v0 = (double)mic1[i];
            double v2 = (double)mic2[i];
            s00 += v0 * v0;
            s22 += v2 * v2;
            s02 += v0 * v2;
        }
        double p0 = (s00 * k_inv_sq) / (double)samples;
        double p2 = (s22 * k_inv_sq) / (double)samples;
        if (p0 > (double)ORB_M12_MIN_RMS_PWR || p2 > (double)ORB_M12_MIN_RMS_PWR) {
            c->sum_00 += s00;
            c->sum_22 += s22;
            c->sum_02 += s02;
            c->valid_blocks++;
            if (c->valid_blocks >= ORB_M12_CALIB_BLOCKS) {
                double denom = sqrt(c->sum_00 * c->sum_22);
                c->rho_12  = (denom > 1e-12) ? (float)(c->sum_02 / denom) : 0.0f;
                c->use_sum = (c->rho_12 >= ORB_M12_RHO_THRESHOLD);
                c->decided = true;
                if (just_decided) *just_decided = true;
            }
        }
    }

    if (c->decided && c->use_sum) {
        for (size_t i = 0; i < samples; i++) {
            out[i] = (int16_t)(((int32_t)mic1[i] + (int32_t)mic2[i] + 1) >> 1);
        }
        return true;
    }

    if (out != mic1) {
        memcpy(out, mic1, samples * sizeof(int16_t));
    }
    return false;
}

/* ---- Stage 3: Dual-Path Pre-NLP Coherent Post-Filter + G.168 Pink TPDF CNG ---- */

static inline uint32_t xorshift32_next(uint32_t *state)
{
    uint32_t x = *state;
    if (x == 0U) x = 0x2468ACE1U;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static inline int16_t clamp_round_i16(float y)
{
    if (y >= 32767.0f) return 32767;
    if (y <= -32768.0f) return -32768;
    return (int16_t)((y >= 0.0f) ? (y + 0.5f) : (y - 0.5f));
}

void orb_aec_post_init(orb_aec_post_t *st)
{
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->p_ref_env   = 1e-10f;
    st->p_noise     = 1.0e-6f;       /* -60.0 dBFS initial broadband noise floor */
    st->kappa1      = 0.0158489f;    /* -18.0 dB conservative initial linear residual coupling */
    st->p_low_noise = 3.9810717e-7f; /* -64.0 dBFS initial low-band noise floor */
    st->kappa_low   = 0.0005012f;    /* -33.0 dB initial low-band leakage for BW4 320 Hz LPF */
    st->cold_start  = true;
    st->cur_gain    = 1.0f;
    st->prng_state  = 0x2468ACE1U;
}

void orb_aec_post_notify_aec_reset(orb_aec_post_t *st)
{
    if (!st) return;
    /* Re-enter cold-start -18 dB clamp and clear stale ref envelope/history while keeping
     * learned ambient noise floor & cumulative diagnostic counters. */
    memset(st->ref_pwr_hist, 0, sizeof(st->ref_pwr_hist));
    st->ref_hist_idx        = 0U;
    st->p_ref_env           = 1e-10f;
    st->cold_start          = true;
    st->cold_active_subs    = 0U;
    st->cold_good_erle_subs = 0U;
    st->diverge_subs        = 0U;
    st->diverged            = false;
    st->prev_dtd_active     = false;
    st->ext_near_active     = false;
    st->dt_confirm_subs     = 0U;
    st->dtd_hold_subs       = 0U;
    st->tier1_streak        = 0U;
    st->kappa1              = 0.0158489f;    /* -18.0 dB */
    st->kappa_low           = 0.0005012f;    /* -33.0 dB */
    st->bp_z1               = 0.0f;
    st->bp_z2               = 0.0f;
    st->lp_z1               = 0.0f;
    st->lp_z2               = 0.0f;
    st->lp2_z1              = 0.0f;
    st->lp2_z2              = 0.0f;
    st->cur_gain            = ORB_AEC_POST_FAR_FLOOR_COLD;
}

void orb_aec_post_reset_transients(orb_aec_post_t *st)
{
    if (!st) return;
    /* Clear transient hold/envelope bits on warm persistent AEC reuse across WS reconnect
     * while keeping learned p_noise, kappa1, p_low_noise, kappa_low, cold_start & counters. */
    memset(st->ref_pwr_hist, 0, sizeof(st->ref_pwr_hist));
    st->ref_hist_idx    = 0U;
    st->p_ref_env       = 1e-10f;
    st->bp_z1           = 0.0f;
    st->bp_z2           = 0.0f;
    st->lp_z1           = 0.0f;
    st->lp_z2           = 0.0f;
    st->lp2_z1          = 0.0f;
    st->lp2_z2          = 0.0f;
    st->dt_confirm_subs = 0U;
    st->dtd_hold_subs   = 0U;
    st->tier1_streak    = 0U;
    st->diverge_subs    = 0U;
    st->diverged        = false;
    st->prev_dtd_active = false;
    st->ext_near_active = false;
    st->cur_gain        = 1.0f;
}

void orb_aec_post_set_ext_near(orb_aec_post_t *st, bool near_present)
{
    if (!st) return;
    st->use_ext_near    = true;
    st->ext_near_active = near_present;
}

void orb_aec_post_process_512(orb_aec_post_t *st,
                              const int16_t *mic_512,
                              const int16_t *ref_512,
                              const int16_t *lin_512,
                              int16_t *out_512,
                              bool playback_active,
                              float tier1_thresh_boost_db,
                              orb_aec_post_info_t *out_info)
{
    if (!lin_512) return;
    if (!st || !mic_512 || !ref_512) {
        if (out_512 && out_512 != lin_512) {
            memcpy(out_512, lin_512, ORB_AEC_POST_BLOCK_SAMPLES * sizeof(int16_t));
        }
        if (out_info) memset(out_info, 0, sizeof(*out_info));
        return;
    }

    /*
     * 90-320 Hz low-band bandpass filter (BW2 HPF @ 90 Hz + cascaded BW4 LPF @ 320 Hz, fs=16 kHz):
     *   - Flat 0 dB passband across male/female vocal F0 (120-260 Hz)
     *   - -24 dB/oct upper stopband adds +6 dB rejection of 1.75C 910 Hz watch cavity resonance
     *     over BW2 @ 350 Hz, pushing real vol=100% pure-playback p_low down to -60.3 dBFS RMS
     *     (peak <= -54.0 dBFS) and unlocking clean -44..-40 dBFS soft-voice detection.
     */
    static const float k_hp90_b0 =  0.9753184f;
    static const float k_hp90_b1 = -1.9506368f;
    static const float k_hp90_b2 =  0.9753184f;
    static const float k_hp90_a1 = -1.9500275f;
    static const float k_hp90_a2 =  0.9512461f;

    /* BW4 LPF @ 320 Hz (fs=16 kHz): stage 1 Q=0.54119610, stage 2 Q=1.30656296 */
    static const float k_lp1_b0 =  0.00353350f;
    static const float k_lp1_b1 =  0.00706699f;
    static const float k_lp1_b2 =  0.00353350f;
    static const float k_lp1_a1 = -1.77831352f;
    static const float k_lp1_a2 =  0.79244745f;

    static const float k_lp2_b0 =  0.00376220f;
    static const float k_lp2_b1 =  0.00752441f;
    static const float k_lp2_b2 =  0.00376220f;
    static const float k_lp2_a1 = -1.89341557f;
    static const float k_lp2_a2 =  0.90846443f;

    static const float k_inv_32768    = 1.0f / 32768.0f;
    static const float k_inv_128      = 1.0f / (float)ORB_AEC_POST_SUBBLOCK_SAMPLES;
    static const float k_ref_silent   = 6.3095734e-6f; /* -52.0 dBFS */
    static const float k_ref_noise_tr = 3.1622777e-6f; /* -55.0 dBFS */
    static const float k_ref_far_min  = 6.3095734e-5f; /* -42.0 dBFS */
    static const float k_ref_div_min  = 1.5848932e-4f; /* -38.0 dBFS */
    static const float k_noise_min    = 1.5848932e-7f; /* -68.0 dBFS */
    static const float k_noise_max    = 1.0e-5f;       /* -50.0 dBFS */
    static const float k_lnoise_min   = 3.9810717e-8f; /* -74.0 dBFS */
    static const float k_lnoise_max   = 6.3095734e-6f; /* -52.0 dBFS */
    static const float k_k1_min       = 1.5848932e-3f; /* -28.0 dB (prevents over-optimistic dip on non-resonant syllables) */
    static const float k_k1_max       = 1.0000000e-1f; /* -10.0 dB (handles reflective desk coupling without pinning) */
    static const float k_klow_min     = 1.5848932e-5f; /* -48.0 dB */
    static const float k_klow_max     = 1.2589254e-3f; /* -29.0 dB (capped for BW4 320 Hz; prevents voice-onset self-poisoning) */
    static const float k_cng_min_norm = 0.0015488166f; /* -56.2 dBFS (~50.7 LSB, inside [-60,-56] dBFS; raw-TTS PNR < 5.0) */
    static const float k_cng_max_norm = 0.0015848932f; /* -56.0 dBFS */

    /* Subblock-rate (8 ms) IIR smoothing factors: 1 - exp(-8 / tau_ms) */
    static const float k_a_noise_dn   = 0.0951626f; /* tau = 80 ms */
    static const float k_a_noise_up   = 0.0039920f; /* tau = 2000 ms */
    static const float k_a_k1_up      = 0.1535183f; /* tau = 48 ms */
    static const float k_a_k1_dn      = 0.0124222f; /* tau = 640 ms (smoothly spans resonant/non-resonant syllables) */
    static const float k_a_klow_up    = 0.0099502f; /* tau = 800 ms (slow rise prevents soft-speech onset poisoning kappa_low) */
    static const float k_a_klow_dn    = 0.0165285f; /* tau = 480 ms */

    /* Per-sample gain smoothing @ 16 kHz */
    static const float k_gain_fast_step = (1.0f - ORB_AEC_POST_FAR_FLOOR_COLD) / 64.0f;  /* 4 ms */
    static const float k_gain_sil_step  = (1.0f - ORB_AEC_POST_FAR_FLOOR_COLD) / 256.0f; /* 16 ms */
    static const float k_gain_rel_coeff = 0.99960945f; /* exp(-1 / (0.160 * 16000)) = 160 ms (post-DT) */
    static const float k_gain_ons_coeff = 0.96923323f; /* exp(-1 / (0.002 * 16000)) = 2 ms (play onset / div) */

    orb_aec_post_info_t info;
    memset(&info, 0, sizeof(info));
    info.snr_near_db = -96.0f;
    info.snr_low_db  = -96.0f;

    float erle_db_sum = 0.0f;
    uint32_t erle_db_cnt = 0U;

    for (size_t sb = 0; sb < ORB_AEC_POST_SUBBLOCKS; sb++) {
        const size_t base = sb * ORB_AEC_POST_SUBBLOCK_SAMPLES;
        const int16_t *mic_s = mic_512 + base;
        const int16_t *ref_s = ref_512 + base;
        const int16_t *lin_s = lin_512 + base;
        int16_t       *out_s = out_512 ? (out_512 + base) : NULL;

        /* Pass 1: subblock powers + mic-lin correlation + 90-320 Hz BW4 low-band BPF energy */
        float sum_mic = 0.0f;
        float sum_ref = 0.0f;
        float sum_lin = 0.0f;
        float sum_ml  = 0.0f;
        float sum_low = 0.0f;
        float z1 = st->bp_z1;
        float z2 = st->bp_z2;
        float l1 = st->lp_z1;
        float l2 = st->lp_z2;
        float m1 = st->lp2_z1;
        float m2 = st->lp2_z2;

        for (size_t i = 0; i < ORB_AEC_POST_SUBBLOCK_SAMPLES; i++) {
            float fm = (float)mic_s[i] * k_inv_32768;
            float fr = (float)ref_s[i] * k_inv_32768;
            float fl = (float)lin_s[i] * k_inv_32768;
            sum_mic += fm * fm;
            sum_ref += fr * fr;
            sum_lin += fl * fl;
            sum_ml  += fm * fl;

            float y_hp = k_hp90_b0 * fl + z1;
            z1 = k_hp90_b1 * fl - k_hp90_a1 * y_hp + z2;
            z2 = k_hp90_b2 * fl - k_hp90_a2 * y_hp;

            float y_lp1 = k_lp1_b0 * y_hp + l1;
            l1 = k_lp1_b1 * y_hp - k_lp1_a1 * y_lp1 + l2;
            l2 = k_lp1_b2 * y_hp - k_lp1_a2 * y_lp1;

            float y_bp = k_lp2_b0 * y_lp1 + m1;
            m1 = k_lp2_b1 * y_lp1 - k_lp2_a1 * y_bp + m2;
            m2 = k_lp2_b2 * y_lp1 - k_lp2_a2 * y_bp;
            sum_low += y_bp * y_bp;
        }
        /* Flush tiny subnormal biquad states to zero to avoid ESP32-S3 Xtensa soft-FP traps */
        st->bp_z1  = (z1 > 1e-20f || z1 < -1e-20f) ? z1 : 0.0f;
        st->bp_z2  = (z2 > 1e-20f || z2 < -1e-20f) ? z2 : 0.0f;
        st->lp_z1  = (l1 > 1e-20f || l1 < -1e-20f) ? l1 : 0.0f;
        st->lp_z2  = (l2 > 1e-20f || l2 < -1e-20f) ? l2 : 0.0f;
        st->lp2_z1 = (m1 > 1e-20f || m1 < -1e-20f) ? m1 : 0.0f;
        st->lp2_z2 = (m2 > 1e-20f || m2 < -1e-20f) ? m2 : 0.0f;

        float p_mic = sum_mic * k_inv_128;
        float p_ref = sum_ref * k_inv_128;
        float p_lin = sum_lin * k_inv_128;
        float p_low = sum_low * k_inv_128;
        if (p_mic < 1e-10f) p_mic = 1e-10f;
        if (p_ref < 1e-10f) p_ref = 1e-10f;
        if (p_lin < 1e-10f) p_lin = 1e-10f;
        if (p_low < 1e-10f) p_low = 1e-10f;
        float rho_ml = (sum_ml * k_inv_128) / (sqrtf(p_mic * p_lin) + 1e-10f);

        /* 4-subblock (32 ms) reference peak-hold envelope + desk T60 (~180 ms) tail decay */
        st->ref_pwr_hist[st->ref_hist_idx] = p_ref;
        st->ref_hist_idx = (uint8_t)((st->ref_hist_idx + 1U) & 3U);
        float ref_max = st->ref_pwr_hist[0];
        if (st->ref_pwr_hist[1] > ref_max) ref_max = st->ref_pwr_hist[1];
        if (st->ref_pwr_hist[2] > ref_max) ref_max = st->ref_pwr_hist[2];
        if (st->ref_pwr_hist[3] > ref_max) ref_max = st->ref_pwr_hist[3];
        float ref_dec = 0.65f * st->p_ref_env;
        st->p_ref_env = (ref_max > ref_dec) ? ref_max : ref_dec;
        if (st->p_ref_env < 1e-10f) st->p_ref_env = 1e-10f;

        bool ref_silent = (st->p_ref_env < k_ref_silent);

        /* Ambient floor tracking in playback silence (P_ref_env < -55 dBFS) */
        if (st->p_ref_env < k_ref_noise_tr) {
            if (p_lin < st->p_noise) {
                st->p_noise += k_a_noise_dn * (p_lin - st->p_noise);
            } else if (p_lin < 3.1622777e-5f) { /* < -45 dBFS: ambient only, ignore near speech */
                st->p_noise += k_a_noise_up * (p_lin - st->p_noise);
            }
            if (st->p_noise < k_noise_min) st->p_noise = k_noise_min;
            if (st->p_noise > k_noise_max) st->p_noise = k_noise_max;

            if (p_low < st->p_low_noise) {
                st->p_low_noise += k_a_noise_dn * (p_low - st->p_low_noise);
            } else if (p_low < 1.0e-5f) { /* < -50 dBFS */
                st->p_low_noise += k_a_noise_up * (p_low - st->p_low_noise);
            }
            if (st->p_low_noise < k_lnoise_min) st->p_low_noise = k_lnoise_min;
            if (st->p_low_noise > k_lnoise_max) st->p_low_noise = k_lnoise_max;
        }

        /* Path A & Path B excess SNRs */
        float p_res_hat = st->p_noise + st->kappa1 * st->p_ref_env +
                          ORB_AEC_POST_KAPPA2 * st->p_ref_env * st->p_ref_env;
        float p_low_hat = st->p_low_noise + st->kappa_low * st->p_ref_env;

        float snr_near_db = 10.0f * log10f(p_lin / (p_res_hat + 1e-9f));
        float snr_low_db  = 10.0f * log10f(p_low / (p_low_hat + 1e-9f));
        float p_lin_db    = 10.0f * log10f(p_lin);
        float p_low_db    = 10.0f * log10f(p_low);

        if (snr_near_db > info.snr_near_db) info.snr_near_db = snr_near_db;
        if (snr_low_db > info.snr_low_db)   info.snr_low_db  = snr_low_db;

        float erle_ratio = p_mic / (p_lin + 1e-10f);
        float erle_db    = 10.0f * log10f(erle_ratio > 1e-6f ? erle_ratio : 1e-6f);

        /* Cold-start exit & linear ERLE monitor (require live instantaneous far-end ref) */
        if (p_ref > k_ref_far_min && st->p_ref_env > k_ref_far_min) {
            erle_db_sum += erle_db;
            erle_db_cnt++;
            if (st->cold_start) {
                st->cold_active_subs++;
                if (erle_ratio >= 15.848932f) { /* +12.0 dB */
                    st->cold_good_erle_subs++;
                } else {
                    st->cold_good_erle_subs = 0U;
                }
                if (st->cold_active_subs >= ORB_AEC_POST_COLD_SUBS ||
                    st->cold_good_erle_subs >= ORB_AEC_POST_COLD_ERLE_SUBS) {
                    st->cold_start = false;
                }
            }
        }

        /* Dual-path pre-NLP DTD evaluation (M3 self-lock fix: bare erle_db <= 9.5f removed;
         * Path A requires corroborating 90-320 Hz vocal F0 so AEC misadjustment on echo onsets
         * or cavity resonances can never self-lock DTD):
         *   - Path A: broadband residual excess corroborated by 90-320 Hz vocal F0
         *   - Path B: echo-free 90-320 Hz BW4 vocal fundamental band */
        bool path_a = (snr_near_db >= 5.5f) && (p_lin_db >= -43.0f) &&
                      (snr_low_db >= 7.0f && p_low_db >= -46.5f);
        bool path_b = ((snr_low_db >= 8.0f) && (p_low_db >= -44.5f) && (p_lin_db >= -43.8f)) ||
                      ((snr_low_db >= 13.0f) && (p_low_db >= -46.3f) &&
                       (p_lin_db >= -45.7f) && (snr_near_db >= 11.0f));
        bool strong_dt = (snr_near_db >= 10.0f && p_lin_db >= -37.0f && erle_ratio < 10.0f &&
                          snr_low_db >= 6.0f && p_low_db >= -48.0f) ||
                         (snr_low_db >= 12.0f && p_low_db >= -41.0f && p_lin_db >= -40.0f);

        /*
         * During cold-start (until linear AEC achieves ERLE >= 12 dB for 160 ms or
         * 1500 ms active far-end elapses), gate DTD so unconverged initial playback echo
         * cannot self-open DTD or poison kappa1/kappa_low adaptation.
         */
        if (st->cold_start) {
            path_a = false;
            path_b = false;
            strong_dt = false;
        }

        /* 5-subblock (40 ms) confirmation ALSO enforced during hold (M3 self-lock fix:
         * single 8 ms echo spikes can never indefinitely extend DTD hold). */
        bool raw_dt = (!ref_silent) && (path_a || path_b);
        bool dt_hit = false;
        if (raw_dt) {
            if (st->dt_confirm_subs < 255U) st->dt_confirm_subs++;
            if (st->dt_confirm_subs >= 5U || strong_dt) {
                dt_hit = true;
            }
        } else {
            st->dt_confirm_subs = 0U;
        }

        /*
         * Divergence protection (>300 ms ERLE < 8 dB / P_lin > 0.5*P_mic on pure far-end):
         * When 22-band Wiener RES supplies `ext_near_active`, `far_unconv` is driven by RES
         * near-end presence instead of DTD hold, preventing echo self-lock from masking divergence.
         */
        if (!st->cold_start && p_ref > k_ref_div_min && st->p_ref_env > k_ref_div_min &&
            p_mic > (16.0f * st->p_noise)) {
            bool near_block = st->use_ext_near ? st->ext_near_active
                                               : (dt_hit || st->dtd_hold_subs > 0U);
            bool far_unconv = (!near_block) &&
                              (erle_ratio < 6.3095734f || p_lin > 0.5f * p_mic);
            bool blowup     = (p_lin > 1.25f * p_mic);
            bool echo_leak  = (erle_ratio < 6.3095734f && rho_ml > 0.75f && p_low < 0.12f * p_lin);
            if (far_unconv || blowup || echo_leak) {
                if (st->diverge_subs < 1000U) st->diverge_subs++;
                if (st->diverge_subs >= ORB_AEC_POST_DIVERGE_SUBS) {
                    if (!st->diverged) {
                        st->diverged = true;
                        st->diverge_count++;
                    }
                    info.diverged = true;
                    dt_hit = false;
                    st->dtd_hold_subs = 0U;
                }
            } else {
                st->diverge_subs = 0U;
            }
        } else if (ref_silent || p_ref <= k_ref_far_min) {
            st->diverge_subs = 0U;
        }

        /* DTD hold state (400 ms = 50 subblocks) */
        bool was_held = (st->dtd_hold_subs > 0U);
        if (dt_hit) {
            if (!was_held) {
                st->dtd_trigger_count++;
            }
            st->dtd_hold_subs = ORB_AEC_POST_DTD_HOLD_SUBS;
            info.dtd_subblock_hits++;
        } else if (st->dtd_hold_subs > 0U) {
            st->dtd_hold_subs--;
        }
        bool dtd_now = dt_hit || was_held;
        if (dtd_now) {
            info.dtd_near_active = true;
        } else if (!ref_silent) {
            info.far_only_active = true;
        }

        /* Adapt kappa1 & kappa_low ONLY on confirmed pure far-end playback subblocks; freeze
         * during low-band near-voice onset so soft -44..-42 dBFS speech never poisons kappa_low. */
        bool low_voice_susp = (snr_low_db >= 3.5f && p_low_db >= -55.0f);
        if (st->p_ref_env > k_ref_far_min && erle_ratio >= 12.6f && !dtd_now &&
            !st->diverged && !low_voice_susp) {
            float k1_obs = (1.585f * p_lin) / st->p_ref_env; /* +2.0 dB crest margin */
            if (k1_obs < k_k1_min) k1_obs = k_k1_min;
            if (k1_obs > k_k1_max) k1_obs = k_k1_max;
            float a1 = (k1_obs > st->kappa1) ? k_a_k1_up : k_a_k1_dn;
            st->kappa1 += a1 * (k1_obs - st->kappa1);
            if (st->kappa1 < k_k1_min) st->kappa1 = k_k1_min;
            if (st->kappa1 > k_k1_max) st->kappa1 = k_k1_max;

            float klow_obs = (1.778f * p_low) / st->p_ref_env; /* +2.5 dB low-band margin */
            if (klow_obs < k_klow_min) klow_obs = k_klow_min;
            if (klow_obs > k_klow_max) klow_obs = k_klow_max;
            float al = (klow_obs > st->kappa_low) ? k_a_klow_up : k_a_klow_dn;
            st->kappa_low += al * (klow_obs - st->kappa_low);
            if (st->kappa_low < k_klow_min) st->kappa_low = k_klow_min;
            if (st->kappa_low > k_klow_max) st->kappa_low = k_klow_max;
        }

        /* Tier-1 local pre-duck streak: 13 consecutive 8 ms subblocks (104 ms) of sustained DT
         * (driven by either Path A or echo-free Path B down to -44..-42 dBFS natural voice,
         * while rejecting <80 ms desk knocks, 2.5-3 m colleagues, and pure playback). */
        if (playback_active && !ref_silent && !st->diverged) {
            bool t1_a = (snr_near_db >= (6.5f + tier1_thresh_boost_db)) && (p_lin_db >= -42.0f) &&
                        (snr_low_db >= 7.0f && p_low_db >= -46.5f);
            bool t1_b = ((snr_low_db >= (8.5f + tier1_thresh_boost_db)) &&
                         (p_low_db >= -44.5f) && (p_lin_db >= -43.8f)) ||
                        (dtd_now && (snr_low_db >= (12.0f + tier1_thresh_boost_db)) &&
                         (p_low_db >= -46.8f) && (p_lin_db >= -46.0f));
            if (st->cold_start) {
                t1_a = false;
                t1_b = false;
            }
            if (t1_a || t1_b) {
                if (st->tier1_streak < 1000U) st->tier1_streak++;
            } else {
                st->tier1_streak = 0U;
            }
        } else {
            st->tier1_streak = 0U;
        }
        if (st->tier1_streak >= ORB_AEC_POST_TIER1_SUBS) {
            info.tier1_preduck_req = true;
        }

        /* Info-only mode (out_s == NULL): 22-band Wiener RES owns spectral suppression & CNG;
         * skip broadband scalar gate completely so DTD never opens a full-band echo gate. */
        if (!out_s) {
            st->cur_gain = 1.0f;
            continue;
        }

        /* Legacy / rollback broadband scalar gain + G.168 pink TPDF CNG (only when out_512 != NULL) */
        float g_floor = (st->cold_start || st->diverged)
                        ? ORB_AEC_POST_FAR_FLOOR_COLD
                        : ORB_AEC_POST_FAR_FLOOR_NORM;
        /* During initial unconverged cold-start (ERLE < 8 dB), deepen floor to -24 dB
         * so raw -19 dBFS echo never exceeds -39.5 dBFS and falsely latches uplink gate. */
        if (st->cold_start && erle_ratio < 6.3095734f) {
            g_floor = 0.0625f; /* -24.0 dB */
        }
        float g_target  = 1.0f;
        bool  fast_open = false;
        bool  apply_cng = true;

        if (ref_silent) {
            g_target  = 1.0f;
            apply_cng = false;
            st->prev_dtd_active = false;
        } else if (dtd_now) {
            g_target  = 1.0f;
            fast_open = true;
            st->prev_dtd_active = true;
        } else {
            /* Keep pure far-end locked at g_floor until DTD confirms (16 ms / 8 ms strong DT),
             * preventing unconfirmed single-8ms echo spikes from leaking through partial gain. */
            g_target = g_floor;
        }

        /* Unbiased RMS estimate from downward-biased 8 ms minimum tracker, clamped to [-60, -56] dBFS */
        float n_rms = sqrtf(st->p_noise) * 1.25f;
        if (n_rms < k_cng_min_norm) n_rms = k_cng_min_norm;
        if (n_rms > k_cng_max_norm) n_rms = k_cng_max_norm;
        float cng_sigma = n_rms * 32768.0f;

        float g = st->cur_gain;
        float pink = st->pink_z1;
        uint32_t rng = st->prng_state;
        float rel_coeff = (st->prev_dtd_active && !st->diverged) ? k_gain_rel_coeff : k_gain_ons_coeff;

        for (size_t i = 0; i < ORB_AEC_POST_SUBBLOCK_SAMPLES; i++) {
            if (g_target > g) {
                g += fast_open ? k_gain_fast_step : k_gain_sil_step;
                if (g > g_target) g = g_target;
            } else if (g_target < g) {
                g = g_target + rel_coeff * (g - g_target);
                if (g < g_target) g = g_target;
            }

            if (!apply_cng && g >= 0.9995f) {
                out_s[i] = lin_s[i];
            } else {
                float y = g * (float)lin_s[i];
                if (apply_cng && g < 0.9999f) {
                    /* Unit-variance TPDF white noise -> 1st-order pink (unit variance) */
                    float u1 = ((float)(int32_t)xorshift32_next(&rng)) * (1.0f / 2147483648.0f);
                    float u2 = ((float)(int32_t)xorshift32_next(&rng)) * (1.0f / 2147483648.0f);
                    float tpdf = (u1 + u2) * 1.22474487f;
                    pink = 0.35f * pink + 0.93674970f * tpdf;
                    float cng_w = sqrtf(1.0f - g * g);
                    y += cng_w * pink * cng_sigma;
                }
                out_s[i] = clamp_round_i16(y);
            }
        }

        st->cur_gain   = g;
        st->pink_z1    = pink;
        st->prng_state = rng;
    }

    info.cold_start  = st->cold_start;
    info.cur_gain    = st->cur_gain;
    info.erle_lin_db = (erle_db_cnt > 0U) ? (erle_db_sum / (float)erle_db_cnt) : 0.0f;
    if (out_info) {
        *out_info = info;
    }
}

/* ---- Stage 4: Two-Tier Playback Ducking Controller ---- */

void orb_preduck_ctrl_reset(orb_preduck_ctrl_t *ctrl)
{
    if (!ctrl) return;
    memset(ctrl, 0, sizeof(*ctrl));
}

float orb_preduck_ctrl_get_boost_db(orb_preduck_ctrl_t *ctrl, uint32_t now_ms)
{
    if (!ctrl || !ctrl->boost_active) return 0.0f;
    if ((int32_t)(now_ms - ctrl->boost_until_ms) >= 0) {
        ctrl->boost_active = false;
        return 0.0f;
    }
    return ORB_PREDUCK_BOOST_DB;
}

float orb_preduck_ctrl_step(orb_preduck_ctrl_t *ctrl,
                            bool playback_active,
                            bool tier1_req,
                            bool dtd_near_active,
                            uint32_t now_ms,
                            bool *out_triggered,
                            bool *out_false_expired)
{
    if (out_triggered)     *out_triggered     = false;
    if (out_false_expired) *out_false_expired = false;
    if (!ctrl) return 1.0f;

    /* Expire +2 dB boost if 30 s window elapsed */
    (void)orb_preduck_ctrl_get_boost_db(ctrl, now_ms);

    if (!playback_active) {
        ctrl->local_active     = false;
        ctrl->server_confirmed = false;
        return 1.0f;
    }

    if (ctrl->server_confirmed) {
        /* Cloud Tier-2 (-14 dB) owns ducking for this utterance */
        ctrl->local_active = false;
        return 1.0f;
    }

    if (!ctrl->local_active) {
        if (tier1_req) {
            ctrl->local_active = true;
            ctrl->start_ms     = now_ms;
            ctrl->trigger_count++;
            if (out_triggered) *out_triggered = true;
            return ORB_PREDUCK_LOCAL_GAIN;
        }
        return 1.0f;
    }

    uint32_t elapsed = now_ms - ctrl->start_ms;
    if ((elapsed >= ORB_PREDUCK_TIMEOUT_MS && !dtd_near_active) ||
        elapsed >= ORB_PREDUCK_HARD_CAP_MS) {
        ctrl->local_active = false;
        ctrl->false_count++;
        if (out_false_expired) *out_false_expired = true;

        /* Record unconfirmed expiration in 3-slot ring; 3 within 15 s -> +2 dB for 30 s */
        if (ctrl->unconfirmed_count < ORB_PREDUCK_FALSE_LIMIT) {
            ctrl->unconfirmed_ts[ctrl->unconfirmed_count++] = now_ms;
        } else {
            ctrl->unconfirmed_ts[0] = ctrl->unconfirmed_ts[1];
            ctrl->unconfirmed_ts[1] = ctrl->unconfirmed_ts[2];
            ctrl->unconfirmed_ts[2] = now_ms;
        }
        if (ctrl->unconfirmed_count >= ORB_PREDUCK_FALSE_LIMIT &&
            (now_ms - ctrl->unconfirmed_ts[0]) <= ORB_PREDUCK_FALSE_WINDOW_MS) {
            ctrl->boost_active   = true;
            ctrl->boost_until_ms = now_ms + ORB_PREDUCK_BOOST_DUR_MS;
            ctrl->unconfirmed_count = 0U;
        }
        return 1.0f;
    }

    return ORB_PREDUCK_LOCAL_GAIN;
}

void orb_preduck_ctrl_on_server_confirm(orb_preduck_ctrl_t *ctrl)
{
    if (!ctrl) return;
    ctrl->server_confirmed  = true;
    ctrl->local_active      = false;
    ctrl->unconfirmed_count = 0U;
}

void orb_preduck_ctrl_on_server_release(orb_preduck_ctrl_t *ctrl)
{
    if (!ctrl) return;
    ctrl->server_confirmed = false;
}

void orb_preduck_ctrl_on_playback_stop(orb_preduck_ctrl_t *ctrl)
{
    if (!ctrl) return;
    ctrl->local_active     = false;
    ctrl->server_confirmed = false;
}

/* ---- Stage 5: Statement-Level 360 ms Hold Constant-Gain Uplink Leveler ---- */

void orb_uplink_dsp_reset(orb_uplink_dsp_t *dsp)
{
    if (!dsp) return;
    memset(dsp, 0, sizeof(*dsp));
    dsp->cur_gain = 1.0f;
}

int16_t orb_uplink_soft_limit_i16(int32_t sample)
{
    const int32_t knee     = ORB_UPLINK_LIMITER_KNEE;
    const int32_t headroom = ORB_UPLINK_LIMITER_CEILING - ORB_UPLINK_LIMITER_KNEE; /* 7204 */
    int32_t sign = (sample < 0) ? -1 : 1;
    int64_t mag  = (sample < 0) ? -(int64_t)sample : (int64_t)sample;

    if (mag <= knee) {
        return (int16_t)sample;
    }

    int64_t excess = mag - knee;
    int64_t compressed = (int64_t)knee + ((int64_t)headroom * excess) / ((int64_t)headroom + excess);
    if (compressed >= ORB_UPLINK_LIMITER_CEILING) {
        compressed = ORB_UPLINK_LIMITER_CEILING - 1;
    }
    return (int16_t)(sign * (int32_t)compressed);
}

static uint32_t uplink_process_subframe(orb_uplink_dsp_t *dsp, int16_t *pcm, size_t n,
                                        bool near_present, bool far_active)
{
    /* 10 ms linear attack (160 samples @ 16 kHz);
     * 180 ms smooth exponential release in idle; 30 ms fast smooth release on far-only echo
     * so post-utterance echo tail drops below -50 dBFS within +80 ms with zero click. */
    static const float k_att_step     = (ORB_UPLINK_ACTIVE_GAIN_LIN - 1.0f) / 160.0f;
    static const float k_rel_idle     = 0.9996528f; /* exp(-1 / (0.180 * 16000)) = 180 ms */
    static const float k_rel_far_only = 0.9979188f; /* exp(-1 / (0.030 * 16000)) = 30 ms */

    if (dsp->cur_gain < 1.0f) {
        dsp->cur_gain = 1.0f;
    }

    double sq = 0.0;
    for (size_t i = 0; i < n; i++) {
        double v = (double)pcm[i] / 32768.0;
        sq += v * v;
    }
    float rms_db = (sq > 0.0) ? (float)(10.0 * log10(sq / (double)n)) : -100.0f;

    /*
     * Presence-gated statement-level uplink leveler:
     *   - far_active && !near_present: NEVER open, NEVER renew hold, target=1.0f immediately
     *     (eliminates M2-ii echo-renewed hold & 0.56-1.64 s post-utterance echo tails; keeps
     *     ul_open_far_only_ms strictly 0).
     *   - far_active && near_present: open immediately when rms >= -50 dBFS (RES double-talk).
     *   - !far_active (idle): keep full 360 ms constant-gain hold (-39.5 1-frame / -43.0 2-frame
     *     open, -46.0 close hysteresis) for zero-fluctuation natural sentences & anti-S02.
     */
    bool fast_far_release = false;
    if (far_active && !near_present) {
        dsp->gate_open      = false;
        dsp->hold_frames    = 0U;
        dsp->confirm_frames = 0U;
        fast_far_release    = true;
    } else if (far_active) {
        /* far_active && near_present */
        if (rms_db >= ORB_UPLINK_DTD_MIN_RMS_DBFS) {
            dsp->gate_open      = true;
            dsp->hold_frames    = ORB_UPLINK_HOLD_FRAMES;
            dsp->confirm_frames = 0U;
        } else if (dsp->gate_open) {
            if (dsp->hold_frames > 0U) {
                dsp->hold_frames--;
            } else {
                dsp->gate_open = false;
            }
            dsp->confirm_frames = 0U;
        } else {
            dsp->confirm_frames = 0U;
        }
    } else {
        /* !far_active (playback silent / idle room) */
        if ((near_present && rms_db >= ORB_UPLINK_DTD_MIN_RMS_DBFS) ||
            rms_db >= ORB_UPLINK_FAST_OPEN_DBFS) {
            dsp->gate_open      = true;
            dsp->hold_frames    = ORB_UPLINK_HOLD_FRAMES;
            dsp->confirm_frames = 0U;
        } else if (dsp->gate_open) {
            if (near_present || rms_db >= ORB_UPLINK_CLOSE_RMS_DBFS) {
                dsp->hold_frames = ORB_UPLINK_HOLD_FRAMES;
            } else if (dsp->hold_frames > 0U) {
                dsp->hold_frames--;
            } else {
                dsp->gate_open = false;
            }
            dsp->confirm_frames = 0U;
        } else {
            if (rms_db >= ORB_UPLINK_OPEN_RMS_DBFS) {
                dsp->confirm_frames++;
                if (dsp->confirm_frames >= ORB_UPLINK_OPEN_CONFIRM) {
                    dsp->gate_open      = true;
                    dsp->hold_frames    = ORB_UPLINK_HOLD_FRAMES;
                    dsp->confirm_frames = 0U;
                }
            } else {
                dsp->confirm_frames = 0U;
            }
        }
    }

    float target = dsp->gate_open ? ORB_UPLINK_ACTIVE_GAIN_LIN : 1.0f;
    float rel_coef = fast_far_release ? k_rel_far_only : k_rel_idle;
    float g = dsp->cur_gain;
    uint32_t lim_cnt = 0U;

    for (size_t i = 0; i < n; i++) {
        if (target > g) {
            g += k_att_step;
            if (g > target) g = target;
        } else if (target < g) {
            g = target + rel_coef * (g - target);
            if (g < 1.0001f) g = 1.0f;
        }

        float scaled = (float)pcm[i] * g;
        if (scaled > 200000.0f)  scaled = 200000.0f;
        if (scaled < -200000.0f) scaled = -200000.0f;
        int32_t q = (int32_t)((scaled >= 0.0f) ? (scaled + 0.5f) : (scaled - 0.5f));
        int32_t mag = (q < 0) ? -q : q;
        if (mag > ORB_UPLINK_LIMITER_KNEE) {
            lim_cnt++;
        }
        pcm[i] = orb_uplink_soft_limit_i16(q);
    }

    dsp->cur_gain = g;
    return lim_cnt;
}

void orb_uplink_dsp_process_frame_ex(orb_uplink_dsp_t *dsp, int16_t *pcm, size_t samples,
                                     bool near_present, bool far_active, uint32_t *out_limited)
{
    uint32_t lim_cnt = 0U;
    if (dsp && pcm && samples > 0U) {
        size_t off = 0U;
        while (off < samples) {
            size_t chunk = samples - off;
            if (chunk > ORB_AUDIO_FRAME_SAMPLES) {
                chunk = ORB_AUDIO_FRAME_SAMPLES;
            }
            lim_cnt += uplink_process_subframe(dsp, pcm + off, chunk, near_present, far_active);
            off += chunk;
        }
    }
    if (out_limited) {
        *out_limited = lim_cnt;
    }
}

void orb_uplink_dsp_process_frame(orb_uplink_dsp_t *dsp, int16_t *pcm, size_t samples,
                                  uint32_t *out_limited)
{
    orb_uplink_dsp_process_frame_ex(dsp, pcm, samples, false, false, out_limited);
}
