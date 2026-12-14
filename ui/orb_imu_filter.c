#include "orb_imu_filter.h"
#include <math.h>
#include <string.h>

static float clamp_unit(float v)
{
    if (v < -1.0f) return -1.0f;
    if (v >  1.0f) return  1.0f;
    return v;
}

static float apply_deadzone(float v, float dz)
{
    if (fabsf(v) < dz) return 0.0f;
    return v;
}

void orb_imu_filter_reset(orb_imu_filter_t *f, orb_imu_state_t *out)
{
    if (f) {
        memset(f, 0, sizeof(*f));
    }
    if (out) {
        memset(out, 0, sizeof(*out));
    }
}

void orb_imu_filter_step(orb_imu_filter_t *f,
                         const orb_imu_data_t *sample,
                         uint32_t now_ms,
                         orb_imu_state_t *out)
{
    if (!f || !out) return;

    out->shaken  = false;
    out->flipped = false;

    if (!sample || !sample->valid) {
        out->raw.valid = false;
        return;
    }

    out->raw = *sample;

    /* 1. Smooth tilt [-1, +1] with small rest deadzone */
    float tx = apply_deadzone(clamp_unit(sample->ax), ORB_IMU_TILT_DEADZONE_G);
    float ty = apply_deadzone(clamp_unit(sample->ay), ORB_IMU_TILT_DEADZONE_G);
    if (!f->initialized) {
        out->tilt_x    = tx;
        out->tilt_y    = ty;
        out->face_down = (sample->az < ORB_IMU_FACEDOWN_ENTER_Z);
        f->initialized    = true;
        f->last_sample_ms = now_ms;
        return;
    }

    out->tilt_x = out->tilt_x * (1.0f - ORB_IMU_TILT_LPF_ALPHA) + tx * ORB_IMU_TILT_LPF_ALPHA;
    out->tilt_y = out->tilt_y * (1.0f - ORB_IMU_TILT_LPF_ALPHA) + ty * ORB_IMU_TILT_LPF_ALPHA;
    if (fabsf(out->tilt_x) < 0.01f && tx == 0.0f) out->tilt_x = 0.0f;
    if (fabsf(out->tilt_y) < 0.01f && ty == 0.0f) out->tilt_y = 0.0f;

    uint32_t dt_ms = (now_ms >= f->last_sample_ms) ? (now_ms - f->last_sample_ms) : 16u;
    if (dt_ms == 0u) dt_ms = 1u;
    if (dt_ms > 200u) dt_ms = 200u;
    f->last_sample_ms = now_ms;

    /* 2. Face-down detection with wide hysteresis (-0.70g enter / -0.25g exit) & hold duration */
    bool flip_ready = (f->last_flip_ms == 0u) || ((now_ms - f->last_flip_ms) >= ORB_IMU_FLIP_COOLDOWN_MS);
    if (!out->face_down) {
        if (sample->az < ORB_IMU_FACEDOWN_ENTER_Z) {
            f->facedown_enter_ms += dt_ms;
            if (f->facedown_enter_ms >= ORB_IMU_FACEDOWN_ENTER_MS && flip_ready) {
                out->face_down       = true;
                out->flipped         = true;
                f->facedown_enter_ms = 0u;
                f->facedown_exit_ms  = 0u;
                f->last_flip_ms      = now_ms;
            }
        } else {
            f->facedown_enter_ms = 0u;
        }
    } else {
        if (sample->az > ORB_IMU_FACEDOWN_EXIT_Z) {
            f->facedown_exit_ms += dt_ms;
            if (f->facedown_exit_ms >= ORB_IMU_FACEDOWN_EXIT_MS && flip_ready) {
                out->face_down       = false;
                out->flipped         = true;
                f->facedown_enter_ms = 0u;
                f->facedown_exit_ms  = 0u;
                f->last_flip_ms      = now_ms;
            }
        } else {
            f->facedown_exit_ms = 0u;
        }
    }

    /* 3. Dual-path shake detection (rejects rest, gentle pickup, single bumps, and 180-deg flips) */
    float mag = sqrtf(sample->ax * sample->ax +
                      sample->ay * sample->ay +
                      sample->az * sample->az);

    /* Path A: sustained linear high-g (or near-freefall) acceleration */
    if (mag > ORB_IMU_SHAKE_MAG_HIGH_G || mag < ORB_IMU_SHAKE_MAG_LOW_G) {
        f->shake_lin_ms            += dt_ms;
        f->shake_lin_win_remain_ms  = ORB_IMU_SHAKE_LIN_WINDOW_MS;
    } else if (f->shake_lin_win_remain_ms > dt_ms) {
        f->shake_lin_win_remain_ms -= dt_ms;
    } else {
        f->shake_lin_win_remain_ms  = 0u;
        f->shake_lin_ms             = 0u;
    }

    /* Path B: oscillatory wrist shake (>=2 back-and-forth gyro sign reversals on same axis) */
    if (f->gyro_rev_count > 0u && (now_ms - f->gyro_win_start_ms) > ORB_IMU_SHAKE_GYRO_WINDOW_MS) {
        f->gyro_rev_count = 0u;
        f->gyro_last_sign[0] = f->gyro_last_sign[1] = f->gyro_last_sign[2] = 0;
    }

    const float g_axes[3] = { sample->gx, sample->gy, sample->gz };
    for (int k = 0; k < 3; k++) {
        if (f->gyro_last_sign[k] != 0 &&
            (now_ms - f->gyro_last_peak_ms[k]) > ORB_IMU_SHAKE_GYRO_WINDOW_MS) {
            f->gyro_last_sign[k] = 0;
        }
        int8_t cur_sign = 0;
        if (g_axes[k] >= ORB_IMU_SHAKE_GYRO_THRESH_DPS) {
            cur_sign = 1;
        } else if (g_axes[k] <= -ORB_IMU_SHAKE_GYRO_THRESH_DPS) {
            cur_sign = -1;
        }
        if (cur_sign != 0) {
            if (f->gyro_last_sign[k] == -cur_sign) {
                if (f->gyro_rev_count == 0u) {
                    f->gyro_win_start_ms = now_ms;
                }
                f->gyro_rev_count++;
            }
            f->gyro_last_sign[k]    = cur_sign;
            f->gyro_last_peak_ms[k] = now_ms;
        }
    }

    bool shake_ready = (f->last_shake_ms == 0u) ||
                       ((now_ms - f->last_shake_ms) >= ORB_IMU_SHAKE_COOLDOWN_MS);
    if ((f->shake_lin_ms >= ORB_IMU_SHAKE_LIN_HOLD_MS ||
         f->gyro_rev_count >= ORB_IMU_SHAKE_GYRO_MIN_REVS) &&
        shake_ready) {
        out->shaken                = true;
        f->last_shake_ms           = now_ms;
        f->shake_lin_ms            = 0u;
        f->shake_lin_win_remain_ms = 0u;
        f->gyro_rev_count          = 0u;
        f->gyro_last_sign[0] = f->gyro_last_sign[1] = f->gyro_last_sign[2] = 0;
    }
}
