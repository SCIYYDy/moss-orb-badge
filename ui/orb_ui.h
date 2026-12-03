#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_ui.h
 * @brief Top-level entry point for the platform-independent moss-orb-badge UI.
 */

/**
 * Initialize design system, cached orb art, app framework, 5 built-in apps,
 * and display the circular Home carousel on the active LVGL display.
 * Must be called with LVGL lock held after LVGL display + touch indev exist.
 */
bool orb_ui_init(void);

/**
 * Periodic UI tick (button polling, IMU sampling, gesture tracking, active app tick).
 * Automatically driven by an internal LVGL timer (16ms), so platforms only need to
 * run lv_timer_handler() — calling orb_ui_tick() directly is optional.
 */
void orb_ui_tick(void);

/** Programmatically return to Home from any app (same behavior as PWR key). */
void orb_ui_go_home(bool animated);

/** Programmatically enter an app by index (0..count-1). */
bool orb_ui_enter_app(uint32_t index, bool animated);

/** Return current active app index, or -1 if currently on Home. */
int32_t orb_ui_active_app_index(void);

/** Return currently focused launcher index (0..count-1). */
uint32_t orb_ui_focused_index(void);

#ifdef __cplusplus
}
#endif
