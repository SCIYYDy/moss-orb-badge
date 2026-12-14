#pragma once

#include "orb_platform.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_imu_cal.h
 * @brief One-step flat IMU user calibration (body-frame accel & gyro zero-bias).
 *
 * Applied in the calibrated screen body frame (+X right, +Y down, +Z out-of-screen)
 * AFTER hardware PCB X/Y axis mapping. Persisted as a versioned CRC32-protected KV
 * blob under `"imu_cal"`.
 */

#define ORB_IMU_CAL_KV_KEY            "imu_cal"
#define ORB_IMU_CAL_MAGIC             0x4F494331u /* "OIC1" */
#define ORB_IMU_CAL_VERSION           1u

/* Collection & rejection thresholds */
#define ORB_IMU_CAL_MIN_SAMPLES       40u
#define ORB_IMU_CAL_MAX_ACCEL_STD_G   0.035f
#define ORB_IMU_CAL_MAX_ACCEL_SPAN_G  0.12f
#define ORB_IMU_CAL_MAX_GYRO_STD_DPS  2.5f
#define ORB_IMU_CAL_MAX_GYRO_SPAN_DPS 10.0f
#define ORB_IMU_CAL_MIN_FACEUP_Z_G     0.85f
#define ORB_IMU_CAL_MAX_TILT_XY_G      0.12f /* >~6.9 deg tilt -> NOT_FACE_UP */
#define ORB_IMU_CAL_MIN_NORM_G         0.85f
#define ORB_IMU_CAL_MAX_NORM_G         1.15f
#define ORB_IMU_CAL_MAX_ACCEL_XY_OFF_G 0.06f /* Tightened from 0.15g -> +/-60 mg (~3.4 deg) */
#define ORB_IMU_CAL_MAX_ACCEL_Z_OFF_G  0.08f /* +/-80 mg on Z (covers real board +38 mg with >2x margin) */
#define ORB_IMU_CAL_MAX_ACCEL_OFF_G    ORB_IMU_CAL_MAX_ACCEL_XY_OFF_G
#define ORB_IMU_CAL_MAX_GYRO_OFF_DPS   10.0f

typedef enum {
    ORB_IMU_CAL_OK = 0,
    ORB_IMU_CAL_ERR_TOO_FEW,
    ORB_IMU_CAL_ERR_NOT_STILL,
    ORB_IMU_CAL_ERR_NOT_FACE_UP,
    ORB_IMU_CAL_ERR_OUT_OF_RANGE,
    ORB_IMU_CAL_ERR_STORAGE,
} orb_imu_cal_err_t;

typedef struct {
    bool  calibrated;
    float ax_off; /* Subtracted from body.ax (g) */
    float ay_off; /* Subtracted from body.ay (g) */
    float az_off; /* Subtracted from body.az (g) so flat face-up reads +1.0 g */
    float gx_off; /* Subtracted from body.gx (deg/s) */
    float gy_off; /* Subtracted from body.gy (deg/s) */
    float gz_off; /* Subtracted from body.gz (deg/s) */
} orb_imu_cal_data_t;

typedef struct {
    uint32_t count;
    double   mean[6];
    double   m2[6];
    float    vmin[6];
    float    vmax[6];
} orb_imu_cal_collector_t;

/** Load & validate `"imu_cal"` blob from KV (falls back to zero offsets if missing/corrupt). */
void orb_imu_cal_init(void);

/** Return true if a valid user calibration is currently active. */
bool orb_imu_cal_is_calibrated(void);

/** Copy currently active calibration offsets (all zeros when uncalibrated). */
void orb_imu_cal_get(orb_imu_cal_data_t *out);

/** Subtract active body-frame offsets in-place when `sample->valid` is true. */
void orb_imu_cal_apply(orb_imu_data_t *sample);

/** Reset sample collector before starting a 2-second flat capture. */
void orb_imu_cal_collect_begin(orb_imu_cal_collector_t *c);

/** Push one uncalibrated body-frame sample into the collector. */
void orb_imu_cal_collect_add(orb_imu_cal_collector_t *c, const orb_imu_data_t *sample);

/**
 * Evaluate collected samples without mutating active calibration or KV.
 * Populates `out_cal` on ORB_IMU_CAL_OK.
 */
orb_imu_cal_err_t orb_imu_cal_evaluate(const orb_imu_cal_collector_t *c,
                                       orb_imu_cal_data_t *out_cal);

/**
 * Evaluate collected samples, and on success apply immediately and persist to KV `"imu_cal"`.
 * On any error, existing active calibration & KV remain untouched.
 */
orb_imu_cal_err_t orb_imu_cal_finish_and_save(const orb_imu_cal_collector_t *c,
                                              orb_imu_cal_data_t *out_cal);

/** Clear active calibration to zero offsets and erase `"imu_cal"` from KV. Returns true on clean erase. */
bool orb_imu_cal_reset(void);

/** Return concise human-readable Chinese error text for UI display. */
const char *orb_imu_cal_err_text(orb_imu_cal_err_t err);

#ifdef __cplusplus
}
#endif
