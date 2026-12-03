#include "orb_hal.h"
#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "esp_log.h"

/* qmi8658.h defines M_PI; undefine first if math.h already provided it */
#ifdef M_PI
#undef M_PI
#endif
#include "qmi8658.h"

static const char *TAG = "orb_hal_imu";
static qmi8658_dev_t s_qmi;
static bool          s_imu_ready = false;

esp_err_t orb_hal_imu_init(void)
{
    if (s_imu_ready) {
        return ESP_OK;
    }

    /* Configure QMI8658 INT1 pin (GPIO21 per 1.75C schematic) as input for future wake/motion IRQ. */
    gpio_config_t int_cfg = {
        .pin_bit_mask = (1ULL << ORB_GPIO_IMU_INT1),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&int_cfg);

    i2c_master_bus_handle_t i2c_bus = bsp_i2c_get_handle();
    if (!i2c_bus) {
        ESP_LOGE(TAG, "Shared BSP I2C bus unavailable");
        return ESP_ERR_INVALID_STATE;
    }

    /*
     * Address QMI8658_ADDRESS_HIGH (0x6B) per official Waveshare example
     * `examples/esp-idf/04_Immersive_block/main/main.c`.
     */
    esp_err_t err = qmi8658_init(&s_qmi, i2c_bus, QMI8658_ADDRESS_HIGH);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "QMI8658 init failed at 0x6B (%s); IMU disabled", esp_err_to_name(err));
        return err;
    }

    qmi8658_set_accel_range(&s_qmi, QMI8658_ACCEL_RANGE_8G);
    qmi8658_set_accel_odr(&s_qmi, QMI8658_ACCEL_ODR_125HZ);
    qmi8658_set_accel_unit_mps2(&s_qmi, false); /* Output in g to match orb_imu_data_t */

    qmi8658_set_gyro_range(&s_qmi, QMI8658_GYRO_RANGE_512DPS);
    qmi8658_set_gyro_odr(&s_qmi, QMI8658_GYRO_ODR_125HZ);
    qmi8658_set_gyro_unit_rads(&s_qmi, false); /* Output in deg/s */

    /* Enable accel + gyro low-pass filter (CTRL5 = 0x33) */
    qmi8658_write_register(&s_qmi, QMI8658_CTRL5, 0x33);

    s_imu_ready = true;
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
