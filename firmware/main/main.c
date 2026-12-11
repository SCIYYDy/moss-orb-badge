#include "apps/frame/orb_frame.h"
#include "apps/meeting/orb_meeting_live.h"
#include "apps/orb_live_async.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "fonts/orb_fonts.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "orb_hal.h"
#include "orb_platform_fs.h"
#include "orb_platform_net.h"
#include "orb_platform_ota.h"
#include "orb_power.h"
#include "orb_ui.h"
#include "orb_web.h"
#include "svc_live.h"
#include "sys/orb_sys_setup.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *TAG = "orb_main";

static void log_mem_snapshot(const char *stage)
{
    size_t int_free    = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t int_min     = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t int_largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t dma_free    = heap_caps_get_free_size(MALLOC_CAP_DMA);
    size_t ps_free     = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    size_t ps_min      = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG,
             "[mem:%s] INT free=%u KB min=%u KB maxblk=%u KB | DMA=%u KB | PSRAM free=%u KB min=%u KB",
             stage,
             (unsigned)(int_free / 1024),
             (unsigned)(int_min / 1024),
             (unsigned)(int_largest / 1024),
             (unsigned)(dma_free / 1024),
             (unsigned)(ps_free / 1024),
             (unsigned)(ps_min / 1024));
}

static atomic_bool s_tls_probe_running = false;

static void tls_probe_task_fn(void *arg)
{
    (void)arg;
    log_mem_snapshot("before_tls_probe");
    orb_http_response_t resp;
    int rc = orb_http_get_to_mem("https://api.mosi.cn/v1/models", NULL, 0,
                                 10000, 10000, 4096, &resp);
    ESP_LOGI(TAG, "tls_probe https://api.mosi.cn/v1/models rc=%d status=%d body_len=%u",
             rc, resp.status_code, (unsigned)resp.body_len);
    orb_http_response_free(&resp);
    log_mem_snapshot("after_tls_probe");
    heap_caps_print_heap_info(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    atomic_store(&s_tls_probe_running, false);
    vTaskDelete(NULL);
}

static void imu_diag_power_hold_async_cb(void *arg)
{
    bool enable = ((uintptr_t)arg != 0u);
    orb_power_hold(ORB_POWER_HOLD_DIAG, enable);
    if (enable) {
        orb_power_notify_activity(ORB_POWER_ACT_APP);
    }
}

#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
typedef struct {
    TaskHandle_t handle;
    uint32_t     runtime;
} cpu_prev_entry_t;

static cpu_prev_entry_t s_cpu_prev[32];
static UBaseType_t      s_cpu_prev_cnt = 0;
static uint32_t         s_cpu_prev_total = 0;

void orb_diag_log_task_cpu(const char *tag)
{
    TaskStatus_t *arr = (TaskStatus_t *)heap_caps_calloc(32, sizeof(TaskStatus_t),
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!arr) return;

    uint32_t total = 0;
    UBaseType_t n = uxTaskGetSystemState(arr, 32, &total);
    uint32_t d_total = total - s_cpu_prev_total;

    bool imu_en = true;
    uint32_t imu_calls = 0, imu_avg = 0, imu_max = 0;
    orb_ui_get_imu_poll_stats(&imu_en, &imu_calls, &imu_avg, &imu_max, true);

    if (d_total > 0 && s_cpu_prev_cnt > 0) {
        /* 2 cores -> total counter sums across single clock; normalize to 100% per core (200% max) */
        char *buf = (char *)heap_caps_calloc(1, 320, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf) {
            size_t pos = (size_t)snprintf(buf, 320, "[CPU:%s]", tag ? tag : "snap");
            static const char *const kWatch[] = {
                "orb_audio_play", "orb_afe_feed", "orb_afe_fetch",
                "websocket_task", "orb_ws_tx", "orb_moss_live",
                "lvgl", "lv_draw_sw", "wifi", "tiT", "IDLE0", "IDLE1"
            };
            for (size_t w = 0; w < sizeof(kWatch) / sizeof(kWatch[0]); w++) {
                for (UBaseType_t i = 0; i < n; i++) {
                    if (strncmp(arr[i].pcTaskName, kWatch[w], strlen(kWatch[w])) == 0) {
                        uint32_t prev_rt = 0;
                        for (UBaseType_t p = 0; p < s_cpu_prev_cnt; p++) {
                            if (s_cpu_prev[p].handle == arr[i].xHandle) {
                                prev_rt = s_cpu_prev[p].runtime;
                                break;
                            }
                        }
                        uint32_t d_rt = arr[i].ulRunTimeCounter - prev_rt;
                        unsigned pct10 = (unsigned)(((uint64_t)d_rt * 1000ULL) / d_total);
                        if (pos + 24 < 320) {
                            pos += (size_t)snprintf(buf + pos, 320 - pos, " %s=%u.%u%%",
                                                    arr[i].pcTaskName, pct10 / 10u, pct10 % 10u);
                        }
                        break;
                    }
                }
            }
            ESP_LOGI(TAG, "%s | imu_poll=%s(%u calls avg=%uus max=%uus)",
                     buf, imu_en ? "ON" : "OFF",
                     (unsigned)imu_calls, (unsigned)imu_avg, (unsigned)imu_max);
            free(buf);
        }
    }

    s_cpu_prev_cnt = n < 32 ? n : 32;
    for (UBaseType_t i = 0; i < s_cpu_prev_cnt; i++) {
        s_cpu_prev[i].handle  = arr[i].xHandle;
        s_cpu_prev[i].runtime = arr[i].ulRunTimeCounter;
    }
    s_cpu_prev_total = total;
    free(arr);
}
#else
void orb_diag_log_task_cpu(const char *tag)
{
    (void)tag;
}
#endif

static void on_serial_cli_cmd(const char *line)
{
    if (!line) return;
    if (strcmp(line, "mem") == 0) {
        log_mem_snapshot("cli_mem");
        heap_caps_print_heap_info(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    } else if (strcmp(line, "cpu") == 0) {
        orb_diag_log_task_cpu("cli");
    } else if (strcmp(line, "imu_poll off") == 0 || strcmp(line, "imu_poll 0") == 0) {
        orb_ui_set_imu_poll_enabled(false);
        ESP_LOGI(TAG, "CLI: IMU 60 Hz polling DISABLED (A/B test mode)");
    } else if (strcmp(line, "imu_poll on") == 0 || strcmp(line, "imu_poll 1") == 0) {
        orb_ui_set_imu_poll_enabled(true);
        ESP_LOGI(TAG, "CLI: IMU 60 Hz polling ENABLED");
    } else if (strcmp(line, "imu_diag") == 0 || strcmp(line, "imu_diag on") == 0 || strcmp(line, "imu_diag 1") == 0) {
        orb_hal_imu_set_diag(true);
        (void)orb_live_async_call(imu_diag_power_hold_async_cb, (void *)(uintptr_t)1u);
    } else if (strcmp(line, "imu_diag off") == 0 || strcmp(line, "imu_diag 0") == 0) {
        orb_hal_imu_set_diag(false);
        (void)orb_live_async_call(imu_diag_power_hold_async_cb, (void *)(uintptr_t)0u);
    } else if (strcmp(line, "tls_probe") == 0) {
        bool expected = false;
        if (atomic_compare_exchange_strong(&s_tls_probe_running, &expected, true)) {
            if (xTaskCreatePinnedToCore(tls_probe_task_fn, "orb_tls_probe", 6144, NULL, 3, NULL, 0) != pdPASS) {
                atomic_store(&s_tls_probe_running, false);
                ESP_LOGE(TAG, "tls_probe: failed to create task");
            }
        }
    }
}

/*
 * Firmware task topology (ESP32-S3 dual-core, PSRAM stacks where SPI-flash safe):
 *   - wifi / tiT (LwIP)  : Core 0 / Any, Prio 23 / 18, Internal SRAM (ESP-IDF defaults)
 *   - orb_audio_play     : Core 1,       Prio 8,       4096 B PSRAM (128 KB ring + 8 KB SFX in PSRAM)
 *   - orb_afe_feed       : Core 1,       Prio 6,       8192 B PSRAM (static internal TCB; direct FP32 linear AEC or VC AFE)
 *   - orb_afe_fetch      : Core 1,       Prio 7,       5120 B Internal SRAM (reframe + statement-level uplink DSP; invokes callbacks)
 *   - lvgl (adapter)     : Core Any,     Prio 6,       8192 B Internal SRAM (draw bufs in PSRAM; FATFS/NVS safe)
 *   - lv_draw_sw (x1)    : Core Any,     Prio 5,       8192 B Internal SRAM (single SW draw unit)
 *   - websocket_task     : Core Any,     Prio 5,       6144 B Internal SRAM (RX reassembly in PSRAM)
 *   - orb_moss_live      : Core 0,       Prio 4,       6144 B PSRAM (network/audio-control only; no flash/NVS)
 *   - orb_meeting_live   : Core 0,       Prio 4,       8192 B PSRAM (ASR/LLM only; /media/notes write on LVGL task)
 *   - orb_frame_live     : Core 0,       Prio 4,       8192 B PSRAM (ASR/ImageGen only; ORBM write on LVGL task)
 *   - httpd (orb_web)    : Core 0,       Prio 4,       8192 B Internal SRAM (streams uploads to FATFS)
 *   - orb_audio_cli      : Core 0,       Prio 1,       3072 B PSRAM
 */

static SemaphoreHandle_t s_net_url_mux = NULL;
static char              s_board_ip[16] = "";
static esp_partition_mmap_handle_t s_assets_mmap_handle = 0;

static void mount_font_assets(void)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "assets");
    if (!part) {
        ESP_LOGE(TAG, "Partition 'assets' not found; UI will fall back to built-in ASCII font");
        return;
    }

    const void *mmap_ptr = NULL;
    esp_err_t err = esp_partition_mmap(part, 0, part->size,
                                       ESP_PARTITION_MMAP_DATA,
                                       &mmap_ptr, &s_assets_mmap_handle);
    if (err != ESP_OK || !mmap_ptr) {
        ESP_LOGE(TAG, "esp_partition_mmap('assets', %u B) failed: %s",
                 (unsigned)part->size, esp_err_to_name(err));
        return;
    }

    if (orb_fonts_init_from_pack((const uint8_t *)mmap_ptr, part->size)) {
        ESP_LOGI(TAG, "Mounted zero-copy binary fonts from 'assets' partition (%u KB mmap)",
                 (unsigned)(part->size / 1024));
    } else {
        ESP_LOGE(TAG, "Invalid/missing ORBA font pack in 'assets' partition; run `idf.py flash` to flash assets.bin");
    }
}

typedef struct {
    char upload_url[128];
    char setup_url[128];
    char masked_key[32];
    char key_err[128];
    bool reload_media;
    bool notify_key_saved;
    bool notify_key_failed;
} web_ui_sync_t;

static void web_ui_sync_async_cb(void *arg)
{
    web_ui_sync_t *msg = (web_ui_sync_t *)arg;
    if (!msg) return;
    if (msg->upload_url[0] || !msg->notify_key_failed) {
        orb_frame_push_upload_url(msg->upload_url);
        orb_sys_set_setup_url(msg->setup_url);
    }
    if (msg->reload_media) {
        orb_frame_reload_media();
    }
    if (msg->notify_key_saved) {
        orb_sys_setup_notify_key_saved(msg->masked_key);
    }
    if (msg->notify_key_failed) {
        orb_sys_setup_notify_key_failed(msg->key_err);
    }
    free(msg);
}

static void push_web_state_to_ui(bool reload_media)
{
    web_ui_sync_t *msg = (web_ui_sync_t *)calloc(1, sizeof(*msg));
    if (!msg) return;
    msg->reload_media = reload_media;

    char ip[16] = "";
    if (s_net_url_mux && xSemaphoreTake(s_net_url_mux, pdMS_TO_TICKS(500)) == pdTRUE) {
        snprintf(ip, sizeof(ip), "%s", s_board_ip);
        xSemaphoreGive(s_net_url_mux);
    }

    if (ip[0] != '\0' && orb_web_is_running()) {
        char tok[32] = "";
        orb_web_get_token(tok, sizeof(tok));
        if (tok[0] != '\0') {
            snprintf(msg->upload_url, sizeof(msg->upload_url), "http://%s/?token=%s", ip, tok);
            snprintf(msg->setup_url, sizeof(msg->setup_url), "http://%s/setup?token=%s", ip, tok);
        } else {
            snprintf(msg->upload_url, sizeof(msg->upload_url), "http://%s/", ip);
            snprintf(msg->setup_url, sizeof(msg->setup_url), "http://%s/setup", ip);
        }
    }

    if (!orb_live_async_call(web_ui_sync_async_cb, msg)) {
        free(msg);
    }
}

static void on_web_media_updated(void *user_ctx)
{
    (void)user_ctx;
    ESP_LOGI(TAG, "orb_web upload complete; notifying Frame UI to reload and refresh token QR");
    push_web_state_to_ui(true);
}

static void on_web_key_updated(const char *masked_key, void *user_ctx)
{
    (void)user_ctx;
    ESP_LOGI(TAG, "MOSS API Key saved via /setup (%s); refreshing token QR & notifying UI",
             masked_key ? masked_key : "****");
    web_ui_sync_t *msg = (web_ui_sync_t *)calloc(1, sizeof(*msg));
    if (!msg) return;
    msg->notify_key_saved = true;
    snprintf(msg->masked_key, sizeof(msg->masked_key), "%s", masked_key ? masked_key : "****");

    char ip[16] = "";
    if (s_net_url_mux && xSemaphoreTake(s_net_url_mux, pdMS_TO_TICKS(500)) == pdTRUE) {
        snprintf(ip, sizeof(ip), "%s", s_board_ip);
        xSemaphoreGive(s_net_url_mux);
    }
    if (ip[0] != '\0' && orb_web_is_running()) {
        char tok[32] = "";
        orb_web_get_token(tok, sizeof(tok));
        if (tok[0] != '\0') {
            snprintf(msg->upload_url, sizeof(msg->upload_url), "http://%s/?token=%s", ip, tok);
            snprintf(msg->setup_url, sizeof(msg->setup_url), "http://%s/setup?token=%s", ip, tok);
        }
    }
    if (!orb_live_async_call(web_ui_sync_async_cb, msg)) {
        free(msg);
    }
}

static void on_web_key_failed(const char *reason, void *user_ctx)
{
    (void)user_ctx;
    web_ui_sync_t *msg = (web_ui_sync_t *)calloc(1, sizeof(*msg));
    if (!msg) return;
    msg->notify_key_failed = true;
    snprintf(msg->key_err, sizeof(msg->key_err), "%s", reason ? reason : "API Key 校验失败");
    if (!orb_live_async_call(web_ui_sync_async_cb, msg)) {
        free(msg);
    }
}

static void on_web_token_rotated(const char *new_token, void *user_ctx)
{
    (void)new_token;
    (void)user_ctx;
    ESP_LOGI(TAG, "orb_web one-time token rotated; refreshing on-screen QR URLs");
    push_web_state_to_ui(false);
}

static void ota_progress_async_cb(void *arg)
{
    orb_ota_status_t *st = (orb_ota_status_t *)arg;
    if (!st) return;
    orb_sys_setup_show_ota(st);
    free(st);
}

static void on_ota_progress(const orb_ota_status_t *status, void *user_ctx)
{
    (void)user_ctx;
    if (!status) return;
    orb_ota_status_t *copy = (orb_ota_status_t *)malloc(sizeof(*copy));
    if (!copy) return;
    *copy = *status;
    if (!orb_live_async_call(ota_progress_async_cb, copy)) {
        free(copy);
    }
}

typedef struct {
    StaticSemaphore_t sem_buf;
    SemaphoreHandle_t sem;
    atomic_uint       gen;
    atomic_bool       armed;
} lvgl_probe_state_t;

static lvgl_probe_state_t s_lvgl_probe;

static void lvgl_alive_probe_cb(void *arg)
{
    unsigned expected_gen = (unsigned)(uintptr_t)arg;
    if (atomic_load_explicit(&s_lvgl_probe.armed, memory_order_acquire) &&
        atomic_load_explicit(&s_lvgl_probe.gen, memory_order_acquire) == expected_gen &&
        s_lvgl_probe.sem != NULL) {
        xSemaphoreGive(s_lvgl_probe.sem);
    }
}

static void on_net_status_changed(const orb_net_status_t *status, void *user_data)
{
    (void)user_data;
    if (!status) return;

    if (status->state == ORB_WIFI_CONNECTED && status->ip[0] != '\0') {
        if (s_net_url_mux && xSemaphoreTake(s_net_url_mux, pdMS_TO_TICKS(500)) == pdTRUE) {
            snprintf(s_board_ip, sizeof(s_board_ip), "%s", status->ip);
            xSemaphoreGive(s_net_url_mux);
        }

        char base_url[64];
        snprintf(base_url, sizeof(base_url), "http://%s", status->ip);
        orb_meeting_live_set_base_url(base_url);

        if (!orb_web_is_running()) {
            orb_web_config_t wcfg = ORB_WEB_CONFIG_DEFAULT();
            wcfg.on_media_updated = on_web_media_updated;
            wcfg.on_key_updated   = on_web_key_updated;
            wcfg.on_key_failed    = on_web_key_failed;
            wcfg.on_token_rotated = on_web_token_rotated;
            wcfg.user_ctx         = NULL;
            esp_err_t werr = orb_web_start(&wcfg);
            if (werr != ESP_OK) {
                ESP_LOGW(TAG, "orb_web_start failed: %s", esp_err_to_name(werr));
            }
        }
        push_web_state_to_ui(false);
        log_mem_snapshot("after_wifi_ip");
    } else if (status->state == ORB_WIFI_DISCONNECTED || status->state == ORB_WIFI_FAILED) {
        if (s_net_url_mux && xSemaphoreTake(s_net_url_mux, pdMS_TO_TICKS(500)) == pdTRUE) {
            s_board_ip[0] = '\0';
            xSemaphoreGive(s_net_url_mux);
        }
        orb_meeting_live_set_base_url("");
        push_web_state_to_ui(false);
    }
}

void app_main(void)
{
    int64_t t_boot_us = esp_timer_get_time();
    ESP_LOGI(TAG, "moss-orb-badge firmware booting (ESP32-S3-Touch-AMOLED-1.75C)");

    s_net_url_mux = xSemaphoreCreateMutex();

    esp_err_t err = orb_hal_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "orb_hal_init failed: %s", esp_err_to_name(err));
        orb_ota_init();
        if (orb_ota_is_pending_verify()) {
            ESP_LOGE(TAG, "HAL init failed on PENDING_VERIFY image; triggering OTA rollback reboot");
            orb_ota_self_test_t fail_checks = {
                .display_ok  = false,
                .ui_ok       = false,
                .fonts_ok    = false,
                .net_init_ok = false,
                .tasks_alive = false,
            };
            (void)orb_ota_run_boot_self_test(&fail_checks);
        }
        return;
    }

    /* Inspect OTA transaction BEFORE mounting /media so an active recovery backup
     * is never formatted away, and propagate mount / persistence failures to self-test. */
    (void)orb_ota_apply_pending_assets_on_boot();
    if (orb_platform_fs_is_ready()) {
        (void)mkdir("/media/notes", 0755);
    } else {
        ESP_LOGW(TAG, "orb_platform_fs_init failed; /media unavailable");
    }
    log_mem_snapshot("after_fs");

    orb_live_set_lvgl_lock(orb_hal_display_lock, orb_hal_display_unlock);

    bool net_ok = (orb_net_init() == ORB_NET_OK);
    if (!net_ok) {
        ESP_LOGW(TAG, "orb_net_init failed; continuing offline");
    }
    orb_hal_power_apply_wifi_ps(false);
    log_mem_snapshot("after_net_init");

    mount_font_assets();
    log_mem_snapshot("after_fonts");

    bool ui_ok = false;
    if (orb_hal_display_lock(UINT32_MAX)) {
        if (!orb_ui_init()) {
            ESP_LOGE(TAG, "orb_ui_init failed");
        } else {
            ui_ok = true;
            log_mem_snapshot("after_ui_init");
#ifdef ORB_USE_FAKE_BACKENDS
            ESP_LOGW(TAG, "ORB_USE_FAKE_BACKENDS enabled: using fake app backends");
            orb_live_use_fake_all();
#else
            orb_live_register_all();
            ESP_LOGI(TAG, "Real cloud backends registered (MOSS=%s / Meeting / Frame, api_key=%s, moss_key_src=%s)",
                     SVC_LIVE_DEFAULT_URL,
                     orb_net_has_api_key() ? "present" : "missing",
                     svc_live_has_api_key_override() ? "override" : "nvs");
#endif
            orb_sys_boot_evaluate();
            log_mem_snapshot("after_boot_eval");
        }
        orb_hal_display_unlock();
    } else {
        ESP_LOGE(TAG, "Failed to acquire LVGL display lock");
    }

    int64_t t_ui_ms = (esp_timer_get_time() - t_boot_us) / 1000;
    ESP_LOGI(TAG, "First UI screen ready in %lld ms from app_main", (long long)t_ui_ms);

    /* Run OTA partition inspection after first UI screen is live so assets read does not delay boot */
    orb_ota_init();
    orb_ota_set_progress_cb(on_ota_progress, NULL);

    orb_net_set_status_cb(on_net_status_changed, NULL);
    orb_net_status_t net_st;
    orb_net_get_status(&net_st);
    if (net_st.state == ORB_WIFI_CONNECTED && net_st.ip[0] != '\0') {
        on_net_status_changed(&net_st, NULL);
    }

    /* Confirm new OTA firmware valid only after display, UI, fonts, net, and LVGL task self-test pass */
    if (orb_ota_is_pending_verify()) {
        bool lvgl_alive = false;
        if (!s_lvgl_probe.sem) {
            s_lvgl_probe.sem = xSemaphoreCreateBinaryStatic(&s_lvgl_probe.sem_buf);
        }
        if (s_lvgl_probe.sem) {
            (void)xSemaphoreTake(s_lvgl_probe.sem, 0);
            unsigned gen = atomic_fetch_add_explicit(&s_lvgl_probe.gen, 1u, memory_order_acq_rel) + 1u;
            atomic_store_explicit(&s_lvgl_probe.armed, true, memory_order_release);
            void *probe_arg = (void *)(uintptr_t)gen;
            if (orb_live_async_call(lvgl_alive_probe_cb, probe_arg)) {
                lvgl_alive = (xSemaphoreTake(s_lvgl_probe.sem, pdMS_TO_TICKS(3000)) == pdTRUE);
            }
            atomic_store_explicit(&s_lvgl_probe.armed, false, memory_order_release);
            if (!lvgl_alive && orb_hal_display_lock(50)) {
                (void)lv_async_call_cancel(lvgl_alive_probe_cb, probe_arg);
                orb_hal_display_unlock();
            }
        }
        orb_ota_self_test_t checks = {
            .display_ok  = true,
            .ui_ok       = ui_ok,
            .fonts_ok    = orb_fonts_is_ready(),
            .net_init_ok = net_ok,
            .tasks_alive = lvgl_alive,
        };
        (void)orb_ota_run_boot_self_test(&checks);
    }

    log_mem_snapshot("boot_after_ui");
    heap_caps_print_heap_info(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    orb_hal_audio_set_cli_cb(on_serial_cli_cmd);

    /* UI timers and display refresh run inside esp_lv_adapter task; main services sleep/wake */
    while (true) {
        orb_hal_power_service_sleep_wait();
    }
}
