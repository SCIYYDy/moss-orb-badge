#pragma once

#include "orb_platform_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file sim_net.h
 * @brief Simulator-only test hooks for Wi-Fi / BLE provisioning UI states.
 */

/** Override simulated Wi-Fi status (used by interactive/headless screenshot scripts). */
void sim_net_set_mock_state(orb_net_wifi_state_t state, const char *ssid, const char *ip);

#ifdef __cplusplus
}
#endif
