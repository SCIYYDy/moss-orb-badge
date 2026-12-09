#include "orb_imu_cal.h"
#include <math.h>
#include <stddef.h>
#include <string.h>

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t reserved;
    float    ax_off;
    float    ay_off;
    float    az_off;
    float    gx_off;
    float    gy_off;
    float    gz_off;
    uint32_t crc32;
} imu_cal_blob_t;

static orb_imu_cal_data_t s_cal;
static bool               s_inited = false;

static uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1u));
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static bool offsets_within_bounds(float ax, float ay, float az, float gx, float gy, float gz)
{
    if (!isfinite(ax) || !isfinite(ay) || !isfinite(az) ||
        !isfinite(gx) || !isfinite(gy) || !isfinite(gz)) {
        return false;
    }
    if (fabsf(ax) > ORB_IMU_CAL_MAX_ACCEL_XY_OFF_G ||
        fabsf(ay) > ORB_IMU_CAL_MAX_ACCEL_XY_OFF_G ||
        fabsf(az) > ORB_IMU_CAL_MAX_ACCEL_Z_OFF_G) {
        return false;
    }
    if (fabsf(gx) > ORB_IMU_CAL_MAX_GYRO_OFF_DPS ||
        fabsf(gy) > ORB_IMU_CAL_MAX_GYRO_OFF_DPS ||
        fabsf(gz) > ORB_IMU_CAL_MAX_GYRO_OFF_DPS) {
        return false;
    }
    return true;
}

void orb_imu_cal_init(void)
{
    memset(&s_cal, 0, sizeof(s_cal));
    s_inited = true;

    imu_cal_blob_t blob;
    size_t sz = sizeof(blob);
    if (orb_platform_kv_get_blob_ex(ORB_IMU_CAL_KV_KEY, &blob, &sz) != ORB_KV_OK ||
        sz != sizeof(blob)) {
        return;
    }

    uint32_t expected_crc = crc32_ieee((const uint8_t *)&blob, offsetof(imu_cal_blob_t, crc32));
    if (blob.magic != ORB_IMU_CAL_MAGIC ||
        blob.version != ORB_IMU_CAL_VERSION ||
        blob.crc32 != expected_crc) {
        return;
    }

    if (!offsets_within_bounds(blob.ax_off, blob.ay_off, blob.az_off,
                               blob.gx_off, blob.gy_off, blob.gz_off)) {
        return;
    }

    s_cal.calibrated = true;
    s_cal.ax_off     = blob.ax_off;
    s_cal.ay_off     = blob.ay_off;
    s_cal.az_off     = blob.az_off;
    s_cal.gx_off     = blob.gx_off;
    s_cal.gy_off     = blob.gy_off;
    s_cal.gz_off     = blob.gz_off;
}

bool orb_imu_cal_is_calibrated(void)
{
    if (!s_inited) orb_imu_cal_init();
    return s_cal.calibrated;
}

void orb_imu_cal_get(orb_imu_cal_data_t *out)
{
    if (!out) return;
    if (!s_inited) orb_imu_cal_init();
    *out = s_cal;
}

void orb_imu_cal_apply(orb_imu_data_t *sample)
{
    if (!sample || !sample->valid) return;
    if (!s_inited) orb_imu_cal_init();
    if (!s_cal.calibrated) return;

    sample->ax -= s_cal.ax_off;
    sample->ay -= s_cal.ay_off;
    sample->az -= s_cal.az_off;
    sample->gx -= s_cal.gx_off;
    sample->gy -= s_cal.gy_off;
    sample->gz -= s_cal.gz_off;
}

void orb_imu_cal_collect_begin(orb_imu_cal_collector_t *c)
{
    if (!c) return;
    memset(c, 0, sizeof(*c));
}

void orb_imu_cal_collect_add(orb_imu_cal_collector_t *c, const orb_imu_data_t *sample)
{
    if (!c || !sample || !sample->valid) return;

    const float v[6] = {
        sample->ax, sample->ay, sample->az,
        sample->gx, sample->gy, sample->gz,
    };
    for (int k = 0; k < 6; k++) {
        if (!isfinite(v[k])) return;
    }

    c->count++;
    for (int k = 0; k < 6; k++) {
        if (c->count == 1u) {
            c->mean[k] = (double)v[k];
            c->m2[k]   = 0.0;
            c->vmin[k] = v[k];
            c->vmax[k] = v[k];
        } else {
            double delta  = (double)v[k] - c->mean[k];
            c->mean[k]   += delta / (double)c->count;
            double delta2 = (double)v[k] - c->mean[k];
            c->m2[k]     += delta * delta2;
            if (v[k] < c->vmin[k]) c->vmin[k] = v[k];
            if (v[k] > c->vmax[k]) c->vmax[k] = v[k];
        }
    }
}

orb_imu_cal_err_t orb_imu_cal_evaluate(const orb_imu_cal_collector_t *c,
                                       orb_imu_cal_data_t *out_cal)
{
    if (!c || c->count < ORB_IMU_CAL_MIN_SAMPLES) {
        return ORB_IMU_CAL_ERR_TOO_FEW;
    }

    /* 1. Stillness check (Welford std-dev + peak-to-peak span across all 6 axes) */
    for (int k = 0; k < 3; k++) {
        double var = c->m2[k] / (double)(c->count - 1u);
        float std_g  = (float)sqrt(var > 0.0 ? var : 0.0);
        float span_g = c->vmax[k] - c->vmin[k];
        if (std_g > ORB_IMU_CAL_MAX_ACCEL_STD_G || span_g > ORB_IMU_CAL_MAX_ACCEL_SPAN_G) {
            return ORB_IMU_CAL_ERR_NOT_STILL;
        }
    }
    for (int k = 3; k < 6; k++) {
        double var = c->m2[k] / (double)(c->count - 1u);
        float std_dps  = (float)sqrt(var > 0.0 ? var : 0.0);
        float span_dps = c->vmax[k] - c->vmin[k];
        if (std_dps > ORB_IMU_CAL_MAX_GYRO_STD_DPS || span_dps > ORB_IMU_CAL_MAX_GYRO_SPAN_DPS) {
            return ORB_IMU_CAL_ERR_NOT_STILL;
        }
    }

    /* 2. Face-up orientation check (dominant +Z gravity, |a| ~ 1.0 g) */
    float mx = (float)c->mean[0];
    float my = (float)c->mean[1];
    float mz = (float)c->mean[2];
    float norm = sqrtf(mx * mx + my * my + mz * mz);

    if (mz < ORB_IMU_CAL_MIN_FACEUP_Z_G ||
        fabsf(mx) > ORB_IMU_CAL_MAX_TILT_XY_G ||
        fabsf(my) > ORB_IMU_CAL_MAX_TILT_XY_G ||
        norm < ORB_IMU_CAL_MIN_NORM_G ||
        norm > ORB_IMU_CAL_MAX_NORM_G) {
        return ORB_IMU_CAL_ERR_NOT_FACE_UP;
    }

    /* 3. Compute body-frame offsets so flat face-up reads (0, 0, +1.0 g) and (0, 0, 0) dps */
    float ax_off = mx;
    float ay_off = my;
    float az_off = mz - 1.0f;
    float gx_off = (float)c->mean[3];
    float gy_off = (float)c->mean[4];
    float gz_off = (float)c->mean[5];

    if (!offsets_within_bounds(ax_off, ay_off, az_off, gx_off, gy_off, gz_off)) {
        return ORB_IMU_CAL_ERR_OUT_OF_RANGE;
    }

    if (out_cal) {
        out_cal->calibrated = true;
        out_cal->ax_off     = ax_off;
        out_cal->ay_off     = ay_off;
        out_cal->az_off     = az_off;
        out_cal->gx_off     = gx_off;
        out_cal->gy_off     = gy_off;
        out_cal->gz_off     = gz_off;
    }
    return ORB_IMU_CAL_OK;
}

orb_imu_cal_err_t orb_imu_cal_finish_and_save(const orb_imu_cal_collector_t *c,
                                              orb_imu_cal_data_t *out_cal)
{
    orb_imu_cal_data_t cand;
    orb_imu_cal_err_t err = orb_imu_cal_evaluate(c, &cand);
    if (err != ORB_IMU_CAL_OK) {
        return err;
    }

    imu_cal_blob_t blob;
    memset(&blob, 0, sizeof(blob));
    blob.magic    = ORB_IMU_CAL_MAGIC;
    blob.version  = ORB_IMU_CAL_VERSION;
    blob.reserved = 0u;
    blob.ax_off   = cand.ax_off;
    blob.ay_off   = cand.ay_off;
    blob.az_off   = cand.az_off;
    blob.gx_off   = cand.gx_off;
    blob.gy_off   = cand.gy_off;
    blob.gz_off   = cand.gz_off;
    blob.crc32    = crc32_ieee((const uint8_t *)&blob, offsetof(imu_cal_blob_t, crc32));

    if (orb_platform_kv_set_blob_ex(ORB_IMU_CAL_KV_KEY, &blob, sizeof(blob)) != ORB_KV_OK) {
        return ORB_IMU_CAL_ERR_STORAGE;
    }

    s_cal    = cand;
    s_inited = true;
    if (out_cal) {
        *out_cal = s_cal;
    }
    return ORB_IMU_CAL_OK;
}

bool orb_imu_cal_reset(void)
{
    memset(&s_cal, 0, sizeof(s_cal));
    s_inited = true;

    orb_kv_err_t er = orb_platform_kv_erase_ex(ORB_IMU_CAL_KV_KEY);
    if (er != ORB_KV_OK && er != ORB_KV_NOT_FOUND) {
        return false;
    }
    uint8_t probe[sizeof(imu_cal_blob_t)];
    size_t sz = sizeof(probe);
    return orb_platform_kv_get_blob_ex(ORB_IMU_CAL_KV_KEY, probe, &sz) == ORB_KV_NOT_FOUND;
}

const char *orb_imu_cal_err_text(orb_imu_cal_err_t err)
{
    switch (err) {
        case ORB_IMU_CAL_OK:               return "校准完成";
        case ORB_IMU_CAL_ERR_TOO_FEW:      return "采样不足，请重试";
        case ORB_IMU_CAL_ERR_NOT_STILL:    return "检测到晃动，请平放重试";
        case ORB_IMU_CAL_ERR_NOT_FACE_UP:  return "未面朝上平放，请重试";
        case ORB_IMU_CAL_ERR_OUT_OF_RANGE: return "偏差超限，请平放重试";
        case ORB_IMU_CAL_ERR_STORAGE:      return "保存失败，请重试";
        default:                           return "校准失败，请重试";
    }
}
