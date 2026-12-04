#pragma once

#include "lvgl.h"
#include "orb_app.h"
#include "orb_platform.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_power.h
 * @brief Global idle power management, AMOLED burn-in protection, wake-locks,
 *        and cached battery status for moss-orb-badge.
 *
 * Default policy (fixed, no settings UI):
 *   - 30 s idle  -> dim brightness to 30%
 *   - 60 s idle  -> screen off (AMOLED off + LVGL paused + low power)
 *   - Face-down  -> immediate screen off (also disconnects active MOSS session)
 *   - Flip-up / tap / pickup IMU -> wake; first touch only wakes (never clicks app)
 *   - Frame hold -> stays awake with 2.5 min smooth 1-4 px shift, 22:00-07:00
 *                   35% night cap (only when SNTP wall clock is valid), and
 *                   4 h continuous-on without interaction auto screen-off
 *   - PWR 3 s    -> shutdown / deep sleep via platform hook
 */

typedef enum {
    ORB_POWER_STATE_ACTIVE = 0,
    ORB_POWER_STATE_DIM    = 1,
    ORB_POWER_STATE_SLEEP  = 2,
    ORB_POWER_STATE_OFF    = 3,
} orb_power_state_t;

typedef enum {
    ORB_POWER_HOLD_FRAME     = (1u << 0),
    ORB_POWER_HOLD_MOSS      = (1u << 1),
    ORB_POWER_HOLD_MEETING   = (1u << 2),
    ORB_POWER_HOLD_HOURGLASS = (1u << 3),
    ORB_POWER_HOLD_SNAKE     = (1u << 4),
} orb_power_hold_reason_t;

typedef enum {
    ORB_POWER_ACT_NONE = 0,
    ORB_POWER_ACT_TOUCH,
    ORB_POWER_ACT_BUTTON,
    ORB_POWER_ACT_IMU_MOTION,
    ORB_POWER_ACT_FLIP_UP,
    ORB_POWER_ACT_APP,
} orb_power_activity_t;

typedef struct {
    void (*on_screen_off)(bool due_to_facedown);
    void (*on_screen_on)(orb_power_activity_t wake_reason);
    void (*on_power_off)(void);
} orb_power_platform_ops_t;

typedef void (*orb_power_sleep_cb_t)(void *user_ctx);

#define ORB_POWER_DIM_TIMEOUT_MS         30000u    /* 30 s -> 30% brightness */
#define ORB_POWER_SLEEP_TIMEOUT_MS       60000u    /* 60 s -> screen off */
#define ORB_POWER_FRAME_MAX_ON_MS        14400000u /* 4 h continuous on -> screen off */
#define ORB_POWER_BURNIN_STEP_MS         150000u   /* 2.5 min pixel-shift cadence */
#define ORB_POWER_BURNIN_TRANS_MS        4000u     /* 4 s smooth glide */
#define ORB_POWER_BRIGHT_NORMAL          100u
#define ORB_POWER_BRIGHT_NIGHT           35u       /* 22:00-07:00 after SNTP sync */
#define ORB_POWER_BRIGHT_DIM             30u
#define ORB_POWER_LOW_BATT_PERCENT       15

/** Register platform hardware/simulator sleep & power-off hooks. */
void orb_power_set_platform_ops(const orb_power_platform_ops_t *ops);

/** Initialize power manager and top-layer wake shield (call once in orb_ui_init). */
void orb_power_init(lv_obj_t *root_scr);

/** Declare or release an application stay-awake hold. */
void orb_power_hold(orb_power_hold_reason_t reason, bool hold);

/** Query bitmask of currently active stay-awake holds. */
uint32_t orb_power_get_holds(void);

/** Register/unregister a listener invoked immediately before screen-off. */
bool orb_power_register_sleep_cb(orb_power_sleep_cb_t cb, void *user_ctx);
void orb_power_unregister_sleep_cb(orb_power_sleep_cb_t cb);

/** Reset idle timer (wakes from DIM back to ACTIVE; does not wake SLEEP). */
void orb_power_notify_activity(orb_power_activity_t source);

/** Wake from SLEEP state (invoked by input hooks or HAL wake resume). */
void orb_power_wake(orb_power_activity_t source);

/** Enter SLEEP state immediately (e.g., face-down). */
void orb_power_sleep_now(bool due_to_facedown);

/** Trigger PWR 3s power-off / deep-sleep sequence. */
void orb_power_request_power_off(void);

/**
 * Input & periodic hooks called from ui/orb_app.c.
 *
 * orb_power_on_pointer() returns true if the pointer event may propagate to UI,
 * or false if it was consumed for wake-up (first touch after sleep).
 * orb_power_on_button() returns true if the button event may propagate to UI,
 * or false if consumed for wake-up or power-off.
 */
bool orb_power_on_pointer(bool pressed, lv_indev_t *indev, uint32_t now_ms);
bool orb_power_on_button(const orb_btn_event_t *evt, uint32_t now_ms);
void orb_power_on_imu(const orb_imu_state_t *imu, uint32_t now_ms);
void orb_power_tick(uint32_t now_ms);

/** State & telemetry queries. */
orb_power_state_t orb_power_get_state(void);
bool              orb_power_is_sleeping(void);
uint8_t           orb_power_get_brightness(void);
uint32_t          orb_power_get_idle_ms(void);

/** Burn-in protection offsets: smooth float [-4, +4] for Frame, integer [-2, +2] for static UI. */
void orb_power_get_frame_shift(float *out_dx, float *out_dy);
void orb_power_get_ui_shift(int32_t *out_dx, int32_t *out_dy);

/** Cached battery status (polled every 2 s via orb_platform_power_read). */
bool orb_power_get_battery(orb_power_status_t *out);
void orb_power_refresh_battery(void);

#ifdef __cplusplus
}
#endif
