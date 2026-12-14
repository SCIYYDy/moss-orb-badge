#pragma once

#include "orb_app.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_imu_filter.h
 * @brief Calibrated IMU tilt, face-down (hysteresis + duration), and shake filter.
 *
 * Expects body-frame samples in g and deg/s (+X right, +Y down, +Z out-of-screen):
 *   - Face-up flat rest:   ax~0, ay~0, az~+1.0 g
 *   - Face-down flat rest: ax~0, ay~0, az~-1.0 g
 */

/* Tilt filtering */
#define ORB_IMU_TILT_DEADZONE_G        0.04f
#define ORB_IMU_TILT_LPF_ALPHA         0.35f

/* Face-down hysteresis + sustained duration */
#define ORB_IMU_FACEDOWN_ENTER_Z       (-0.70f)
#define ORB_IMU_FACEDOWN_EXIT_Z        (-0.25f)
#define ORB_IMU_FACEDOWN_ENTER_MS      350u
#define ORB_IMU_FACEDOWN_EXIT_MS       200u
#define ORB_IMU_FLIP_COOLDOWN_MS       500u

/* Dual-path shake detection (linear high-g OR oscillatory wrist rotation) */
#define ORB_IMU_SHAKE_MAG_HIGH_G       1.85f
#define ORB_IMU_SHAKE_MAG_LOW_G        0.25f
#define ORB_IMU_SHAKE_LIN_HOLD_MS      100u
#define ORB_IMU_SHAKE_LIN_WINDOW_MS    350u
#define ORB_IMU_SHAKE_GYRO_THRESH_DPS  260.0f
#define ORB_IMU_SHAKE_GYRO_MIN_REVS    2u
#define ORB_IMU_SHAKE_GYRO_WINDOW_MS   650u
#define ORB_IMU_SHAKE_COOLDOWN_MS      1000u

typedef struct {
    bool     initialized;
    uint32_t last_sample_ms;

    /* Face-down duration accumulators */
    uint32_t facedown_enter_ms;
    uint32_t facedown_exit_ms;
    uint32_t last_flip_ms;

    /* Path A: linear high-g shake accumulator */
    uint32_t shake_lin_ms;
    uint32_t shake_lin_win_remain_ms;

    /* Path B: oscillatory wrist-shake gyro reversal tracker */
    int8_t   gyro_last_sign[3];
    uint32_t gyro_last_peak_ms[3];
    uint32_t gyro_rev_count;
    uint32_t gyro_win_start_ms;

    uint32_t last_shake_ms;
} orb_imu_filter_t;

/** Reset filter state and output struct to clean face-up defaults. */
void orb_imu_filter_reset(orb_imu_filter_t *f, orb_imu_state_t *out);

/**
 * Feed one calibrated body-frame sample at monotonic timestamp `now_ms`.
 * Updates `out->raw`, `tilt_x`, `tilt_y`, `face_down`, and one-frame pulses
 * `shaken` and `flipped`.
 */
void orb_imu_filter_step(orb_imu_filter_t *f,
                         const orb_imu_data_t *sample,
                         uint32_t now_ms,
                         orb_imu_state_t *out);

#ifdef __cplusplus
}
#endif
