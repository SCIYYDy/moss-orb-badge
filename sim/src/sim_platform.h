#pragma once

#include "orb_platform.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize simulator platform layer. If headless=true, uses virtual clock only. */
void sim_platform_init(bool headless);

/** Release SDL audio / platform resources cleanly on exit. */
void sim_platform_shutdown(void);

/** Advance virtual clock by dt_ms (used in headless script mode). */
void sim_platform_advance_ms(uint32_t dt_ms);

/** Push a button event from SDL2 keyboard or headless script. */
void sim_platform_push_btn(orb_btn_id_t id, orb_btn_event_type_t type);

/** Set simulated IMU tilt inputs (-1..+1). */
void sim_platform_set_tilt(float tx, float ty);

/** Trigger a simulated shake impulse (lasts ~140ms). */
void sim_platform_trigger_shake(void);

/** Trigger a gentle pick-up IMU impulse (~0.45g, wakes without dizzy shake). */
void sim_platform_trigger_pickup(void);

/** Toggle simulated face-up / face-down flip. */
void sim_platform_trigger_flip(void);

/** Step simulated IMU physics/decay by dt_ms. */
void sim_platform_tick(uint32_t dt_ms);

/** Simulated display brightness (0..100) and screen-off state. */
uint8_t sim_platform_get_brightness(void);
bool    sim_platform_is_screen_off(void);
void    sim_platform_set_screen_off(bool off);
bool    sim_platform_consume_display_dirty(void);

/** Simulated AXP2101 battery & SNTP wall-clock overrides. */
void sim_platform_set_battery(int percent, bool charging, bool usb_present);
void sim_platform_set_wall_time(int hour, int minute, bool valid);
void sim_platform_clear_wall_time_override(void);

/** Interactive time scale multiplier (1 = realtime, e.g. 10 = 10x fast-forward). */
void     sim_platform_set_time_scale(uint32_t scale);
uint32_t sim_platform_get_time_scale(void);

#ifdef __cplusplus
}
#endif
