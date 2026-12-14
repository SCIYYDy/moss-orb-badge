#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_settings.h
 * @brief Internal coordination API between the Settings app (`ui/apps/orb_app_settings.c`)
 *        and the system onboarding / OTA coordinator (`ui/sys/orb_sys_setup.c`).
 */

typedef enum {
    ORB_SETTINGS_PAGE_LIST = 0,
    ORB_SETTINGS_PAGE_WIFI,
    ORB_SETTINGS_PAGE_API_KEY,
    ORB_SETTINGS_PAGE_API_KEY_QR,
    ORB_SETTINGS_PAGE_API_KEY_ERASE,
    ORB_SETTINGS_PAGE_SCREEN_OFF,
    ORB_SETTINGS_PAGE_BRIGHTNESS,
    ORB_SETTINGS_PAGE_VOLUME,
    ORB_SETTINGS_PAGE_SOUND,
    ORB_SETTINGS_PAGE_IMU_CAL,
    ORB_SETTINGS_PAGE_OTA,
    ORB_SETTINGS_PAGE_OTA_ONLINE,
    ORB_SETTINGS_PAGE_OTA_UPLOAD_QR,
    ORB_SETTINGS_PAGE_FACTORY_RESET,
} orb_settings_page_t;

/**
 * Enter the Settings app in first-use onboarding mode and land directly on the
 * required setup step:
 *   - `need_wifi == true`  -> opens Wi-Fi + BLE Provisioning QR
 *   - `need_wifi == false` -> opens API Key -> Scan QR (/setup?token=<once>)
 */
void orb_settings_enter_for_onboarding(bool need_wifi);

/** Query whether Settings is currently gating exit for first-use onboarding. */
bool orb_settings_is_onboarding(void);

/** Clear onboarding gate and return smoothly to Home. */
void orb_settings_finish_onboarding(void);

/** Switch the active page inside Settings (if Settings app is active). */
void orb_settings_open_page(orb_settings_page_t page);

/** Scroll the main Settings list vertically (for programmatic testing / capture). */
void orb_settings_scroll_list_to(int32_t y_px);

/** Notify Settings UI that `/setup?token=...` URL changed (called on LVGL thread). */
void orb_settings_on_setup_url_changed(const char *url);

/**
 * Notify Settings UI of real-time `/api/setup/key` validation result on LVGL thread.
 * When `ok == true`, `detail` is the masked key (`****xxxx`).
 * When `ok == false`, `detail` is the human-readable failure reason.
 */
void orb_settings_on_key_result(bool ok, const char *detail);

/** Query currently displayed page inside Settings (returns LIST when inactive). */
orb_settings_page_t orb_settings_current_page(void);

typedef struct {
    bool     ok;
    bool     api_key_ok;
    bool     wifi_ok;
    bool     media_ok;
    bool     notes_ok;
    bool     ota_ok;
    bool     kv_ok;
    uint32_t failed_mask;
    char     error_summary[96];
} orb_factory_reset_result_t;

/**
 * Execute factory reset with meeting persistence write barrier, module-exported
 * cleanup APIs, and full error aggregation. Does NOT trigger reboot itself; the
 * caller inspects `ok` before showing reset confirmation or requesting reboot.
 */
bool orb_settings_execute_factory_reset(orb_factory_reset_result_t *out_result);

#ifdef __cplusplus
}
#endif
