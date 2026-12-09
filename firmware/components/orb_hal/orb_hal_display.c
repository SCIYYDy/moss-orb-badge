#include "orb_hal.h"
#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_lcd_co5300.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_lv_adapter.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define CO5300_DCS_SLPIN  0x10u
#define CO5300_DCS_SLPOUT 0x11u
#define CO5300_DCS_WRDISBV 0x51u

/*
 * Waveshare 1.75C CO5300 QSPI init sequence (identical registers to BSP 3.0.0,
 * with RASET 0x2B delay fixed from 600 ms -> 0 ms and SLPOUT 0x11 set to MIPI
 * DCS standard 120 ms instead of 600 ms, saving ~1.08 s on cold boot).
 */
static const co5300_lcd_init_cmd_t s_co5300_init_cmds[] = {
    {0xFE, (uint8_t[]){0x20}, 1, 0},
    {0x19, (uint8_t[]){0x10}, 1, 0},
    {0x1C, (uint8_t[]){0xA0}, 1, 0},

    {0xFE, (uint8_t[]){0x00}, 1, 0},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x53, (uint8_t[]){0x20}, 1, 0},
    {0x51, (uint8_t[]){0xFF}, 1, 0},
    {0x63, (uint8_t[]){0xFF}, 1, 0},
    {0x2A, (uint8_t[]){0x00, 0x06, 0x01, 0xD7}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xD1}, 4, 0},
    {0x11, NULL, 0, 120},
    {0x29, NULL, 0, 0},
};

static const char *TAG = "orb_hal_disp";
static bool                        s_disp_ready = false;
static bool                        s_disp_sleeping = false;
static bool                        s_lvgl_paused = false;
static esp_lcd_panel_handle_t      s_panel_handle = NULL;
static esp_lcd_panel_io_handle_t   s_io_handle = NULL;
static esp_lcd_touch_handle_t      s_touch_handle = NULL;
static lv_indev_t                 *s_touch_indev = NULL;

/*
 * Touch GPIO11 (BSP_LCD_TOUCH_INT) single-owner wake bridge:
 * esp_lv_adapter owns the GPIO11 ISR permanently via esp_lcd_touch_register_interrupt_callback().
 * We hook esp_lv_adapter_touch_callbacks_t.on_interrupt so light-sleep wake reuses the same
 * ISR without ever calling gpio_isr_handler_add/remove() on GPIO11.
 */
static portMUX_TYPE                s_touch_wake_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool               s_touch_wake_armed = false;
static orb_hal_touch_wake_isr_cb_t s_touch_wake_cb = NULL;
static void                       *s_touch_wake_arg = NULL;

static void IRAM_ATTR touch_on_interrupt_isr(esp_lcd_touch_handle_t tp, void *user_ctx)
{
    (void)user_ctx;
    orb_hal_touch_wake_isr_cb_t cb = NULL;
    void *arg = NULL;

    portENTER_CRITICAL_ISR(&s_touch_wake_mux);
    if (s_touch_wake_armed) {
        s_touch_wake_armed = false;
        cb = s_touch_wake_cb;
        arg = s_touch_wake_arg;
    }
    portEXIT_CRITICAL_ISR(&s_touch_wake_mux);

    if (cb) {
        /* Silence level-triggered wake IRQ until arm_touch_wake(false) restores edge mode */
        if (tp && tp->config.int_gpio_num != GPIO_NUM_NC) {
            gpio_intr_disable(tp->config.int_gpio_num);
        }
        cb(arg);
    }
}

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

static esp_err_t co5300_set_brightness_raw(uint8_t percent)
{
    if (!s_io_handle) return ESP_ERR_INVALID_STATE;
    if (percent > 100) percent = 100;
    uint8_t param = (uint8_t)((uint32_t)percent * 255u / 100u);
    uint32_t lcd_cmd = ((uint32_t)CO5300_DCS_WRDISBV << 8) | (0x02u << 24);
    return esp_lcd_panel_io_tx_param(s_io_handle, (int)lcd_cmd, &param, 1);
}

static esp_err_t init_co5300_panel(size_t max_transfer_sz)
{
    const spi_bus_config_t buscfg = CO5300_PANEL_BUS_QSPI_CONFIG(
        BSP_LCD_PCLK,
        BSP_LCD_DATA0,
        BSP_LCD_DATA1,
        BSP_LCD_DATA2,
        BSP_LCD_DATA3,
        max_transfer_sz
    );
    esp_err_t err = spi_bus_initialize(BSP_LCD_SPI_NUM, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_lcd_panel_io_spi_config_t io_config = CO5300_PANEL_IO_QSPI_CONFIG(BSP_LCD_CS, NULL, NULL);
    io_config.trans_queue_depth = CONFIG_BSP_LCD_TRANS_QUEUE_DEPTH;
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BSP_LCD_SPI_NUM, &io_config, &s_io_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_spi failed: %s", esp_err_to_name(err));
        return err;
    }

    co5300_vendor_config_t vendor_config = {
        .init_cmds      = s_co5300_init_cmds,
        .init_cmds_size = sizeof(s_co5300_init_cmds) / sizeof(s_co5300_init_cmds[0]),
        .flags = {
            .use_qspi_interface = 1,
        },
    };
    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = BSP_LCD_RST,
        .rgb_ele_order  = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = BSP_LCD_BITS_PER_PIXEL,
        .vendor_config  = &vendor_config,
    };
    err = esp_lcd_new_panel_co5300(s_io_handle, &panel_config, &s_panel_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_co5300 failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_lcd_panel_set_gap(s_panel_handle, 0x06, 0);
    err = esp_lcd_panel_reset(s_panel_handle);
    if (err != ESP_OK) return err;
    err = esp_lcd_panel_init(s_panel_handle);
    if (err != ESP_OK) return err;
    return esp_lcd_panel_disp_on_off(s_panel_handle, true);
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
    /*
     * Pin LVGL rendering to Core 0 at priority 4 so it never migrates onto
     * Core 1 (dedicated to realtime audio/AFE at prio 6-8) and never preempts
     * Core 0 network/WS tasks (wifi/tiT/websocket_task/orb_ws_tx/orb_moss_live at prio 6-23).
     */
    cfg.lv_adapter_cfg.task_priority = 4;
    cfg.lv_adapter_cfg.task_core_id  = 0;

    esp_err_t err = esp_lv_adapter_init(&cfg.lv_adapter_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lv_adapter_init failed: %s", esp_err_to_name(err));
        return err;
    }

    const size_t max_transfer_sz = BSP_LCD_H_RES * BSP_LCD_V_RES * BSP_LCD_BITS_PER_PIXEL / 8;
    err = init_co5300_panel(max_transfer_sz);
    if (err != ESP_OK || !s_panel_handle || !s_io_handle) {
        ESP_LOGE(TAG, "init_co5300_panel failed: %s", esp_err_to_name(err));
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
            /* 12-line double buffer in internal DMA SRAM (466*12*2*2 = 21.8 KB):
             * avoids spi_master's 46.6 KB bounce-buffer spike (use_psram=true without
             * direct DMA) and avoids PSRAM EDMA TX underflow at 40 MHz QSPI. */
            .buffer_height         = 12,
            .use_psram             = false,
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
    esp_lv_adapter_touch_config_t touch_cfg =
        ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(disp, s_touch_handle);
    touch_cfg.callbacks.on_interrupt = touch_on_interrupt_isr;
    touch_cfg.callbacks.user_ctx = NULL;
    s_touch_indev = esp_lv_adapter_register_touch(&touch_cfg);
    if (!s_touch_indev) {
        ESP_LOGE(TAG, "esp_lv_adapter_register_touch returned NULL");
        return ESP_FAIL;
    }

    (void)co5300_set_brightness_raw(100);
    err = esp_lv_adapter_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lv_adapter_start failed: %s", esp_err_to_name(err));
        return err;
    }

    s_disp_ready = true;
    s_disp_sleeping = false;
    s_lvgl_paused = false;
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
    return co5300_set_brightness_raw(percent);
}

esp_err_t orb_hal_display_pause_lvgl(int32_t timeout_ms)
{
    if (!s_disp_ready) return ESP_ERR_INVALID_STATE;
    if (s_lvgl_paused) return ESP_OK;

    esp_err_t err = esp_lv_adapter_pause(timeout_ms);
    if (err == ESP_OK) {
        s_lvgl_paused = true;
    } else {
        ESP_LOGW(TAG, "esp_lv_adapter_pause returned %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t orb_hal_display_resume_lvgl(void)
{
    if (!s_disp_ready) return ESP_ERR_INVALID_STATE;
    if (!s_lvgl_paused) return ESP_OK;

    /* Force one immediate touch sample on wake so LVGL syncs finger pressed/released state */
    orb_hal_display_touch_notify();

    esp_err_t err = esp_lv_adapter_resume();
    if (err == ESP_OK) {
        s_lvgl_paused = false;
    } else {
        ESP_LOGW(TAG, "esp_lv_adapter_resume returned %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t orb_hal_display_panel_sleep(bool sleep, bool deep_standby)
{
    if (!s_disp_ready) return ESP_ERR_INVALID_STATE;

    if (sleep) {
        if (s_disp_sleeping && !deep_standby) return ESP_OK;

        (void)co5300_set_brightness_raw(0);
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

    s_disp_sleeping = false;
    ESP_LOGI(TAG, "AMOLED panel resumed from sleep");
    return ESP_OK;
}

esp_err_t orb_hal_display_set_sleep(bool sleep, bool deep_standby)
{
    if (!s_disp_ready) return ESP_ERR_INVALID_STATE;

    if (sleep) {
        (void)orb_hal_display_pause_lvgl(1000);
        return orb_hal_display_panel_sleep(true, deep_standby);
    }

    esp_err_t err = orb_hal_display_panel_sleep(false, false);
    if (err != ESP_OK) return err;
    return orb_hal_display_resume_lvgl();
}

esp_err_t orb_hal_display_arm_touch_wake(bool enable, orb_hal_touch_wake_isr_cb_t cb, void *arg)
{
    if (!s_disp_ready || !s_touch_handle) {
        return ESP_ERR_INVALID_STATE;
    }

    gpio_num_t int_gpio = s_touch_handle->config.int_gpio_num;
    if (int_gpio == GPIO_NUM_NC) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    if (enable) {
        /* ESP32-S3 GPIO light-sleep wakeup requires level trigger (active-low for CST9217) */
        gpio_int_type_t wake_level = s_touch_handle->config.levels.interrupt
                                         ? GPIO_INTR_HIGH_LEVEL
                                         : GPIO_INTR_LOW_LEVEL;
        (void)gpio_intr_disable(int_gpio);
        portENTER_CRITICAL(&s_touch_wake_mux);
        s_touch_wake_cb = cb;
        s_touch_wake_arg = arg;
        s_touch_wake_armed = true;
        portEXIT_CRITICAL(&s_touch_wake_mux);

        (void)gpio_set_intr_type(int_gpio, wake_level);
        (void)gpio_wakeup_enable(int_gpio, wake_level);
        return gpio_intr_enable(int_gpio);
    }

    /* Restore CST9217 driver's original edge trigger (GPIO_INTR_NEGEDGE) and keep adapter ISR enabled */
    gpio_int_type_t active_edge = s_touch_handle->config.levels.interrupt
                                      ? GPIO_INTR_POSEDGE
                                      : GPIO_INTR_NEGEDGE;
    (void)gpio_intr_disable(int_gpio);
    portENTER_CRITICAL(&s_touch_wake_mux);
    s_touch_wake_armed = false;
    s_touch_wake_cb = NULL;
    s_touch_wake_arg = NULL;
    portEXIT_CRITICAL(&s_touch_wake_mux);

    (void)gpio_wakeup_disable(int_gpio);
    (void)gpio_set_intr_type(int_gpio, active_edge);
    return gpio_intr_enable(int_gpio);
}

void orb_hal_display_touch_notify(void)
{
    if (s_touch_indev) {
        (void)esp_lv_adapter_touch_notify_interrupt(s_touch_indev);
    }
}
