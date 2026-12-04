#include "orb_hal.h"
#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define CO5300_DCS_SLPIN  0x10u
#define CO5300_DCS_SLPOUT 0x11u

static const char *TAG = "orb_hal_disp";
static bool                      s_disp_ready = false;
static bool                      s_disp_sleeping = false;
static esp_lcd_panel_handle_t    s_panel_handle = NULL;
static esp_lcd_panel_io_handle_t s_io_handle = NULL;
static esp_lcd_touch_handle_t    s_touch_handle = NULL;

static void rounder_event_cb(lv_event_t *e)
{
    lv_area_t *area = (lv_area_t *)lv_event_get_param(e);
    if (!area) return;
    uint16_t x1 = (uint16_t)area->x1;
    uint16_t x2 = (uint16_t)area->x2;
    uint16_t y1 = (uint16_t)area->y1;
    uint16_t y2 = (uint16_t)area->y2;
    area->x1 = (x1 >> 1) << 1;
    area->y1 = (y1 >> 1) << 1;
    area->x2 = ((x2 >> 1) << 1) + 1;
    area->y2 = ((y2 >> 1) << 1) + 1;
}

static esp_err_t co5300_send_dcs(uint8_t cmd)
{
    if (!s_io_handle) return ESP_ERR_INVALID_STATE;
    uint32_t lcd_cmd = ((uint32_t)cmd << 8) | (0x02u << 24);
    return esp_lcd_panel_io_tx_param(s_io_handle, (int)lcd_cmd, NULL, 0);
}

esp_err_t orb_hal_display_init(void)
{
    if (s_disp_ready) {
        return ESP_OK;
    }

    /*
     * Initialize using the same BSP 3.0.0 CO5300 + CST9217 + esp_lv_adapter
     * parameters as bsp_display_start(), while retaining `s_panel_handle` and
     * `s_io_handle` so screen-off can send CO5300 DISPOFF/SLPIN cleanly.
     */
    bsp_display_cfg_t cfg = {
        .lv_adapter_cfg = ESP_LV_ADAPTER_DEFAULT_CONFIG(),
        .rotation = ESP_LV_ADAPTER_ROTATE_0,
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
        .touch_flags = {
            .swap_xy  = 0,
            .mirror_x = 1,
            .mirror_y = 1,
        },
    };

    esp_err_t err = esp_lv_adapter_init(&cfg.lv_adapter_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lv_adapter_init failed: %s", esp_err_to_name(err));
        return err;
    }

    const bsp_display_config_t disp_cfg = {
        .max_transfer_sz = BSP_LCD_H_RES * BSP_LCD_V_RES * BSP_LCD_BITS_PER_PIXEL / 8,
    };
    err = bsp_display_new(&disp_cfg, &s_panel_handle, &s_io_handle);
    if (err != ESP_OK || !s_panel_handle || !s_io_handle) {
        ESP_LOGE(TAG, "bsp_display_new failed: %s", esp_err_to_name(err));
        return err != ESP_OK ? err : ESP_FAIL;
    }

    esp_lv_adapter_display_config_t lv_disp_cfg = {
        .panel    = s_panel_handle,
        .panel_io = s_io_handle,
        .profile  = {
            .interface             = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation              = cfg.rotation,
            .hor_res               = BSP_LCD_H_RES,
            .ver_res               = BSP_LCD_V_RES,
            .buffer_height         = 50,
            .use_psram             = true,
            .enable_ppa_accel      = false,
            .require_double_buffer = true,
        },
        .tear_avoid_mode = cfg.tear_avoid_mode,
    };
    lv_display_t *disp = esp_lv_adapter_register_display(&lv_disp_cfg);
    if (!disp) {
        ESP_LOGE(TAG, "esp_lv_adapter_register_display returned NULL");
        return ESP_FAIL;
    }
    lv_display_add_event_cb(disp, rounder_event_cb, LV_EVENT_INVALIDATE_AREA, NULL);

    err = bsp_touch_new(&cfg, &s_touch_handle);
    if (err != ESP_OK || !s_touch_handle) {
        ESP_LOGE(TAG, "bsp_touch_new failed: %s", esp_err_to_name(err));
        return err != ESP_OK ? err : ESP_FAIL;
    }
    const esp_lv_adapter_touch_config_t touch_cfg =
        ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, s_touch_handle);
    if (!esp_lv_adapter_register_touch(&touch_cfg)) {
        ESP_LOGE(TAG, "esp_lv_adapter_register_touch returned NULL");
        return ESP_FAIL;
    }

    (void)bsp_display_brightness_init();
    err = esp_lv_adapter_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lv_adapter_start failed: %s", esp_err_to_name(err));
        return err;
    }

    s_disp_ready = true;
    s_disp_sleeping = false;
    ESP_LOGI(TAG, "CO5300 466x466 AMOLED + CST9217 touch initialized (SLPIN/DISPOFF sleep ready)");
    return ESP_OK;
}

bool orb_hal_display_lock(uint32_t timeout_ms)
{
    if (!s_disp_ready) return false;
    return bsp_display_lock(timeout_ms) == ESP_OK;
}

void orb_hal_display_unlock(void)
{
    if (!s_disp_ready) return;
    bsp_display_unlock();
}

esp_err_t orb_hal_display_set_brightness(uint8_t percent)
{
    if (!s_disp_ready) return ESP_ERR_INVALID_STATE;
    if (percent > 100) percent = 100;
    return bsp_display_brightness_set((int)percent);
}

esp_err_t orb_hal_display_set_sleep(bool sleep, bool deep_standby)
{
    if (!s_disp_ready) return ESP_ERR_INVALID_STATE;

    if (sleep) {
        if (s_disp_sleeping && !deep_standby) return ESP_OK;

        /* Pause LVGL worker & stop its internal tick timer before QSPI sleep cmds */
        esp_err_t err = esp_lv_adapter_pause(1000);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_lv_adapter_pause returned %s", esp_err_to_name(err));
        }

        (void)bsp_display_brightness_set(0);
        if (s_panel_handle) {
            (void)esp_lcd_panel_disp_on_off(s_panel_handle, false);
            if (deep_standby) {
                /* Full SLPIN + DSTBON (0x4F) prior to deep sleep / shutdown */
                (void)esp_lcd_panel_disp_sleep(s_panel_handle, true);
            } else {
                /* Lightweight SLPIN (0x10) only -> <120ms fast wake without full re-init */
                (void)co5300_send_dcs(CO5300_DCS_SLPIN);
                vTaskDelay(pdMS_TO_TICKS(5));
            }
        }
        s_disp_sleeping = true;
        ESP_LOGI(TAG, "AMOLED sleep entered (deep_standby=%d)", (int)deep_standby);
        return ESP_OK;
    }

    if (!s_disp_sleeping) return ESP_OK;

    if (s_panel_handle) {
        (void)co5300_send_dcs(CO5300_DCS_SLPOUT);
        vTaskDelay(pdMS_TO_TICKS(120)); /* MIPI DCS spec SLPOUT booster settle */
        (void)esp_lcd_panel_disp_on_off(s_panel_handle, true);
    }

    esp_err_t err = esp_lv_adapter_resume();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_lv_adapter_resume returned %s", esp_err_to_name(err));
    }
    s_disp_sleeping = false;
    ESP_LOGI(TAG, "AMOLED resumed from sleep");
    return ESP_OK;
}
