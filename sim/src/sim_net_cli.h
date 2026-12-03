#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file sim_net_cli.h
 * @brief Simulator-only key & headless script hooks for Task F (provisioning UI).
 *
 * Added interactive key:
 *   - 'N' : Toggle BLE provisioning / network status system overlay.
 *
 * Added headless script commands:
 *   - `net_prov`                    : Show BLE provisioning QR overlay.
 *   - `net_connecting <ssid>`       : Switch overlay to connecting state.
 *   - `net_connected <ssid> <ip>`   : Switch overlay to connected state (SSID + IP).
 *   - `net_hide`                    : Dismiss provisioning overlay.
 */

/** Handle a headless script line. Returns true if consumed. */
bool sim_net_cli_handle_script(const char *cmd, const char *line);

/** Handle an interactive SDL keycode (e.g. 'n'). Returns true if consumed. */
bool sim_net_cli_handle_key(int sdl_sym);

#ifdef __cplusplus
}
#endif
