#include "orb_hal.h"
#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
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
#define QMI8658_REG_RESET         0x60u /* Soft reset: write 0xB0, wait 15 ms */
#define QMI8658_RESET_MAGIC       0xB0u
#define QMI8658_CTRL1_DEFAULT             0x60u /* ADDR_AI=1, little-endian, internal 2 MHz osc enabled */
#define QMI8658_CTRL8_HANDSHAKE_STATUSINT 0x80u /* bit 7: CTRL9 handshake via STATUSINT.CmdDone, NOT INT1 */
#define QMI8658_CTRL9_CMD_NOP             0x00u
#define QMI8658_CTRL9_CMD_WOM             0x08u
#define QMI8658_CTRL1_INT1_EN             0x08u
#define QMI8658_WOM_THRESH_MG             120u  /* ~0.12g pick-up threshold (ignores desk hum) */
#define QMI8658_WOM_CFG_INT1_HIGH         0x04u /* INT1 initial LOW -> HIGH on motion, 4-sample (~190ms) blanking */

/*
 * Explicit QMI8658 scale factors for active mode:
 *   Accel +/-8g    -> 4096 LSB/g   (NOTE: waveshare__qmi8658's qmi8658_read_sensor_data()
 *                                   returns mg = raw*1000/4096 when accel_unit_mps2=false,
 *                                   so we read raw 12-byte AX_L..GZ_H registers directly
 *                                   and scale to g and deg/s here without unit ambiguity.)
 *   Gyro +/-1024dps -> 32 LSB/(deg/s) (avoids clipping at +/-512 dps during vigorous wrist shake)
 */
#define QMI8658_ACCEL_LSB_PER_G   4096.0f
#define QMI8658_GYRO_LSB_PER_DPS  32.0f

static const char *TAG = "orb_hal_imu";
static qmi8658_dev_t     s_qmi;
static SemaphoreHandle_t s_imu_mtx    = NULL;
static bool              s_imu_ready  = false;
static bool              s_wom_active = false;
static volatile bool     s_diag_on    = false;
static TaskHandle_t      s_diag_task  = NULL;

typedef struct {
    int16_t raw_ax, raw_ay, raw_az;
    int16_t raw_gx, raw_gy, raw_gz;
    float   sens_ax, sens_ay, sens_az; /* Sensor-frame acceleration in g */
    float   sens_gx, sens_gy, sens_gz; /* Sensor-frame angular rate in deg/s */
} qmi_raw_sample_t;

static void map_sensor_to_body(const qmi_raw_sample_t *s, orb_imu_data_t *out)
{
    /*
     * Calibrated Waveshare ESP32-S3-Touch-AMOLED-1.75C PCB axis mapping
     * (verified via 6-pose real-board capture imu-6pose-capture-v3-20261209-140708.log):
     *   - Face-up flat:       sens=(+0.01, -0.02, +1.04)g -> body=(-0.02, +0.01, +1.04)g
     *   - Face-down flat:     sens=(+0.02,  0.00, -0.97)g -> body=( 0.00, +0.02, -0.97)g
     *   - Tilt left  ~45 deg: sens=(+0.11, -0.68, +0.77)g -> body=(-0.68, +0.11, +0.77)g (-X)
     *   - Tilt right ~45 deg: sens=(+0.19, +0.72, +0.70)g -> body=(+0.72, +0.19, +0.70)g (+X)
     *   - Tilt fwd   ~45 deg: sens=(-0.41, -0.01, +0.94)g -> body=(-0.01, -0.41, +0.94)g (-Y)
     *   - Tilt back  ~45 deg: sens=(+0.67, -0.07, +0.79)g -> body=(-0.07, +0.67, +0.79)g (+Y)
     * Screen body frame: +X=right, +Y=down, +Z=out-of-screen (face-up +1.0g).
     */
    out->ax    = s->sens_ay;
    out->ay    = s->sens_ax;
    out->az    = s->sens_az;
    out->gx    = s->sens_gy;
    out->gy    = s->sens_gx;
    out->gz    = s->sens_gz;
    out->valid = true;
}

static bool read_raw_locked(qmi_raw_sample_t *out)
{
    uint8_t buf[12];
    if (qmi8658_read_register(&s_qmi, QMI8658_AX_L, buf, sizeof(buf)) != ESP_OK) {
        return false;
    }
    out->raw_ax = (int16_t)((buf[1] << 8) | buf[0]);
    out->raw_ay = (int16_t)((buf[3] << 8) | buf[2]);
    out->raw_az = (int16_t)((buf[5] << 8) | buf[4]);
    out->raw_gx = (int16_t)((buf[7] << 8) | buf[6]);
    out->raw_gy = (int16_t)((buf[9] << 8) | buf[8]);
    out->raw_gz = (int16_t)((buf[11] << 8) | buf[10]);

    const float accel_div = (s_qmi.accel_lsb_div > 0) ? (float)s_qmi.accel_lsb_div : QMI8658_ACCEL_LSB_PER_G;
    const float gyro_div  = (s_qmi.gyro_lsb_div > 0)  ? (float)s_qmi.gyro_lsb_div  : QMI8658_GYRO_LSB_PER_DPS;

    out->sens_ax = (float)out->raw_ax / accel_div;
    out->sens_ay = (float)out->raw_ay / accel_div;
    out->sens_az = (float)out->raw_az / accel_div;
    out->sens_gx = (float)out->raw_gx / gyro_div;
    out->sens_gy = (float)out->raw_gy / gyro_div;
    out->sens_gz = (float)out->raw_gz / gyro_div;
    return true;
}

static void imu_diag_task_fn(void *arg)
{
    (void)arg;
    for (;;) {
        while (!s_diag_on) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
        ESP_LOGI(TAG, "IMU 10 Hz diagnostic logging STARTED (screen face-down sleep suppressed while active)");
        while (s_diag_on) {
            qmi_raw_sample_t raw;
            bool ok = false;
            if (s_imu_ready && s_imu_mtx && xSemaphoreTake(s_imu_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
                ok = read_raw_locked(&raw);
                xSemaphoreGive(s_imu_mtx);
            }
            if (ok) {
                orb_imu_data_t body;
                map_sensor_to_body(&raw, &body);
                ESP_LOGI(TAG,
                         "[IMU_DIAG] raw_a=(%6d,%6d,%6d) sens_g=(%+6.3f,%+6.3f,%+6.3f) body_g=(%+6.3f,%+6.3f,%+6.3f) raw_g=(%6d,%6d,%6d) dps=(%+6.1f,%+6.1f,%+6.1f)",
                         (int)raw.raw_ax, (int)raw.raw_ay, (int)raw.raw_az,
                         raw.sens_ax, raw.sens_ay, raw.sens_az,
                         body.ax, body.ay, body.az,
                         (int)raw.raw_gx, (int)raw.raw_gy, (int)raw.raw_gz,
                         raw.sens_gx, raw.sens_gy, raw.sens_gz);
            } else {
                ESP_LOGW(TAG, "[IMU_DIAG] read failed (ready=%d)", s_imu_ready ? 1 : 0);
            }
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        ESP_LOGI(TAG, "IMU 10 Hz diagnostic logging STOPPED");
    }
}

void orb_hal_imu_set_diag(bool enable)
{
    if (enable == s_diag_on) return;
    s_diag_on = enable;
    if (enable) {
        if (!s_diag_task) {
            if (xTaskCreatePinnedToCoreWithCaps(imu_diag_task_fn, "orb_imu_diag",
                                                3072, NULL, 2, &s_diag_task, 0,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
                xTaskCreatePinnedToCore(imu_diag_task_fn, "orb_imu_diag",
                                        3072, NULL, 2, &s_diag_task, 0);
            }
        } else {
            xTaskNotifyGive(s_diag_task);
        }
    }
}

bool orb_hal_imu_is_diag(void)
{
    return s_diag_on;
}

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

    qmi8658_set_gyro_range(&s_qmi, QMI8658_GYRO_RANGE_1024DPS);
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

    if (!s_imu_mtx) {
        s_imu_mtx = xSemaphoreCreateMutex();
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

    /*
     * QMI8658 stays powered by AXP2101 across ESP32-S3 software resets.
     * Issue a full chip soft-reset (RESET reg 0x60 = 0xB0) on every boot so any
     * prior WoM/CTRL9 latch is cleanly cleared before configuring 125 Hz active mode.
     */
    (void)qmi8658_write_register(&s_qmi, QMI8658_REG_RESET, QMI8658_RESET_MAGIC);
    vTaskDelay(pdMS_TO_TICKS(20));
    (void)qmi8658_write_register(&s_qmi, QMI8658_CTRL1, QMI8658_CTRL1_DEFAULT);
    (void)qmi8658_write_register(&s_qmi, QMI8658_CTRL8, QMI8658_CTRL8_HANDSHAKE_STATUSINT);
    (void)configure_active_mode();
    vTaskDelay(pdMS_TO_TICKS(15));
    uint8_t c1 = 0, c2 = 0, c3 = 0, c7 = 0, c8 = 0, s0 = 0, s1 = 0;
    (void)qmi8658_read_register(&s_qmi, QMI8658_CTRL1, &c1, 1);
    (void)qmi8658_read_register(&s_qmi, QMI8658_CTRL2, &c2, 1);
    (void)qmi8658_read_register(&s_qmi, QMI8658_CTRL3, &c3, 1);
    (void)qmi8658_read_register(&s_qmi, QMI8658_CTRL7, &c7, 1);
    (void)qmi8658_read_register(&s_qmi, QMI8658_CTRL8, &c8, 1);
    (void)qmi8658_read_register(&s_qmi, QMI8658_STATUS0, &s0, 1);
    (void)qmi8658_read_register(&s_qmi, QMI8658_STATUS1, &s1, 1);
    s_imu_ready = true;
    s_wom_active = false;
    ESP_LOGI(TAG, "QMI8658 IMU initialized on BSP I2C1 (addr=0x6B, INT1=GPIO%d, C1=%02X C2=%02X C3=%02X C7=%02X C8=%02X S0=%02X S1=%02X)",
             ORB_GPIO_IMU_INT1, c1, c2, c3, c7, c8, s0, s1);
    return ESP_OK;
}

bool orb_hal_imu_read(orb_imu_data_t *out)
{
    if (!out) return false;
    if (!s_imu_ready) {
        out->valid = false;
        return false;
    }

    if (s_diag_on) {
        /* Hold neutral face-up reading to UI during 6-pose raw diagnostic capture */
        out->ax = 0.0f;
        out->ay = 0.0f;
        out->az = 1.0f;
        out->gx = 0.0f;
        out->gy = 0.0f;
        out->gz = 0.0f;
        out->valid = true;
        return true;
    }

    qmi_raw_sample_t raw;
    bool ok = false;
    if (s_imu_mtx) {
        if (xSemaphoreTake(s_imu_mtx, pdMS_TO_TICKS(20)) == pdTRUE) {
            ok = read_raw_locked(&raw);
            xSemaphoreGive(s_imu_mtx);
        }
    } else {
        ok = read_raw_locked(&raw);
    }

    if (!ok) {
        out->valid = false;
        return false;
    }

    map_sensor_to_body(&raw, out);
    return true;
}

bool orb_hal_imu_clear_wom_status(void)
{
    if (!s_imu_ready) return false;
    uint8_t st1 = 0;
    esp_err_t err = ESP_FAIL;
    if (s_imu_mtx && xSemaphoreTake(s_imu_mtx, pdMS_TO_TICKS(50)) == pdTRUE) {
        err = qmi8658_read_register(&s_qmi, QMI8658_STATUS1, &st1, 1);
        xSemaphoreGive(s_imu_mtx);
    } else if (!s_imu_mtx) {
        err = qmi8658_read_register(&s_qmi, QMI8658_STATUS1, &st1, 1);
    }
    if (err != ESP_OK) {
        return false;
    }
    return (st1 & 0x04u) != 0u; /* bit 2 = WoM event flag */
}

esp_err_t orb_hal_imu_set_low_power_wom(bool enable)
{
    if (!s_imu_ready) return ESP_ERR_INVALID_STATE;
    if (enable && s_diag_on) {
        /* Keep QMI8658 in active 125 Hz mode during live IMU diagnostics */
        return ESP_OK;
    }

    if (s_imu_mtx && xSemaphoreTake(s_imu_mtx, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = ESP_OK;
    if (enable) {
        /* 1. Disable sensors (gyro OFF saves ~0.7 mA) */
        err = qmi8658_enable_sensors(&s_qmi, QMI8658_DISABLE_ALL);
        if (err != ESP_OK) goto out;

        /*
         * 2. Route CTRL9 handshake to STATUSINT.CmdDone (CTRL8 bit 7 = 1) so
         *    CTRL9=0x08 never latches INT1 HIGH, and enable INT1 push-pull output.
         */
        (void)qmi8658_write_register(&s_qmi, QMI8658_CTRL8, QMI8658_CTRL8_HANDSHAKE_STATUSINT);
        (void)qmi8658_write_register(&s_qmi, QMI8658_CTRL1,
                                     (uint8_t)(QMI8658_CTRL1_DEFAULT | QMI8658_CTRL1_INT1_EN));

        /* 3. Low-power 21 Hz accel only (~40 uA) */
        qmi8658_set_accel_range(&s_qmi, QMI8658_ACCEL_RANGE_8G);
        qmi8658_set_accel_odr(&s_qmi, QMI8658_ACCEL_ODR_LOWPOWER_21HZ);

        /* 4. Program WoM threshold & INT1 routing (initial LOW -> HIGH on motion) via CTRL9=0x08 */
        qmi8658_write_register(&s_qmi, QMI8658_REG_CAL1_L, QMI8658_WOM_THRESH_MG);
        qmi8658_write_register(&s_qmi, QMI8658_REG_CAL1_H, QMI8658_WOM_CFG_INT1_HIGH);
        (void)qmi_issue_ctrl9(QMI8658_CTRL9_CMD_WOM);

        /* 5. Clear any stale WoM status, enable accel only, and let INT1 settle LOW */
        uint8_t st1 = 0, stint = 0;
        (void)qmi8658_read_register(&s_qmi, QMI8658_STATUS1, &st1, 1);
        err = qmi8658_enable_sensors(&s_qmi, QMI8658_ENABLE_ACCEL);
        vTaskDelay(pdMS_TO_TICKS(5));
        (void)qmi8658_read_register(&s_qmi, QMI8658_STATUS1, &st1, 1);
        (void)qmi8658_read_register(&s_qmi, QMI8658_REG_STATUSINT, &stint, 1);
        int int1_lvl = gpio_get_level(ORB_GPIO_IMU_INT1);
        s_wom_active = (err == ESP_OK);
        ESP_LOGI(TAG, "QMI8658 entered 21 Hz low-power WoM (thresh=%umg, INT1=GPIO%d lvl=%d S1=%02X SI=%02X)",
                 (unsigned)QMI8658_WOM_THRESH_MG, ORB_GPIO_IMU_INT1, int1_lvl, st1, stint);
        goto out;
    }

    /*
     * Exit WoM and cleanly restore 125 Hz 6-axis active mode.
     * Issue a full QMI8658 soft-reset (reg 0x60 = 0xB0) so exiting 21 Hz LP-WoM
     * never leaves CTRL9/WoM state latched and freezing AX_L..GZ_H registers.
     */
    (void)qmi8658_write_register(&s_qmi, QMI8658_REG_RESET, QMI8658_RESET_MAGIC);
    vTaskDelay(pdMS_TO_TICKS(15));
    (void)qmi8658_write_register(&s_qmi, QMI8658_CTRL1, QMI8658_CTRL1_DEFAULT);
    (void)qmi8658_write_register(&s_qmi, QMI8658_CTRL8, QMI8658_CTRL8_HANDSHAKE_STATUSINT);
    err = configure_active_mode();
    s_wom_active = false;
    ESP_LOGI(TAG, "QMI8658 restored 125 Hz active mode (post-WoM soft reset)");

out:
    if (s_imu_mtx) {
        xSemaphoreGive(s_imu_mtx);
    }
    return err;
}

esp_err_t orb_hal_imu_power_down(void)
{
    if (!s_imu_ready) return ESP_OK;
    if (s_imu_mtx && xSemaphoreTake(s_imu_mtx, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_wom_active = false;
    esp_err_t err = qmi8658_enable_sensors(&s_qmi, QMI8658_DISABLE_ALL);
    if (s_imu_mtx) {
        xSemaphoreGive(s_imu_mtx);
    }
    return err;
}
