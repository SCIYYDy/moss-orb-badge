#include "orb_volume.h"
#include "orb_platform.h"
#include "orb_platform_audio.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static int s_fail = 0;
#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));      \
            s_fail++;                                                              \
        }                                                                          \
    } while (0)

/* Minimal in-memory KV + audio spy stubs */
static bool    s_kv_has_vol   = false;
static int32_t s_kv_vol       = 0;
static int     s_kv_writes    = 0;
static bool    s_kv_fail_io   = false;
static uint8_t s_audio_vol    = 255;
static int     s_audio_writes = 0;

orb_kv_err_t orb_platform_kv_get_i32_ex(const char *key, int32_t *out_val)
{
    if (s_kv_fail_io) return ORB_KV_ERR_IO;
    if (key && strcmp(key, ORB_VOLUME_KV_KEY) == 0 && s_kv_has_vol) {
        if (out_val) *out_val = s_kv_vol;
        return ORB_KV_OK;
    }
    return ORB_KV_NOT_FOUND;
}

orb_kv_err_t orb_platform_kv_set_i32_ex(const char *key, int32_t val)
{
    if (s_kv_fail_io) return ORB_KV_ERR_IO;
    if (key && strcmp(key, ORB_VOLUME_KV_KEY) == 0) {
        s_kv_has_vol = true;
        s_kv_vol     = val;
        s_kv_writes++;
        return ORB_KV_OK;
    }
    return ORB_KV_ERR_IO;
}

orb_kv_err_t orb_platform_kv_erase_ex(const char *key)
{
    if (s_kv_fail_io) return ORB_KV_ERR_IO;
    if (key && strcmp(key, ORB_VOLUME_KV_KEY) == 0) {
        if (!s_kv_has_vol) return ORB_KV_NOT_FOUND;
        s_kv_has_vol = false;
        s_kv_vol     = 0;
        return ORB_KV_OK;
    }
    return ORB_KV_NOT_FOUND;
}

void orb_audio_play_set_volume(uint8_t percent)
{
    s_audio_vol = percent;
    s_audio_writes++;
}

uint8_t orb_audio_play_get_volume(void)
{
    return s_audio_vol;
}

static void test_default_boot_and_persistence(void)
{
    s_kv_has_vol = false;
    s_kv_fail_io = false;
    s_audio_vol = 255;
    s_audio_writes = 0;

    orb_volume_init();
    CHECK(orb_volume_get() == ORB_VOLUME_DEFAULT, "default boot volume must be 70");
    CHECK(s_audio_vol == ORB_VOLUME_DEFAULT, "init must apply default 70 to audio backend");

    CHECK(orb_volume_set(40) == 40, "set(40) must return 40");
    CHECK(s_kv_has_vol && s_kv_vol == 40, "set(40) must persist aud_vol=40");
    CHECK(s_audio_vol == 40, "set(40) must immediately apply to audio backend");

    /* Simulate reboot: re-init loads persisted 40 */
    s_audio_vol = 0;
    orb_volume_init();
    CHECK(orb_volume_get() == 40, "reboot init must restore persisted 40");
    CHECK(s_audio_vol == 40, "reboot init must apply persisted 40 to audio backend");

    /* Out-of-range persisted value falls back to default */
    s_kv_vol = 150;
    orb_volume_init();
    CHECK(orb_volume_get() == ORB_VOLUME_DEFAULT, "corrupt >100 KV value must fall back to 70");
    s_kv_vol = -10;
    orb_volume_init();
    CHECK(orb_volume_get() == ORB_VOLUME_DEFAULT, "corrupt <0 KV value must fall back to 70");
}

static void test_step_clamping_mute_and_reset(void)
{
    s_kv_has_vol = false;
    s_kv_fail_io = false;
    orb_volume_init();

    CHECK(orb_volume_step(+10) == 80, "70 + 10 = 80");
    CHECK(orb_volume_step(+30) == 100, "clamp max at 100");
    CHECK(orb_volume_step(+10) == 100, "stay clamped at 100");
    CHECK(orb_volume_set(0) == 0, "mute at 0");
    CHECK(s_audio_vol == 0, "audio backend receives 0 on mute");
    CHECK(orb_volume_step(-10) == 0, "clamp min at 0");
    CHECK(orb_volume_step(+10) == 10, "step up from mute to 10");

    /* Unaligned value snaps cleanly to step grid */
    orb_volume_set(67);
    CHECK(orb_volume_step(+10) == 80, "67 snaps to 70 then +10 = 80");

    /* Factory reset restores 70 and erases KV */
    CHECK(orb_volume_reset(), "reset must succeed");
    CHECK(orb_volume_get() == ORB_VOLUME_DEFAULT, "reset restores 70");
    CHECK(s_audio_vol == ORB_VOLUME_DEFAULT, "reset applies 70 to audio backend");
    CHECK(!s_kv_has_vol, "reset erases aud_vol from KV");

    /* KV IO fault during reset must report false */
    s_kv_fail_io = true;
    CHECK(!orb_volume_reset(), "reset must return false on KV IO error");
    s_kv_fail_io = false;
}

static void test_deferred_commit_during_drag(void)
{
    s_kv_has_vol = false;
    s_kv_writes  = 0;
    s_kv_fail_io = false;
    s_audio_vol  = 255;
    orb_volume_init();

    /* Dragging across multiple steps updates audio live with zero NVS writes */
    CHECK(orb_volume_set_live(60) == 60, "live(60) returns 60");
    CHECK(orb_volume_set_live(50) == 50, "live(50) returns 50");
    CHECK(orb_volume_set_live(30) == 30, "live(30) returns 30");
    CHECK(s_audio_vol == 30, "live updates audio immediately");
    CHECK(s_kv_writes == 0 && !s_kv_has_vol, "live drag must not write KV/NVS");

    /* Commit on release persists once */
    orb_volume_commit();
    CHECK(s_kv_writes == 1 && s_kv_has_vol && s_kv_vol == 30, "commit persists once");

    /* Repeated commit with same value is a no-op */
    orb_volume_commit();
    CHECK(s_kv_writes == 1, "redundant commit must not rewrite KV");
}

static void test_voice_makeup_and_soft_limiter(void)
{
    CHECK(orb_volume_soft_limit_i16(0) == 0, "limiter preserves zero DC");
    CHECK(orb_volume_soft_limit_i16(5000) == 5000, "linear below knee (+)");
    CHECK(orb_volume_soft_limit_i16(-5000) == -5000, "linear below knee (-)");
    CHECK(orb_volume_soft_limit_i16(ORB_VOLUME_LIMITER_KNEE) == ORB_VOLUME_LIMITER_KNEE,
          "continuous right at knee");

    /* MOSS typical peak (-6 dBFS = 16447) after +8 dB makeup compresses cleanly < ceiling */
    int32_t boosted_moss_pk = orb_volume_boost_voice_sample(16447);
    int16_t lim_moss_pk = orb_volume_soft_limit_i16(boosted_moss_pk);
    CHECK(lim_moss_pk > ORB_VOLUME_LIMITER_KNEE && lim_moss_pk < ORB_VOLUME_LIMITER_CEILING,
          "boosted MOSS peak must smoothly compress below -6.02 dBFS ceiling");

    /* Full-scale +-32767 after +8 dB makeup must NEVER reach or exceed ceiling (16384) */
    int16_t lim_pos_max = orb_volume_soft_limit_i16(orb_volume_boost_voice_sample(32767));
    int16_t lim_neg_max = orb_volume_soft_limit_i16(orb_volume_boost_voice_sample(-32768));
    CHECK(lim_pos_max > 15000 && lim_pos_max < ORB_VOLUME_LIMITER_CEILING,
          "+FS boosted must stay strictly below -6.02 dBFS ceiling");
    CHECK(lim_neg_max < -15000 && lim_neg_max > -ORB_VOLUME_LIMITER_CEILING,
          "-FS boosted must stay strictly above -(-6.02 dBFS) ceiling");

    /* Strictly monotonic and odd-symmetric across full boosted dynamic range */
    int16_t prev = -32768;
    for (int32_t x = -80000; x <= 80000; x += 250) {
        int16_t y = orb_volume_soft_limit_i16(x);
        CHECK(y >= prev, "soft limiter must be monotonically non-decreasing");
        CHECK(orb_volume_soft_limit_i16(-x) == -y, "soft limiter must be odd-symmetric");
        prev = y;
    }
}

static double measure_tone_rms(orb_voice_dsp_t *dsp, double freq_hz, double amp, int samples)
{
    orb_voice_dsp_reset(dsp);
    double sq = 0.0;
    int skip = samples / 4;
    for (int i = 0; i < samples; i++) {
        double s = amp * sin(2.0 * 3.14159265358979323846 * freq_hz * (double)i / 16000.0);
        int16_t in = (int16_t)(s >= 0.0 ? s + 0.5 : s - 0.5);
        int16_t out = orb_volume_soft_limit_i16(orb_voice_dsp_process(dsp, in));
        if (i >= skip) {
            sq += (double)out * (double)out;
        }
    }
    return sqrt(sq / (double)(samples - skip));
}

static void test_voice_eq_drc_and_buzz_rejection(void)
{
    orb_voice_dsp_t dsp;

    /* 1. Frequency shaping at low linear level (-30 dBFS = 600 amp):
     *    4th-order 450 Hz HPF strongly attenuates 150 Hz cavity buzz (>35 dB),
     *    post-DRC -8.0 dB @ 910 Hz notch tames 1.75C watch cavity resonance, and
     *    +3.5 dB @ 2.5 kHz boosts presence. */
    double rms_150  = measure_tone_rms(&dsp, 150.0,  600.0, 3200);
    double rms_910  = measure_tone_rms(&dsp, 910.0,  600.0, 3200);
    double rms_2500 = measure_tone_rms(&dsp, 2500.0, 600.0, 3200);
    double ratio_db = 20.0 * log10((rms_2500 + 1e-6) / (rms_150 + 1e-6));
    double notch_db = 20.0 * log10((rms_2500 + 1e-6) / (rms_910 + 1e-6));
    CHECK(ratio_db > 32.0, "4th-order 450 Hz HPF + 2.5 kHz presence must give >32 dB rejection at 150 Hz");
    CHECK(notch_db > 9.0, "post-DRC -8.0 dB @ 910 Hz notch + 2.5 kHz presence must attenuate 910 Hz by >9 dB vs 2.5 kHz");

    /* 2. Synthetic MOSS-like speech (~-25 dBFS active RMS) lifted cleanly with +13.5 dB DRC, zero clip */
    orb_voice_dsp_reset(&dsp);
    double in_sq = 0.0, out_sq = 0.0;
    int active_n = 0;
    int32_t out_pk = 0;
    for (int i = 0; i < 32000; i++) {
        double t = (double)i / 16000.0;
        double syl = sin(2.0 * 3.14159265358979323846 * 2.2 * t);
        if (syl < 0.0) syl = 0.0;
        double x = 0.45 * sin(2.0 * 3.14159265358979323846 * 180.0 * t)
                 + 0.55 * sin(2.0 * 3.14159265358979323846 * 550.0 * t + 0.3)
                 + 0.30 * sin(2.0 * 3.14159265358979323846 * 1800.0 * t + 1.1)
                 + 0.20 * sin(2.0 * 3.14159265358979323846 * 3000.0 * t + 2.0);
        double v = x * syl * 4600.0;
        int16_t in = (int16_t)v;
        int16_t out = orb_volume_soft_limit_i16(orb_voice_dsp_process(&dsp, in));
        int32_t a = out < 0 ? -(int32_t)out : (int32_t)out;
        if (a > out_pk) out_pk = a;
        if (syl > 0.25) {
            in_sq  += (double)in * (double)in;
            out_sq += (double)out * (double)out;
            active_n++;
        }
    }
    double in_db  = 20.0 * log10(sqrt(in_sq / active_n) / 32768.0);
    double out_db = 20.0 * log10(sqrt(out_sq / active_n) / 32768.0);
    CHECK(in_db > -27.0 && in_db < -22.0, "synthetic speech input around -25 dBFS");
    CHECK(out_db > -16.5 && out_db < -10.5, "4th-order HPF + +13.5 dB DRC lifts speech cleanly without overdriving");
    CHECK(out_pk > 10000 && out_pk < ORB_VOLUME_LIMITER_CEILING,
          "peaks stay strictly below -6.02 dBFS soft-limiter ceiling");

    /* 3. Silence / low floor noise (-60 dBFS) must NOT be amplified into loud hiss */
    orb_voice_dsp_reset(&dsp);
    int32_t floor_pk = 0;
    for (int i = 0; i < 4000; i++) {
        int16_t in = (int16_t)(((i * 37) % 61) - 30);
        int16_t out = orb_volume_soft_limit_i16(orb_voice_dsp_process(&dsp, in));
        int32_t a = out < 0 ? -(int32_t)out : (int32_t)out;
        if (a > floor_pk) floor_pk = a;
    }
    CHECK(floor_pk < 250, "noise floor gate keeps silence quiet (<250 peak)");
}

static void test_adaptive_jitter_prebuffer(void)
{
    orb_jbuf_ctrl_t jb;
    memset(&jb, 0, sizeof(jb));

    /* 1. New turn starts at 95 ms (1520 samples): <1 chunk stays buffering, 1x100ms chunk (1600) starts immediately */
    orb_jbuf_ctrl_start_turn(&jb, 1000);
    CHECK(jb.buffering && jb.target_samples == ORB_JBUF_PREBUF_SAMPLES, "turn starts at 95 ms prebuf");
    CHECK(!orb_jbuf_ctrl_ready(&jb, 1200, true, 1020, 1500), "75 ms < 95 ms stays buffering");
    CHECK(orb_jbuf_ctrl_ready(&jb, 1600, true, 1040, 1500), "1st 100 ms chunk immediately triggers startup");
    CHECK(!jb.buffering, "buffering flag cleared after startup");

    /* 2. Mid-turn 1st underrun raises rebuffer target to 160 ms (2560 samples) */
    orb_jbuf_ctrl_on_underrun(&jb, 1500);
    CHECK(jb.buffering && jb.target_samples == ORB_JBUF_REBUF_SAMPLES, "1st underrun raises target to 160 ms");
    CHECK(!orb_jbuf_ctrl_ready(&jb, 1600, true, 1550, 1500), "100 ms stays rebuffering after underrun");
    CHECK(orb_jbuf_ctrl_ready(&jb, 2560, true, 1600, 1500), "160 ms resumes playback after 1st underrun");

    /* 3. Mid-turn 2nd underrun raises rebuffer target to 180 ms (2880 samples) */
    orb_jbuf_ctrl_on_underrun(&jb, 2000);
    CHECK(jb.buffering && jb.target_samples == ORB_JBUF_REBUF_MAX_SAMPLES, "2nd underrun caps target at 180 ms");
    CHECK(!orb_jbuf_ctrl_ready(&jb, 2600, true, 2050, 1500), "162 ms stays rebuffering at 180 ms cap");
    CHECK(orb_jbuf_ctrl_ready(&jb, 2880, true, 2100, 1500), "180 ms resumes playback");

    /* 4. Next turn resets cleanly back to 95 ms (1520 samples) */
    orb_jbuf_ctrl_start_turn(&jb, 3000);
    CHECK(jb.buffering && jb.target_samples == ORB_JBUF_PREBUF_SAMPLES && jb.turn_underruns == 0,
          "next turn resets adaptive threshold back to 95 ms");
    CHECK(orb_jbuf_ctrl_ready(&jb, 1600, true, 3020, 1500), "next turn starts on 1st 100 ms chunk");

    /* 5. Short end-of-stream (<95 ms) flushes immediately when stream_active becomes false */
    orb_jbuf_ctrl_start_turn(&jb, 4000);
    CHECK(orb_jbuf_ctrl_ready(&jb, 400, false, 4020, 1500), "stream end bypasses prebuf gate");
}

static void test_uplink_speech_gain_noise_gate_and_soft_limiter(void)
{
    /* 1. Soft limiter linearity, monotonicity, odd symmetry, and strict < -1 dBFS ceiling */
    CHECK(orb_uplink_soft_limit_i16(0) == 0, "uplink limiter preserves 0");
    CHECK(orb_uplink_soft_limit_i16(15000) == 15000, "uplink limiter linear below knee");
    CHECK(orb_uplink_soft_limit_i16(ORB_UPLINK_LIMITER_KNEE) == ORB_UPLINK_LIMITER_KNEE,
          "uplink limiter continuous at knee");
    int16_t prev = -32768;
    for (int32_t x = -180000; x <= 180000; x += 500) {
        int16_t y = orb_uplink_soft_limit_i16(x);
        CHECK(y >= prev, "uplink limiter monotonic");
        CHECK(orb_uplink_soft_limit_i16(-x) == -y, "uplink limiter odd-symmetric");
        CHECK(y < ORB_UPLINK_LIMITER_CEILING && y > -ORB_UPLINK_LIMITER_CEILING,
              "uplink limiter strictly within (-1 dBFS, +1 dBFS) with zero hard clipping");
        prev = y;
    }

    /* 2. Typical near-field speech (-35 dBFS sine > -39.5 dBFS fast open) lifted by +15.0 dB, zero limiting */
    orb_uplink_dsp_t dsp;
    orb_uplink_dsp_reset(&dsp);
    int16_t speech[3200]; /* 200 ms = 10 x 20 ms frames */
    double in_sq = 0.0, out_sq = 0.0;
    for (int i = 0; i < 3200; i++) {
        /* Amplitude 823 -> RMS 582.0 -> -35.0 dBFS (> -39.5 dBFS single-frame fast open) */
        double s = 823.0 * sin(2.0 * 3.14159265358979323846 * 400.0 * (double)i / 16000.0);
        speech[i] = (int16_t)(s >= 0.0 ? s + 0.5 : s - 0.5);
        if (i >= 320) in_sq += (double)speech[i] * (double)speech[i];
    }
    uint32_t lim_cnt = 0;
    orb_uplink_dsp_process_frame(&dsp, speech, 3200, &lim_cnt);
    for (int i = 320; i < 3200; i++) out_sq += (double)speech[i] * (double)speech[i];
    double in_db  = 20.0 * log10(sqrt(in_sq / 2880.0) / 32768.0);
    double out_db = 20.0 * log10(sqrt(out_sq / 2880.0) / 32768.0);
    CHECK(in_db > -36.0 && in_db < -34.0, "input near-field speech around -35 dBFS");
    CHECK(out_db > -20.5 && out_db < -19.5, "statement-level +15.0 dB lifts -35 dBFS speech to ~-20.0 dBFS");
    CHECK(lim_cnt == 0, "normal speech stays strictly below soft-limiter knee (zero distortion)");

    /* 3. Residual AEC echo & distant 2.5-3 m office talk (-47 dBFS < -43.0 dBFS) stay at unity (0 dB) */
    orb_uplink_dsp_reset(&dsp);
    int16_t echo_buf[3200];
    double echo_in_sq = 0.0, echo_out_sq = 0.0;
    for (int i = 0; i < 3200; i++) {
        /* Amplitude 207 -> RMS 146.4 -> -47.0 dBFS (strictly below -43.0 dBFS open gate) */
        double s = 207.0 * sin(2.0 * 3.14159265358979323846 * 600.0 * (double)i / 16000.0);
        echo_buf[i] = (int16_t)(s >= 0.0 ? s + 0.5 : s - 0.5);
        if (i >= 320) echo_in_sq += (double)echo_buf[i] * (double)echo_buf[i];
    }
    orb_uplink_dsp_process_frame(&dsp, echo_buf, 3200, &lim_cnt);
    for (int i = 320; i < 3200; i++) echo_out_sq += (double)echo_buf[i] * (double)echo_buf[i];
    double echo_out_db = 20.0 * log10(sqrt(echo_out_sq / 2880.0) / 32768.0);
    CHECK(!dsp.gate_open, "distant colleague (-47 dBFS) must NEVER open statement gate");
    CHECK(echo_out_sq <= echo_in_sq * 1.01, "residual echo / far-field chatter stays at unity (0 dB)");
    CHECK(echo_out_db <= -46.9, "residual echo stays strictly <= -47 dBFS");
    CHECK(lim_cnt == 0, "residual echo never hits limiter");

    /* 4. Quiet silence / noise floor (-60 dBFS) stays at unity (no hiss amplification) */
    orb_uplink_dsp_reset(&dsp);
    int16_t floor_buf[1600];
    double floor_in_sq = 0.0, floor_out_sq = 0.0;
    for (int i = 0; i < 1600; i++) {
        floor_buf[i] = (int16_t)(((i * 37) % 61) - 30);
        floor_in_sq += (double)floor_buf[i] * (double)floor_buf[i];
    }
    orb_uplink_dsp_process_frame(&dsp, floor_buf, 1600, &lim_cnt);
    for (int i = 0; i < 1600; i++) floor_out_sq += (double)floor_buf[i] * (double)floor_buf[i];
    CHECK(floor_out_sq <= floor_in_sq * 1.05, "quiet noise floor stays at unity (0 dB gain)");
    CHECK(lim_cnt == 0, "quiet noise floor never hits limiter");

    /* 5. Soft speech (-41.0 dBFS) requires 2 consecutive frames (40 ms) to open, then holds +15.0 dB for 360 ms */
    orb_uplink_dsp_reset(&dsp);
    int16_t frame[320];
    for (int i = 0; i < 320; i++) {
        /* Amplitude 413 -> RMS 292.0 -> -41.0 dBFS (in [-43.0, -39.5) 2-frame confirm band) */
        double s = 413.0 * sin(2.0 * 3.14159265358979323846 * 400.0 * (double)i / 16000.0);
        frame[i] = (int16_t)(s >= 0.0 ? s + 0.5 : s - 0.5);
    }
    orb_uplink_dsp_process_frame(&dsp, frame, 320, &lim_cnt);
    CHECK(!dsp.gate_open && dsp.confirm_frames == 1U, "1st soft -41 dBFS frame increments confirm to 1");
    for (int i = 0; i < 320; i++) {
        double s = 413.0 * sin(2.0 * 3.14159265358979323846 * 400.0 * (double)i / 16000.0);
        frame[i] = (int16_t)(s >= 0.0 ? s + 0.5 : s - 0.5);
    }
    orb_uplink_dsp_process_frame(&dsp, frame, 320, &lim_cnt);
    CHECK(dsp.gate_open && dsp.hold_frames == ORB_UPLINK_HOLD_FRAMES,
          "2nd soft -41 dBFS frame opens gate with 360 ms (18-frame) hold");
    CHECK(fabsf(dsp.cur_gain - ORB_UPLINK_ACTIVE_GAIN_LIN) < 1e-4f,
          "10 ms attack reaches exact +15.0 dB constant gain within 20 ms frame");

    /* 18 quiet frames (360 ms) keep exact constant +15.0 dB (0.0 dB fluctuation) */
    for (unsigned f = 0; f < ORB_UPLINK_HOLD_FRAMES; f++) {
        memset(frame, 0, sizeof(frame));
        orb_uplink_dsp_process_frame(&dsp, frame, 320, &lim_cnt);
        CHECK(dsp.gate_open && fabsf(dsp.cur_gain - ORB_UPLINK_ACTIVE_GAIN_LIN) < 1e-4f,
              "360 ms hold keeps exact constant +15.0 dB without dipping");
    }
    /* 19th quiet frame (380 ms) closes gate and smoothly releases toward unity */
    memset(frame, 0, sizeof(frame));
    orb_uplink_dsp_process_frame(&dsp, frame, 320, &lim_cnt);
    CHECK(!dsp.gate_open && dsp.cur_gain < ORB_UPLINK_ACTIVE_GAIN_LIN,
          "gate closes after 360 ms hold and begins 180 ms smooth release");

    /* 6. RES presence-gated uplink:
     *   - far_active=true && near_present=true: opens on frame 1 down to -50 dBFS (refuses -52 dBFS)
     *   - far_active=true && near_present=false: NEVER opens gate and NEVER renews hold even on -30 dBFS echo! */
    orb_uplink_dsp_reset(&dsp);
    for (int i = 0; i < 320; i++) {
        /* Amplitude 116 -> RMS 82.0 -> -52.0 dBFS (< -50.0 dBFS RES near floor) */
        double s = 116.0 * sin(2.0 * 3.14159265358979323846 * 400.0 * (double)i / 16000.0);
        frame[i] = (int16_t)(s >= 0.0 ? s + 0.5 : s - 0.5);
    }
    orb_uplink_dsp_process_frame_ex(&dsp, frame, 320, true, true, &lim_cnt);
    CHECK(!dsp.gate_open && fabsf(dsp.cur_gain - 1.0f) < 1e-4f,
          "near_present=true still refuses -52 dBFS below -50 dBFS floor");

    for (int i = 0; i < 320; i++) {
        /* Amplitude 184 -> RMS 130.1 -> -48.0 dBFS (>= -50.0 dBFS RES near floor) */
        double s = 184.0 * sin(2.0 * 3.14159265358979323846 * 400.0 * (double)i / 16000.0);
        frame[i] = (int16_t)(s >= 0.0 ? s + 0.5 : s - 0.5);
    }
    orb_uplink_dsp_process_frame_ex(&dsp, frame, 320, true, true, &lim_cnt);
    CHECK(dsp.gate_open && fabsf(dsp.cur_gain - ORB_UPLINK_ACTIVE_GAIN_LIN) < 1e-4f,
          "far_active=true && near_present=true immediately opens gate on frame 1 at -48 dBFS");

    /* Pure far-end echo (far_active=true, near_present=false) MUST close gate & NEVER renew hold even at -30 dBFS */
    for (int i = 0; i < 320; i++) {
        double s = 1465.0 * sin(2.0 * 3.14159265358979323846 * 910.0 * (double)i / 16000.0);
        frame[i] = (int16_t)(s >= 0.0 ? s + 0.5 : s - 0.5);
    }
    orb_uplink_dsp_process_frame_ex(&dsp, frame, 320, false, true, &lim_cnt);
    CHECK(!dsp.gate_open && dsp.hold_frames == 0U,
          "far_active=true && near_present=false MUST close gate and zero hold even at -30 dBFS echo");
    /* 4 more far-only frames (80 ms): cur_gain decays rapidly back near unity */
    for (int f = 0; f < 4; f++) {
        for (int i = 0; i < 320; i++) {
            double s = 1465.0 * sin(2.0 * 3.14159265358979323846 * 910.0 * (double)i / 16000.0);
            frame[i] = (int16_t)(s >= 0.0 ? s + 0.5 : s - 0.5);
        }
        orb_uplink_dsp_process_frame_ex(&dsp, frame, 320, false, true, &lim_cnt);
    }
    CHECK(!dsp.gate_open && dsp.cur_gain < 1.35f,
          "far_active=true && near_present=false decays near unity within +80 ms");

    /* 7. Loud close-talk full-scale input (+0 dBFS) smoothly soft-limited < -1 dBFS, zero hard clip */
    orb_uplink_dsp_reset(&dsp);
    int16_t loud[1600];
    for (int i = 0; i < 1600; i++) {
        double s = 32767.0 * sin(2.0 * 3.14159265358979323846 * 500.0 * (double)i / 16000.0);
        loud[i] = (int16_t)(s >= 0.0 ? s + 0.5 : s - 0.5);
    }
    orb_uplink_dsp_process_frame(&dsp, loud, 1600, &lim_cnt);
    int32_t max_abs = 0;
    for (int i = 0; i < 1600; i++) {
        int32_t a = loud[i] < 0 ? -(int32_t)loud[i] : (int32_t)loud[i];
        if (a > max_abs) max_abs = a;
    }
    CHECK(lim_cnt > 100, "full-scale loud input engages soft limiter");
    CHECK(max_abs > 26000 && max_abs < ORB_UPLINK_LIMITER_CEILING,
          "full-scale peak stays strictly < 29204 (-1.0 dBFS), zero hard clip");
}

int main(void)
{
    test_default_boot_and_persistence();
    test_step_clamping_mute_and_reset();
    test_deferred_commit_during_drag();
    test_voice_makeup_and_soft_limiter();
    test_voice_eq_drc_and_buzz_rejection();
    test_adaptive_jitter_prebuffer();
    test_uplink_speech_gain_noise_gate_and_soft_limiter();

    if (s_fail == 0) {
        printf("ALL test_volume tests PASSED.\n");
        return 0;
    }
    fprintf(stderr, "test_volume FAILED (%d failures).\n", s_fail);
    return 1;
}
