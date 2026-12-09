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
 * Default policy (screen-off timeout and user brightness configurable via Settings):
 *   - Screen-off : 30 / 60 / 300 s, or 0 = never (default 60 s, KV "pwr_off_s")
 *   - Dimming    : fixed 30 s before screen-off (skipped when 0 or <= 30 s), 30% of user brightness
 *   - Brightness : 20..100% (default 80%, KV "pwr_bright"); dim & night scale proportionally
 *   - Face-down  : immediate screen off (also disconnects active MOSS session)
 *   - Flip-up / tap / pickup IMU : wake; first touch only wakes (never clicks app)
 *   - Frame hold : stays awake w/ 2.5 min smooth 1-4 px shift, 22:00-07:00 35% proportional
 *                  night cap (only when SNTP wall clock is valid), and 4 h continuous-on
 *                  without interaction auto screen-off (unaffected by user screen-off setting)
 *   - PWR 3 s    : shutdown / deep sleep via platform hook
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
    ORB_POWER_HOLD_DIAG      = (1u << 5),
    ORB_POWER_HOLD_IMU_CAL   = (1u << 6),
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

#define ORB_POWER_KV_SCREEN_OFF_S        "pwr_off_s"
#define ORB_POWER_KV_BRIGHTNESS          "pwr_bright"

#define ORB_POWER_DEFAULT_SCREEN_OFF_S   60u       /* Valid: 30, 60, 300, 0 (never) */
#define ORB_POWER_DIM_LEAD_S             30u       /* Dim fixed at 30 s before screen-off */
#define ORB_POWER_DEFAULT_BRIGHTNESS     80u       /* Default user brightness (20..100%) */
#define ORB_POWER_BRIGHT_MIN             20u
#define ORB_POWER_BRIGHT_MAX             100u
#define ORB_POWER_BRIGHT_FLOOR           5u        /* Minimum scaled dim/night brightness */
/* Aliases used by the Settings app (ui/apps/orb_app_settings.c) */
#define ORB_POWER_SCREEN_OFF_DEFAULT_S   ORB_POWER_DEFAULT_SCREEN_OFF_S
#define ORB_POWER_BRIGHTNESS_DEFAULT     ORB_POWER_DEFAULT_BRIGHTNESS
#define ORB_POWER_BRIGHTNESS_MIN         ORB_POWER_BRIGHT_MIN
#define ORB_POWER_BRIGHTNESS_MAX         ORB_POWER_BRIGHT_MAX

#define ORB_POWER_FRAME_MAX_ON_MS        14400000u /* 4 h continuous on -> screen off */
#define ORB_POWER_BURNIN_STEP_MS         150000u   /* 2.5 min pixel-shift cadence */
#define ORB_POWER_BURNIN_TRANS_MS        4000u     /* 4 s smooth glide */
#define ORB_POWER_NIGHT_SCALE_PCT        35u       /* 22:00-07:00 proportional scale (SNTP valid) */
#define ORB_POWER_DIM_SCALE_PCT          30u       /* Pre-sleep dim proportional scale */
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

/** User-configurable settings (persisted in KV "pwr_off_s" and "pwr_bright"). */

/** Get auto screen-off timeout in seconds (30, 60, 300, or 0 = never; default 60). */
uint32_t orb_power_get_screen_off_s(void);

/**
 * Set auto screen-off timeout in seconds (30, 60, 300, or 0 = never).
 * Takes effect immediately and persists to KV key "pwr_off_s".
 * Dimming occurs 30 s before screen-off (skipped when s == 0 or s <= 30).
 */
void orb_power_set_screen_off_s(uint32_t s);

/** Get user brightness setting in [20..100] (default 80). */
uint8_t orb_power_get_brightness(void);

/**
 * Set user brightness in [20..100].
 * Takes effect immediately, persists to KV key "pwr_bright", and scales
 * dim (30%) and nighttime Frame (35%) brightness proportionally.
 */
void orb_power_set_brightness(uint8_t pct);

/** State & telemetry queries. */
orb_power_state_t orb_power_get_state(void);
bool              orb_power_is_sleeping(void);
uint32_t          orb_power_get_state_epoch(void);
uint8_t           orb_power_get_applied_brightness(void);
uint32_t          orb_power_get_idle_ms(void);

/**
 * Mark a physical button gesture as wake-only so its remaining events
 * (PRESS / SHORT_CLICK / RELEASE) are swallowed until the key is released.
 * Used by firmware HAL when hardware wake occurred while a key is still held.
 */
void orb_power_swallow_button_until_release(orb_btn_id_t id);

/** Burn-in protection offsets: smooth float [-4, +4] for Frame, integer [-2, +2] for static UI. */
void orb_power_get_frame_shift(float *out_dx, float *out_dy);
void orb_power_get_ui_shift(int32_t *out_dx, int32_t *out_dy);

/** Cached battery status (polled every 2 s via orb_platform_power_read). */
bool orb_power_get_battery(orb_power_status_t *out);
void orb_power_refresh_battery(void);

#ifdef __cplusplus
}
#endif
