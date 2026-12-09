#include "orb_hal.h"
#include "orb_imu_cal.h"
#include "orb_platform_net.h"
#include "orb_power.h"
#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/rtc_io.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/*
 * AXP2101 register reference:
 * Waveshare `examples/esp-idf/01_AXP2101/main/axp2101_registers.h`
 */
#define AXP2101_I2C_ADDR         0x34u
#define AXP2101_CHIP_ID_EXPECTED 0x4Au
#define AXP2101_REG_STATUS1      0x00u
#define AXP2101_REG_STATUS2      0x01u
#define AXP2101_REG_IC_TYPE      0x03u
#define AXP2101_REG_COMMON_CFG   0x10u /* bit 0 = POWER_OFF (volatile software shutdown) */
#define AXP2101_REG_BAT_PERCENT  0xA4u

#define WAKE_BIT_TOUCH (1u << 0)
#define WAKE_BIT_IMU   (1u << 1)
#define WAKE_BIT_PWR   (1u << 2)

static const char *TAG = "orb_hal_pwr";
static i2c_master_dev_handle_t s_axp_dev = NULL;
static bool                    s_pwr_ready = false;

#if CONFIG_PM_ENABLE
static esp_pm_lock_handle_t    s_no_ls_lock = NULL;
static bool                    s_no_ls_held = false;
#endif

static SemaphoreHandle_t       s_ctrl_sem = NULL;
static SemaphoreHandle_t       s_wake_sem = NULL;
static portMUX_TYPE            s_req_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t                s_req_epoch = 0;
static uint32_t                s_req_sleep_ui_epoch = 0;
static bool                    s_req_sleep = false;
static bool                    s_req_facedown = false;
static bool                    s_req_poweroff = false;
static volatile uint32_t       s_wake_bits = 0;
static bool                    s_isr_service_installed = false;
static bool                    s_imu_wake_armed = false;

static esp_err_t axp_read_reg(uint8_t reg, uint8_t *val)
{
    if (!s_axp_dev || !val) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(s_axp_dev, &reg, 1, val, 1, 50);
}

static esp_err_t axp_write_reg(uint8_t reg, uint8_t val)
{
    if (!s_axp_dev) return ESP_ERR_INVALID_STATE;
    uint8_t buf[2] = { reg, val };
    return i2c_master_transmit(s_axp_dev, buf, sizeof(buf), 50);
}

static void IRAM_ATTR wake_gpio_isr(void *arg)
{
    uint32_t bit = (uint32_t)(uintptr_t)arg;
    s_wake_bits |= bit;

    if (bit == WAKE_BIT_IMU) {
        gpio_intr_disable(ORB_GPIO_IMU_INT1);
    } else if (bit == WAKE_BIT_PWR) {
        gpio_intr_disable(ORB_GPIO_BTN_PWR);
    }

    if (s_wake_sem) {
        BaseType_t hpw = pdFALSE;
        xSemaphoreGiveFromISR(s_wake_sem, &hpw);
        if (hpw) portYIELD_FROM_ISR();
    }
}

static void IRAM_ATTR on_touch_wake_isr(void *arg)
{
    (void)arg;
    s_wake_bits |= WAKE_BIT_TOUCH;

    if (s_wake_sem) {
        BaseType_t hpw = pdFALSE;
        xSemaphoreGiveFromISR(s_wake_sem, &hpw);
        if (hpw) portYIELD_FROM_ISR();
    }
}

static void pm_set_no_light_sleep(bool hold)
{
#if CONFIG_PM_ENABLE
    if (!s_no_ls_lock) return;
    if (hold && !s_no_ls_held) {
        if (esp_pm_lock_acquire(s_no_ls_lock) == ESP_OK) {
            s_no_ls_held = true;
        }
    } else if (!hold && s_no_ls_held) {
        if (esp_pm_lock_release(s_no_ls_lock) == ESP_OK) {
            s_no_ls_held = false;
        }
    }
#else
    (void)hold;
#endif
}

static esp_err_t add_wake_gpio_isr_handler(gpio_num_t pin, gpio_isr_t handler, void *arg)
{
    esp_err_t err = gpio_isr_handler_add(pin, handler, arg);
    if (err == ESP_OK) {
        s_isr_service_installed = true;
        return ESP_OK;
    }
    if (err == ESP_ERR_INVALID_STATE && !s_isr_service_installed) {
        esp_err_t isr_err = gpio_install_isr_service(0);
        if (isr_err == ESP_OK || isr_err == ESP_ERR_INVALID_STATE) {
            s_isr_service_installed = true;
            err = gpio_isr_handler_add(pin, handler, arg);
        } else {
            ESP_LOGW(TAG, "gpio_install_isr_service failed: %s", esp_err_to_name(isr_err));
            return isr_err;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "gpio_isr_handler_add(GPIO%d) failed: %s", (int)pin, esp_err_to_name(err));
    }
    return err;
}

static void arm_wake_gpios(bool enable)
{
    if (enable) {
        s_wake_bits = 0;

        /*
         * CST9217 Touch INT (GPIO11, active-low):
         * Keep esp_lv_adapter as the sole GPIO11 ISR owner; switch trigger to
         * LOW_LEVEL wakeup via orb_hal_display_arm_touch_wake() instead of
         * overwriting/removing the adapter's ISR handler.
         */
        (void)orb_hal_display_arm_touch_wake(true, on_touch_wake_isr, NULL);

        /*
         * QMI8658 IMU INT1 WoM (GPIO21, active-high):
         * Verify INT1 is actually LOW before enabling HIGH_LEVEL wake so a stuck
         * or uncleared INT1 latch can never cause an immediate 1 ms wake loop.
         */
        int imu_lvl = gpio_get_level(ORB_GPIO_IMU_INT1);
        if (imu_lvl != 0) {
            (void)orb_hal_imu_clear_wom_status();
            vTaskDelay(pdMS_TO_TICKS(5));
            imu_lvl = gpio_get_level(ORB_GPIO_IMU_INT1);
        }
        if (imu_lvl == 0) {
            gpio_set_intr_type(ORB_GPIO_IMU_INT1, GPIO_INTR_HIGH_LEVEL);
            (void)add_wake_gpio_isr_handler(ORB_GPIO_IMU_INT1, wake_gpio_isr, (void *)(uintptr_t)WAKE_BIT_IMU);
            gpio_wakeup_enable(ORB_GPIO_IMU_INT1, GPIO_INTR_HIGH_LEVEL);
            gpio_intr_enable(ORB_GPIO_IMU_INT1);
            s_imu_wake_armed = true;
        } else {
            s_imu_wake_armed = false;
            ESP_LOGW(TAG, "QMI8658 INT1 (GPIO%d) stuck HIGH before sleep; skipping IMU wake (touch/PWR remain armed)",
                     ORB_GPIO_IMU_INT1);
        }

        /* PWR button (GPIO3, active-high) */
        gpio_set_intr_type(ORB_GPIO_BTN_PWR, GPIO_INTR_HIGH_LEVEL);
        (void)add_wake_gpio_isr_handler(ORB_GPIO_BTN_PWR, wake_gpio_isr, (void *)(uintptr_t)WAKE_BIT_PWR);
        gpio_wakeup_enable(ORB_GPIO_BTN_PWR, GPIO_INTR_HIGH_LEVEL);
        gpio_intr_enable(ORB_GPIO_BTN_PWR);

        (void)esp_sleep_enable_gpio_wakeup();
    } else {
        /* Restore GPIO11 to CST9217 edge trigger (NEGEDGE) with adapter ISR intact */
        (void)orb_hal_display_arm_touch_wake(false, NULL, NULL);

        if (s_imu_wake_armed) {
            gpio_intr_disable(ORB_GPIO_IMU_INT1);
            gpio_isr_handler_remove(ORB_GPIO_IMU_INT1);
            gpio_wakeup_disable(ORB_GPIO_IMU_INT1);
            gpio_set_intr_type(ORB_GPIO_IMU_INT1, GPIO_INTR_DISABLE);
            s_imu_wake_armed = false;
        }
        gpio_intr_disable(ORB_GPIO_BTN_PWR);
        gpio_isr_handler_remove(ORB_GPIO_BTN_PWR);
        gpio_wakeup_disable(ORB_GPIO_BTN_PWR);
        gpio_set_intr_type(ORB_GPIO_BTN_PWR, GPIO_INTR_DISABLE);
    }
}

esp_err_t orb_hal_power_configure_pm(void)
{
    if (!s_ctrl_sem) s_ctrl_sem = xSemaphoreCreateBinary();
    if (!s_wake_sem) s_wake_sem = xSemaphoreCreateBinary();

#if CONFIG_PM_ENABLE
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz       = 240,
        .min_freq_mhz       = 80,
        .light_sleep_enable = true,
    };
    esp_err_t err = esp_pm_configure(&pm_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_pm_configure(80..240MHz, light_sleep) failed: %s", esp_err_to_name(err));
        return err;
    }

    if (!s_no_ls_lock) {
        err = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "orb_screen_on", &s_no_ls_lock);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_pm_lock_create failed: %s", esp_err_to_name(err));
            return err;
        }
    }
    pm_set_no_light_sleep(true);
    ESP_LOGI(TAG, "ESP32-S3 PM configured: DFS 80-240 MHz + tickless auto light sleep (gated by screen)");
    return ESP_OK;
#else
    ESP_LOGW(TAG, "CONFIG_PM_ENABLE is disabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

void orb_hal_power_apply_wifi_ps(bool screen_off)
{
    wifi_ps_type_t ps = screen_off
                      ? WIFI_PS_MAX_MODEM
                      : (orb_net_is_realtime_ps_active() ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM);
    esp_err_t err = esp_wifi_set_ps(ps);
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGD(TAG, "esp_wifi_set_ps(%d): %s", (int)ps, esp_err_to_name(err));
    }
}

esp_err_t orb_hal_power_init(void)
{
    if (!s_ctrl_sem) s_ctrl_sem = xSemaphoreCreateBinary();
    if (!s_wake_sem) s_wake_sem = xSemaphoreCreateBinary();

    if (s_pwr_ready) {
        return ESP_OK;
    }

    i2c_master_bus_handle_t i2c_bus = bsp_i2c_get_handle();
    if (!i2c_bus) {
        ESP_LOGE(TAG, "Shared BSP I2C bus unavailable");
        return ESP_ERR_INVALID_STATE;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address  = AXP2101_I2C_ADDR,
        .scl_speed_hz    = CONFIG_BSP_I2C_CLK_SPEED_HZ,
    };
    esp_err_t err = i2c_master_bus_add_device(i2c_bus, &dev_cfg, &s_axp_dev);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to register AXP2101 on I2C bus: %s", esp_err_to_name(err));
        return err;
    }

    uint8_t chip_id = 0;
    err = axp_read_reg(AXP2101_REG_IC_TYPE, &chip_id);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "AXP2101 not responding at 0x34 (%s)", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "AXP2101 detected (IC_TYPE=0x%02X, expected 0x%02X)", chip_id, AXP2101_CHIP_ID_EXPECTED);
    s_pwr_ready = true;
    return ESP_OK;
}

bool orb_hal_power_read(orb_power_status_t *out)
{
    if (!out) return false;
    out->percent     = -1;
    out->charging    = false;
    out->usb_present = false;

    if (!s_pwr_ready) {
        return false;
    }

    uint8_t st1 = 0, st2 = 0, pct = 0;
    if (axp_read_reg(AXP2101_REG_STATUS1, &st1) != ESP_OK ||
        axp_read_reg(AXP2101_REG_STATUS2, &st2) != ESP_OK) {
        return false;
    }

    /* STATUS1 bit 5 = VBUS good; STATUS2 bits [6:5] == 0b01 means charging */
    out->usb_present = ((st1 >> 5) & 0x01) != 0;
    out->charging    = (((st2 >> 5) & 0x03) == 0x01);

    if (axp_read_reg(AXP2101_REG_BAT_PERCENT, &pct) == ESP_OK && pct <= 100) {
        out->percent = (int)pct;
    }
    return true;
}

void orb_hal_power_request_screen_off(bool due_to_facedown)
{
    uint32_t ui_epoch = orb_power_get_state_epoch();
    portENTER_CRITICAL(&s_req_mux);
    s_req_epoch++;
    s_req_facedown = due_to_facedown;
    s_req_sleep = true;
    s_req_sleep_ui_epoch = ui_epoch;
    portEXIT_CRITICAL(&s_req_mux);

    if (s_ctrl_sem) {
        xSemaphoreGive(s_ctrl_sem);
    }
}

void orb_hal_power_notify_screen_on(void)
{
    portENTER_CRITICAL(&s_req_mux);
    s_req_epoch++;
    s_req_sleep = false;
    portEXIT_CRITICAL(&s_req_mux);
}

void orb_hal_power_request_power_off(void)
{
    portENTER_CRITICAL(&s_req_mux);
    s_req_epoch++;
    s_req_poweroff = true;
    s_req_sleep = false;
    portEXIT_CRITICAL(&s_req_mux);

    if (s_ctrl_sem) {
        xSemaphoreGive(s_ctrl_sem);
    }
}

static void execute_power_off_sequence(void)
{
    ESP_LOGI(TAG, "Executing PWR 3s shutdown sequence...");

    /* Wait up to 2 s for PWR button release to prevent instant ext1 re-wake */
    for (int i = 0; i < 40 && orb_hal_buttons_pwr_is_pressed(); i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    (void)orb_hal_display_set_sleep(true, true); /* CO5300 DISPOFF + SLPIN + DSTBON */
    orb_hal_audio_force_pa_off();
    (void)orb_hal_imu_power_down();
    (void)esp_wifi_stop();

    /*
     * Strategy (detailed in docs/power.md):
     *   - Primary on battery: AXP2101 software shutdown (REG 0x10 bit 0 = 1) cuts all
     *     DCDC/LDO rails (~30-50 uA total standby; physical PWR button wakes via PWRON).
     *   - Fallback (USB attached, AXP2101 absent, or if rails stay powered): ESP32-S3
     *     Deep Sleep with ext1 wakeup on GPIO3 (RTC_GPIO3, active-high, pull-down).
     */
    orb_power_status_t st = { .percent = -1, .charging = false, .usb_present = false };
    bool have_axp = orb_hal_power_read(&st);
    if (have_axp && !st.usb_present) {
        uint8_t cfg = 0;
        if (axp_read_reg(AXP2101_REG_COMMON_CFG, &cfg) == ESP_OK) {
            ESP_LOGI(TAG, "Issuing AXP2101 software power-off (REG 0x10 |= 0x01)");
            (void)axp_write_reg(AXP2101_REG_COMMON_CFG, (uint8_t)(cfg | 0x01u));
            vTaskDelay(pdMS_TO_TICKS(150));
        }
    }

    ESP_LOGI(TAG, "Entering ESP32-S3 Deep Sleep (wake source: ext1 GPIO%d ANY_HIGH)", ORB_GPIO_BTN_PWR);
    (void)rtc_gpio_init(ORB_GPIO_BTN_PWR);
    (void)rtc_gpio_set_direction(ORB_GPIO_BTN_PWR, RTC_GPIO_MODE_INPUT_ONLY);
    (void)rtc_gpio_pullup_dis(ORB_GPIO_BTN_PWR);
    (void)rtc_gpio_pulldown_en(ORB_GPIO_BTN_PWR);
    (void)esp_sleep_enable_ext1_wakeup_io(1ULL << ORB_GPIO_BTN_PWR, ESP_EXT1_WAKEUP_ANY_HIGH);
    esp_deep_sleep_start();
}

static bool sleep_request_is_stale(uint32_t req_epoch)
{
    bool stale;
    portENTER_CRITICAL(&s_req_mux);
    stale = (s_req_epoch != req_epoch) || s_req_poweroff;
    portEXIT_CRITICAL(&s_req_mux);
    return stale;
}

static void execute_screen_off_sleep_cycle(bool facedown, uint32_t req_epoch, uint32_t ui_epoch)
{
    /* Allow LVGL task one beat to flush the black wake_shield before pausing */
    vTaskDelay(pdMS_TO_TICKS(35));

    /* Fast-path abort if UI already woke or superseded this sleep request */
    if (sleep_request_is_stale(req_epoch)) {
        ESP_LOGI(TAG, "Sleep request superseded during flush window (epoch=%lu); aborting",
                 (unsigned long)req_epoch);
        return;
    }

    /* Pause LVGL worker BEFORE touching panel hardware so no UI wake can race */
    if (orb_hal_display_pause_lvgl(1000) != ESP_OK) {
        ESP_LOGW(TAG, "Aborting screen-off sleep: failed to pause LVGL worker");
        return;
    }

    /* Authoritative post-pause validation: LVGL is quiescent now */
    bool ui_still_sleeping = false;
    uint8_t restore_bright = 0;
    if (orb_hal_display_lock(1000)) {
        ui_still_sleeping = (orb_power_get_state() == ORB_POWER_STATE_SLEEP) &&
                            (orb_power_get_state_epoch() == ui_epoch);
        restore_bright = orb_power_get_applied_brightness();
        orb_hal_display_unlock();
    }

    if (sleep_request_is_stale(req_epoch) || !ui_still_sleeping) {
        ESP_LOGI(TAG, "Sleep request superseded before panel sleep (epoch=%lu); restoring active UI",
                 (unsigned long)req_epoch);
        if (restore_bright > 0u) {
            (void)orb_hal_display_set_brightness(restore_bright);
        }
        (void)orb_hal_display_resume_lvgl();
        return;
    }

    (void)orb_hal_display_panel_sleep(true, false);
    orb_hal_audio_force_pa_off();
    (void)orb_hal_imu_set_low_power_wom(true);
    orb_hal_power_apply_wifi_ps(true);

    orb_power_activity_t wake_src = ORB_POWER_ACT_TOUCH;
    bool imu_already_restored = false;

    for (;;) {
        /* Clear any stale wake semaphore token before arming wake GPIOs */
        if (s_wake_sem) {
            (void)xSemaphoreTake(s_wake_sem, 0);
        }
        arm_wake_gpios(true);
        pm_set_no_light_sleep(false); /* Tickless idle now enters automatic light sleep */

        if (s_wake_sem) {
            (void)xSemaphoreTake(s_wake_sem, portMAX_DELAY);
        } else {
            vTaskDelay(pdMS_TO_TICKS(200));
        }

        pm_set_no_light_sleep(true);
        uint32_t bits = s_wake_bits;
        arm_wake_gpios(false);

        if ((bits & WAKE_BIT_PWR) != 0u) {
            wake_src = ORB_POWER_ACT_BUTTON;
            break;
        }
        if ((bits & WAKE_BIT_TOUCH) != 0u) {
            wake_src = ORB_POWER_ACT_TOUCH;
            break;
        }
        if ((bits & WAKE_BIT_IMU) != 0u) {
            (void)orb_hal_imu_clear_wom_status();
            if (facedown) {
                /*
                 * QMI8658 freezes AX_L..GZ_H while in 21 Hz LP-WoM. Briefly exit WoM
                 * to take a fresh gravity reading; re-enter WoM if still face-down.
                 */
                (void)orb_hal_imu_set_low_power_wom(false);
                vTaskDelay(pdMS_TO_TICKS(15));
                orb_imu_data_t sample;
                if (orb_hal_imu_read(&sample) && sample.valid) {
                    orb_imu_cal_apply(&sample);
                    if (sample.az < -0.25f) {
                        (void)orb_hal_imu_set_low_power_wom(true);
                        continue;
                    }
                }
                imu_already_restored = true;
                wake_src = ORB_POWER_ACT_FLIP_UP;
            } else {
                wake_src = ORB_POWER_ACT_IMU_MOTION;
            }
            break;
        }
        break;
    }

    /* Restore active peripherals and wake panel while LVGL is still paused */
    orb_hal_power_apply_wifi_ps(false);
    if (!imu_already_restored) {
        (void)orb_hal_imu_set_low_power_wom(false);
    }
    (void)orb_hal_display_panel_sleep(false, false);

    /*
     * Synchronize UI state, wake-gesture guards, and forced panel brightness
     * BEFORE resuming the LVGL worker so the waking touch/PWR press cannot race
     * ahead of orb_power_wake() and trigger an unintended app click or Go-Home.
     */
    bool woke_ui = false;
    if (orb_hal_display_lock(1000)) {
        bool pwr_held = (wake_src == ORB_POWER_ACT_BUTTON) && orb_hal_buttons_sync_wake_pwr();
        orb_power_wake(wake_src);
        if (pwr_held) {
            orb_power_swallow_button_until_release(ORB_BTN_PWR);
        }
        woke_ui = true;
        orb_hal_display_unlock();
    }
    if (!woke_ui) {
        (void)orb_hal_display_set_brightness(orb_power_get_brightness());
    }

    /* Resumes LVGL worker and queues one touch sample via esp_lv_adapter_touch_notify_interrupt() */
    (void)orb_hal_display_resume_lvgl();
}

void orb_hal_power_service_sleep_wait(void)
{
    if (!s_ctrl_sem) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        return;
    }

    (void)xSemaphoreTake(s_ctrl_sem, pdMS_TO_TICKS(1000));

    bool do_poweroff = false;
    bool do_sleep = false;
    bool fd = false;
    uint32_t req_ep = 0;
    uint32_t ui_ep = 0;

    portENTER_CRITICAL(&s_req_mux);
    if (s_req_poweroff) {
        do_poweroff = true;
        s_req_poweroff = false;
        s_req_sleep = false;
    } else if (s_req_sleep) {
        do_sleep = true;
        fd = s_req_facedown;
        req_ep = s_req_epoch;
        ui_ep = s_req_sleep_ui_epoch;
        s_req_sleep = false;
    }
    portEXIT_CRITICAL(&s_req_mux);

    if (do_poweroff) {
        execute_power_off_sequence();
        return;
    }

    if (do_sleep) {
        execute_screen_off_sleep_cycle(fd, req_ep, ui_ep);
    }
}
