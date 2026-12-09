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

    /* 1. Frequency shaping at low linear level (-30 dBFS = 1000 amp):
     *    350 Hz HPF attenuates 150 Hz cavity buzz while +5 dB @ 2.5 kHz boosts presence. */
    double rms_150  = measure_tone_rms(&dsp, 150.0,  600.0, 3200);
    double rms_2500 = measure_tone_rms(&dsp, 2500.0, 600.0, 3200);
    double ratio_db = 20.0 * log10((rms_2500 + 1e-6) / (rms_150 + 1e-6));
    CHECK(ratio_db > 14.0, "2.5 kHz presence must be >14 dB stronger than 150 Hz low-freq buzz");

    /* 2. Synthetic MOSS-like speech (~-25 dBFS active RMS) lifted toward -12 dBFS with zero clip */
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
    CHECK(out_db > -13.5 && out_db < -9.5, "EQ+DRC lifts speech active RMS toward -12 dBFS");
    CHECK(out_pk > 14000 && out_pk < ORB_VOLUME_LIMITER_CEILING,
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

int main(void)
{
    test_default_boot_and_persistence();
    test_step_clamping_mute_and_reset();
    test_deferred_commit_during_drag();
    test_voice_makeup_and_soft_limiter();
    test_voice_eq_drc_and_buzz_rejection();

    if (s_fail == 0) {
        printf("ALL test_volume tests PASSED.\n");
        return 0;
    }
    fprintf(stderr, "test_volume FAILED (%d failures).\n", s_fail);
    return 1;
}
