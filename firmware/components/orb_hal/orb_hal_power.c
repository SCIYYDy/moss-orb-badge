#include "orb_hal.h"
#include "bsp/esp-bsp.h"
#include "driver/i2c_master.h"
#include "esp_log.h"

/*
 * AXP2101 register reference:
 * Waveshare `examples/esp-idf/01_AXP2101/main/axp2101_registers.h`
 */
#define AXP2101_I2C_ADDR         0x34
#define AXP2101_CHIP_ID_EXPECTED 0x4A
#define AXP2101_REG_STATUS1      0x00
#define AXP2101_REG_STATUS2      0x01
#define AXP2101_REG_IC_TYPE      0x03
#define AXP2101_REG_BAT_PERCENT  0xA4

static const char *TAG = "orb_hal_pwr";
static i2c_master_dev_handle_t s_axp_dev = NULL;
static bool                    s_pwr_ready = false;

static esp_err_t axp_read_reg(uint8_t reg, uint8_t *val)
{
    if (!s_axp_dev || !val) return ESP_ERR_INVALID_STATE;
    return i2c_master_transmit_receive(s_axp_dev, &reg, 1, val, 1, 50);
}

esp_err_t orb_hal_power_init(void)
{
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

    /*
     * TODO(hardware): Verify power rail voltages (ALDO/BLDO/DLDO for AMOLED & audio),
     * charge current/termination limits, ADC fuel-gauge enable (REG 0x30), and
     * PWRON key IRQ routing against `01_AXP2101/main/port_axp2101.cpp` on real hardware.
     */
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
