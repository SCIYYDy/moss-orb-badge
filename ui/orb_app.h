#pragma once

#include "lvgl.h"
#include "orb_platform.h"
#include "orb_orb_art.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_app.h
 * @brief Application registry, lifecycle contract, and shared IMU gesture state.
 */

#define ORB_MAX_APPS 8

/** Filtered IMU state available to every app inside on_tick(). */
typedef struct {
    orb_imu_data_t raw;
    float          tilt_x;    /**< Clamped [-1.0, +1.0], +1 = tilted right */
    float          tilt_y;    /**< Clamped [-1.0, +1.0], +1 = tilted down */
    bool           face_down; /**< Hysteresis: enter az < -0.70g (>=350ms), exit az > -0.25g (>=200ms) */
    bool           shaken;    /**< One-frame pulse on shake detection */
    bool           flipped;   /**< One-frame pulse on face-up <-> face-down flip */
} orb_imu_state_t;

/** Descriptor for a registered moss-orb-badge application. */
typedef struct {
    const char  *id;               /**< Stable ASCII slug, e.g. "moss" */
    const char  *name;             /**< Display title on Home carousel (UTF-8) */
    const char  *hint;             /**< Optional subtitle/hint on Home carousel */
    orb_art_id_t art_id;           /**< Pre-rendered orb art ID */
    uint32_t     accent_primary;   /**< Primary signature hex color */
    uint32_t     accent_secondary; /**< Secondary accent hex color */
    bool         show_moss_eyes;   /**< Enable live blinking eyes overlay on Home orb */

    /** Build app UI inside `parent` (466x466 pure black container). No back buttons! */
    void (*on_enter)(lv_obj_t *parent);

    /** Clean up any timers, allocations, or hardware states before container destruction. */
    void (*on_exit)(void);

    /** Periodic update (~30-60Hz) while this app is active. */
    void (*on_tick)(uint32_t dt_ms, const orb_imu_state_t *imu);

    /** Optional button handler for non-PWR buttons (e.g., BOOT). PWR is reserved for Home. */
    void (*on_button)(const orb_btn_event_t *evt);
} orb_app_desc_t;

/** Register an app before orb_ui_init() completes. Returns false if full. */
bool orb_app_register(const orb_app_desc_t *desc);

/** Query number of registered apps. */
uint32_t orb_app_count(void);

/** Get registered app descriptor by index, or NULL if out of range. */
const orb_app_desc_t *orb_app_get(uint32_t index);

/** Read latest filtered IMU gesture state. */
const orb_imu_state_t *orb_app_get_imu_state(void);

/**
 * Temporarily enable or disable the global right-swipe back gesture for the
 * active app (e.g. while drawing ribbon strokes or swiping on summary pages).
 * The physical PWR key remains active at all times.
 * Automatically reset to `true` when entering or exiting an app.
 */
void orb_app_set_back_gesture_enabled(bool enabled);

/** Query whether the global right-swipe back gesture is currently enabled. */
bool orb_app_is_back_gesture_enabled(void);

/** Diagnostic toggle to enable/disable 60 Hz IMU polling in the LVGL tick (A/B stutter test). */
void orb_ui_set_imu_poll_enabled(bool enabled);

/** Query IMU polling state and execution latency stats in microseconds. */
void orb_ui_get_imu_poll_stats(bool *enabled, uint32_t *calls, uint32_t *avg_us,
                               uint32_t *max_us, bool reset);

#ifdef __cplusplus
}
#endif
