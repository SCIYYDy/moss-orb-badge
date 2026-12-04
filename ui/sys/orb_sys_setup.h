#pragma once

#include "orb_platform_ota.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_sys_setup.h
 * @brief First-use boot routing into the Settings app, global OTA progress overlay,
 *        and shared MOSS API Key validation/masking helpers.
 *
 * Boot state machine:
 *   1. No stored Wi-Fi credentials -> Enter Settings app (onboarding) on Wi-Fi / BLE Provisioning.
 *   2. Wi-Fi configured, no API Key -> Enter Settings app (onboarding) on API Key -> Scan QR
 *      (`http://<ip>/setup?token=<one-time>`).
 *   3. Wi-Fi + API Key ready        -> Stay on Home.
 *
 * NOTE: PWR long-press is reserved for Task B (deep sleep); Settings is the 6th app in Home.
 */

/** Push latest `/setup?token=<once>` URL from orb_web / sim_web (LVGL thread). */
void orb_sys_set_setup_url(const char *url);

/** Read latest `/setup?token=<once>` URL (or empty string if unavailable). */
void orb_sys_get_setup_url(char *out, size_t out_sz);

/**
 * Evaluate boot state and route first-use devices directly into Settings on the
 * missing step (Wi-Fi BLE prov or API Key Scan QR). Call on LVGL thread after `orb_ui_init()`.
 */
void orb_sys_boot_evaluate(void);

/** Notify UI on LVGL thread that MOSS API Key was validated & saved via `/setup`. */
void orb_sys_setup_notify_key_saved(const char *masked_key);

/** Notify UI on LVGL thread that MOSS API Key validation via `/setup` failed. */
void orb_sys_setup_notify_key_failed(const char *reason);

/** Display/update global OTA progress / ready-reboot / error overlay (LVGL thread). */
void orb_sys_setup_show_ota(const orb_ota_status_t *status);

/** Dismiss the global OTA overlay (`force=false` ignores dismiss while Flash write is active). */
void orb_sys_setup_hide(bool force);

/** True while a top-layer modal (`orb_sys_prov` or OTA overlay) covers `lv_layer_top()`. */
bool orb_sys_is_overlay_active(void);

/** True when exiting to Home via PWR should be blocked (active onboarding or OTA flash write). */
bool orb_sys_is_home_blocked(void);

/** Periodic tick invoked by `ui/orb_app.c` (`orb_ui_tick()`) to advance onboarding transitions. */
void orb_sys_tick(uint32_t now_ms);

/* ---- Shared MOSS API Key Helpers (used by orb_web, sim_web, and Settings) ---- */

/**
 * Format an API Key showing ONLY the last 4 characters (e.g. `****9f2a`).
 * Keys shorter than 5 chars yield `****`; empty keys yield `""`.
 */
void orb_setup_mask_api_key(const char *api_key, char *out, size_t out_sz);

/**
 * Validate a candidate MOSS API Key against the non-billing endpoint `GET /v1/models`.
 * Returns `ORB_NET_OK` on HTTP 200 with valid JSON payload; otherwise negative error code
 * and populates `err_buf` with a user-facing reason.
 */
int orb_setup_validate_api_key(const char *api_key,
                               int *out_http_status,
                               int *out_models_count,
                               char *err_buf,
                               size_t err_sz);

#ifdef __cplusplus
}
#endif
