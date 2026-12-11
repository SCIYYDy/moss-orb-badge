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

    /* 1. 2nd-order Butterworth HPF @ 350 Hz (fs=16 kHz, Q=0.7071): cuts sub-350 Hz buzz */
    static const float k_hpf_b0 =  0.9073752f;
    static const float k_hpf_b1 = -1.8147504f;
    static const float k_hpf_b2 =  0.9073752f;
    static const float k_hpf_a1 = -1.8061527f;
    static const float k_hpf_a2 =  0.8233481f;

    /* 2. 2nd-order Peaking Presence EQ @ 2500 Hz (+5.0 dB, Q=0.8, fs=16 kHz) */
    static const float k_pk_b0  =  1.2182438f;
    static const float k_pk_b1  = -0.7995563f;
    static const float k_pk_b2  =  0.2209194f;
    static const float k_pk_a1  = -0.7995563f;
    static const float k_pk_a2  =  0.4391633f;

    /* 3. Fast-attack (4 ms) / smooth-release (100 ms) 4:1 speech DRC */
    static const float k_env_att     = 0.9844964f; /* exp(-1 / (0.004 * 16000)) */
    static const float k_env_rel     = 0.9993752f; /* exp(-1 / (0.100 * 16000)) */
    static const float k_drc_thresh  = 4125.0f;    /* -18.0 dBFS peak envelope */
    static const float k_noise_floor = 164.0f;     /* -46.0 dBFS silence gate */
    static const float k_makeup      = 6.3095734f; /* +16.0 dB */
    static const float k_inv_makeup  = 0.1584893f; /* 1 / k_makeup */

    float xf = (float)sample;
    float yh = k_hpf_b0 * xf + dsp->hpf_z1;
    dsp->hpf_z1 = k_hpf_b1 * xf - k_hpf_a1 * yh + dsp->hpf_z2;
    dsp->hpf_z2 = k_hpf_b2 * xf - k_hpf_a2 * yh;

    float yp = k_pk_b0 * yh + dsp->pk_z1;
    dsp->pk_z1 = k_pk_b1 * yh - k_pk_a1 * yp + dsp->pk_z2;
    dsp->pk_z2 = k_pk_b2 * yh - k_pk_a2 * yp;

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
        (void)k_inv_makeup;
    } else {
        gain = k_makeup;
    }

    float y = yp * gain;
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

/* ---- P1-1: AEC-Safe Post-AFE Uplink Speech Calibration + Soft Limiter ---- */

void orb_uplink_dsp_reset(orb_uplink_dsp_t *dsp)
{
    if (!dsp) return;
    dsp->env = 0.0f;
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

int16_t orb_uplink_dsp_process_sample(orb_uplink_dsp_t *dsp, int16_t sample, bool *out_limited)
{
    /* Fast attack (4 ms) / smooth release (120 ms) peak envelope @ 16 kHz */
    static const float k_att      = 0.9844964f;        /* exp(-1 / (0.004 * 16000)) */
    static const float k_rel      = 0.9994793f;        /* exp(-1 / (0.120 * 16000)) */
    static const float k_floor_lo = ORB_UPLINK_GATE_LO; /* -42.0 dBFS: keep floor, echo & far-field at 0 dB */
    static const float k_floor_hi = ORB_UPLINK_GATE_HI; /* -36.0 dBFS: full +12.0 dB near-field calibration */

    float xf = (float)sample;
    float ax = (xf < 0.0f) ? -xf : xf;
    float env = ax;
    if (dsp) {
        env = dsp->env;
        env = (ax > env) ? (k_att * env + (1.0f - k_att) * ax)
                         : (k_rel * env + (1.0f - k_rel) * ax);
        dsp->env = env;
    }

    float gain;
    if (env <= k_floor_lo) {
        gain = 1.0f;
    } else if (env >= k_floor_hi) {
        gain = ORB_UPLINK_GAIN_LINEAR;
    } else {
        float t = (env - k_floor_lo) / (k_floor_hi - k_floor_lo);
        gain = 1.0f + (ORB_UPLINK_GAIN_LINEAR - 1.0f) * t;
    }

    float scaled = xf * gain;
    if (scaled > 200000.0f)  scaled = 200000.0f;
    if (scaled < -200000.0f) scaled = -200000.0f;
    int32_t q = (int32_t)((scaled >= 0.0f) ? (scaled + 0.5f) : (scaled - 0.5f));
    int32_t mag = (q < 0) ? -q : q;
    if (out_limited) {
        *out_limited = (mag > ORB_UPLINK_LIMITER_KNEE);
    }
    return orb_uplink_soft_limit_i16(q);
}

void orb_uplink_dsp_process_frame(orb_uplink_dsp_t *dsp, int16_t *pcm, size_t samples,
                                  uint32_t *out_limited)
{
    uint32_t lim_cnt = 0U;
    if (pcm) {
        for (size_t i = 0; i < samples; i++) {
            bool lim = false;
            pcm[i] = orb_uplink_dsp_process_sample(dsp, pcm[i], &lim);
            if (lim) lim_cnt++;
        }
    }
    if (out_limited) {
        *out_limited = lim_cnt;
    }
}
