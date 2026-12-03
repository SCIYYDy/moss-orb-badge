#include "orb_hal.h"
#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_log.h"
#include <math.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const char *TAG = "orb_hal_audio";

static esp_codec_dev_handle_t s_spk_dev = NULL;
static esp_codec_dev_handle_t s_mic_dev = NULL;
static bool                   s_audio_ready = false;

esp_err_t orb_hal_audio_init(void)
{
    if (s_audio_ready) {
        return ESP_OK;
    }

    /*
     * BSP `waveshare/esp32_s3_touch_amoled_1_75c` v3.0.0 exposes:
     *   - `bsp_audio_codec_speaker_init()` -> ES8311 DAC + PA=GPIO46 on I2S1
     *   - `bsp_audio_codec_microphone_init()` -> ES7210 ADC on I2S1
     *
     * TODO(hardware): BSP 3.0.0 `bsp_audio_init(NULL)` defaults I2S to 22050 Hz mono.
     * For Phase 2+ MOSS Live & Meeting Notes (ES7210 dual-mic + MIC3 speaker AEC echo
     * reference), configure I2S TDM 16kHz 4-slot capture and verify ES7210 mic channel
     * mask + gain on real hardware, and move tone synthesis to a dedicated async task
     * so `orb_platform_play_tone()` never blocks the LVGL task.
     */
    s_spk_dev = bsp_audio_codec_speaker_init();
    if (!s_spk_dev) {
        ESP_LOGW(TAG, "ES8311 speaker codec init failed");
    } else {
        esp_codec_dev_set_out_vol(s_spk_dev, 65);
    }

    s_mic_dev = bsp_audio_codec_microphone_init();
    if (!s_mic_dev) {
        ESP_LOGW(TAG, "ES7210 microphone codec init failed");
    }

    s_audio_ready = (s_spk_dev != NULL || s_mic_dev != NULL);
    ESP_LOGI(TAG, "Audio codecs initialized (ES8311 spk=%s, ES7210 mic=%s, PA=GPIO%d)",
             s_spk_dev ? "ok" : "fail", s_mic_dev ? "ok" : "fail", BSP_POWER_AMP_IO);
    return s_audio_ready ? ESP_OK : ESP_FAIL;
}

esp_err_t orb_hal_audio_play_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    if (!s_spk_dev || freq_hz == 0 || duration_ms == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Cap synchronous skeleton beep to 120ms; TODO(hardware): move to async audio queue */
    if (duration_ms > 120) {
        duration_ms = 120;
    }

    const uint32_t sample_rate = 22050;
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel         = 1,
        .sample_rate     = sample_rate,
    };

    if (esp_codec_dev_open(s_spk_dev, &fs) != ESP_CODEC_DEV_OK) {
        return ESP_FAIL;
    }

    size_t samples = (sample_rate * duration_ms) / 1000;
    int16_t chunk[256];
    size_t generated = 0;

    while (generated < samples) {
        size_t n = samples - generated;
        if (n > 256) n = 256;
        for (size_t i = 0; i < n; i++) {
            size_t idx = generated + i;
            float env = 1.0f;
            if (idx < 64) env = (float)idx / 64.0f;
            else if (samples - idx < 64) env = (float)(samples - idx) / 64.0f;
            float s = sinf(2.0f * (float)M_PI * (float)freq_hz * (float)idx / (float)sample_rate);
            chunk[i] = (int16_t)(s * env * 6000.0f);
        }
        esp_codec_dev_write(s_spk_dev, chunk, (int)(n * sizeof(int16_t)));
        generated += n;
    }

    esp_codec_dev_close(s_spk_dev);
    return ESP_OK;
}

esp_err_t orb_hal_audio_read_mic(void *dst, size_t bytes, size_t *bytes_read)
{
    if (bytes_read) *bytes_read = 0;
    if (!s_mic_dev || !dst || bytes == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    /* TODO(hardware): Open ES7210 with verified TDM channel map (MIC1/MIC2 + MIC3 AEC ref) */
    int ret = esp_codec_dev_read(s_mic_dev, dst, (int)bytes);
    if (ret != ESP_CODEC_DEV_OK) {
        return ESP_FAIL;
    }
    if (bytes_read) *bytes_read = bytes;
    return ESP_OK;
}
