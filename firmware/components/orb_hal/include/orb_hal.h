#pragma once

#include "esp_err.h"
#include "orb_platform.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_hal.h
 * @brief Board-level Hardware Abstraction Layer for Waveshare ESP32-S3-Touch-AMOLED-1.75C.
 *
 * Pinout & Bus Reference:
 *   - BSP `waveshare/esp32_s3_touch_amoled_1_75c` ^3.0.0 (`include/bsp/esp32_s3_touch_amoled_1_75c.h`):
 *     * Shared I2C1: SCL=GPIO14, SDA=GPIO15 (CST9217 touch, ES8311, ES7210, QMI8658, AXP2101)
 *     * QSPI CO5300 AMOLED 466x466: CS=GPIO12, PCLK=GPIO38, D0..D3=GPIO4..7, RST=GPIO1
 *     * Touch CST9217: RST=GPIO2, INT=GPIO11
 *     * I2S1 Audio: MCLK=GPIO16, SCLK=GPIO9, LCLK=GPIO45, DOUT=GPIO8, DSIN=GPIO10, PA=GPIO46
 *   - Board schematic / Waveshare examples:
 *     * QMI8658 IMU: I2C addr 0x6B (`QMI8658_ADDRESS_HIGH`, per `04_Immersive_block`), INT1=GPIO21
 *     * AXP2101 PMIC: I2C addr 0x34, Chip ID 0x4A (per `01_AXP2101/main/axp2101_registers.h`)
 *     * PWR key: GPIO3 (active-high, TODO: verify on real board vs AXP2101 PWRON IRQ)
 *     * BOOT key: GPIO0 (active-low with pull-up, per `04_Immersive_block`)
 *     * No microSD slot, no external hardware RTC.
 */

/* Board GPIOs not exposed by BSP 3.0.0 */
#define ORB_GPIO_BTN_PWR     3   /**< PWR key input (active-high; TODO: verify on hardware) */
#define ORB_GPIO_BTN_BOOT    0   /**< BOOT key input (active-low with pull-up) */
#define ORB_GPIO_IMU_INT1    21  /**< QMI8658 INT1 interrupt pin */

/** Initialize all board peripherals (NVS, display+touch, IMU, PMIC, buttons, audio). */
esp_err_t orb_hal_init(void);

/* ---- Display & Touch (BSP CO5300 + CST9217 + esp_lv_adapter) ---- */
typedef void (*orb_hal_touch_wake_isr_cb_t)(void *arg);

esp_err_t orb_hal_display_init(void);
bool      orb_hal_display_lock(uint32_t timeout_ms);
void      orb_hal_display_unlock(void);
esp_err_t orb_hal_display_set_brightness(uint8_t percent);
esp_err_t orb_hal_display_pause_lvgl(int32_t timeout_ms);
esp_err_t orb_hal_display_resume_lvgl(void);
esp_err_t orb_hal_display_panel_sleep(bool sleep, bool deep_standby);
esp_err_t orb_hal_display_set_sleep(bool sleep, bool deep_standby);
esp_err_t orb_hal_display_arm_touch_wake(bool enable, orb_hal_touch_wake_isr_cb_t cb, void *arg);
void      orb_hal_display_touch_notify(void);

/* ---- IMU (QMI8658 over shared BSP I2C) ---- */
esp_err_t orb_hal_imu_init(void);
bool      orb_hal_imu_read(orb_imu_data_t *out);
void      orb_hal_imu_set_diag(bool enable);
bool      orb_hal_imu_is_diag(void);
esp_err_t orb_hal_imu_set_low_power_wom(bool enable);
bool      orb_hal_imu_clear_wom_status(void);
esp_err_t orb_hal_imu_power_down(void);

/* ---- Power / PMIC (AXP2101 over shared BSP I2C) & ESP32-S3 PM ---- */
esp_err_t orb_hal_power_init(void);
bool      orb_hal_power_read(orb_power_status_t *out);
esp_err_t orb_hal_power_configure_pm(void);
void      orb_hal_power_apply_wifi_ps(bool screen_off);
void      orb_hal_power_request_screen_off(bool due_to_facedown);
void      orb_hal_power_notify_screen_on(void);
void      orb_hal_power_request_power_off(void);
void      orb_hal_power_service_sleep_wait(void);

/* ---- Buttons (GPIO3 PWR + GPIO0 BOOT) ---- */
esp_err_t orb_hal_buttons_init(void);
bool      orb_hal_buttons_poll(orb_btn_event_t *out);
bool      orb_hal_buttons_pwr_is_pressed(void);
bool      orb_hal_buttons_sync_wake_pwr(void);

/* ---- Audio (ES8311 speaker PA=GPIO46 + ES7210 dual-mic + MIC3 AEC ref) ---- */
esp_err_t orb_hal_audio_init(void);
esp_err_t orb_hal_audio_play_tone(uint32_t freq_hz, uint32_t duration_ms);
esp_err_t orb_hal_audio_read_mic(void *dst, size_t bytes, size_t *bytes_read);
void      orb_hal_audio_force_pa_off(void);

/* Optional serial CLI handler for non-audio bring-up commands (e.g. "mem", "tls_probe") */
typedef void (*orb_hal_cli_cb_t)(const char *line);
void      orb_hal_audio_set_cli_cb(orb_hal_cli_cb_t cb);

#ifdef __cplusplus
}
#endif
