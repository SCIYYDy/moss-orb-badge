#include "orb_hal.h"
#include "orb_platform.h"
#include "orb_power.h"
#include "sys/orb_ota_ext.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <string.h>
#include <time.h>

static const char *TAG = "orb_hal";
static const char *ORB_NVS_NS = "orb";
static bool s_nvs_erased_on_boot = false;

static void hal_log_mem(const char *stage)
{
    size_t f = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t m = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t l = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t d = heap_caps_get_free_size(MALLOC_CAP_DMA);
    ESP_LOGI("orb_mem", "[%s] INT free=%u B (%u KB) min=%u B (%u KB) maxblk=%u B | DMA=%u KB",
             stage, (unsigned)f, (unsigned)(f / 1024),
             (unsigned)m, (unsigned)(m / 1024), (unsigned)l, (unsigned)(d / 1024));
}

bool orb_platform_nvs_was_erased_on_boot(void)
{
    return s_nvs_erased_on_boot;
}

static void hal_on_screen_off(bool due_to_facedown)
{
    orb_hal_power_request_screen_off(due_to_facedown);
}

static void hal_on_screen_on(orb_power_activity_t wake_reason)
{
    (void)wake_reason;
    orb_hal_power_notify_screen_on();
}

static void hal_on_power_off(void)
{
    orb_hal_power_request_power_off();
}

static const orb_power_platform_ops_t s_hal_power_ops = {
    .on_screen_off = hal_on_screen_off,
    .on_screen_on  = hal_on_screen_on,
    .on_power_off  = hal_on_power_off,
};

esp_err_t orb_hal_init(void)
{
    /* 1. Initialize NVS for KV storage.
     * Note: Fresh all-0xFF factory flash returns ESP_OK here; NO_FREE_PAGES /
     * NEW_VERSION_FOUND indicates an existing NVS image had to be wiped, which
     * loses any prior ota_txn record. Latch s_nvs_erased_on_boot so OTA boot
     * recovery enters its conservative path (allow_format=false, no destructive
     * assets flash, fail PENDING_VERIFY self-test). */
    hal_log_mem("hal_entry");
    s_nvs_erased_on_boot = false;
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "nvs_flash_init returned %s; erasing NVS and flagging conservative OTA boot",
                 esp_err_to_name(ret));
        s_nvs_erased_on_boot = true;
        ret = nvs_flash_erase();
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "nvs_flash_erase failed: %s", esp_err_to_name(ret));
            return ret;
        }
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(ret));
        return ret;
    }
    hal_log_mem("after_nvs");

    /* 2. Display + Touch (also brings up shared BSP I2C1 bus) */
    ret = orb_hal_display_init();
    if (ret != ESP_OK) {
        return ret;
    }
    hal_log_mem("after_disp");

    /* 3. Secondary peripherals (non-fatal if absent/unpowered during bring-up) */
    if (orb_hal_power_init() != ESP_OK) {
        ESP_LOGW(TAG, "Continuing without AXP2101 telemetry");
    }
    if (orb_hal_imu_init() != ESP_OK) {
        ESP_LOGW(TAG, "Continuing without QMI8658 IMU");
    }
    if (orb_hal_buttons_init() != ESP_OK) {
        ESP_LOGW(TAG, "Continuing without GPIO buttons");
    }
    hal_log_mem("after_pwr_imu_btn");
    if (orb_hal_audio_init() != ESP_OK) {
        ESP_LOGW(TAG, "Continuing without audio codecs");
    }
    hal_log_mem("after_audio");

    (void)orb_hal_power_configure_pm();
    orb_power_set_platform_ops(&s_hal_power_ops);
    hal_log_mem("after_pm");

    return ESP_OK;
}

/* ---- Implementation of ui/orb_platform.h ---- */

bool orb_platform_imu_read(orb_imu_data_t *out)
{
    return orb_hal_imu_read(out);
}

bool orb_platform_btn_poll(orb_btn_event_t *out)
{
    return orb_hal_buttons_poll(out);
}

void orb_platform_play_sound(orb_sound_id_t sound)
{
    /* Short 10-40ms tactile-replacement acoustic cues; Phase 2+ can stream assets/sfx/fb_wav files */
    switch (sound) {
        case ORB_SOUND_TICK:    orb_hal_audio_play_tone(1350, 22); break;
        case ORB_SOUND_SUCCESS: orb_hal_audio_play_tone(1046, 38); break;
        case ORB_SOUND_WARN:    orb_hal_audio_play_tone(330,  38); break;
        case ORB_SOUND_BACK:    orb_hal_audio_play_tone(680,  22); break;
        default: break;
    }
}

void orb_platform_play_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    (void)orb_hal_audio_play_tone(freq_hz, duration_ms);
}

uint32_t orb_platform_uptime_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

bool orb_platform_wall_time(orb_wall_time_t *out)
{
    if (!out) return false;
    time_t now = time(NULL);
    /* No hardware RTC on 1.75C: consider valid only once synced past 2025-01-01 */
    if (now < 1735689600) {
        memset(out, 0, sizeof(*out));
        out->valid = false;
        return false;
    }
    struct tm tm_local;
    localtime_r(&now, &tm_local);
    out->year   = tm_local.tm_year + 1900;
    out->month  = tm_local.tm_mon + 1;
    out->day    = tm_local.tm_mday;
    out->hour   = tm_local.tm_hour;
    out->minute = tm_local.tm_min;
    out->second = tm_local.tm_sec;
    out->valid  = true;
    return true;
}

static orb_kv_err_t map_nvs_err(esp_err_t err)
{
    switch (err) {
        case ESP_OK:
            return ORB_KV_OK;
        case ESP_ERR_NVS_NOT_FOUND:
            return ORB_KV_NOT_FOUND;
        case ESP_ERR_NVS_INVALID_LENGTH:
        case ESP_ERR_NVS_NOT_ENOUGH_SPACE:
        case ESP_ERR_NVS_VALUE_TOO_LONG:
            return ORB_KV_ERR_SPACE;
        case ESP_ERR_NVS_INVALID_NAME:
        case ESP_ERR_INVALID_ARG:
            return ORB_KV_ERR_ARG;
        default:
            return ORB_KV_ERR_IO;
    }
}

orb_kv_err_t orb_platform_kv_get_i32_ex(const char *key, int32_t *out_val)
{
    if (!key || !out_val) return ORB_KV_ERR_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(ORB_NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) return map_nvs_err(err);
    err = nvs_get_i32(h, key, out_val);
    nvs_close(h);
    return map_nvs_err(err);
}

orb_kv_err_t orb_platform_kv_set_i32_ex(const char *key, int32_t val)
{
    if (!key) return ORB_KV_ERR_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(ORB_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return map_nvs_err(err);
    err = nvs_set_i32(h, key, val);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return map_nvs_err(err);
}

orb_kv_err_t orb_platform_kv_get_str_ex(const char *key, char *buf, size_t buf_size)
{
    if (!key || !buf || buf_size == 0) return ORB_KV_ERR_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(ORB_NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) return map_nvs_err(err);
    size_t len = buf_size;
    err = nvs_get_str(h, key, buf, &len);
    nvs_close(h);
    return map_nvs_err(err);
}

orb_kv_err_t orb_platform_kv_set_str_ex(const char *key, const char *val)
{
    if (!key || !val) return ORB_KV_ERR_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(ORB_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return map_nvs_err(err);
    err = nvs_set_str(h, key, val);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return map_nvs_err(err);
}

orb_kv_err_t orb_platform_kv_get_blob_ex(const char *key, void *buf, size_t *io_size)
{
    if (!key || !buf || !io_size) return ORB_KV_ERR_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(ORB_NVS_NS, NVS_READONLY, &h);
    if (err != ESP_OK) return map_nvs_err(err);
    err = nvs_get_blob(h, key, buf, io_size);
    nvs_close(h);
    return map_nvs_err(err);
}

orb_kv_err_t orb_platform_kv_set_blob_ex(const char *key, const void *data, size_t size)
{
    if (!key || !data) return ORB_KV_ERR_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(ORB_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return map_nvs_err(err);
    err = nvs_set_blob(h, key, data, size);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return map_nvs_err(err);
}

orb_kv_err_t orb_platform_kv_erase_ex(const char *key)
{
    if (!key) return ORB_KV_ERR_ARG;
    nvs_handle_t h;
    esp_err_t err = nvs_open(ORB_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) return map_nvs_err(err);
    err = nvs_erase_key(h, key);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return map_nvs_err(err);
}

bool orb_platform_kv_get_i32(const char *key, int32_t *out_val)
{
    return orb_platform_kv_get_i32_ex(key, out_val) == ORB_KV_OK;
}

bool orb_platform_kv_set_i32(const char *key, int32_t val)
{
    return orb_platform_kv_set_i32_ex(key, val) == ORB_KV_OK;
}

bool orb_platform_kv_get_str(const char *key, char *buf, size_t buf_size)
{
    return orb_platform_kv_get_str_ex(key, buf, buf_size) == ORB_KV_OK;
}

bool orb_platform_kv_set_str(const char *key, const char *val)
{
    return orb_platform_kv_set_str_ex(key, val) == ORB_KV_OK;
}

bool orb_platform_kv_get_blob(const char *key, void *buf, size_t *io_size)
{
    return orb_platform_kv_get_blob_ex(key, buf, io_size) == ORB_KV_OK;
}

bool orb_platform_kv_set_blob(const char *key, const void *data, size_t size)
{
    return orb_platform_kv_set_blob_ex(key, data, size) == ORB_KV_OK;
}

bool orb_platform_kv_erase(const char *key)
{
    orb_kv_err_t rc = orb_platform_kv_erase_ex(key);
    return (rc == ORB_KV_OK || rc == ORB_KV_NOT_FOUND);
}

bool orb_platform_power_read(orb_power_status_t *out)
{
    return orb_hal_power_read(out);
}

void orb_platform_set_brightness(uint8_t percent)
{
    (void)orb_hal_display_set_brightness(percent);
}
