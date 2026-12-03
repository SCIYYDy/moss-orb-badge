#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "orb_hal.h"
#include "orb_platform_net.h"
#include "orb_ui.h"

static const char *TAG = "orb_main";

void app_main(void)
{
    ESP_LOGI(TAG, "moss-orb-badge firmware booting (ESP32-S3-Touch-AMOLED-1.75C)");

    esp_err_t err = orb_hal_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "orb_hal_init failed: %s", esp_err_to_name(err));
        return;
    }

    if (orb_net_init() != ORB_NET_OK) {
        ESP_LOGW(TAG, "orb_net_init failed; continuing offline");
    }

    if (orb_hal_display_lock(UINT32_MAX)) {
        if (!orb_ui_init()) {
            ESP_LOGE(TAG, "orb_ui_init failed");
        }
        orb_hal_display_unlock();
    } else {
        ESP_LOGE(TAG, "Failed to acquire LVGL display lock");
    }

    ESP_LOGI(TAG, "Free internal RAM: %u KB, Free PSRAM: %u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    /* UI timers and display refresh run inside esp_lv_adapter task */
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
