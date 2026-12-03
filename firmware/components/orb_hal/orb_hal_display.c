#include "orb_hal.h"
#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "esp_log.h"

static const char *TAG = "orb_hal_disp";
static bool s_disp_ready = false;

esp_err_t orb_hal_display_init(void)
{
    if (s_disp_ready) {
        return ESP_OK;
    }

    /*
     * BSP `bsp_display_start()` initializes:
     *   - QSPI CO5300 466x466 RGB565 panel (gap x=0x06, rounder_event_cb to 2px boundary)
     *   - CST9217 capacitive touch over BSP I2C1 (SCL=14, SDA=15, RST=2, INT=11)
     *   - esp_lv_adapter with double PSRAM draw buffers (466 x 50 x 2 bytes x 2 = ~93.2 KB)
     *     kept in 8MB Octal PSRAM (80 MHz) to preserve internal SRAM for Wi-Fi/TLS/I2S DMA;
     *     the LVGL task stack stays in internal SRAM (`stack_in_psram = false`) because UI
     *     callbacks perform NVS and FATFS flash I/O.
     *   - Backlight brightness at 100% via CO5300 DCS command 0x51
     *
     * TODO(hardware): Verify whether `touch_flags` mirror_x=1, mirror_y=1 in BSP 3.0.0
     * matches our chosen physical mounting orientation once the board arrives.
     */
    lv_display_t *disp = bsp_display_start();
    if (!disp) {
        ESP_LOGE(TAG, "bsp_display_start() returned NULL");
        return ESP_FAIL;
    }

    bsp_display_backlight_on();
    s_disp_ready = true;
    ESP_LOGI(TAG, "CO5300 466x466 AMOLED + CST9217 touch initialized via BSP");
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
