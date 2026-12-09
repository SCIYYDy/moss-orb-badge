#include "orb_imu_cal.h"
#include "orb_imu_filter.h"
#include "orb_platform.h"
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

#define CHECK_NEAR(actual, expected, tol, msg)                                     \
    CHECK(fabsf((actual) - (expected)) <= (tol), (msg))

/* Minimal in-memory KV blob store with fault injection */
static bool    s_kv_has_blob = false;
static uint8_t s_kv_blob[128];
static size_t  s_kv_blob_len = 0;
static bool    s_kv_fail_io  = false;

static void kv_clear(void)
{
    s_kv_has_blob = false;
    s_kv_blob_len = 0;
    s_kv_fail_io  = false;
    memset(s_kv_blob, 0, sizeof(s_kv_blob));
}

orb_kv_err_t orb_platform_kv_get_blob_ex(const char *key, void *out_buf, size_t *inout_len)
{
    if (s_kv_fail_io) return ORB_KV_ERR_IO;
    if (!key || strcmp(key, ORB_IMU_CAL_KV_KEY) != 0 || !s_kv_has_blob) {
        return ORB_KV_NOT_FOUND;
    }
    if (!inout_len) return ORB_KV_ERR_IO;
    if (!out_buf) {
        *inout_len = s_kv_blob_len;
        return ORB_KV_OK;
    }
    if (*inout_len < s_kv_blob_len) {
        *inout_len = s_kv_blob_len;
        return ORB_KV_ERR_IO;
    }
    memcpy(out_buf, s_kv_blob, s_kv_blob_len);
    *inout_len = s_kv_blob_len;
    return ORB_KV_OK;
}

orb_kv_err_t orb_platform_kv_set_blob_ex(const char *key, const void *buf, size_t len)
{
    if (s_kv_fail_io) return ORB_KV_ERR_IO;
    if (!key || strcmp(key, ORB_IMU_CAL_KV_KEY) != 0 || !buf || len > sizeof(s_kv_blob)) {
        return ORB_KV_ERR_IO;
    }
    memcpy(s_kv_blob, buf, len);
    s_kv_blob_len = len;
    s_kv_has_blob = true;
    return ORB_KV_OK;
}

orb_kv_err_t orb_platform_kv_erase_ex(const char *key)
{
    if (s_kv_fail_io) return ORB_KV_ERR_IO;
    if (!key || strcmp(key, ORB_IMU_CAL_KV_KEY) != 0) {
        return ORB_KV_NOT_FOUND;
    }
    if (!s_kv_has_blob) return ORB_KV_NOT_FOUND;
    s_kv_has_blob = false;
    s_kv_blob_len = 0;
    return ORB_KV_OK;
}

static orb_imu_data_t make_sample(float ax, float ay, float az, float gx, float gy, float gz)
{
    orb_imu_data_t s = {
        .ax = ax, .ay = ay, .az = az,
        .gx = gx, .gy = gy, .gz = gz,
        .valid = true,
    };
    return s;
}

static void feed_flat_board_samples(orb_imu_cal_collector_t *c, int n)
{
    /* Mirrors real Waveshare 1.75C flat rest capture with tiny sensor noise */
    for (int i = 0; i < n; i++) {
        float jitter = ((i % 5) - 2) * 0.001f;
        float gjit   = ((i % 3) - 1) * 0.15f;
        orb_imu_data_t s = make_sample(-0.021f + jitter,
                                       +0.011f - jitter,
                                       +1.038f + jitter,
                                       +1.20f + gjit,
                                       +1.90f - gjit,
                                       -0.40f + gjit);
        orb_imu_cal_collect_add(c, &s);
    }
}

/* 1. Default boot, flat calibration, apply, reboot persistence, and corrupt blob fallback */
static void test_flat_calibration_and_persistence(void)
{
    kv_clear();
    orb_imu_cal_init();
    CHECK(!orb_imu_cal_is_calibrated(), "default boot without KV must be uncalibrated");

    orb_imu_cal_data_t cal;
    orb_imu_cal_get(&cal);
    CHECK(!cal.calibrated && cal.ax_off == 0.0f && cal.az_off == 0.0f && cal.gx_off == 0.0f,
          "default offsets must all be 0");

    /* Uncalibrated apply leaves sample untouched */
    orb_imu_data_t raw = make_sample(-0.021f, +0.011f, +1.038f, +1.2f, +1.9f, -0.4f);
    orb_imu_data_t s   = raw;
    orb_imu_cal_apply(&s);
    CHECK_NEAR(s.ax, raw.ax, 1e-6f, "uncalibrated apply must not modify ax");
    CHECK_NEAR(s.az, raw.az, 1e-6f, "uncalibrated apply must not modify az");

    /* Run real flat calibration (~120 samples = 2 s @ 60 Hz) */
    orb_imu_cal_collector_t col;
    orb_imu_cal_collect_begin(&col);
    feed_flat_board_samples(&col, 120);

    orb_imu_cal_err_t err = orb_imu_cal_finish_and_save(&col, &cal);
    CHECK(err == ORB_IMU_CAL_OK, "flat rest calibration must succeed");
    CHECK(orb_imu_cal_is_calibrated(), "active state must become calibrated");
    CHECK(s_kv_has_blob && s_kv_blob_len > 0, "calibration blob must persist to KV");
    CHECK_NEAR(cal.ax_off, -0.021f, 0.002f, "ax_off must match flat mean");
    CHECK_NEAR(cal.ay_off, +0.011f, 0.002f, "ay_off must match flat mean");
    CHECK_NEAR(cal.az_off, +0.038f, 0.002f, "az_off must equal mean_z - 1.0g");
    CHECK_NEAR(cal.gx_off, +1.20f,  0.10f,  "gx_off must match gyro mean");
    CHECK_NEAR(cal.gy_off, +1.90f,  0.10f,  "gy_off must match gyro mean");
    CHECK_NEAR(cal.gz_off, -0.40f,  0.10f,  "gz_off must match gyro mean");

    /* Apply brings flat reading to (0, 0, +1.0g) and (0, 0, 0) dps */
    s = raw;
    orb_imu_cal_apply(&s);
    CHECK_NEAR(s.ax, 0.0f, 0.002f, "calibrated flat ax must be ~0");
    CHECK_NEAR(s.ay, 0.0f, 0.002f, "calibrated flat ay must be ~0");
    CHECK_NEAR(s.az, 1.0f, 0.002f, "calibrated flat az must be ~+1.0g");
    CHECK_NEAR(s.gx, 0.0f, 0.15f,  "calibrated flat gx must be ~0");
    CHECK_NEAR(s.gy, 0.0f, 0.15f,  "calibrated flat gy must be ~0");
    CHECK_NEAR(s.gz, 0.0f, 0.15f,  "calibrated flat gz must be ~0");

    /* Simulate reboot: re-init loads persisted KV blob cleanly */
    orb_imu_cal_init();
    CHECK(orb_imu_cal_is_calibrated(), "reboot init must reload persisted calibration");
    orb_imu_cal_data_t reloaded;
    orb_imu_cal_get(&reloaded);
    CHECK_NEAR(reloaded.az_off, cal.az_off, 1e-6f, "reloaded az_off must match saved value");
    CHECK_NEAR(reloaded.gy_off, cal.gy_off, 1e-6f, "reloaded gy_off must match saved value");

    /* Corrupt CRC bit in persisted blob -> init must reject and fall back to zero */
    s_kv_blob[s_kv_blob_len - 1] ^= 0x80u;
    orb_imu_cal_init();
    CHECK(!orb_imu_cal_is_calibrated(), "corrupt CRC blob must fall back to uncalibrated");

    /* Restore valid bit, corrupt version byte -> must reject */
    s_kv_blob[s_kv_blob_len - 1] ^= 0x80u;
    s_kv_blob[4] ^= 0x01u;
    orb_imu_cal_init();
    CHECK(!orb_imu_cal_is_calibrated(), "corrupt version blob must fall back to uncalibrated");
}

/* 2. Rejection tests: too few, hand jitter (accel & gyro), face-down/tilted, out-of-range, storage */
static void test_rejection_and_preservation(void)
{
    kv_clear();
    orb_imu_cal_init();

    /* Establish a valid baseline calibration first */
    orb_imu_cal_collector_t col;
    orb_imu_cal_collect_begin(&col);
    feed_flat_board_samples(&col, 100);
    orb_imu_cal_data_t baseline;
    CHECK(orb_imu_cal_finish_and_save(&col, &baseline) == ORB_IMU_CAL_OK, "baseline save must succeed");

    /* A. Too few samples */
    orb_imu_cal_collect_begin(&col);
    feed_flat_board_samples(&col, 20);
    CHECK(orb_imu_cal_finish_and_save(&col, NULL) == ORB_IMU_CAL_ERR_TOO_FEW,
          "too few samples must return ERR_TOO_FEW");

    /* B. Handheld accel jitter (NOT_STILL) */
    orb_imu_cal_collect_begin(&col);
    for (int i = 0; i < 100; i++) {
        float bump = (i % 2 == 0) ? 0.08f : -0.08f;
        orb_imu_data_t s = make_sample(bump, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
        orb_imu_cal_collect_add(&col, &s);
    }
    CHECK(orb_imu_cal_finish_and_save(&col, NULL) == ORB_IMU_CAL_ERR_NOT_STILL,
          "accel jitter must return ERR_NOT_STILL");

    /* C. Handheld wrist rotation jitter (gyro NOT_STILL) */
    orb_imu_cal_collect_begin(&col);
    for (int i = 0; i < 100; i++) {
        float spin = (i % 2 == 0) ? 8.0f : -8.0f;
        orb_imu_data_t s = make_sample(0.0f, 0.0f, 1.0f, spin, 0.0f, 0.0f);
        orb_imu_cal_collect_add(&col, &s);
    }
    CHECK(orb_imu_cal_finish_and_save(&col, NULL) == ORB_IMU_CAL_ERR_NOT_STILL,
          "gyro jitter must return ERR_NOT_STILL");

    /* D. Face-down orientation (NOT_FACE_UP) */
    orb_imu_cal_collect_begin(&col);
    for (int i = 0; i < 100; i++) {
        orb_imu_data_t s = make_sample(0.0f, 0.0f, -0.98f, 0.0f, 0.0f, 0.0f);
        orb_imu_cal_collect_add(&col, &s);
    }
    CHECK(orb_imu_cal_finish_and_save(&col, NULL) == ORB_IMU_CAL_ERR_NOT_FACE_UP,
          "face-down must return ERR_NOT_FACE_UP");

    /* E. Steeply tilted ~25 deg (NOT_FACE_UP) */
    orb_imu_cal_collect_begin(&col);
    for (int i = 0; i < 100; i++) {
        orb_imu_data_t s = make_sample(0.42f, 0.0f, 0.90f, 0.0f, 0.0f, 0.0f);
        orb_imu_cal_collect_add(&col, &s);
    }
    CHECK(orb_imu_cal_finish_and_save(&col, NULL) == ORB_IMU_CAL_ERR_NOT_FACE_UP,
          "tilted surface must return ERR_NOT_FACE_UP");

    /* F. Out-of-range accel X/Y offset (0.09g > 0.06g tightened bound, still within 0.12g tilt check) */
    orb_imu_cal_collect_begin(&col);
    for (int i = 0; i < 100; i++) {
        orb_imu_data_t s = make_sample(0.09f, 0.0f, 0.99f, 0.0f, 0.0f, 0.0f);
        orb_imu_cal_collect_add(&col, &s);
    }
    CHECK(orb_imu_cal_finish_and_save(&col, NULL) == ORB_IMU_CAL_ERR_OUT_OF_RANGE,
          "excessive accel X/Y offset (>0.06g) must return ERR_OUT_OF_RANGE");

    /* F2. Out-of-range accel Z offset (+0.11g > 0.08g bound) */
    orb_imu_cal_collect_begin(&col);
    for (int i = 0; i < 100; i++) {
        orb_imu_data_t s = make_sample(0.0f, 0.0f, 1.11f, 0.0f, 0.0f, 0.0f);
        orb_imu_cal_collect_add(&col, &s);
    }
    CHECK(orb_imu_cal_finish_and_save(&col, NULL) == ORB_IMU_CAL_ERR_OUT_OF_RANGE,
          "excessive accel Z offset (>0.08g) must return ERR_OUT_OF_RANGE");

    /* G. Out-of-range gyro bias (14 dps > 10 dps bound while still) */
    orb_imu_cal_collect_begin(&col);
    for (int i = 0; i < 100; i++) {
        orb_imu_data_t s = make_sample(0.0f, 0.0f, 1.0f, 14.0f, 0.0f, 0.0f);
        orb_imu_cal_collect_add(&col, &s);
    }
    CHECK(orb_imu_cal_finish_and_save(&col, NULL) == ORB_IMU_CAL_ERR_OUT_OF_RANGE,
          "excessive gyro bias must return ERR_OUT_OF_RANGE");

    /* H. Storage failure preserves prior active calibration */
    orb_imu_cal_collect_begin(&col);
    for (int i = 0; i < 100; i++) {
        orb_imu_data_t s = make_sample(0.05f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
        orb_imu_cal_collect_add(&col, &s);
    }
    s_kv_fail_io = true;
    CHECK(orb_imu_cal_finish_and_save(&col, NULL) == ORB_IMU_CAL_ERR_STORAGE,
          "KV write error must return ERR_STORAGE");
    s_kv_fail_io = false;

    /* Baseline calibration must remain completely intact after all failed attempts */
    orb_imu_cal_data_t after;
    orb_imu_cal_get(&after);
    CHECK(after.calibrated, "prior valid calibration must survive failed retries");
    CHECK_NEAR(after.ax_off, baseline.ax_off, 1e-6f, "prior ax_off must remain intact");
    CHECK_NEAR(after.az_off, baseline.az_off, 1e-6f, "prior az_off must remain intact");

    /* Reset clears active state and erases KV */
    CHECK(orb_imu_cal_reset(), "reset must return true when KV erase succeeds");
    CHECK(!orb_imu_cal_is_calibrated(), "reset must clear calibrated flag");
    CHECK(!s_kv_has_blob, "reset must erase imu_cal blob from KV");

    /* Reset reports false on KV IO fault */
    s_kv_fail_io = true;
    CHECK(!orb_imu_cal_reset(), "reset must return false on KV IO fault");
    s_kv_fail_io = false;
}

/* 3. Verify calibrated samples still work cleanly with orb_imu_filter (rest, snake, shake, face-down) */
static void test_calibrated_pipeline_with_imu_filter(void)
{
    kv_clear();
    orb_imu_cal_init();

    orb_imu_cal_collector_t col;
    orb_imu_cal_collect_begin(&col);
    feed_flat_board_samples(&col, 120);
    CHECK(orb_imu_cal_finish_and_save(&col, NULL) == ORB_IMU_CAL_OK, "pipeline cal must succeed");

    orb_imu_filter_t f;
    orb_imu_state_t st;
    orb_imu_filter_reset(&f, &st);
    uint32_t t = 1000;
    int shakes = 0, flips = 0;

    /* Rest for 3s -> zero tilt, no shake, no face-down */
    for (int i = 0; i < 180; i++) {
        orb_imu_data_t s = make_sample(-0.021f, +0.011f, +1.038f, +1.2f, +1.9f, -0.4f);
        orb_imu_cal_apply(&s);
        t += 16;
        orb_imu_filter_step(&f, &s, t, &st);
        if (st.shaken) shakes++;
        if (st.flipped) flips++;
    }
    CHECK(!st.face_down && shakes == 0 && flips == 0, "calibrated rest must stay quiet");
    CHECK(fabsf(st.tilt_x) < 1e-4f && fabsf(st.tilt_y) < 1e-4f, "calibrated rest tilt must be 0");

    /* Snake left/right tilt still steers cleanly without face-down */
    for (int i = 0; i < 40; i++) {
        orb_imu_data_t s = make_sample(-0.68f, +0.11f, +0.77f, 0, 0, 0);
        orb_imu_cal_apply(&s);
        t += 16;
        orb_imu_filter_step(&f, &s, t, &st);
    }
    CHECK(st.tilt_x < -0.55f && !st.face_down, "calibrated tilt-left must steer snake");

    /* Face-down (-0.97g raw) still enters face_down cleanly, flip-up after cooldown exits cleanly */
    for (int i = 0; i < 60; i++) {
        orb_imu_data_t s = make_sample(0.0f, +0.018f, -0.971f, 0, 0, 0);
        orb_imu_cal_apply(&s);
        t += 16;
        orb_imu_filter_step(&f, &s, t, &st);
        if (st.flipped) flips++;
    }
    CHECK(st.face_down && flips == 1, "calibrated face-down must still sleep");

    for (int i = 0; i < 30; i++) {
        orb_imu_data_t s = make_sample(-0.021f, +0.011f, +1.038f, 0, 0, 0);
        orb_imu_cal_apply(&s);
        t += 16;
        orb_imu_filter_step(&f, &s, t, &st);
        if (st.flipped) flips++;
    }
    CHECK(!st.face_down && flips == 2, "calibrated flip-up must still wake");

    /* Wrist shake still triggers dizzy */
    const float pattern_gy[] = { -450.0f, +480.0f, -420.0f, +460.0f };
    for (size_t p = 0; p < 4; p++) {
        for (int i = 0; i < 5; i++) {
            orb_imu_data_t s = make_sample(0.35f, 0.30f, 1.15f, 40.0f, pattern_gy[p], -30.0f);
            orb_imu_cal_apply(&s);
            t += 20;
            orb_imu_filter_step(&f, &s, t, &st);
            if (st.shaken) shakes++;
        }
    }
    CHECK(shakes == 1, "calibrated wrist shake must still trigger dizzy");
}

int main(void)
{
    test_flat_calibration_and_persistence();
    test_rejection_and_preservation();
    test_calibrated_pipeline_with_imu_filter();

    if (s_fail == 0) {
        printf("ALL test_imu_cal tests PASSED.\n");
        return 0;
    }
    fprintf(stderr, "test_imu_cal FAILED (%d failures).\n", s_fail);
    return 1;
}
