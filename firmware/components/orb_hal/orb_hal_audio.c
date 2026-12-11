#include "orb_hal.h"
#include "orb_platform.h"
#include "orb_platform_audio.h"
#include "orb_volume.h"

#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "driver/i2s_tdm.h"
#include "es7210_adc.h"
#include "es8311_codec.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const char *TAG = "orb_hal_audio";

/* ---- Hardware Topology & Tuning Constants (Waveshare ESP32-S3-Touch-AMOLED-1.75C) ---- */

/*
 * ES7210 4-slot I2S-TDM serialization order (REG12 = 0x02, LRCK 50% duty cycle):
 *   Slot 0 -> physical MIC1 (onboard mic 1)
 *   Slot 1 -> physical MIC3 (speaker loopback AEC reference)
 *   Slot 2 -> physical MIC2 (onboard mic 2)
 *   Slot 3 -> physical MIC4 (unused / NC)
 *
 * NOTE: ES7210 gain masks (`esp_codec_dev_set_in_channel_gain`) index physical
 * MIC1..MIC4 (bits 0..3), NOT TDM slots. Verify slot order & gains on real board
 * via `orb_audio_selftest()`.
 */
#define ORB_ES7210_TDM_SLOTS         4U
#define ORB_ES7210_SLOT_MIC1         0U
#define ORB_ES7210_SLOT_REF          1U
#define ORB_ES7210_SLOT_MIC2         2U
#define ORB_ES7210_SLOT_UNUSED       3U

#define ORB_ES7210_MIC_GAIN_DB       21.0f /* MIC1 & MIC2 PGA: avoids 100% vol echo clipping, +6 dB double-talk headroom */
#define ORB_ES7210_REF_GAIN_DB       27.0f /* MIC3 speaker loopback PGA: lifts ref to -12 dBFS (pk~20k, zero clip) */
#define ORB_ES7210_UNUSED_GAIN_DB    0.0f  /* MIC4 unused / NC */

/*
 * Single-mic + hardware speaker loopback ("MR"): ESP-SR AFE_TYPE_FD / AFE_TYPE_VC
 * only support 1 microphone channel (passing "MMR" wastes CPU/RAM and ignores MIC2).
 */
#ifndef ORB_AUDIO_AFE_DUAL_MIC
#define ORB_AUDIO_AFE_DUAL_MIC       0
#endif

#if ORB_AUDIO_AFE_DUAL_MIC
#define ORB_AFE_INPUT_FORMAT         "MMR"
#define ORB_AFE_INPUT_CHANNELS       3U
#else
#define ORB_AFE_INPUT_FORMAT         "MR"
#define ORB_AFE_INPUT_CHANNELS       2U
#endif

/* Buffer & task sizing */
#define ORB_PLAY_RING_SAMPLES        65536U /* 128 KB in PSRAM = ~4.096 s @ 16 kHz mono s16le */
#define ORB_SFX_BUF_SAMPLES          4096U  /* 8 KB in PSRAM   = 256 ms UI cue @ 16 kHz */
#define ORB_PA_IDLE_TAIL_MS          200U
#define ORB_PA_IDLE_FRAMES           (ORB_PA_IDLE_TAIL_MS / ORB_AUDIO_FRAME_MS) /* 10 x 20ms */
#define ORB_JBUF_MAX_WAIT_MS         1500U  /* Safety cap so stalled partial audio never hangs */
#define ORB_I2S_DMA_DESC_NUM         4U
#define ORB_I2S_DMA_FRAME_NUM        160U   /* 10 ms/desc -> 40 ms DMA ring (~10.2 KB internal DMA) */
#define ORB_REFRAME_FIFO_SAMPLES     2048U  /* PSRAM accumulator to emit exact 320-sample (20 ms) frames */

#define EVT_FEED_DONE_BIT            (1U << 0)
#define EVT_FETCH_DONE_BIT           (1U << 1)
#define EVT_RAW_DONE_BIT             (1U << 2)

/* ---- Static Subsystem State ---- */

static i2s_chan_handle_t            s_i2s_tx_chan  = NULL;
static i2s_chan_handle_t            s_i2s_rx_chan  = NULL;
static const audio_codec_data_if_t *s_i2s_data_if  = NULL;
static const audio_codec_ctrl_if_t *s_spk_ctrl_if  = NULL;
static const audio_codec_ctrl_if_t *s_mic_ctrl_if  = NULL;
static const audio_codec_if_t      *s_es8311_if    = NULL;
static const audio_codec_if_t      *s_es7210_if    = NULL;
static esp_codec_dev_handle_t       s_spk_dev      = NULL;
static esp_codec_dev_handle_t       s_mic_dev      = NULL;
static bool                         s_audio_ready  = false;

/* Playback state (PSRAM ring buffers + internal mutex/semaphore) */
static SemaphoreHandle_t s_play_mtx        = NULL;
static SemaphoreHandle_t s_play_wake_sem   = NULL;
static int16_t          *s_play_ring       = NULL; /* PSRAM: 128 KB */
static size_t            s_play_head       = 0;
static size_t            s_play_tail       = 0;
static size_t            s_play_count      = 0;
static uint64_t          s_played_samples  = 0;
static float             s_play_rms        = 0.0f;
static uint8_t           s_volume          = 70;
static bool              s_pa_enabled      = false;

/* Streaming playback telemetry & adaptive jitter buffer state (protected by s_play_mtx) */
static bool              s_stream_active       = false;
static bool              s_stream_had_audio    = false;
static bool              s_in_underrun         = false;
static orb_jbuf_ctrl_t   s_jbuf                = {0};
static uint32_t          s_stat_min_buf_ms     = UINT32_MAX;
static uint32_t          s_stat_max_buf_ms  = 0;
static uint32_t          s_stat_underruns   = 0;
static uint32_t          s_stat_underrun_ms = 0;
static uint16_t          s_stat_pcm_peak    = 0;
static double            s_stat_rms_sq_sum  = 0.0;
static uint32_t          s_stat_rms_frames  = 0;

/* UI feedback SFX buffer (additive mixed with playback stream) */
static int16_t          *s_sfx_buf         = NULL; /* PSRAM: 8 KB */
static size_t            s_sfx_pos         = 0;
static size_t            s_sfx_len         = 0;
static orb_voice_dsp_t   s_voice_dsp;
static bool              s_duck_target     = false;
static float             s_duck_gain       = 1.0f;
static TaskHandle_t      s_play_task       = NULL;

/* Microphone / AFE capture state */
static SemaphoreHandle_t        s_mic_mtx        = NULL;
static EventGroupHandle_t       s_mic_events     = NULL;
static volatile bool            s_mic_running    = false;
static orb_audio_mic_cb_t       s_mic_cb         = NULL;
static void                    *s_mic_cb_ctx     = NULL;
static float                    s_mic_rms        = 0.0f;
static orb_uplink_dsp_t         s_uplink_dsp     = {0};
static double                   s_mic_pre_sq_sum = 0.0;
static double                   s_mic_post_sq_sum = 0.0;
static uint32_t                 s_mic_stat_frames = 0;
static uint16_t                 s_mic_pre_peak   = 0;
static uint16_t                 s_mic_post_peak  = 0;
static uint32_t                 s_mic_limited_cnt = 0;
static bool                     s_afe_aec_active = false;
static bool                     s_afe_vad_active = false;
static const esp_afe_sr_iface_t *s_afe_handle    = NULL;
static esp_afe_sr_data_t        *s_afe_data      = NULL;
static TaskHandle_t             s_cli_task       = NULL;
static orb_hal_cli_cb_t         s_cli_cb         = NULL;
static StaticTask_t             s_afe_feed_tcb;
static StackType_t             *s_afe_feed_stack = NULL;
static TaskHandle_t             s_afe_feed_task  = NULL;
static TaskHandle_t             s_afe_fetch_task = NULL;
static TaskHandle_t             s_raw_mic_task   = NULL;

/* Lightweight on-demand ERLE telemetry counters for orb_audio_selftest() / `aec_erle` */
static volatile bool            s_erle_meas_active = false;
static double                   s_erle_mic1_sq     = 0.0;
static double                   s_erle_ref_sq      = 0.0;
static uint32_t                 s_erle_feed_n      = 0;
static uint16_t                 s_erle_mic1_pk     = 0;
static uint16_t                 s_erle_ref_pk      = 0;
static double                   s_erle_afe_sq      = 0.0;
static double                   s_erle_post_sq     = 0.0;
static uint32_t                 s_erle_fetch_n     = 0;
static uint32_t                 s_erle_vad_n       = 0;
static uint16_t                 s_erle_afe_pk      = 0;
static uint16_t                 s_erle_post_pk     = 0;

static void selftest_measure_aec_erle(void);

/*
 * Stack budgets (audited by tools/stack/check_stack_frames.py):
 * - orb_afe_feed runs ESP-SR AEC synchronously inside afe_feed():
 *   dios_ssp_aec_res_process (2672 B) + esp_voip_process_api VLA (~1536 B) +
 *   window/ISR frames (~5-6 KB total). It never touches SPI flash/NVS/FATFS,
 *   so its 8 KB stack safely resides in PSRAM (0 B internal SRAM cost).
 * - orb_afe_fetch invokes upper-layer mic callbacks (MOSS/Meeting/Frame) and
 *   runs WebRTC VAD 16 kHz (~912 B static), so it stays on internal SRAM.
 */
#define ORB_AUDIO_PLAY_STACK_BYTES   4096U
#define ORB_AUDIO_CLI_STACK_BYTES    4096U
#define ORB_AFE_FEED_STACK_BYTES     8192U
#define ORB_AFE_FETCH_STACK_BYTES    5120U
#define ORB_MIC_RAW_STACK_BYTES      4096U

/* ---- Helpers ---- */

static void *psram_calloc(size_t count, size_t size)
{
    void *p = heap_caps_calloc(count, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        p = calloc(count, size);
    }
    return p;
}

static inline int16_t clamp_i16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

static float compute_rms_i16(const int16_t *pcm, size_t n)
{
    if (!pcm || n == 0) return 0.0f;
    double sum_sq = 0.0;
    for (size_t i = 0; i < n; i++) {
        double v = (double)pcm[i] / 32768.0;
        sum_sq += v * v;
    }
    float rms = (float)sqrt(sum_sq / (double)n);
    if (rms > 1.0f) rms = 1.0f;
    return rms;
}

static void pa_gpio_init(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << BSP_POWER_AMP_IO,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);
    gpio_set_level(BSP_POWER_AMP_IO, 0);
    s_pa_enabled = false;
}

static void pa_set(bool enable)
{
    if (s_pa_enabled == enable) return;
    gpio_set_level(BSP_POWER_AMP_IO, enable ? 1 : 0);
    s_pa_enabled = enable;
    ESP_LOGD(TAG, "PA GPIO%d -> %s", (int)BSP_POWER_AMP_IO, enable ? "ON" : "OFF");
}

/* ---- Playback Task (Additive Mixer + Auto PA Gating) ---- */

static bool render_mixed_frame(int16_t *out_320)
{
    bool any_stream = false;
    bool any_sfx    = false;

    size_t stream_taken = 0;
    uint32_t now_ms = orb_platform_uptime_ms();
    xSemaphoreTake(s_play_mtx, portMAX_DELAY);

    /*
     * Adaptive jitter buffer gate: start each response turn at 95 ms (1-chunk
     * startup, aligned with browser 80 ms lead); if a mid-turn underrun occurs,
     * automatically raise rebuffer target to 160..180 ms for the remainder of
     * this turn, resetting back to 95 ms on the next response or flush. While
     * buffering, s_played_samples does NOT advance and speaker outputs silence
     * (keeping subtitle played_ms alignment and MIC3 AEC reference exact).
     * UI SFX cues bypass the gate and still play immediately.
     */
    if (s_jbuf.buffering &&
        orb_jbuf_ctrl_ready(&s_jbuf, s_play_count, s_stream_active, now_ms, ORB_JBUF_MAX_WAIT_MS)) {
        s_in_underrun = false;
    }

    size_t pre_count = s_play_count;
    uint32_t pre_ms = (uint32_t)((pre_count * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
    if (pre_ms > s_stat_max_buf_ms) s_stat_max_buf_ms = pre_ms;
    if (s_stream_active && s_stream_had_audio && !s_jbuf.buffering && pre_ms < s_stat_min_buf_ms) {
        s_stat_min_buf_ms = pre_ms;
    }

    /* Smooth click-free ducking gain ramp (-14.0 dB = 0.20x): 40 ms fade-down, 180 ms fade-up */
    static const float k_duck_min      = 0.20f;
    static const float k_duck_down_step = (1.0f - 0.20f) / 640.0f;  /* 40 ms @ 16 kHz */
    static const float k_duck_up_step   = (1.0f - 0.20f) / 2880.0f; /* 180 ms @ 16 kHz */

    bool allow_stream = !s_jbuf.buffering;
    for (size_t i = 0; i < ORB_AUDIO_FRAME_SAMPLES; i++) {
        bool has_stream = allow_stream && (s_play_count > 0);
        bool has_sfx    = (s_sfx_pos < s_sfx_len);
        int32_t s_stream = 0;
        int32_t s_sfx    = 0;

        if (s_duck_target) {
            if (s_duck_gain > k_duck_min) {
                s_duck_gain -= k_duck_down_step;
                if (s_duck_gain < k_duck_min) s_duck_gain = k_duck_min;
            }
        } else if (s_duck_gain < 1.0f) {
            s_duck_gain += k_duck_up_step;
            if (s_duck_gain > 1.0f) s_duck_gain = 1.0f;
        }

        if (has_stream) {
            int16_t voice_lim = orb_volume_soft_limit_i16(
                orb_voice_dsp_process(&s_voice_dsp, s_play_ring[s_play_head]));
            s_stream = (s_duck_gain < 0.9999f)
                     ? (int32_t)((float)voice_lim * s_duck_gain)
                     : (int32_t)voice_lim;
            s_play_head = (s_play_head + 1U) % ORB_PLAY_RING_SAMPLES;
            s_play_count--;
            s_played_samples++;
            stream_taken++;
            any_stream = true;
            s_stream_had_audio = true;
        }
        if (has_sfx) {
            s_sfx = s_sfx_buf[s_sfx_pos++];
            any_sfx = true;
            if (s_sfx_pos >= s_sfx_len) {
                s_sfx_pos = 0;
                s_sfx_len = 0;
            }
        }

        int32_t mixed = 0;
        if (has_stream && has_sfx) {
            /* Coexistence policy: additive mix with gentle -3 dB ducking on voice stream */
            mixed = (s_stream * 7) / 10 + s_sfx;
        } else if (has_stream) {
            mixed = s_stream;
        } else if (has_sfx) {
            mixed = s_sfx;
        }
        out_320[i] = orb_volume_soft_limit_i16(mixed);
    }

    if (s_stream_active && s_stream_had_audio) {
        if (s_jbuf.buffering) {
            /* Mid-response rebuffering after an underrun: honestly count gap ms */
            s_stat_underrun_ms += ORB_AUDIO_FRAME_MS;
        } else if (stream_taken < ORB_AUDIO_FRAME_SAMPLES) {
            /* Gentle 2 ms fade-out on partial tail to avoid click before rebuffer */
            if (stream_taken > 1 && !any_sfx) {
                size_t ramp = stream_taken < 32 ? stream_taken : 32;
                size_t start = stream_taken - ramp;
                for (size_t k = 0; k < ramp; k++) {
                    out_320[start + k] = (int16_t)(((int32_t)out_320[start + k] *
                                                    (int32_t)(ramp - 1U - k)) / (int32_t)ramp);
                }
            }
            uint32_t missing_ms = (uint32_t)(((ORB_AUDIO_FRAME_SAMPLES - stream_taken) * 1000ULL) /
                                             ORB_AUDIO_SAMPLE_RATE);
            if (missing_ms == 0) missing_ms = 1;
            s_stat_underrun_ms += missing_ms;
            if (!s_in_underrun) {
                s_in_underrun = true;
                s_stat_underruns++;
            }
            /* Adaptively raise rebuffer threshold (160 ms -> 180 ms) for this turn */
            orb_jbuf_ctrl_on_underrun(&s_jbuf, now_ms);
        } else {
            s_in_underrun = false;
        }
    } else {
        s_in_underrun = false;
    }

    bool active = any_stream || any_sfx;
    float rms = active ? compute_rms_i16(out_320, ORB_AUDIO_FRAME_SAMPLES) : 0.0f;
    if (any_stream) {
        for (size_t i = 0; i < ORB_AUDIO_FRAME_SAMPLES; i++) {
            int32_t a = out_320[i] < 0 ? -(int32_t)out_320[i] : (int32_t)out_320[i];
            if (a > 32767) a = 32767;
            if ((uint16_t)a > s_stat_pcm_peak) s_stat_pcm_peak = (uint16_t)a;
        }
        s_stat_rms_sq_sum += (double)rms * (double)rms;
        s_stat_rms_frames++;
    }
    xSemaphoreGive(s_play_mtx);

    s_play_rms = rms;
    return active;
}

static void audio_play_task(void *arg)
{
    (void)arg;
    int16_t *frame = (int16_t *)psram_calloc(ORB_AUDIO_FRAME_SAMPLES, sizeof(int16_t));
    if (!frame) {
        ESP_LOGE(TAG, "Failed to allocate playback frame buffer");
        vTaskSuspend(NULL);
        return;
    }

    uint32_t idle_frames = 0;

    while (true) {
        /*
         * Sleep with 0% CPU ONLY when PA is off AND both playback ring and SFX
         * buffers are empty. At 0% volume (muted), PA remains OFF while stream
         * audio is still queued, so we MUST keep draining every 20 ms frame to
         * advance s_played_samples and unblock MOSS playback.chunk.completed ACKs.
         */
        if (!s_pa_enabled) {
            bool has_work = false;
            bool jbuf_pending = false;
            xSemaphoreTake(s_play_mtx, portMAX_DELAY);
            bool sfx_ready = (s_sfx_pos < s_sfx_len);
            bool stream_ready = (s_play_count > 0) &&
                                (!s_jbuf.buffering || !s_stream_active ||
                                 s_play_count >= s_jbuf.target_samples);
            has_work = sfx_ready || stream_ready;
            jbuf_pending = s_jbuf.buffering && (s_play_count > 0);
            xSemaphoreGive(s_play_mtx);
            if (!has_work) {
                xSemaphoreTake(s_play_wake_sem,
                               jbuf_pending ? pdMS_TO_TICKS(50) : portMAX_DELAY);
            }
        }

        bool active = render_mixed_frame(frame);
        if (active) {
            if (s_volume == 0) {
                /* Master volume muted (0%): keep PA OFF & output silence while preserving 20 ms pacing */
                pa_set(false);
                idle_frames = 0;
                s_play_rms = 0.0f;
                memset(frame, 0, ORB_AUDIO_FRAME_BYTES);
                if (s_spk_dev) {
                    esp_codec_dev_write(s_spk_dev, frame, (int)ORB_AUDIO_FRAME_BYTES);
                } else {
                    vTaskDelay(pdMS_TO_TICKS(ORB_AUDIO_FRAME_MS));
                }
                continue;
            }
            if (!s_pa_enabled) {
                /* Ramp-in first 32 samples (2 ms) to avoid speaker turn-on pop */
                for (size_t i = 0; i < 32 && i < ORB_AUDIO_FRAME_SAMPLES; i++) {
                    frame[i] = (int16_t)(((int32_t)frame[i] * (int32_t)i) / 32);
                }
                pa_set(true);
                vTaskDelay(pdMS_TO_TICKS(5));
            }
            idle_frames = 0;
            if (s_spk_dev) {
                esp_codec_dev_write(s_spk_dev, frame, (int)ORB_AUDIO_FRAME_BYTES);
            } else {
                vTaskDelay(pdMS_TO_TICKS(ORB_AUDIO_FRAME_MS));
            }
        } else {
            /* Output zero frame while waiting out PA idle tail to keep DMA silent */
            memset(frame, 0, ORB_AUDIO_FRAME_BYTES);
            if (s_spk_dev) {
                esp_codec_dev_write(s_spk_dev, frame, (int)ORB_AUDIO_FRAME_BYTES);
            } else {
                vTaskDelay(pdMS_TO_TICKS(ORB_AUDIO_FRAME_MS));
            }
            idle_frames++;
            if (idle_frames >= ORB_PA_IDLE_FRAMES) {
                pa_set(false);
                idle_frames = 0;
                s_play_rms = 0.0f;
            }
        }
    }
}

/* ---- Hardware I2S1 + ES8311 + ES7210 Init ---- */

static esp_err_t init_i2s_duplex_tdm(void)
{
    i2s_chan_config_t chan_cfg = {
        .id                  = CONFIG_BSP_I2S_NUM,
        .role                = I2S_ROLE_MASTER,
        .dma_desc_num        = ORB_I2S_DMA_DESC_NUM,
        .dma_frame_num       = ORB_I2S_DMA_FRAME_NUM,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority       = 0,
    };
    esp_err_t ret = i2s_new_channel(&chan_cfg, &s_i2s_tx_chan, &s_i2s_rx_chan);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel(I2S%d) failed: %s", CONFIG_BSP_I2S_NUM, esp_err_to_name(ret));
        return ret;
    }

    i2s_std_config_t tx_std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = ORB_AUDIO_SAMPLE_RATE,
            .clk_src        = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple  = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode      = I2S_SLOT_MODE_STEREO,
            .slot_mask      = I2S_STD_SLOT_BOTH,
            .ws_width       = I2S_DATA_BIT_WIDTH_16BIT,
            .ws_pol         = false,
            .bit_shift      = true,
            .left_align     = true,
            .big_endian     = false,
            .bit_order_lsb  = false,
        },
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws   = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din  = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };

    i2s_tdm_config_t rx_tdm_cfg = {
        .clk_cfg = {
            .sample_rate_hz = ORB_AUDIO_SAMPLE_RATE,
            .clk_src        = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple  = I2S_MCLK_MULTIPLE_256,
            .bclk_div       = 8,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode      = I2S_SLOT_MODE_STEREO,
            .slot_mask      = (i2s_tdm_slot_mask_t)(I2S_TDM_SLOT0 | I2S_TDM_SLOT1 |
                                                    I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
            .ws_width       = I2S_TDM_AUTO_WS_WIDTH,
            .ws_pol         = false,
            .bit_shift      = true,
            .left_align     = true,
            .big_endian     = false,
            .bit_order_lsb  = false,
            .skip_mask      = false,
            .total_slot     = ORB_ES7210_TDM_SLOTS,
        },
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws   = BSP_I2S_LCLK,
            .dout = I2S_GPIO_UNUSED,
            .din  = BSP_I2S_DSIN,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv   = false,
            },
        },
    };

    ret = i2s_channel_init_std_mode(s_i2s_tx_chan, &tx_std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_std_mode(TX) failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = i2s_channel_init_tdm_mode(s_i2s_rx_chan, &rx_tdm_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "i2s_channel_init_tdm_mode(RX) failed: %s", esp_err_to_name(ret));
        return ret;
    }
    ret = i2s_channel_enable(s_i2s_tx_chan);
    if (ret != ESP_OK) return ret;
    ret = i2s_channel_enable(s_i2s_rx_chan);
    if (ret != ESP_OK) return ret;

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port      = CONFIG_BSP_I2S_NUM,
        .rx_handle = s_i2s_rx_chan,
        .tx_handle = s_i2s_tx_chan,
    };
    s_i2s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    return s_i2s_data_if ? ESP_OK : ESP_FAIL;
}

static esp_err_t init_codecs(void)
{
    i2c_master_bus_handle_t i2c_bus = bsp_i2c_get_handle();
    if (!i2c_bus) {
        ESP_LOGE(TAG, "Shared BSP I2C1 bus unavailable");
        return ESP_FAIL;
    }

    /* 1. ES7210 4-channel TDM ADC (MIC1, MIC2, MIC3 speaker loopback ref, MIC4) */
    audio_codec_i2c_cfg_t mic_i2c_cfg = {
        .port       = BSP_I2C_NUM,
        .addr       = ES7210_CODEC_DEFAULT_ADDR, /* 0x80 (7-bit 0x40) */
        .bus_handle = i2c_bus,
    };
    s_mic_ctrl_if = audio_codec_new_i2c_ctrl(&mic_i2c_cfg);
    if (s_mic_ctrl_if) {
        es7210_codec_cfg_t es7210_cfg = {
            .ctrl_if      = s_mic_ctrl_if,
            .master_mode  = false,
            .mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 |
                            ES7210_SEL_MIC3 | ES7210_SEL_MIC4,
            .mclk_src     = ES7210_MCLK_FROM_PAD,
            .mclk_div     = 256,
        };
        s_es7210_if = es7210_codec_new(&es7210_cfg);
        if (s_es7210_if) {
            esp_codec_dev_cfg_t mic_dev_cfg = {
                .dev_type = ESP_CODEC_DEV_TYPE_IN,
                .codec_if = s_es7210_if,
                .data_if  = s_i2s_data_if,
            };
            s_mic_dev = esp_codec_dev_new(&mic_dev_cfg);
        }
    }

    /* 2. ES8311 DAC (PA GPIO46 managed directly by playback task to stay OFF when idle) */
    audio_codec_i2c_cfg_t spk_i2c_cfg = {
        .port       = BSP_I2C_NUM,
        .addr       = ES8311_CODEC_DEFAULT_ADDR, /* 0x30 (7-bit 0x18) */
        .bus_handle = i2c_bus,
    };
    s_spk_ctrl_if = audio_codec_new_i2c_ctrl(&spk_i2c_cfg);
    if (s_spk_ctrl_if) {
        es8311_codec_cfg_t es8311_cfg = {
            .ctrl_if     = s_spk_ctrl_if,
            .gpio_if     = NULL,
            .codec_mode  = ESP_CODEC_DEV_WORK_MODE_DAC,
            .pa_pin      = -1,
            .pa_reverted = false,
            .master_mode = false,
            .use_mclk    = true,
            .digital_mic = false,
            .invert_mclk = false,
            .invert_sclk = false,
            /*
             * Waveshare 1.75C schematic (ESP32-S3-Touch-AMOLED-1.75.pdf): NS4150B U7
             * pin 6 (VDD) is tied to VCC3V3 (3.3 V), matching ES8311 AVDD = A3V3 = 3.3 V
             * (hw_gain = 0 dB).
             */
            .hw_gain = {
                .pa_voltage        = 3.3f,
                .codec_dac_voltage = 3.3f,
            },
        };
        s_es8311_if = es8311_codec_new(&es8311_cfg);
        if (s_es8311_if) {
            esp_codec_dev_cfg_t spk_dev_cfg = {
                .dev_type = ESP_CODEC_DEV_TYPE_OUT,
                .codec_if = s_es8311_if,
                .data_if  = s_i2s_data_if,
            };
            s_spk_dev = esp_codec_dev_new(&spk_dev_cfg);
        }
    }

    /*
     * Open RX (4ch x 16-bit TDM = 64 BCLK/LRCK) FIRST, then TX (1ch x 16-bit STD),
     * so `audio_codec_data_i2s` extends TX slot width to 32-bit stereo automatically
     * and keeps full-duplex BCLK/LRCK clock-locked across both ES7210 and ES8311.
     */
    if (s_mic_dev) {
        esp_codec_dev_sample_info_t rx_fs = {
            .bits_per_sample = ORB_AUDIO_BITS_PER_SAMPLE,
            .channel         = ORB_ES7210_TDM_SLOTS,
            .channel_mask    = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0) |
                               ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1) |
                               ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2) |
                               ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3),
            .sample_rate     = ORB_AUDIO_SAMPLE_RATE,
            .mclk_multiple   = 256,
        };
        if (esp_codec_dev_open(s_mic_dev, &rx_fs) == ESP_CODEC_DEV_OK) {
            /* Physical MIC1 & MIC2 gain vs MIC3 speaker loopback reference gain vs unused MIC4 */
            esp_codec_dev_set_in_channel_gain(
                s_mic_dev,
                ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0) | ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1),
                ORB_ES7210_MIC_GAIN_DB);
            esp_codec_dev_set_in_channel_gain(
                s_mic_dev,
                ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2),
                ORB_ES7210_REF_GAIN_DB);
            esp_codec_dev_set_in_channel_gain(
                s_mic_dev,
                ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3),
                ORB_ES7210_UNUSED_GAIN_DB);
        } else {
            ESP_LOGW(TAG, "ES7210 open failed");
        }
    }

    if (s_spk_dev) {
        /*
         * Clip-free high-loudness ES8311 DAC volume curve (hw_gain = 0 dB since
         * NS4150B VDD = VCC3V3 = 3.3 V == ES8311 AVDD = 3.3 V):
         * Pre-DAC voice stream runs through Voice EQ (350 Hz HPF + 2.5 kHz +5 dB)
         * + 4:1 speech DRC (~-12 dBFS active RMS) + C1 soft limiter strictly < -6.02 dBFS
         * (16384), so ES8311 DAC digital gain safely reaches +6.0 dB (REG32 = 0xCB)
         * at vol=100% with zero digital DAC clipping:
         *   vol=0   -> -96.0 dB (hardware mute + PA off)
         *   vol=10  -> -22.8 dB (DAC reg 0x91: gentle quiet level)
         *   vol=70  ->  -3.6 dB (DAC reg 0xB8: crisp desktop default)
         *   vol=100 ->  +6.0 dB (DAC reg 0xCB: max clean speaker ceiling)
         * Even 3.20 dB per 10% step across 10..100 without clipping.
         */
        static const esp_codec_dev_vol_map_t k_es8311_vol_map[3] = {
            { .vol = 0,   .db_value = -96.0f },
            { .vol = 10,  .db_value = -22.8f },
            { .vol = 100, .db_value =   6.0f },
        };
        esp_codec_dev_vol_curve_t curve = {
            .vol_map = (esp_codec_dev_vol_map_t *)k_es8311_vol_map,
            .count   = 3,
        };
        (void)esp_codec_dev_set_vol_curve(s_spk_dev, &curve);

        esp_codec_dev_sample_info_t tx_fs = {
            .bits_per_sample = ORB_AUDIO_BITS_PER_SAMPLE,
            .channel         = 1,
            .channel_mask    = 0,
            .sample_rate     = ORB_AUDIO_SAMPLE_RATE,
            .mclk_multiple   = 256,
        };
        if (esp_codec_dev_open(s_spk_dev, &tx_fs) == ESP_CODEC_DEV_OK) {
            esp_codec_dev_set_out_vol(s_spk_dev, s_volume);
            esp_codec_dev_set_out_mute(s_spk_dev, s_volume == 0);
        } else {
            ESP_LOGW(TAG, "ES8311 open failed");
        }
    }

    return (s_spk_dev != NULL || s_mic_dev != NULL) ? ESP_OK : ESP_FAIL;
}

/* ---- Serial Command Trigger Task for On-Board Selftest ---- */

void orb_hal_audio_set_cli_cb(orb_hal_cli_cb_t cb)
{
    s_cli_cb = cb;
}

static void audio_serial_cli_task(void *arg)
{
    (void)arg;
    char line[48];
    size_t pos = 0;

    while (true) {
        int ch = fgetc(stdin);
        if (ch == EOF) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            line[pos] = '\0';
            if (strcmp(line, "audio_selftest") == 0 || strcmp(line, "selftest") == 0) {
                ESP_LOGI(TAG, "Serial command '%s' received -> running orb_audio_selftest()", line);
                orb_audio_selftest();
            } else if (strcmp(line, "aec_erle") == 0) {
                ESP_LOGI(TAG, "Serial command 'aec_erle' received -> running TDM + ERLE regression test");
                selftest_measure_aec_erle();
            } else if (pos > 0 && s_cli_cb) {
                s_cli_cb(line);
            }
            pos = 0;
        } else if (pos + 1 < sizeof(line)) {
            line[pos++] = (char)ch;
        }
    }
}

/* ---- Legacy orb_hal.h Entry Points ---- */

esp_err_t orb_hal_audio_init(void)
{
    if (s_audio_ready) {
        return ESP_OK;
    }

    pa_gpio_init();

    s_play_mtx      = xSemaphoreCreateMutex();
    s_play_wake_sem = xSemaphoreCreateBinary();
    s_mic_mtx       = xSemaphoreCreateMutex();
    s_mic_events    = xEventGroupCreate();

    s_play_ring = (int16_t *)psram_calloc(ORB_PLAY_RING_SAMPLES, sizeof(int16_t));
    s_sfx_buf   = (int16_t *)psram_calloc(ORB_SFX_BUF_SAMPLES, sizeof(int16_t));

    if (!s_play_mtx || !s_play_wake_sem || !s_mic_mtx || !s_mic_events ||
        !s_play_ring || !s_sfx_buf) {
        ESP_LOGE(TAG, "Audio buffer/primitive allocation failed");
        return ESP_ERR_NO_MEM;
    }

    if (init_i2s_duplex_tdm() != ESP_OK) {
        ESP_LOGW(TAG, "I2S1 full-duplex TDM init failed");
    } else if (init_codecs() != ESP_OK) {
        ESP_LOGW(TAG, "Codec init (ES8311/ES7210) failed");
    }

    /*
     * Place permanent non-flash-touching audio daemon stacks in PSRAM to preserve
     * internal SRAM for DMA, Wi-Fi/TLS, and flash-accessing tasks (LVGL/NVS/FATFS).
     * Core 1 audio hierarchy: orb_audio_play (8) > orb_afe_fetch (7) > orb_afe_feed (6).
     */
    if (xTaskCreatePinnedToCoreWithCaps(audio_play_task, "orb_audio_play",
                                        ORB_AUDIO_PLAY_STACK_BYTES, NULL, 8, &s_play_task, 1,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        xTaskCreatePinnedToCore(audio_play_task, "orb_audio_play",
                                ORB_AUDIO_PLAY_STACK_BYTES, NULL, 8, &s_play_task, 1);
    }
    if (xTaskCreatePinnedToCoreWithCaps(audio_serial_cli_task, "orb_audio_cli",
                                        ORB_AUDIO_CLI_STACK_BYTES, NULL, 1, &s_cli_task, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        xTaskCreatePinnedToCore(audio_serial_cli_task, "orb_audio_cli",
                                ORB_AUDIO_CLI_STACK_BYTES, NULL, 1, &s_cli_task, 0);
    }

    s_audio_ready = (s_spk_dev != NULL || s_mic_dev != NULL);
    ESP_LOGI(TAG,
             "Audio platform ready (ES8311=%s, ES7210=%s, PA=GPIO%d OFF, AFE=%s, play_ring=128KB PSRAM)",
             s_spk_dev ? "ok" : "fail",
             s_mic_dev ? "ok" : "fail",
             (int)BSP_POWER_AMP_IO,
             ORB_AFE_INPUT_FORMAT);
    return s_audio_ready ? ESP_OK : ESP_FAIL;
}

esp_err_t orb_hal_audio_play_tone(uint32_t freq_hz, uint32_t duration_ms)
{
    if (!s_audio_ready || !s_sfx_buf || freq_hz == 0 || duration_ms == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (duration_ms > 200) {
        duration_ms = 200;
    }

    size_t samples = (ORB_AUDIO_SAMPLE_RATE * duration_ms) / 1000U;
    if (samples == 0) samples = 1;
    if (samples > ORB_SFX_BUF_SAMPLES) samples = ORB_SFX_BUF_SAMPLES;

    /* Non-blocking synthesis into PSRAM SFX slot; mixed asynchronously by orb_audio_play */
    xSemaphoreTake(s_play_mtx, portMAX_DELAY);
    for (size_t i = 0; i < samples; i++) {
        float t = (float)i / (float)ORB_AUDIO_SAMPLE_RATE;
        float atk = t < 0.0015f ? (t / 0.0015f) : 1.0f;
        float decay = expf(-t / ((float)duration_ms * 0.00032f));
        float env = atk * decay;
        float s = sinf(2.0f * (float)M_PI * (float)freq_hz * t) * env * 0.42f;
        s_sfx_buf[i] = clamp_i16((int32_t)lroundf(s * 32767.0f));
    }
    s_sfx_pos = 0;
    s_sfx_len = samples;
    xSemaphoreGive(s_play_mtx);

    xSemaphoreGive(s_play_wake_sem);
    return ESP_OK;
}

esp_err_t orb_hal_audio_read_mic(void *dst, size_t bytes, size_t *bytes_read)
{
    if (bytes_read) *bytes_read = 0;
    if (!s_mic_dev || !dst || bytes == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    int ret = esp_codec_dev_read(s_mic_dev, dst, (int)bytes);
    if (ret != ESP_CODEC_DEV_OK) {
        return ESP_FAIL;
    }
    if (bytes_read) *bytes_read = bytes;
    return ESP_OK;
}

/* ---- ESP-SR AFE Feed & Fetch Tasks ---- */

static void deliver_mic_frame_20ms(int16_t *pcm_320, bool vad_speech, bool aec_active)
{
    /* Measure post-AFE pre-gain RMS & peak before digital speech calibration */
    float pre_rms = compute_rms_i16(pcm_320, ORB_AUDIO_FRAME_SAMPLES);
    uint16_t pre_pk = 0U;
    for (size_t i = 0; i < ORB_AUDIO_FRAME_SAMPLES; i++) {
        int32_t a = pcm_320[i] < 0 ? -(int32_t)pcm_320[i] : (int32_t)pcm_320[i];
        if (a > 32767) a = 32767;
        if ((uint16_t)a > pre_pk) pre_pk = (uint16_t)a;
    }

    /* P1-1: AEC-safe post-AFE noise-gated (+12 dB above -36 dBFS, 0 dB below -42 dBFS) + -1 dBFS limiter */
    uint32_t limited = 0U;
    orb_uplink_dsp_process_frame(&s_uplink_dsp, pcm_320, ORB_AUDIO_FRAME_SAMPLES, &limited);

    float post_rms = compute_rms_i16(pcm_320, ORB_AUDIO_FRAME_SAMPLES);
    uint16_t post_pk = 0U;
    for (size_t i = 0; i < ORB_AUDIO_FRAME_SAMPLES; i++) {
        int32_t a = pcm_320[i] < 0 ? -(int32_t)pcm_320[i] : (int32_t)pcm_320[i];
        if (a > 32767) a = 32767;
        if ((uint16_t)a > post_pk) post_pk = (uint16_t)a;
    }
    s_mic_rms = post_rms;

    orb_audio_mic_cb_t cb = NULL;
    void *ctx = NULL;
    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    s_mic_pre_sq_sum  += (double)pre_rms * (double)pre_rms;
    s_mic_post_sq_sum += (double)post_rms * (double)post_rms;
    s_mic_stat_frames++;
    if (pre_pk > s_mic_pre_peak)   s_mic_pre_peak  = pre_pk;
    if (post_pk > s_mic_post_peak) s_mic_post_peak = post_pk;
    s_mic_limited_cnt += limited;
    if (s_erle_meas_active) {
        s_erle_afe_sq  += (double)pre_rms * (double)pre_rms;
        s_erle_post_sq += (double)post_rms * (double)post_rms;
        s_erle_fetch_n++;
        if (vad_speech) s_erle_vad_n++;
        if (pre_pk > s_erle_afe_pk)   s_erle_afe_pk  = pre_pk;
        if (post_pk > s_erle_post_pk) s_erle_post_pk = post_pk;
    }
    if (s_mic_running) {
        cb  = s_mic_cb;
        ctx = s_mic_cb_ctx;
    }
    xSemaphoreGive(s_mic_mtx);

    if (cb) {
        orb_audio_mic_frame_t frame = {
            .pcm          = pcm_320,
            .samples      = ORB_AUDIO_FRAME_SAMPLES,
            .rms          = post_rms,
            .vad_speech   = vad_speech,
            .aec_active   = aec_active,
            .timestamp_ms = orb_platform_uptime_ms(),
        };
        cb(&frame, ctx);
    }
}

static void log_audio_stack_hwm(const char *reason)
{
    unsigned feed_hwm = 0;
    unsigned fetch_hwm = 0;
    unsigned play_hwm = 0;
    unsigned raw_hwm = 0;

    TaskHandle_t h_feed  = s_afe_feed_task;
    TaskHandle_t h_fetch = s_afe_fetch_task;
    TaskHandle_t h_play  = s_play_task;
    TaskHandle_t h_raw   = s_raw_mic_task;

    if (h_feed)  feed_hwm  = (unsigned)(uxTaskGetStackHighWaterMark(h_feed) * sizeof(StackType_t));
    if (h_fetch) fetch_hwm = (unsigned)(uxTaskGetStackHighWaterMark(h_fetch) * sizeof(StackType_t));
    if (h_play)  play_hwm  = (unsigned)(uxTaskGetStackHighWaterMark(h_play) * sizeof(StackType_t));
    if (h_raw)   raw_hwm   = (unsigned)(uxTaskGetStackHighWaterMark(h_raw) * sizeof(StackType_t));

    ESP_LOGI(TAG,
             "Audio stack HWM [%s] (min free B): orb_afe_feed=%u/%u (PSRAM) orb_afe_fetch=%u/%u (INT) orb_audio_play=%u/%u (PSRAM) orb_mic_raw=%u/%u",
             reason ? reason : "periodic",
             feed_hwm, (unsigned)ORB_AFE_FEED_STACK_BYTES,
             fetch_hwm, (unsigned)ORB_AFE_FETCH_STACK_BYTES,
             play_hwm, (unsigned)ORB_AUDIO_PLAY_STACK_BYTES,
             raw_hwm, (unsigned)ORB_MIC_RAW_STACK_BYTES);
}

static void afe_feed_task(void *arg)
{
    (void)arg;
    int chunksize = s_afe_handle->get_feed_chunksize(s_afe_data);
    int afe_ch    = s_afe_handle->get_feed_channel_num(s_afe_data);
    if (chunksize <= 0) chunksize = 256;
    if (afe_ch <= 0)    afe_ch    = (int)ORB_AFE_INPUT_CHANNELS;

    size_t tdm_samples = (size_t)chunksize * ORB_ES7210_TDM_SLOTS;
    size_t afe_samples = (size_t)chunksize * (size_t)afe_ch;
    int16_t *tdm_buf   = (int16_t *)psram_calloc(tdm_samples, sizeof(int16_t));
    int16_t *afe_in    = (int16_t *)psram_calloc(afe_samples, sizeof(int16_t));

    if (!tdm_buf || !afe_in) {
        ESP_LOGE(TAG, "afe_feed_task: PSRAM alloc failed");
        free(tdm_buf);
        free(afe_in);
        s_afe_feed_task = NULL;
        xEventGroupSetBits(s_mic_events, EVT_FEED_DONE_BIT);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "AFE feed task running (chunk=%d samples, TDM 4-slot -> %s %dch, stack=%u B PSRAM)",
             chunksize, ORB_AFE_INPUT_FORMAT, afe_ch, (unsigned)ORB_AFE_FEED_STACK_BYTES);

    uint32_t feed_chunks = 0;
    while (s_mic_running) {
        if (!s_mic_dev) {
            vTaskDelay(pdMS_TO_TICKS(ORB_AUDIO_FRAME_MS));
            continue;
        }
        int ret = esp_codec_dev_read(s_mic_dev, tdm_buf, (int)(tdm_samples * sizeof(int16_t)));
        if (ret != ESP_CODEC_DEV_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }

        /* Pack ES7210 TDM [MIC1, MIC3(Ref), MIC2, MIC4] -> AFE interleaved [MIC1, (MIC2,) REF] */
        for (int i = 0; i < chunksize; i++) {
            const int16_t *slot = &tdm_buf[(size_t)i * ORB_ES7210_TDM_SLOTS];
            int16_t *dst        = &afe_in[(size_t)i * (size_t)afe_ch];
#if ORB_AUDIO_AFE_DUAL_MIC
            dst[0] = slot[ORB_ES7210_SLOT_MIC1];
            dst[1] = slot[ORB_ES7210_SLOT_MIC2];
            dst[2] = slot[ORB_ES7210_SLOT_REF];
#else
            dst[0] = slot[ORB_ES7210_SLOT_MIC1];
            dst[1] = slot[ORB_ES7210_SLOT_REF];
#endif
        }

        if (s_erle_meas_active) {
            for (int i = 0; i < chunksize; i++) {
                int16_t m1 = tdm_buf[(size_t)i * ORB_ES7210_TDM_SLOTS + ORB_ES7210_SLOT_MIC1];
                int16_t rf = tdm_buf[(size_t)i * ORB_ES7210_TDM_SLOTS + ORB_ES7210_SLOT_REF];
                double dm = (double)m1 / 32768.0;
                double dr = (double)rf / 32768.0;
                s_erle_mic1_sq += dm * dm;
                s_erle_ref_sq  += dr * dr;
                int32_t am = m1 < 0 ? -(int32_t)m1 : (int32_t)m1;
                int32_t ar = rf < 0 ? -(int32_t)rf : (int32_t)rf;
                if (am > 32767) am = 32767;
                if (ar > 32767) ar = 32767;
                if ((uint16_t)am > s_erle_mic1_pk) s_erle_mic1_pk = (uint16_t)am;
                if ((uint16_t)ar > s_erle_ref_pk)  s_erle_ref_pk  = (uint16_t)ar;
            }
            s_erle_feed_n += (uint32_t)chunksize;
        }

        if (s_mic_running && s_afe_handle && s_afe_data) {
            s_afe_handle->feed(s_afe_data, afe_in);
            feed_chunks++;
            /* Log stack high-water marks after ~2 s (125 chunks @ 16 ms) and every ~15 s (938 chunks) */
            if (feed_chunks == 125U || (feed_chunks % 938U) == 0U) {
                log_audio_stack_hwm(feed_chunks == 125U ? "2s" : "15s");
            }
        }
    }

    log_audio_stack_hwm("stop");
    free(tdm_buf);
    free(afe_in);
    s_afe_feed_task = NULL;
    xEventGroupSetBits(s_mic_events, EVT_FEED_DONE_BIT);
    vTaskDelete(NULL);
}

static void afe_fetch_task(void *arg)
{
    (void)arg;
    int16_t *fifo = (int16_t *)psram_calloc(ORB_REFRAME_FIFO_SAMPLES, sizeof(int16_t));
    if (!fifo) {
        ESP_LOGE(TAG, "afe_fetch_task: PSRAM FIFO alloc failed");
        s_afe_fetch_task = NULL;
        xEventGroupSetBits(s_mic_events, EVT_FETCH_DONE_BIT);
        vTaskDelete(NULL);
        return;
    }

    size_t fifo_len = 0;
    while (s_mic_running) {
        afe_fetch_result_t *res =
            s_afe_handle->fetch_with_delay(s_afe_data, pdMS_TO_TICKS(100));
        if (!res || res->ret_value == ESP_FAIL || !res->data || res->data_size <= 0) {
            continue;
        }

        size_t got = (size_t)res->data_size / sizeof(int16_t);
        bool vad_speech = s_afe_vad_active && (res->vad_state == VAD_SPEECH);

        /* Re-frame AFE fetch chunks (e.g. 256 or 512 samples) into exact 320-sample (20 ms) frames */
        size_t offset = 0;
        while (offset < got) {
            size_t space = ORB_REFRAME_FIFO_SAMPLES - fifo_len;
            size_t copy  = (got - offset) < space ? (got - offset) : space;
            memcpy(&fifo[fifo_len], &res->data[offset], copy * sizeof(int16_t));
            fifo_len += copy;
            offset   += copy;

            while (fifo_len >= ORB_AUDIO_FRAME_SAMPLES) {
                deliver_mic_frame_20ms(fifo, vad_speech, s_afe_aec_active);
                fifo_len -= ORB_AUDIO_FRAME_SAMPLES;
                if (fifo_len > 0) {
                    memmove(fifo, &fifo[ORB_AUDIO_FRAME_SAMPLES], fifo_len * sizeof(int16_t));
                }
            }
        }
    }

    free(fifo);
    s_afe_fetch_task = NULL;
    xEventGroupSetBits(s_mic_events, EVT_FETCH_DONE_BIT);
    vTaskDelete(NULL);
}

static void raw_mic_task(void *arg)
{
    (void)arg;
    size_t tdm_samples = ORB_AUDIO_FRAME_SAMPLES * ORB_ES7210_TDM_SLOTS;
    int16_t *tdm_buf   = (int16_t *)psram_calloc(tdm_samples, sizeof(int16_t));
    int16_t *mono_buf  = (int16_t *)psram_calloc(ORB_AUDIO_FRAME_SAMPLES, sizeof(int16_t));

    if (!tdm_buf || !mono_buf) {
        free(tdm_buf);
        free(mono_buf);
        s_raw_mic_task = NULL;
        xEventGroupSetBits(s_mic_events, EVT_RAW_DONE_BIT);
        vTaskDelete(NULL);
        return;
    }

    while (s_mic_running) {
        if (!s_mic_dev) {
            vTaskDelay(pdMS_TO_TICKS(ORB_AUDIO_FRAME_MS));
            continue;
        }
        int ret = esp_codec_dev_read(s_mic_dev, tdm_buf, (int)(tdm_samples * sizeof(int16_t)));
        if (ret != ESP_CODEC_DEV_OK) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        for (size_t i = 0; i < ORB_AUDIO_FRAME_SAMPLES; i++) {
            mono_buf[i] = tdm_buf[i * ORB_ES7210_TDM_SLOTS + ORB_ES7210_SLOT_MIC1];
        }
        deliver_mic_frame_20ms(mono_buf, false, false);
    }

    free(tdm_buf);
    free(mono_buf);
    s_raw_mic_task = NULL;
    xEventGroupSetBits(s_mic_events, EVT_RAW_DONE_BIT);
    vTaskDelete(NULL);
}

/* ---- ui/orb_platform_audio.h Implementation ---- */

bool orb_audio_init(void)
{
    if (s_audio_ready) return true;
    return orb_hal_audio_init() == ESP_OK;
}

bool orb_audio_is_ready(void)
{
    return s_audio_ready;
}

bool orb_audio_mic_start(const orb_audio_mic_cfg_t *cfg, orb_audio_mic_cb_t cb, void *user_ctx)
{
    if (!s_audio_ready) {
        orb_hal_audio_init();
    }
    if (!cb || !s_mic_dev) {
        return false;
    }

    orb_audio_mic_stop();

    orb_audio_mic_cfg_t def = ORB_AUDIO_MIC_CFG_DEFAULT();
    const orb_audio_mic_cfg_t *c = cfg ? cfg : &def;

    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    s_mic_cb          = cb;
    s_mic_cb_ctx      = user_ctx;
    s_mic_rms         = 0.0f;
    orb_uplink_dsp_reset(&s_uplink_dsp);
    s_mic_pre_sq_sum  = 0.0;
    s_mic_post_sq_sum = 0.0;
    s_mic_stat_frames = 0;
    s_mic_pre_peak    = 0;
    s_mic_post_peak   = 0;
    s_mic_limited_cnt = 0;
    s_afe_aec_active  = false;
    s_afe_vad_active  = false;
    s_mic_running     = true;
    xSemaphoreGive(s_mic_mtx);

    xEventGroupClearBits(s_mic_events, EVT_FEED_DONE_BIT | EVT_FETCH_DONE_BIT | EVT_RAW_DONE_BIT);

    bool use_afe = c->enable_aec || c->enable_ns || c->enable_vad;
    if (use_afe) {
        size_t int_before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        size_t ps_before  = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

        /*
         * Full-duplex AEC sessions (MOSS Live) use AFE_TYPE_FD + AEC_MODE_FD_HIGH_PERF
         * (flen=4, NLP_AGGR, NS off): real-board verified 32.3 dB Turn-2 ERLE across
         * PA pauses (vs 11.1 dB on legacy AFE_TYPE_VC/VOIP), -56.3 dBFS residual echo,
         * r=+0.85..0.90 double-talk voice fidelity, 36.8% Core 1 CPU, and 6.1 KB free
         * feed stack. Non-AEC capture (Meeting / Frame) retains AFE_TYPE_VC + WebRTC NS.
         */
        afe_type_t afe_type = c->enable_aec ? AFE_TYPE_FD : AFE_TYPE_VC;
        afe_config_t *afe_cfg = afe_config_init(
            ORB_AFE_INPUT_FORMAT, NULL, afe_type, AFE_MODE_LOW_COST);
        if (afe_cfg) {
            afe_cfg->aec_init               = c->enable_aec;
            afe_cfg->aec_mode               = c->enable_aec ? AEC_MODE_FD_HIGH_PERF : AEC_MODE_VOIP_LOW_COST;
            afe_cfg->aec_filter_length      = 4;
            afe_cfg->aec_nlp_level          = AEC_NLP_LEVEL_AGGR;
#if ORB_AUDIO_AFE_DUAL_MIC
            afe_cfg->se_init                = true;
#else
            afe_cfg->se_init                = false;
#endif
            afe_cfg->ns_init                = c->enable_aec ? false : c->enable_ns;
            afe_cfg->ns_model_name          = NULL; /* WebRTC NS */
            afe_cfg->afe_ns_mode            = AFE_NS_MODE_WEBRTC;
            afe_cfg->vad_init               = c->enable_vad;
            afe_cfg->vad_mode               = VAD_MODE_2;
            afe_cfg->vad_model_name         = NULL; /* WebRTC VAD */
            afe_cfg->wakenet_init           = false;
            afe_cfg->agc_init               = false;
            afe_cfg->memory_alloc_mode      = AFE_MEMORY_ALLOC_MORE_PSRAM;
            afe_cfg->afe_perferred_core     = 1;
            afe_cfg->afe_perferred_priority = 5;
            afe_cfg->afe_ringbuf_size       = 50;
            afe_cfg->fixed_first_channel    = false;

            afe_cfg = afe_config_check(afe_cfg);
            s_afe_handle = esp_afe_handle_from_config(afe_cfg);
            if (s_afe_handle) {
                s_afe_data = s_afe_handle->create_from_config(afe_cfg);
            }
            afe_config_free(afe_cfg);
        }

        if (s_afe_handle && s_afe_data) {
            size_t int_after = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
            size_t ps_after  = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
            s_afe_aec_active = c->enable_aec;
            s_afe_vad_active = c->enable_vad;
            ESP_LOGI(TAG,
                     "ESP-SR AFE created (fmt=%s, feed=%d, fetch=%d, int_ram=-%u KB, psram=-%u KB)",
                     ORB_AFE_INPUT_FORMAT,
                     s_afe_handle->get_feed_chunksize(s_afe_data),
                     s_afe_handle->get_fetch_chunksize(s_afe_data),
                     (unsigned)((int_before > int_after ? int_before - int_after : 0) / 1024),
                     (unsigned)((ps_before > ps_after ? ps_before - ps_after : 0) / 1024));

            /*
             * afe_feed_task only touches I2S RX + PSRAM + ESP-SR feed (no flash/NVS ops),
             * so its stack can safely reside in PSRAM with an internal StaticTask_t TCB.
             * afe_fetch_task invokes upper-layer callbacks and stays on an internal stack.
             */
            s_afe_feed_stack = (StackType_t *)heap_caps_malloc(
                ORB_AFE_FEED_STACK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (s_afe_feed_stack) {
                s_afe_feed_task = xTaskCreateStaticPinnedToCore(
                    afe_feed_task, "orb_afe_feed",
                    ORB_AFE_FEED_STACK_BYTES / sizeof(StackType_t),
                    NULL, 6, s_afe_feed_stack, &s_afe_feed_tcb, 1);
            } else {
                xTaskCreatePinnedToCore(afe_feed_task, "orb_afe_feed",
                                        ORB_AFE_FEED_STACK_BYTES, NULL, 6, &s_afe_feed_task, 1);
            }
            xTaskCreatePinnedToCore(afe_fetch_task, "orb_afe_fetch",
                                    ORB_AFE_FETCH_STACK_BYTES, NULL, 7, &s_afe_fetch_task, 1);
            return true;
        }

        ESP_LOGW(TAG, "ESP-SR AFE create failed; falling back to raw MIC1 capture");
        s_afe_handle = NULL;
        s_afe_data   = NULL;
    }

    xTaskCreatePinnedToCore(raw_mic_task, "orb_mic_raw",
                            ORB_MIC_RAW_STACK_BYTES, NULL, 7, &s_raw_mic_task, 1);
    return true;
}

void orb_audio_mic_stop(void)
{
    if (!s_mic_running && !s_afe_data) {
        return;
    }

    bool had_afe = (s_afe_data != NULL);

    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    s_mic_running = false;
    s_mic_cb      = NULL;
    s_mic_cb_ctx  = NULL;
    s_mic_rms     = 0.0f;
    xSemaphoreGive(s_mic_mtx);

    if (had_afe) {
        xEventGroupWaitBits(s_mic_events,
                            EVT_FEED_DONE_BIT | EVT_FETCH_DONE_BIT,
                            pdTRUE, pdTRUE, pdMS_TO_TICKS(1000));
        if (s_afe_feed_stack) {
            /* Allow idle task one tick to finish cleaning up exited static feed task */
            vTaskDelay(pdMS_TO_TICKS(10));
            heap_caps_free(s_afe_feed_stack);
            s_afe_feed_stack = NULL;
        }
        if (s_afe_handle && s_afe_data) {
            s_afe_handle->destroy(s_afe_data);
        }
        s_afe_handle     = NULL;
        s_afe_data       = NULL;
        s_afe_aec_active = false;
        s_afe_vad_active = false;
    } else {
        xEventGroupWaitBits(s_mic_events,
                            EVT_RAW_DONE_BIT,
                            pdTRUE, pdTRUE, pdMS_TO_TICKS(500));
    }
}

bool orb_audio_mic_is_running(void)
{
    return s_mic_running;
}

float orb_audio_mic_get_rms(void)
{
    return s_mic_rms;
}

size_t orb_audio_play_write(const int16_t *pcm, size_t samples, uint32_t timeout_ms)
{
    if (!s_audio_ready || !s_play_ring || !pcm || samples == 0) {
        return 0;
    }

    size_t written = 0;
    uint32_t waited_ms = 0;

    while (written < samples) {
        xSemaphoreTake(s_play_mtx, portMAX_DELAY);
        size_t free_space = ORB_PLAY_RING_SAMPLES - s_play_count;
        if (free_space > 0) {
            size_t to_copy = samples - written;
            if (to_copy > free_space) to_copy = free_space;

            size_t first = ORB_PLAY_RING_SAMPLES - s_play_tail;
            if (first > to_copy) first = to_copy;
            memcpy(&s_play_ring[s_play_tail], &pcm[written], first * sizeof(int16_t));
            if (to_copy > first) {
                memcpy(&s_play_ring[0], &pcm[written + first], (to_copy - first) * sizeof(int16_t));
            }
            s_play_tail  = (s_play_tail + to_copy) % ORB_PLAY_RING_SAMPLES;
            s_play_count += to_copy;
            written      += to_copy;
            xSemaphoreGive(s_play_mtx);

            xSemaphoreGive(s_play_wake_sem);
            continue;
        }
        xSemaphoreGive(s_play_mtx);

        if (timeout_ms == 0 || waited_ms >= timeout_ms) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
        waited_ms += 5;
    }

    return written;
}

uint64_t orb_audio_play_flush(void)
{
    if (!s_play_mtx) return 0;
    xSemaphoreTake(s_play_mtx, portMAX_DELAY);
    s_play_head        = 0;
    s_play_tail        = 0;
    s_play_count       = 0;
    s_stream_active    = false;
    s_stream_had_audio = false;
    orb_jbuf_ctrl_stop(&s_jbuf);
    s_in_underrun      = false;
    s_duck_target      = false;
    s_duck_gain        = 1.0f;
    orb_voice_dsp_reset(&s_voice_dsp);
    uint64_t snapshot  = s_played_samples;
    xSemaphoreGive(s_play_mtx);
    s_play_rms = 0.0f;
    return snapshot;
}

uint64_t orb_audio_play_get_played_samples(void)
{
    if (!s_play_mtx) return 0;
    xSemaphoreTake(s_play_mtx, portMAX_DELAY);
    uint64_t v = s_played_samples;
    xSemaphoreGive(s_play_mtx);
    return v;
}

uint32_t orb_audio_play_get_played_ms(void)
{
    return (uint32_t)((orb_audio_play_get_played_samples() * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
}

void orb_audio_play_reset_played_samples(void)
{
    if (!s_play_mtx) return;
    xSemaphoreTake(s_play_mtx, portMAX_DELAY);
    s_played_samples = 0;
    xSemaphoreGive(s_play_mtx);
}

size_t orb_audio_play_get_buffered_samples(void)
{
    if (!s_play_mtx) return 0;
    xSemaphoreTake(s_play_mtx, portMAX_DELAY);
    size_t c = s_play_count;
    xSemaphoreGive(s_play_mtx);
    return c;
}

bool orb_audio_play_is_active(void)
{
    if (!s_play_mtx) return false;
    xSemaphoreTake(s_play_mtx, portMAX_DELAY);
    bool active = (s_play_count > 0) || (s_sfx_pos < s_sfx_len) || s_pa_enabled;
    xSemaphoreGive(s_play_mtx);
    return active;
}

float orb_audio_play_get_rms(void)
{
    return s_play_rms;
}

void orb_audio_play_set_volume(uint8_t percent)
{
    if (percent > 100) percent = 100;
    s_volume = percent;
    if (s_spk_dev) {
        esp_codec_dev_set_out_vol(s_spk_dev, s_volume);
        esp_codec_dev_set_out_mute(s_spk_dev, s_volume == 0);
    }
    if (s_volume == 0) {
        pa_set(false);
    }
}

uint8_t orb_audio_play_get_volume(void)
{
    return s_volume;
}

bool orb_audio_pa_is_enabled(void)
{
    return s_pa_enabled;
}

void orb_audio_play_set_stream_active(bool active)
{
    if (!s_play_mtx) return;
    bool wake = false;
    xSemaphoreTake(s_play_mtx, portMAX_DELAY);
    s_stream_active = active;
    if (active) {
        s_stream_had_audio = false;
        s_in_underrun      = false;
        orb_jbuf_ctrl_start_turn(&s_jbuf, orb_platform_uptime_ms());
        s_duck_target      = false;
        s_duck_gain        = 1.0f;
        orb_voice_dsp_reset(&s_voice_dsp);
    } else {
        orb_jbuf_ctrl_stop(&s_jbuf);
        s_stream_had_audio = false;
        s_in_underrun      = false;
        s_duck_target      = false;
        wake = (s_play_count > 0);
    }
    xSemaphoreGive(s_play_mtx);
    if (wake && s_play_wake_sem) {
        xSemaphoreGive(s_play_wake_sem);
    }
}

void orb_audio_play_set_duck(bool duck)
{
    if (!s_play_mtx) return;
    xSemaphoreTake(s_play_mtx, portMAX_DELAY);
    s_duck_target = duck;
    xSemaphoreGive(s_play_mtx);
}

bool orb_audio_play_is_ducked(void)
{
    if (!s_play_mtx) return false;
    xSemaphoreTake(s_play_mtx, portMAX_DELAY);
    bool d = s_duck_target;
    xSemaphoreGive(s_play_mtx);
    return d;
}

void orb_audio_play_get_stats(orb_audio_play_stats_t *out, bool reset)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->pcm_rms_dbfs = -96.0f;
    out->vol_pct      = s_volume;

    if (s_spk_ctrl_if && s_spk_ctrl_if->read_reg) {
        int rv = 0;
        if (s_spk_ctrl_if->read_reg(s_spk_ctrl_if, 0x32, 1, &rv, 1) == 0) {
            out->es8311_reg32 = (uint8_t)(rv & 0xFF);
        }
    }

    if (!s_play_mtx) return;
    xSemaphoreTake(s_play_mtx, portMAX_DELAY);
    out->buffered_ms    = (uint32_t)((s_play_count * 1000ULL) / ORB_AUDIO_SAMPLE_RATE);
    out->min_buf_ms     = (s_stat_min_buf_ms == UINT32_MAX) ? out->buffered_ms : s_stat_min_buf_ms;
    out->max_buf_ms     = s_stat_max_buf_ms;
    out->underrun_count = s_stat_underruns;
    out->underrun_ms    = s_stat_underrun_ms;
    out->pcm_peak       = s_stat_pcm_peak;
    if (s_stat_rms_frames > 0) {
        double mean_rms = sqrt(s_stat_rms_sq_sum / (double)s_stat_rms_frames);
        out->pcm_rms_dbfs = (mean_rms > 1e-5) ? (float)(20.0 * log10(mean_rms)) : -96.0f;
    }
    if (reset) {
        s_stat_min_buf_ms  = UINT32_MAX;
        s_stat_max_buf_ms  = 0;
        s_stat_underruns   = 0;
        s_stat_underrun_ms = 0;
        s_stat_pcm_peak    = 0;
        s_stat_rms_sq_sum  = 0.0;
        s_stat_rms_frames  = 0;
    }
    xSemaphoreGive(s_play_mtx);
}

void orb_audio_mic_get_stats(orb_audio_mic_stats_t *out, bool reset)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->pre_rms_dbfs  = -96.0f;
    out->post_rms_dbfs = -96.0f;
    if (!s_mic_mtx) return;

    xSemaphoreTake(s_mic_mtx, portMAX_DELAY);
    out->pre_peak        = s_mic_pre_peak;
    out->post_peak       = s_mic_post_peak;
    out->limited_samples = s_mic_limited_cnt;
    if (s_mic_stat_frames > 0U) {
        double pre_rms  = sqrt(s_mic_pre_sq_sum / (double)s_mic_stat_frames);
        double post_rms = sqrt(s_mic_post_sq_sum / (double)s_mic_stat_frames);
        out->pre_rms_dbfs  = (pre_rms > 1e-5)  ? (float)(20.0 * log10(pre_rms))  : -96.0f;
        out->post_rms_dbfs = (post_rms > 1e-5) ? (float)(20.0 * log10(post_rms)) : -96.0f;
    }
    if (reset) {
        s_mic_pre_sq_sum  = 0.0;
        s_mic_post_sq_sum = 0.0;
        s_mic_stat_frames = 0;
        s_mic_pre_peak    = 0;
        s_mic_post_peak   = 0;
        s_mic_limited_cnt = 0;
    }
    xSemaphoreGive(s_mic_mtx);
}

void orb_hal_audio_force_pa_off(void)
{
    if (s_play_mtx && xSemaphoreTake(s_play_mtx, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_play_head  = 0;
        s_play_tail  = 0;
        s_play_count = 0;
        s_sfx_pos    = s_sfx_len;
        s_play_rms   = 0.0f;
        xSemaphoreGive(s_play_mtx);
    }
    gpio_set_level(BSP_POWER_AMP_IO, 0);
    s_pa_enabled = false;
}

/* ---- Hardware Bring-Up Self-Test (Serial Command: `audio_selftest` / `selftest`) ---- */

typedef struct {
    int16_t *buf;
    size_t   cap_samples;
    size_t   got_samples;
    size_t   frame_count;
    float    sec_rms_sum[3];
    size_t   sec_frames[3];
    size_t   vad_frames;
    bool     done;
} fw_selftest_ctx_t;

static void fw_selftest_mic_cb(const orb_audio_mic_frame_t *frame, void *user_ctx)
{
    fw_selftest_ctx_t *ctx = (fw_selftest_ctx_t *)user_ctx;
    if (!ctx || ctx->done || !frame || !frame->pcm || frame->samples == 0) return;

    size_t remain = ctx->cap_samples - ctx->got_samples;
    size_t n = frame->samples < remain ? frame->samples : remain;
    memcpy(ctx->buf + ctx->got_samples, frame->pcm, n * sizeof(int16_t));

    size_t sec = ctx->got_samples / ORB_AUDIO_SAMPLE_RATE;
    if (sec < 3) {
        ctx->sec_rms_sum[sec] += frame->rms;
        ctx->sec_frames[sec]++;
    }
    if (frame->vad_speech) ctx->vad_frames++;
    ctx->got_samples += n;
    ctx->frame_count++;
    if (ctx->got_samples >= ctx->cap_samples) {
        ctx->done = true;
    }
}

static void selftest_probe_tdm_slots(void)
{
    if (!s_mic_dev) return;

    const size_t n_frames = ORB_AUDIO_FRAME_SAMPLES;
    int16_t *tdm = (int16_t *)psram_calloc(n_frames * ORB_ES7210_TDM_SLOTS, sizeof(int16_t));
    if (!tdm) return;

    /* Play a brief 1 kHz tone so the speaker loopback slot (expected Slot 1 = MIC3) lights up */
    orb_hal_audio_play_tone(1000, 180);
    vTaskDelay(pdMS_TO_TICKS(30));

    double sq[ORB_ES7210_TDM_SLOTS] = {0};
    int16_t peak[ORB_ES7210_TDM_SLOTS] = {0};
    const int blocks = 10; /* 200 ms */
    size_t total_n = 0;

    for (int b = 0; b < blocks; b++) {
        if (esp_codec_dev_read(s_mic_dev, tdm,
                               (int)(n_frames * ORB_ES7210_TDM_SLOTS * sizeof(int16_t))) != ESP_CODEC_DEV_OK) {
            break;
        }
        for (size_t i = 0; i < n_frames; i++) {
            for (size_t s = 0; s < ORB_ES7210_TDM_SLOTS; s++) {
                int16_t v = tdm[i * ORB_ES7210_TDM_SLOTS + s];
                double d = (double)v / 32768.0;
                sq[s] += d * d;
                int32_t a = v < 0 ? -(int32_t)v : (int32_t)v;
                if (a > peak[s]) peak[s] = (int16_t)a;
            }
        }
        total_n += n_frames;
    }

    if (total_n > 0) {
        ESP_LOGI(TAG, "ES7210 TDM 4-slot probe (during 1kHz tone; expected S0=MIC1, S1=MIC3_REF, S2=MIC2, S3=NC):");
        for (size_t s = 0; s < ORB_ES7210_TDM_SLOTS; s++) {
            float rms = (float)sqrt(sq[s] / (double)total_n);
            ESP_LOGI(TAG, "  TDM Slot %u: RMS=%.4f (%.1f dBFS), peak=%d",
                     (unsigned)s, rms, 20.0f * log10f(rms + 1e-6f), (int)peak[s]);
        }
    }

    free(tdm);
    vTaskDelay(pdMS_TO_TICKS(300)); /* Let tone & PA tail settle before 3s recording */
}

static void selftest_gen_voiced_speech(int16_t *dst, size_t n)
{
    static const float kFormants[5][3] = {
        { 730.0f, 1090.0f, 2440.0f },
        { 390.0f, 2290.0f, 3010.0f },
        { 440.0f, 1020.0f, 2240.0f },
        { 530.0f, 1840.0f, 2480.0f },
        { 570.0f,  840.0f, 2410.0f },
    };
    static const float kBw[3]   = { 90.0f, 130.0f, 180.0f };
    static const float kGain[3] = { 1.0f,  0.75f,  0.45f  };

    float *tmp = (float *)psram_calloc(n, sizeof(float));
    if (!tmp) return;

    float phase = 0.0f;
    uint32_t rng = 0xCAFEBABEU;
    float y1[3] = {0}, y2[3] = {0};
    double sq = 0.0;

    for (size_t i = 0; i < n; i++) {
        float t = (float)i / 16000.0f;
        size_t cyc_len = 5120U; /* 320 ms syllable cycle */
        size_t pos_in_cyc = i % cyc_len;
        size_t syl_idx = (i / cyc_len) % 5U;

        float f0 = 155.0f + 55.0f * sinf(2.0f * (float)M_PI * 1.3f * t) +
                   20.0f * sinf(2.0f * (float)M_PI * 4.1f * t);
        phase += f0 / 16000.0f;
        if (phase >= 1.0f) phase -= 1.0f;

        float glot = (phase < 0.08f) ? sinf((float)M_PI * phase / 0.08f) : -0.12f;
        rng = rng * 1664525U + 1013904223U;
        float noise = ((float)(int32_t)rng) * (1.0f / 2147483648.0f);

        float exc = 0.0f;
        if (pos_in_cyc < 3520U) {
            float env = 1.0f;
            if (pos_in_cyc < 240U) env = (float)pos_in_cyc / 240.0f;
            else if (pos_in_cyc > 3280U) env = (float)(3520U - pos_in_cyc) / 240.0f;
            exc = (glot + 0.06f * noise) * env;
        } else if (pos_in_cyc < 4160U) {
            exc = 0.35f * noise;
        }

        float out = 0.0f;
        for (int f = 0; f < 3; f++) {
            float r  = expf(-(float)M_PI * kBw[f] / 16000.0f);
            float a1 = -2.0f * r * cosf(2.0f * (float)M_PI * kFormants[syl_idx][f] / 16000.0f);
            float a2 = r * r;
            float y = (1.0f - r) * exc - a1 * y1[f] - a2 * y2[f];
            y2[f] = y1[f];
            y1[f] = y;
            out += kGain[f] * y;
        }
        tmp[i] = out;
        sq += (double)out * (double)out;
    }

    float cur_rms = (float)sqrt(sq / (double)n);
    float target_rms = 32768.0f * 0.07943f; /* -22.0 dBFS before orb_voice_dsp */
    float scale = (cur_rms > 1e-6f) ? (target_rms / cur_rms) : 0.0f;
    for (size_t i = 0; i < n; i++) {
        dst[i] = clamp_i16((int32_t)lroundf(tmp[i] * scale));
    }
    free(tmp);
}

static void selftest_dummy_mic_cb(const orb_audio_mic_frame_t *frame, void *ctx)
{
    (void)frame;
    (void)ctx;
}

static void selftest_measure_aec_erle(void)
{
    if (!s_mic_dev || !s_spk_dev) return;

    const size_t speech_n = 19200U; /* 1.2 s */
    int16_t *speech = (int16_t *)psram_calloc(speech_n, sizeof(int16_t));
    int16_t *tdm    = (int16_t *)psram_calloc(ORB_AUDIO_FRAME_SAMPLES * ORB_ES7210_TDM_SLOTS, sizeof(int16_t));
    if (!speech || !tdm) {
        free(speech);
        free(tdm);
        return;
    }
    selftest_gen_voiced_speech(speech, speech_n);

    uint8_t orig_vol = s_volume;
    orb_audio_mic_stop();
    orb_audio_play_flush();
    vTaskDelay(pdMS_TO_TICKS(240));
    orb_audio_play_set_volume(100);

    /* 1. Raw ES7210 TDM 4-slot probe at 100% vol voiced speech (300 ms) */
    for (int d = 0; d < 2; d++) {
        esp_codec_dev_read(s_mic_dev, tdm, (int)(ORB_AUDIO_FRAME_SAMPLES * ORB_ES7210_TDM_SLOTS * sizeof(int16_t)));
    }
    orb_audio_play_write(speech, 6400U, 1000); /* 400 ms */
    vTaskDelay(pdMS_TO_TICKS(80));
    double sq[ORB_ES7210_TDM_SLOTS] = {0};
    int16_t peak[ORB_ES7210_TDM_SLOTS] = {0};
    size_t total_n = 0;
    for (int b = 0; b < 15; b++) { /* 300 ms */
        if (esp_codec_dev_read(s_mic_dev, tdm,
                               (int)(ORB_AUDIO_FRAME_SAMPLES * ORB_ES7210_TDM_SLOTS * sizeof(int16_t))) != ESP_CODEC_DEV_OK) {
            break;
        }
        for (size_t i = 0; i < ORB_AUDIO_FRAME_SAMPLES; i++) {
            for (size_t s = 0; s < ORB_ES7210_TDM_SLOTS; s++) {
                int16_t v = tdm[i * ORB_ES7210_TDM_SLOTS + s];
                double d = (double)v / 32768.0;
                sq[s] += d * d;
                int32_t a = v < 0 ? -(int32_t)v : (int32_t)v;
                if (a > peak[s]) peak[s] = (int16_t)a;
            }
        }
        total_n += ORB_AUDIO_FRAME_SAMPLES;
    }
    orb_audio_play_flush();
    vTaskDelay(pdMS_TO_TICKS(260));

    if (total_n > 0) {
        ESP_LOGI(TAG, "ES7210 TDM 4-slot probe @ vol=100%% (MIC1/2=%.0fdB, MIC3_REF=%.0fdB, MIC4=%.0fdB):",
                 ORB_ES7210_MIC_GAIN_DB, ORB_ES7210_REF_GAIN_DB, ORB_ES7210_UNUSED_GAIN_DB);
        for (size_t s = 0; s < ORB_ES7210_TDM_SLOTS; s++) {
            float rms = (float)sqrt(sq[s] / (double)total_n);
            ESP_LOGI(TAG, "  TDM Slot %u: RMS=%.5f (%.1f dBFS), peak=%d",
                     (unsigned)s, rms, 20.0f * log10f(rms + 1e-6f), (int)peak[s]);
        }
    }

    /* 2. 2-turn AEC ERLE regression measurement @ vol=100% (across real PA OFF -> ON pause) */
    orb_audio_mic_cfg_t mcfg = ORB_AUDIO_MIC_CFG_DEFAULT();
    if (orb_audio_mic_start(&mcfg, selftest_dummy_mic_cb, NULL)) {
        vTaskDelay(pdMS_TO_TICKS(80));
        orb_audio_play_write(speech, 16000U, 1000); /* Turn 1: 1.0 s warm-up */
        vTaskDelay(pdMS_TO_TICKS(1300));            /* 1.0 s play + 0.3 s PA-OFF pause */

        orb_audio_play_write(speech, speech_n, 1000); /* Turn 2: 1.2 s steady-state */
        vTaskDelay(pdMS_TO_TICKS(100));

        s_erle_mic1_sq = 0.0;
        s_erle_ref_sq  = 0.0;
        s_erle_feed_n  = 0;
        s_erle_mic1_pk = 0;
        s_erle_ref_pk  = 0;
        s_erle_afe_sq  = 0.0;
        s_erle_post_sq = 0.0;
        s_erle_fetch_n = 0;
        s_erle_vad_n   = 0;
        s_erle_afe_pk  = 0;
        s_erle_post_pk = 0;
        s_erle_meas_active = true;
        vTaskDelay(pdMS_TO_TICKS(800));
        s_erle_meas_active = false;

        orb_audio_mic_stop();
        orb_audio_play_flush();

        float rms_m1   = s_erle_feed_n  ? (float)sqrt(s_erle_mic1_sq / (double)s_erle_feed_n) : 0.0f;
        float rms_ref  = s_erle_feed_n  ? (float)sqrt(s_erle_ref_sq  / (double)s_erle_feed_n) : 0.0f;
        float rms_afe  = s_erle_fetch_n ? (float)sqrt(s_erle_afe_sq  / (double)s_erle_fetch_n) : 0.0f;
        float rms_post = s_erle_fetch_n ? (float)sqrt(s_erle_post_sq / (double)s_erle_fetch_n) : 0.0f;
        float erle_db  = 20.0f * log10f((rms_m1 + 1e-6f) / (rms_afe + 1e-6f));
        float net_db   = 20.0f * log10f((rms_m1 + 1e-6f) / (rms_post + 1e-6f));

        ESP_LOGI(TAG, "AEC ERLE @ vol=100%% (fmt=%s, FD_HIGH_PERF, flen=4, feed_n=%u, fetch_fr=%u, vad=%u):",
                 ORB_AFE_INPUT_FORMAT, (unsigned)s_erle_feed_n,
                 (unsigned)s_erle_fetch_n, (unsigned)s_erle_vad_n);
        ESP_LOGI(TAG, "  MIC1_raw    : %.5f (%.1f dBFS) pk=%u",
                 rms_m1, 20.0f * log10f(rms_m1 + 1e-6f), (unsigned)s_erle_mic1_pk);
        ESP_LOGI(TAG, "  REF_in      : %.5f (%.1f dBFS) pk=%u",
                 rms_ref, 20.0f * log10f(rms_ref + 1e-6f), (unsigned)s_erle_ref_pk);
        ESP_LOGI(TAG, "  AFE_out(pre): %.5f (%.1f dBFS) pk=%u  ==> ERLE = %.2f dB",
                 rms_afe, 20.0f * log10f(rms_afe + 1e-6f), (unsigned)s_erle_afe_pk, erle_db);
        ESP_LOGI(TAG, "  UPLINK(post): %.5f (%.1f dBFS) pk=%u  ==> NET_SUPP = %.2f dB",
                 rms_post, 20.0f * log10f(rms_post + 1e-6f), (unsigned)s_erle_post_pk, net_db);
    }

    orb_audio_play_set_volume(orig_vol);
    free(speech);
    free(tdm);
}

bool orb_audio_selftest(void)
{
    if (!s_audio_ready) {
        orb_hal_audio_init();
    }
    if (!s_mic_dev || !s_spk_dev) {
        ESP_LOGE(TAG, "orb_audio_selftest: codecs not ready (mic=%p, spk=%p)", s_mic_dev, s_spk_dev);
        return false;
    }

    ESP_LOGI(TAG, "=== orb_audio_selftest START ===");
    ESP_LOGI(TAG, "Heap before: internal=%u KB, PSRAM=%u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    /* 1. Probe raw ES7210 TDM slots & measure real-board 2-turn AEC ERLE */
    selftest_probe_tdm_slots();
    selftest_measure_aec_erle();

    /* 2. Record 3 seconds (48,000 samples = 96 KB in PSRAM) */
    const size_t target_samples = ORB_AUDIO_SAMPLE_RATE * 3U;
    fw_selftest_ctx_t ctx = {0};
    ctx.buf = (int16_t *)psram_calloc(target_samples, sizeof(int16_t));
    if (!ctx.buf) {
        ESP_LOGE(TAG, "orb_audio_selftest: failed to alloc 96 KB PSRAM buffer");
        return false;
    }
    ctx.cap_samples = target_samples;

    orb_audio_mic_cfg_t cfg = ORB_AUDIO_MIC_CFG_DEFAULT();
    ESP_LOGI(TAG, "Recording 3.0s (48000 samples @ 16kHz mono s16le)...");
    if (!orb_audio_mic_start(&cfg, fw_selftest_mic_cb, &ctx)) {
        ESP_LOGE(TAG, "orb_audio_selftest: mic_start failed");
        free(ctx.buf);
        return false;
    }

    uint32_t waited_ms = 0;
    while (!ctx.done && waited_ms < 4500U) {
        vTaskDelay(pdMS_TO_TICKS(20));
        waited_ms += 20;
    }
    orb_audio_mic_stop();

    float overall_rms = compute_rms_i16(ctx.buf, ctx.got_samples);
    int16_t peak = 0;
    for (size_t i = 0; i < ctx.got_samples; i++) {
        int32_t a = ctx.buf[i] < 0 ? -(int32_t)ctx.buf[i] : (int32_t)ctx.buf[i];
        if (a > peak) peak = (int16_t)a;
    }

    ESP_LOGI(TAG, "Captured %u samples (%u frames, vad_frames=%u)",
             (unsigned)ctx.got_samples, (unsigned)ctx.frame_count, (unsigned)ctx.vad_frames);
    for (int s = 0; s < 3; s++) {
        float avg = ctx.sec_frames[s] ? (ctx.sec_rms_sum[s] / (float)ctx.sec_frames[s]) : 0.0f;
        ESP_LOGI(TAG, "  sec %d..%d: frames=%u avg_rms=%.4f",
                 s, s + 1, (unsigned)ctx.sec_frames[s], avg);
    }
    ESP_LOGI(TAG, "  overall mic RMS=%.4f (%.1f dBFS), peak=%d",
             overall_rms, 20.0f * log10f(overall_rms + 1e-6f), (int)peak);

    /* 3. Play back recorded 3 seconds */
    ESP_LOGI(TAG, "Playing back 3.0s recording (PA GPIO%d auto-gated)...", (int)BSP_POWER_AMP_IO);
    orb_audio_play_reset_played_samples();
    size_t written = orb_audio_play_write(ctx.buf, ctx.got_samples, 1000);

    float max_play_rms = 0.0f;
    bool  pa_was_on = false;
    uint32_t play_ms = 0;
    while (play_ms < 4500U) {
        vTaskDelay(pdMS_TO_TICKS(20));
        play_ms += 20;
        float r = orb_audio_play_get_rms();
        if (r > max_play_rms) max_play_rms = r;
        if (orb_audio_pa_is_enabled()) pa_was_on = true;
        if (orb_audio_play_get_buffered_samples() == 0 && !orb_audio_pa_is_enabled()) {
            break;
        }
    }

    uint64_t played = orb_audio_play_get_played_samples();
    ESP_LOGI(TAG,
             "Playback done: written=%u, played=%llu (%u ms), max_play_rms=%.4f, PA(was_on=%d, after=%d)",
             (unsigned)written,
             (unsigned long long)played,
             (unsigned)orb_audio_play_get_played_ms(),
             max_play_rms,
             pa_was_on ? 1 : 0,
             orb_audio_pa_is_enabled() ? 1 : 0);

    free(ctx.buf);
    ESP_LOGI(TAG, "Heap after: internal=%u KB, PSRAM=%u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
    ESP_LOGI(TAG, "=== orb_audio_selftest DONE ===");

    return (ctx.got_samples >= target_samples) && (played >= ctx.got_samples);
}
