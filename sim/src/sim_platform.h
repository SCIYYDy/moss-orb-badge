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

/** Toggle simulated face-up / face-down flip. */
void sim_platform_trigger_flip(void);

/** Step simulated IMU physics/decay by dt_ms. */
void sim_platform_tick(uint32_t dt_ms);

#ifdef __cplusplus
}
#endif
