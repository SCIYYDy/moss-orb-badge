#include "orb_hal.h"
#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* qmi8658.h defines M_PI; undefine first if math.h already provided it */
#ifdef M_PI
#undef M_PI
#endif
#include "qmi8658.h"

/* QMI8658 Wake-on-Motion registers & CTRL9 command (per QMI8658C datasheet) */
#define QMI8658_REG_CAL1_L        0x0Bu /* WoM threshold: 1 mg/LSB */
#define QMI8658_REG_CAL1_H        0x0Cu /* [7:6] INT pin & init level, [5:0] blanking samples */
#define QMI8658_REG_STATUSINT     0x2Du /* bit 7 = CmdDone */
#define QMI8658_CTRL9_CMD_NOP     0x00u
#define QMI8658_CTRL9_CMD_WOM     0x08u
#define QMI8658_CTRL1_INT1_EN     0x08u
#define QMI8658_WOM_THRESH_MG     120u  /* ~0.12g pick-up threshold (ignores desk hum) */
#define QMI8658_WOM_CFG_INT1_HIGH 0x02u /* INT1 initial LOW -> HIGH on motion, 2-sample blanking */

static const char *TAG = "orb_hal_imu";
static qmi8658_dev_t s_qmi;
static bool          s_imu_ready = false;
static bool          s_wom_active = false;

static esp_err_t qmi_issue_ctrl9(uint8_t cmd)
{
    esp_err_t err = qmi8658_write_register(&s_qmi, QMI8658_CTRL9, cmd);
    if (err != ESP_OK) return err;

    /* Poll STATUSINT bit 7 (CmdDone) up to 25 ms */
    for (int i = 0; i < 25; i++) {
        uint8_t st = 0;
        if (qmi8658_read_register(&s_qmi, QMI8658_REG_STATUSINT, &st, 1) == ESP_OK &&
            (st & 0x80u) != 0u) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    return qmi8658_write_register(&s_qmi, QMI8658_CTRL9, QMI8658_CTRL9_CMD_NOP);
}

static esp_err_t configure_active_mode(void)
{
    esp_err_t err = qmi8658_enable_sensors(&s_qmi, QMI8658_DISABLE_ALL);
    if (err != ESP_OK) return err;

    qmi8658_set_accel_range(&s_qmi, QMI8658_ACCEL_RANGE_8G);
    qmi8658_set_accel_odr(&s_qmi, QMI8658_ACCEL_ODR_125HZ);
    qmi8658_set_accel_unit_mps2(&s_qmi, false); /* Output in g to match orb_imu_data_t */

    qmi8658_set_gyro_range(&s_qmi, QMI8658_GYRO_RANGE_512DPS);
    qmi8658_set_gyro_odr(&s_qmi, QMI8658_GYRO_ODR_125HZ);
    qmi8658_set_gyro_unit_rads(&s_qmi, false); /* Output in deg/s */

    /* Enable accel + gyro low-pass filter (CTRL5 = 0x33) */
    qmi8658_write_register(&s_qmi, QMI8658_CTRL5, 0x33);
    return qmi8658_enable_sensors(&s_qmi, QMI8658_ENABLE_ACCEL | QMI8658_ENABLE_GYRO);
}

esp_err_t orb_hal_imu_init(void)
{
    if (s_imu_ready) {
        return ESP_OK;
    }

    /* Configure QMI8658 INT1 pin (GPIO21 per 1.75C schematic) as input with pull-down */
    gpio_config_t int_cfg = {
        .pin_bit_mask = (1ULL << ORB_GPIO_IMU_INT1),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&int_cfg);

    i2c_master_bus_handle_t i2c_bus = bsp_i2c_get_handle();
    if (!i2c_bus) {
        ESP_LOGE(TAG, "Shared BSP I2C bus unavailable");
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = qmi8658_init(&s_qmi, i2c_bus, QMI8658_ADDRESS_HIGH);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "QMI8658 init failed at 0x6B (%s); IMU disabled", esp_err_to_name(err));
        return err;
    }

    (void)configure_active_mode();
    s_imu_ready = true;
    s_wom_active = false;
    ESP_LOGI(TAG, "QMI8658 IMU initialized on BSP I2C1 (addr=0x6B, INT1=GPIO%d)", ORB_GPIO_IMU_INT1);
    return ESP_OK;
}

bool orb_hal_imu_read(orb_imu_data_t *out)
{
    if (!out) return false;
    if (!s_imu_ready) {
        out->valid = false;
        return false;
    }

    qmi8658_data_t raw;
    if (qmi8658_read_sensor_data(&s_qmi, &raw) != ESP_OK) {
        out->valid = false;
        return false;
    }

    /*
     * TODO(hardware): Verify physical PCB mounting axis orientation vs screen X/Y/Z
     * once the Waveshare 1.75C board arrives (swap/negate ax/ay/az as needed so
     * +X=right, +Y=down, +Z=out-of-screen face-up +1.0g).
     */
    out->ax    = raw.accelX;
    out->ay    = raw.accelY;
    out->az    = raw.accelZ;
    out->gx    = raw.gyroX;
    out->gy    = raw.gyroY;
    out->gz    = raw.gyroZ;
    out->valid = true;
    return true;
}

bool orb_hal_imu_clear_wom_status(void)
{
    if (!s_imu_ready) return false;
    uint8_t st1 = 0;
    if (qmi8658_read_register(&s_qmi, QMI8658_STATUS1, &st1, 1) != ESP_OK) {
        return false;
    }
    return (st1 & 0x04u) != 0u; /* bit 2 = WoM event flag */
}

esp_err_t orb_hal_imu_set_low_power_wom(bool enable)
{
    if (!s_imu_ready) return ESP_ERR_INVALID_STATE;

    if (enable) {
        /* 1. Disable sensors (gyro OFF saves ~0.7 mA) */
        esp_err_t err = qmi8658_enable_sensors(&s_qmi, QMI8658_DISABLE_ALL);
        if (err != ESP_OK) return err;

        /* 2. Low-power 21 Hz accel only (~40 uA) */
        qmi8658_set_accel_range(&s_qmi, QMI8658_ACCEL_RANGE_8G);
        qmi8658_set_accel_odr(&s_qmi, QMI8658_ACCEL_ODR_LOWPOWER_21HZ);

        /* 3. Program WoM threshold & INT1 routing via CTRL9=0x08 */
        qmi8658_write_register(&s_qmi, QMI8658_REG_CAL1_L, QMI8658_WOM_THRESH_MG);
        qmi8658_write_register(&s_qmi, QMI8658_REG_CAL1_H, QMI8658_WOM_CFG_INT1_HIGH);
        (void)qmi_issue_ctrl9(QMI8658_CTRL9_CMD_WOM);

        /* 4. Enable INT1 pin output in CTRL1 (preserve auto-increment bit 6) */
        uint8_t ctrl1 = 0x40u;
        (void)qmi8658_read_register(&s_qmi, QMI8658_CTRL1, &ctrl1, 1);
        qmi8658_write_register(&s_qmi, QMI8658_CTRL1, (uint8_t)(ctrl1 | QMI8658_CTRL1_INT1_EN));

        /* 5. Clear any stale WoM status & enable accel only */
        (void)orb_hal_imu_clear_wom_status();
        err = qmi8658_enable_sensors(&s_qmi, QMI8658_ENABLE_ACCEL);
        s_wom_active = (err == ESP_OK);
        ESP_LOGI(TAG, "QMI8658 entered 21 Hz low-power WoM (thresh=%umg, INT1=GPIO%d)",
                 (unsigned)QMI8658_WOM_THRESH_MG, ORB_GPIO_IMU_INT1);
        return err;
    }

    /* Exit WoM and restore 125 Hz 6-axis active mode */
    (void)orb_hal_imu_clear_wom_status();
    (void)qmi8658_enable_sensors(&s_qmi, QMI8658_DISABLE_ALL);
    qmi8658_write_register(&s_qmi, QMI8658_REG_CAL1_L, 0x00u);
    qmi8658_write_register(&s_qmi, QMI8658_REG_CAL1_H, 0x00u);
    (void)qmi_issue_ctrl9(QMI8658_CTRL9_CMD_WOM);

    esp_err_t err = configure_active_mode();
    s_wom_active = false;
    ESP_LOGI(TAG, "QMI8658 restored 125 Hz active mode");
    return err;
}

esp_err_t orb_hal_imu_power_down(void)
{
    if (!s_imu_ready) return ESP_OK;
    s_wom_active = false;
    return qmi8658_enable_sensors(&s_qmi, QMI8658_DISABLE_ALL);
}
