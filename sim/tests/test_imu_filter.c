#include "orb_imu_filter.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int s_fail = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));      \
            s_fail++;                                                              \
        }                                                                          \
    } while (0)

static orb_imu_data_t make_sample(float ax, float ay, float az, float gx, float gy, float gz)
{
    orb_imu_data_t s = {
        .ax = ax, .ay = ay, .az = az,
        .gx = gx, .gy = gy, .gz = gz,
        .valid = true,
    };
    return s;
}

static void feed_constant(orb_imu_filter_t *f,
                          orb_imu_state_t *st,
                          orb_imu_data_t s,
                          uint32_t *t_ms,
                          uint32_t duration_ms,
                          uint32_t step_ms,
                          int *shake_cnt,
                          int *flip_cnt)
{
    uint32_t elapsed = 0;
    while (elapsed < duration_ms) {
        *t_ms += step_ms;
        elapsed += step_ms;
        orb_imu_filter_step(f, &s, *t_ms, st);
        if (shake_cnt && st->shaken) (*shake_cnt)++;
        if (flip_cnt && st->flipped) (*flip_cnt)++;
    }
}

/* 1. Static face-up rest (including real QMI8658 ~3% zero-g bias) must never shake or sleep */
static void test_face_up_rest_and_deadzone(void)
{
    orb_imu_filter_t f;
    orb_imu_state_t st;
    orb_imu_filter_reset(&f, &st);

    uint32_t t = 1000;
    int shakes = 0, flips = 0;
    /* Real board face-up flat reading: body_g = (-0.021, +0.011, +1.038), dps=(+1.2,+1.9,0) */
    orb_imu_data_t rest = make_sample(-0.021f, 0.011f, 1.038f, 1.2f, 1.9f, 0.0f);
    orb_imu_filter_step(&f, &rest, t, &st);
    feed_constant(&f, &st, rest, &t, 5000, 16, &shakes, &flips);

    CHECK(!st.face_down, "face-up rest must not be face_down");
    CHECK(shakes == 0, "face-up rest must not trigger shake");
    CHECK(flips == 0, "face-up rest must not trigger flip");
    CHECK(fabsf(st.tilt_x) < 1e-4f, "small rest bias within deadzone must clamp tilt_x to 0");
    CHECK(fabsf(st.tilt_y) < 1e-4f, "small rest bias within deadzone must clamp tilt_y to 0");
}

/* 2. All 4 tilt poses (left/right/forward/backward) steer cleanly without face_down or shake */
static void test_four_tilt_poses_for_snake(void)
{
    orb_imu_filter_t f;
    orb_imu_state_t st;
    orb_imu_filter_reset(&f, &st);
    uint32_t t = 1000;
    int shakes = 0, flips = 0;

    orb_imu_data_t up = make_sample(0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
    orb_imu_filter_step(&f, &up, t, &st);

    /* Tilt left ~45 deg */
    feed_constant(&f, &st, make_sample(-0.68f, 0.11f, 0.77f, 5.0f, 2.0f, 0.0f),
                  &t, 1000, 16, &shakes, &flips);
    CHECK(st.tilt_x < -0.60f, "tilt left must yield negative tilt_x");
    CHECK(!st.face_down, "tilt left must not trigger face_down");

    /* Tilt right ~45 deg */
    feed_constant(&f, &st, make_sample(0.72f, 0.19f, 0.70f, 4.0f, 3.0f, 0.0f),
                  &t, 1000, 16, &shakes, &flips);
    CHECK(st.tilt_x > 0.65f, "tilt right must yield positive tilt_x");
    CHECK(!st.face_down, "tilt right must not trigger face_down");

    /* Tilt forward ~45 deg (top edge down -> -Y) */
    feed_constant(&f, &st, make_sample(-0.01f, -0.41f, 0.94f, 2.0f, 2.0f, 0.0f),
                  &t, 1000, 16, &shakes, &flips);
    CHECK(st.tilt_y < -0.35f, "tilt forward must yield negative tilt_y");

    /* Tilt backward ~45 deg (bottom edge down -> +Y) */
    feed_constant(&f, &st, make_sample(-0.07f, 0.67f, 0.79f, 3.0f, 3.0f, 0.0f),
                  &t, 1000, 16, &shakes, &flips);
    CHECK(st.tilt_y > 0.60f, "tilt backward must yield positive tilt_y");

    /* Extreme 60-deg Snake tilt (az = +0.50g) and even vertical (az = 0.0g) must NOT sleep */
    feed_constant(&f, &st, make_sample(0.87f, 0.0f, 0.50f, 20.0f, 0.0f, 0.0f),
                  &t, 1000, 16, &shakes, &flips);
    feed_constant(&f, &st, make_sample(1.00f, 0.0f, 0.00f, 10.0f, 0.0f, 0.0f),
                  &t, 1000, 16, &shakes, &flips);
    CHECK(!st.face_down, "steep tilt must not trigger face_down");
    CHECK(shakes == 0, "normal snake tilting must not trigger shake");
    CHECK(flips == 0, "normal snake tilting must not trigger flip");
}

/* 3. Face-down hysteresis (-0.70g enter >=350ms, -0.25g exit >=200ms) & brief dip rejection */
static void test_facedown_hysteresis_and_duration(void)
{
    orb_imu_filter_t f;
    orb_imu_state_t st;
    orb_imu_filter_reset(&f, &st);
    uint32_t t = 1000;
    int shakes = 0, flips = 0;

    orb_imu_filter_step(&f, &(orb_imu_data_t){0, 0, 1.0f, 0, 0, 0, true}, t, &st);

    /* Brief dip below -0.70g for only 200 ms (< 350 ms) must NOT trigger face_down */
    feed_constant(&f, &st, make_sample(0.0f, 0.0f, -0.90f, 0, 0, 0),
                  &t, 200, 16, &shakes, &flips);
    CHECK(!st.face_down, "200ms dip must not trigger face_down");
    CHECK(flips == 0, "200ms dip must not emit flip");

    /* Return upright resets enter timer */
    feed_constant(&f, &st, make_sample(0.0f, 0.0f, 0.80f, 0, 0, 0),
                  &t, 200, 16, &shakes, &flips);

    /* Hovering at -0.55g (above -0.70g enter threshold) must NOT trigger face_down */
    feed_constant(&f, &st, make_sample(0.83f, 0.0f, -0.55f, 0, 0, 0),
                  &t, 1000, 16, &shakes, &flips);
    CHECK(!st.face_down, "az=-0.55g must stay face-up");

    /* True face-down (-0.97g) held for 400 ms (>= 350 ms) MUST trigger face_down */
    feed_constant(&f, &st, make_sample(0.0f, 0.02f, -0.97f, 0, 0, 0),
                  &t, 400, 16, &shakes, &flips);
    CHECK(st.face_down, "sustained az=-0.97g >=350ms must enter face_down");
    CHECK(flips == 1, "entering face_down must emit exactly 1 flip pulse");

    /* Hovering inside hysteresis band (-0.50g) must STAY face_down */
    feed_constant(&f, &st, make_sample(0.86f, 0.0f, -0.50f, 0, 0, 0),
                  &t, 1000, 16, &shakes, &flips);
    CHECK(st.face_down, "hysteresis band az=-0.50g must keep face_down");
    CHECK(flips == 1, "hysteresis band must not toggle flip");

    /* Flipping back up (+0.70g) for 250 ms (>= 200 ms) MUST exit face_down */
    feed_constant(&f, &st, make_sample(0.0f, 0.0f, 0.70f, 0, 0, 0),
                  &t, 250, 16, &shakes, &flips);
    CHECK(!st.face_down, "sustained az=+0.70g >=200ms must exit face_down");
    CHECK(flips == 2, "exiting face_down must emit flip pulse");
}

/* 4. Reject single-frame desk bump, gentle pickup, and unidirectional 180-deg flip */
static void test_shake_rejects_bumps_pickup_and_flip(void)
{
    orb_imu_filter_t f;
    orb_imu_state_t st;
    orb_imu_filter_reset(&f, &st);
    uint32_t t = 1000;
    int shakes = 0, flips = 0;

    orb_imu_filter_step(&f, &(orb_imu_data_t){0, 0, 1.0f, 0, 0, 0, true}, t, &st);

    /* Single-frame 2.8g desk bump (16 ms < 100 ms) -> MUST NOT trigger shake */
    t += 16;
    orb_imu_filter_step(&f, &(orb_imu_data_t){0.5f, 0.5f, 2.7f, 30, 20, 0, true}, t, &st);
    if (st.shaken) shakes++;
    feed_constant(&f, &st, make_sample(0.0f, 0.0f, 1.0f, 0, 0, 0),
                  &t, 600, 16, &shakes, &flips);
    CHECK(shakes == 0, "single-frame bump must not trigger shake");

    /* Gentle pick-up (~0.42g delta, ~75 dps) -> MUST NOT trigger shake */
    feed_constant(&f, &st, make_sample(0.35f, -0.25f, 1.25f, 65.0f, -45.0f, 20.0f),
                  &t, 300, 16, &shakes, &flips);
    CHECK(shakes == 0, "gentle pickup must not trigger shake");

    /* Fast unidirectional 180-deg flip (416 dps one way, like real v3 log t=686s) -> MUST NOT shake */
    feed_constant(&f, &st, make_sample(0.14f, 0.45f, 0.67f, 50.0f, 416.0f, 10.0f),
                  &t, 350, 16, &shakes, &flips);
    feed_constant(&f, &st, make_sample(0.0f, 0.0f, 1.0f, 0, 0, 0),
                  &t, 500, 16, &shakes, &flips);
    CHECK(shakes == 0, "unidirectional 180-deg flip must not trigger shake");
}

/* 5. Real firm shakes (both linear high-g and oscillatory wrist shake) MUST trigger + cooldown */
static void test_shake_detects_linear_and_wrist_shake(void)
{
    orb_imu_filter_t f;
    orb_imu_state_t st;
    orb_imu_filter_reset(&f, &st);
    uint32_t t = 1000;
    int shakes = 0;

    orb_imu_filter_step(&f, &(orb_imu_data_t){0, 0, 1.0f, 0, 0, 0, true}, t, &st);

    /* Path A: linear high-g shake (2.2g for 144 ms, matching simulator key SHAKE) */
    feed_constant(&f, &st, make_sample(2.0f, 0.8f, 1.0f, 120.0f, 80.0f, 0.0f),
                  &t, 144, 16, &shakes, NULL);
    CHECK(shakes == 1, "sustained linear high-g shake must trigger once");

    /* Within 1000 ms cooldown, further high-g must not re-fire */
    feed_constant(&f, &st, make_sample(2.3f, 0.5f, 1.0f, 0, 0, 0),
                  &t, 400, 16, &shakes, NULL);
    CHECK(shakes == 1, "shake cooldown must suppress re-trigger within 1000ms");

    /* Wait out cooldown cleanly */
    feed_constant(&f, &st, make_sample(0.0f, 0.0f, 1.0f, 0, 0, 0),
                  &t, 800, 16, &shakes, NULL);

    /* Path B: oscillatory wrist shake (mirrors real v3 capture: |a|~1.1-1.4g, gy alternates +-450 dps) */
    const float pattern_gy[] = { -450.0f, +480.0f, -420.0f, +460.0f };
    for (size_t i = 0; i < sizeof(pattern_gy) / sizeof(pattern_gy[0]); i++) {
        feed_constant(&f, &st, make_sample(0.35f, 0.30f, 1.15f, 40.0f, pattern_gy[i], -30.0f),
                      &t, 100, 20, &shakes, NULL);
    }
    CHECK(shakes == 2, "oscillatory wrist shake with >=2 gyro reversals must trigger shake");
}

int main(void)
{
    test_face_up_rest_and_deadzone();
    test_four_tilt_poses_for_snake();
    test_facedown_hysteresis_and_duration();
    test_shake_rejects_bumps_pickup_and_flip();
    test_shake_detects_linear_and_wrist_shake();

    if (s_fail == 0) {
        printf("ALL test_imu_filter tests PASSED.\n");
        return 0;
    }
    fprintf(stderr, "test_imu_filter FAILED (%d failures).\n", s_fail);
    return 1;
}
