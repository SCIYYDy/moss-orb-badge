#include "orb_hal.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"

#define BTN_DEBOUNCE_MS        30
#define BTN_PWR_LONG_PRESS_MS  3000
#define BTN_BOOT_LONG_PRESS_MS 800

typedef struct {
    gpio_num_t   gpio;
    orb_btn_id_t id;
    int          active_level;
    uint32_t     long_press_ms;
    bool         stable_pressed;
    bool         raw_last;
    bool         long_sent;
    uint32_t     last_change_ms;
    uint32_t     press_start_ms;
} btn_state_t;

static const char *TAG = "orb_hal_btn";

/*
 * Button pinout:
 *   - PWR:  GPIO3, pressed = HIGH (per hardware spec; TODO(hardware): verify pull-down
 *           requirement and active level on real 1.75C board; also confirm whether AXP2101
 *           long-press forces hardware power-off at 4s/6s).
 *   - BOOT: GPIO0, pressed = LOW with internal pull-up (confirmed in Waveshare
 *           `examples/esp-idf/04_Immersive_block/main/main.c`).
 */
static btn_state_t s_btns[2] = {
    { .gpio = ORB_GPIO_BTN_PWR,  .id = ORB_BTN_PWR,  .active_level = 1, .long_press_ms = BTN_PWR_LONG_PRESS_MS },
    { .gpio = ORB_GPIO_BTN_BOOT, .id = ORB_BTN_BOOT, .active_level = 0, .long_press_ms = BTN_BOOT_LONG_PRESS_MS },
};

static bool s_btns_ready = false;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

esp_err_t orb_hal_buttons_init(void)
{
    if (s_btns_ready) {
        return ESP_OK;
    }

    /* PWR button: GPIO3, active-high -> enable weak pull-down */
    gpio_config_t pwr_cfg = {
        .pin_bit_mask = (1ULL << ORB_GPIO_BTN_PWR),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&pwr_cfg);
    if (err != ESP_OK) return err;

    /* BOOT button: GPIO0, active-low -> enable internal pull-up */
    gpio_config_t boot_cfg = {
        .pin_bit_mask = (1ULL << ORB_GPIO_BTN_BOOT),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&boot_cfg);
    if (err != ESP_OK) return err;

    uint32_t t = now_ms();
    for (int i = 0; i < 2; i++) {
        bool pressed = (gpio_get_level(s_btns[i].gpio) == s_btns[i].active_level);
        s_btns[i].stable_pressed = pressed;
        s_btns[i].raw_last = pressed;
        s_btns[i].last_change_ms = t;
    }

    s_btns_ready = true;
    ESP_LOGI(TAG, "Buttons initialized (PWR=GPIO%d active-high, BOOT=GPIO%d active-low)",
             ORB_GPIO_BTN_PWR, ORB_GPIO_BTN_BOOT);
    return ESP_OK;
}

bool orb_hal_buttons_poll(orb_btn_event_t *out)
{
    if (!s_btns_ready || !out) return false;

    uint32_t t = now_ms();
    for (int i = 0; i < 2; i++) {
        btn_state_t *b = &s_btns[i];
        bool raw = (gpio_get_level(b->gpio) == b->active_level);

        if (raw != b->raw_last) {
            b->raw_last = raw;
            b->last_change_ms = t;
        }

        if ((t - b->last_change_ms) >= BTN_DEBOUNCE_MS && raw != b->stable_pressed) {
            b->stable_pressed = raw;
            if (raw) {
                b->press_start_ms = t;
                b->long_sent = false;
                out->id = b->id;
                out->type = ORB_BTN_EVT_PRESS;
                out->timestamp_ms = t;
                return true;
            } else {
                out->id = b->id;
                out->type = b->long_sent ? ORB_BTN_EVT_RELEASE : ORB_BTN_EVT_SHORT_CLICK;
                out->timestamp_ms = t;
                return true;
            }
        }

        if (b->stable_pressed && !b->long_sent && (t - b->press_start_ms) >= b->long_press_ms) {
            b->long_sent = true;
            out->id = b->id;
            out->type = ORB_BTN_EVT_LONG_PRESS;
            out->timestamp_ms = t;
            return true;
        }
    }

    return false;
}

bool orb_hal_buttons_pwr_is_pressed(void)
{
    if (!s_btns_ready) return false;
    return gpio_get_level(ORB_GPIO_BTN_PWR) == s_btns[0].active_level;
}

bool orb_hal_buttons_sync_wake_pwr(void)
{
    if (!s_btns_ready) return false;

    btn_state_t *pwr = &s_btns[0];
    uint32_t t = now_ms();
    bool pressed = (gpio_get_level(pwr->gpio) == pwr->active_level);

    pwr->stable_pressed = pressed;
    pwr->raw_last = pressed;
    pwr->long_sent = false;
    pwr->last_change_ms = t;
    if (pressed) {
        pwr->press_start_ms = t;
    }
    return pressed;
}
