#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*sim_power_step_fn_t)(uint32_t ms);

/** Register simulator platform power hooks with ui/orb_power. */
void sim_power_cli_init(void);

/** Handle headless script power commands (fast_forward, power_battery, power_time, etc.). */
bool sim_power_cli_handle_script(const char *cmd, const char *line, sim_power_step_fn_t step_fn);

/** Handle interactive SDL2 power hotkeys (T=10x time, L=battery cycle, K=night toggle, U=pickup). */
bool sim_power_cli_handle_key(int sdl_sym);

#ifdef __cplusplus
}
#endif
