#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_sys_prov.h
 * @brief Minimal BLE Wi-Fi provisioning & network status system overlay page.
 *
 * Lives outside the 5-app Home carousel (rendered on lv_layer_top()).
 * - While provisioning: displays official ESP BLE Provisioning QR code + short caption.
 * - Once connected: displays Wi-Fi SSID and IP address.
 * - Dismissed via global right-swipe gesture or orb_sys_prov_hide() (no back button).
 */

/** Show the provisioning / network status system overlay. Must be called on LVGL thread. */
void orb_sys_prov_show(bool start_ble_prov);

/** Hide and destroy the system overlay if visible. Must be called on LVGL thread. */
void orb_sys_prov_hide(void);

/** Returns true if the system overlay is currently shown. */
bool orb_sys_prov_is_visible(void);

/** Force an immediate UI refresh from orb_net_get_status() / orb_net_get_prov_info(). */
void orb_sys_prov_refresh(void);

#ifdef __cplusplus
}
#endif
