#include "orb_platform_net.h"
#include "orb_platform.h"

#include "cJSON.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "wifi_provisioning/manager.h"
#include "wifi_provisioning/scheme_ble.h"
#if CONFIG_BT_ENABLED && CONFIG_BT_CONTROLLER_ENABLED
#include "esp_bt.h"
#endif

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "orb_net_wifi";
static const char *ORB_API_KEY_KV = "moss_api_key";
static const char *ORB_PROV_POP = "orb2026";
static const char *ORB_CUSTOM_EP = "orb-config";

/* ---- PSRAM-Aware Memory & Time Helpers ---- */

void *orb_net_malloc(size_t size)
{
    size_t n = size ? size : 1;
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(n);
    return p;
}

void *orb_net_calloc(size_t nmemb, size_t size)
{
    size_t n = nmemb ? nmemb : 1;
    size_t s = size ? size : 1;
    void *p = heap_caps_calloc(n, s, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = calloc(n, s);
    return p;
}

void *orb_net_realloc(void *ptr, size_t size)
{
    size_t n = size ? size : 1;
    void *p = heap_caps_realloc(ptr, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = realloc(ptr, n);
    return p;
}

void orb_net_free(void *ptr)
{
    free(ptr);
}

uint64_t orb_net_now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

void orb_net_sleep_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

/* ---- State & Mutex ---- */

/* Dedicated internal-SRAM worker task for Wi-Fi/IP/Prov/SNTP events.
 * Keeps ESP-IDF's default event loop task (`sys_evt`) thin (enqueue-only) so
 * NVS reads, SNTP init, BLE release, and orb_web/httpd startup never run on
 * `sys_evt`'s small stack. Stack MUST reside in Internal SRAM (touches NVS/Flash). */
#define ORB_NET_EVT_TASK_STACK_BYTES 5120U
#define ORB_NET_EVT_QUEUE_LEN        16U

typedef enum {
    NET_EVT_NONE = 0,
    NET_EVT_STA_START,
    NET_EVT_STA_DISCONNECTED,
    NET_EVT_STA_GOT_IP,
    NET_EVT_PROV_START,
    NET_EVT_PROV_CRED_RECV,
    NET_EVT_PROV_CRED_FAIL,
    NET_EVT_PROV_CRED_SUCCESS,
    NET_EVT_PROV_END,
    NET_EVT_SNTP_SYNCED,
} net_evt_kind_t;

typedef struct {
    net_evt_kind_t kind;
    uint32_t       ip_addr;
    char           ssid[33];
} net_evt_msg_t;

static SemaphoreHandle_t   s_mu = NULL;
static SemaphoreHandle_t   s_prov_mu = NULL;
static QueueHandle_t       s_evt_q = NULL;
static TaskHandle_t        s_evt_task = NULL;
static bool                s_inited = false;
static bool                s_sntp_started = false;
static bool                s_prov_mgr_inited = false;
static bool                s_bt_mem_released = false;
static int                 s_rt_ps_refs = 0;
static orb_net_status_t    s_status;
static orb_net_prov_info_t s_prov;
static orb_net_status_cb_t s_status_cb = NULL;
static void               *s_status_cb_ud = NULL;

/*
 * Release BLE controller + NimBLE static DRAM back to the internal SRAM heap
 * once provisioning is not needed (already provisioned on boot or finished).
 * On ESP32-S3 (BLE-only), esp_bt_mem_release(ESP_BT_MODE_BLE) returns the
 * controller/host .bss/.data and ROM BTDM areas permanently until reboot.
 */
static void release_ble_memory_once(const char *reason)
{
#if CONFIG_BT_ENABLED && CONFIG_BT_CONTROLLER_ENABLED
    if (s_bt_mem_released) return;
    if (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_IDLE) {
        ESP_LOGW(TAG, "Skip BLE memory release (%s): controller still active", reason ? reason : "");
        return;
    }
    size_t before_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
    esp_err_t err = esp_bt_mem_release(ESP_BT_MODE_BLE);
    size_t after_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
    if (err == ESP_OK) {
        s_bt_mem_released = true;
        ESP_LOGI(TAG, "Released BLE memory (%s): internal heap %u KB -> %u KB (+%u KB)",
                 reason ? reason : "",
                 (unsigned)before_kb, (unsigned)after_kb,
                 (unsigned)(after_kb > before_kb ? after_kb - before_kb : 0));
    } else {
        /* Note: if WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BLE already released it,
         * mark released so we don't try to re-init BLE controller without reboot. */
        s_bt_mem_released = true;
        ESP_LOGD(TAG, "esp_bt_mem_release(BLE) (%s): %s (internal heap=%u KB)",
                 reason ? reason : "", esp_err_to_name(err), (unsigned)after_kb);
    }
#else
    (void)reason;
#endif
}

static void lock_prov(void)
{
    if (s_prov_mu) xSemaphoreTake(s_prov_mu, portMAX_DELAY);
}

static void unlock_prov(void)
{
    if (s_prov_mu) xSemaphoreGive(s_prov_mu);
}

static void lock_state(void)
{
    if (s_mu) xSemaphoreTake(s_mu, portMAX_DELAY);
}

static void unlock_state(void)
{
    if (s_mu) xSemaphoreGive(s_mu);
}

static void emit_status(void)
{
    lock_state();
    orb_net_status_t snap = s_status;
    orb_net_status_cb_t cb = s_status_cb;
    void *ud = s_status_cb_ud;
    unlock_state();
    if (cb) cb(&snap, ud);
}

static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    if (s_evt_q) {
        net_evt_msg_t msg = { .kind = NET_EVT_SNTP_SYNCED };
        (void)xQueueSend(s_evt_q, &msg, 0);
    }
}

static void ensure_sntp_started(void)
{
    if (s_sntp_started) return;
    s_sntp_started = true;
    setenv("TZ", "CST-8", 1);
    tzset();
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "ntp.aliyun.com");
    esp_sntp_setservername(1, "cn.pool.ntp.org");
    esp_sntp_setservername(2, "pool.ntp.org");
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();
}

/* ---- Unified Credentials Storage (NVS via orb_platform KV) ---- */

static void secure_zero(void *p, size_t n)
{
    volatile uint8_t *vp = (volatile uint8_t *)p;
    while (n--) *vp++ = 0;
}

bool orb_net_get_api_key(char *buf, size_t buf_size)
{
    if (!buf || buf_size < 2) return false;
    buf[0] = '\0';
    return orb_platform_kv_get_str(ORB_API_KEY_KV, buf, buf_size) && buf[0] != '\0';
}

bool orb_net_set_api_key(const char *api_key)
{
    if (!api_key) return false;
    while (*api_key && isspace((unsigned char)*api_key)) api_key++;
    size_t len = strlen(api_key);
    while (len > 0 && isspace((unsigned char)api_key[len - 1])) len--;
    if (len == 0 || len >= 255) return false;

    char trimmed[256];
    memcpy(trimmed, api_key, len);
    trimmed[len] = '\0';

    bool ok = orb_platform_kv_set_str(ORB_API_KEY_KV, trimmed);
    secure_zero(trimmed, sizeof(trimmed));

    lock_state();
    s_status.has_api_key = ok || orb_net_has_api_key();
    unlock_state();
    emit_status();
    return ok;
}

bool orb_net_has_api_key(void)
{
    char probe[8];
    orb_kv_err_t er = orb_platform_kv_get_str_ex(ORB_API_KEY_KV, probe, sizeof(probe));
    bool ok = (er == ORB_KV_ERR_SPACE) || (er == ORB_KV_OK && probe[0] != '\0');
    secure_zero(probe, sizeof(probe));
    return ok;
}

bool orb_net_clear_api_key(void)
{
    orb_kv_err_t er = orb_platform_kv_erase_ex(ORB_API_KEY_KV);
    bool ok = (er == ORB_KV_OK || er == ORB_KV_NOT_FOUND);
    if (ok) {
        char probe[8];
        orb_kv_err_t gr = orb_platform_kv_get_str_ex(ORB_API_KEY_KV, probe, sizeof(probe));
        secure_zero(probe, sizeof(probe));
        ok = (gr == ORB_KV_NOT_FOUND);
    }
    if (!ok) {
        ESP_LOGE(TAG, "Failed erasing MOSS API Key from NVS (err=%d)", (int)er);
        return false;
    }
    lock_state();
    s_status.has_api_key = false;
    unlock_state();
    ESP_LOGI(TAG, "MOSS API Key cleared from NVS (rc=%d)", (int)er);
    emit_status();
    return true;
}

bool orb_net_clear_wifi(void)
{
    lock_prov();
    if (s_prov_mgr_inited) {
        wifi_prov_mgr_stop_provisioning();
        wifi_prov_mgr_reset_provisioning();
        wifi_prov_mgr_deinit();
        s_prov_mgr_inited = false;
    }
    unlock_prov();
    (void)esp_wifi_disconnect();
    esp_err_t err = esp_wifi_restore();
    lock_state();
    s_prov.active = false;
    s_status.state = ORB_WIFI_DISCONNECTED;
    s_status.ssid[0] = '\0';
    s_status.ip[0] = '\0';
    s_status.rssi = 0;
    unlock_state();
    ESP_LOGI(TAG, "Wi-Fi credentials cleared (%s)", esp_err_to_name(err));
    emit_status();
    return (err == ESP_OK);
}

/*
 * Optional legacy BLE custom endpoint ("orb-config") for CLI tools (esp_prov.py).
 * NOTE: Espressif's stock App Store / Play Store "ESP BLE Provisioning" app does NOT
 * expose UI to write arbitrary custom endpoints; therefore BLE provisioning is Wi-Fi-only
 * as the primary path, and MOSS API Key onboarding goes through LAN HTTP `/setup?token=...`.
 */

static esp_err_t prov_custom_api_key_handler(uint32_t session_id,
                                             const uint8_t *inbuf, ssize_t inlen,
                                             uint8_t **outbuf, ssize_t *outlen,
                                             void *priv_data)
{
    (void)session_id;
    (void)priv_data;
    const char *resp_json = "{\"status\":\"error\"}";

    if (inbuf && inlen > 0 && inlen < 512) {
        char *tmp = (char *)calloc(1, (size_t)inlen + 1);
        if (tmp) {
            memcpy(tmp, inbuf, (size_t)inlen);
            bool saved = false;
            cJSON *root = cJSON_Parse(tmp);
            if (root) {
                const cJSON *jk = cJSON_GetObjectItemCaseSensitive(root, "api_key");
                if (!cJSON_IsString(jk)) {
                    jk = cJSON_GetObjectItemCaseSensitive(root, "moss_api_key");
                }
                if (cJSON_IsString(jk) && jk->valuestring && jk->valuestring[0] != '\0') {
                    saved = orb_net_set_api_key(jk->valuestring);
                }
                cJSON_Delete(root);
            } else {
                /* Accept raw trimmed API key string as fallback */
                char *p = tmp;
                while (*p && isspace((unsigned char)*p)) p++;
                size_t len = strlen(p);
                while (len > 0 && isspace((unsigned char)p[len - 1])) p[--len] = '\0';
                if (len >= 8) {
                    saved = orb_net_set_api_key(p);
                }
            }
            memset(tmp, 0, (size_t)inlen + 1);
            free(tmp);
            if (saved) {
                ESP_LOGI(TAG, "Received MOSS API key via BLE custom endpoint '%s'", ORB_CUSTOM_EP);
                resp_json = "{\"status\":\"ok\"}";
            }
        }
    }

    size_t rlen = strlen(resp_json);
    *outbuf = (uint8_t *)malloc(rlen + 1);
    if (*outbuf) {
        memcpy(*outbuf, resp_json, rlen + 1);
        *outlen = (ssize_t)rlen;
    } else {
        *outlen = 0;
    }
    return ESP_OK;
}

/* ---- Wi-Fi & Provisioning Event Handlers ---- */

/* Runs on `orb_net_evt` (5120 B Internal SRAM stack) — safe for NVS, SNTP, BLE release, and orb_web/httpd. */
static __attribute__((noinline)) void handle_net_evt_msg(const net_evt_msg_t *msg)
{
    if (!msg) return;
    switch (msg->kind) {
        case NET_EVT_STA_START:
            lock_state();
            if (!s_prov.active) {
                s_status.state = ORB_WIFI_CONNECTING;
            }
            unlock_state();
            esp_wifi_connect();
            emit_status();
            break;

        case NET_EVT_STA_DISCONNECTED: {
            lock_state();
            s_status.ip[0] = '\0';
            s_status.rssi = 0;
            bool prov = s_prov.active;
            if (!prov) {
                s_status.state = ORB_WIFI_CONNECTING;
            }
            unlock_state();
            if (!prov) {
                esp_wifi_connect();
            }
            emit_status();
            break;
        }

        case NET_EVT_STA_GOT_IP: {
            /* Keep wifi_ap_record_t (~300 B) off the task stack */
            wifi_ap_record_t *ap = (wifi_ap_record_t *)orb_net_calloc(1, sizeof(*ap));
            if (ap) {
                (void)esp_wifi_sta_get_ap_info(ap);
            }
            esp_ip4_addr_t ip = { .addr = msg->ip_addr };
            bool has_key = orb_net_has_api_key();

            lock_state();
            s_status.state = ORB_WIFI_CONNECTED;
            if (ap && ap->ssid[0] != '\0') {
                snprintf(s_status.ssid, sizeof(s_status.ssid), "%.32s", (const char *)ap->ssid);
            }
            snprintf(s_status.ip, sizeof(s_status.ip), IPSTR, IP2STR(&ip));
            s_status.rssi = ap ? ap->rssi : 0;
            s_status.has_api_key = has_key;
            char ssid_log[33];
            char ip_log[16];
            int8_t rssi_log = s_status.rssi;
            snprintf(ssid_log, sizeof(ssid_log), "%s", s_status.ssid);
            snprintf(ip_log, sizeof(ip_log), "%s", s_status.ip);
            unlock_state();

            orb_net_free(ap);

            ESP_LOGI(TAG, "Wi-Fi connected: SSID=%s IP=%s RSSI=%d", ssid_log, ip_log, (int)rssi_log);
            ensure_sntp_started();
            emit_status();
            break;
        }

        case NET_EVT_PROV_START:
            lock_state();
            s_prov.active = true;
            s_status.state = ORB_WIFI_PROVISIONING;
            unlock_state();
            emit_status();
            break;

        case NET_EVT_PROV_CRED_RECV:
            lock_state();
            snprintf(s_status.ssid, sizeof(s_status.ssid), "%.32s", msg->ssid);
            s_status.state = ORB_WIFI_CONNECTING;
            unlock_state();
            ESP_LOGI(TAG, "Provisioning received Wi-Fi credentials for SSID=%s", msg->ssid);
            emit_status();
            break;

        case NET_EVT_PROV_CRED_FAIL:
            lock_state();
            s_status.state = ORB_WIFI_FAILED;
            unlock_state();
            ESP_LOGW(TAG, "Provisioning STA connect failed; waiting for retry");
            wifi_prov_mgr_reset_sm_state_on_failure();
            emit_status();
            break;

        case NET_EVT_PROV_CRED_SUCCESS:
            ESP_LOGI(TAG, "Provisioning succeeded");
            break;

        case NET_EVT_PROV_END:
            lock_state();
            s_prov.active = false;
            unlock_state();
            lock_prov();
            if (s_prov_mgr_inited) {
                wifi_prov_mgr_deinit();
                s_prov_mgr_inited = false;
            }
            release_ble_memory_once("prov_end");
            unlock_prov();
            emit_status();
            break;

        case NET_EVT_SNTP_SYNCED:
            lock_state();
            s_status.sntp_synced = true;
            unlock_state();
            ESP_LOGI(TAG, "SNTP time synchronized");
            emit_status();
            break;

        default:
            break;
    }
}

static void net_evt_worker_task(void *arg)
{
    (void)arg;
    net_evt_msg_t msg;
    while (true) {
        if (xQueueReceive(s_evt_q, &msg, portMAX_DELAY) == pdTRUE) {
            handle_net_evt_msg(&msg);
        }
    }
}

/* Thin callback on ESP-IDF default event loop (`sys_evt`): ONLY enqueues a small
 * notification to `orb_net_evt` so `sys_evt` never runs NVS/SNTP/orb_web/UI work. */
static void net_event_handler(void *arg, esp_event_base_t base,
                              int32_t event_id, void *event_data)
{
    (void)arg;
    if (!s_evt_q) return;

    net_evt_msg_t msg;
    memset(&msg, 0, sizeof(msg));

    if (base == WIFI_EVENT) {
        if (event_id == WIFI_EVENT_STA_START) {
            msg.kind = NET_EVT_STA_START;
        } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
            msg.kind = NET_EVT_STA_DISCONNECTED;
        }
    } else if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)event_data;
        msg.kind = NET_EVT_STA_GOT_IP;
        if (ev) {
            msg.ip_addr = ev->ip_info.ip.addr;
        }
    } else if (base == WIFI_PROV_EVENT) {
        switch (event_id) {
            case WIFI_PROV_START:        msg.kind = NET_EVT_PROV_START;        break;
            case WIFI_PROV_CRED_FAIL:    msg.kind = NET_EVT_PROV_CRED_FAIL;    break;
            case WIFI_PROV_CRED_SUCCESS: msg.kind = NET_EVT_PROV_CRED_SUCCESS; break;
            case WIFI_PROV_END:          msg.kind = NET_EVT_PROV_END;          break;
            case WIFI_PROV_CRED_RECV:
                msg.kind = NET_EVT_PROV_CRED_RECV;
                if (event_data) {
                    const wifi_sta_config_t *sta = (const wifi_sta_config_t *)event_data;
                    memcpy(msg.ssid, sta->ssid, 32);
                    msg.ssid[32] = '\0';
                }
                break;
            default:
                break;
        }
    }

    if (msg.kind != NET_EVT_NONE) {
        (void)xQueueSend(s_evt_q, &msg, 0);
    }
}

static void build_prov_identity(void)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_prov.device_name, sizeof(s_prov.device_name),
             "ORB_%02X%02X%02X", mac[3], mac[4], mac[5]);
    snprintf(s_prov.pop, sizeof(s_prov.pop), "%s", ORB_PROV_POP);
    snprintf(s_prov.transport, sizeof(s_prov.transport), "ble");
    snprintf(s_prov.qr_payload, sizeof(s_prov.qr_payload),
             "{\"ver\":\"v1\",\"name\":\"%s\",\"pop\":\"%s\",\"transport\":\"ble\"}",
             s_prov.device_name, s_prov.pop);
}

int orb_net_init(void)
{
    if (s_inited) return ORB_NET_OK;

    if (!s_mu) {
        s_mu = xSemaphoreCreateMutex();
    }
    if (!s_prov_mu) {
        s_prov_mu = xSemaphoreCreateMutex();
    }
    if (!s_evt_q) {
        s_evt_q = xQueueCreate(ORB_NET_EVT_QUEUE_LEN, sizeof(net_evt_msg_t));
        if (!s_evt_q) return ORB_NET_ERR_NOMEM;
    }
    if (!s_evt_task) {
        /* Internal SRAM stack required because worker touches NVS/Flash and starts orb_web/httpd */
        if (xTaskCreatePinnedToCore(net_evt_worker_task, "orb_net_evt",
                                    ORB_NET_EVT_TASK_STACK_BYTES, NULL, 5, &s_evt_task, 0) != pdPASS) {
            return ORB_NET_ERR_NOMEM;
        }
    }
    memset(&s_status, 0, sizeof(s_status));
    memset(&s_prov, 0, sizeof(s_prov));
    s_status.state = ORB_WIFI_DISCONNECTED;
    s_status.has_api_key = orb_net_has_api_key();
    build_prov_identity();

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return ORB_NET_ERR_IO;

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return ORB_NET_ERR_IO;

    esp_netif_create_default_wifi_sta();

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));

    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &net_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &net_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_PROV_EVENT, ESP_EVENT_ANY_ID, &net_event_handler, NULL));

    /* Standard STA mode (compatible with home routers & phone hotspots) */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    wifi_config_t stored = {0};
    if (esp_wifi_get_config(WIFI_IF_STA, &stored) == ESP_OK && stored.sta.ssid[0] != '\0') {
        snprintf(s_status.ssid, sizeof(s_status.ssid), "%.32s", (const char *)stored.sta.ssid);
        /* Reflect connecting state immediately so boot onboarding does not start BLE prov */
        s_status.state = ORB_WIFI_CONNECTING;
        /* Already provisioned: reclaim BLE controller/NimBLE DRAM for Wi-Fi/TLS/AFE */
        lock_prov();
        release_ble_memory_once("already_provisioned");
        unlock_prov();
        ESP_ERROR_CHECK(esp_wifi_start());
    }

    s_inited = true;
    return ORB_NET_OK;
}

void orb_net_deinit(void)
{
    if (!s_inited) return;
    orb_net_stop_provisioning();
    if (s_sntp_started) {
        esp_sntp_stop();
        s_sntp_started = false;
    }
    esp_wifi_stop();
    s_inited = false;
}

void orb_net_get_status(orb_net_status_t *out)
{
    if (!out) return;
    lock_state();
    s_status.has_api_key = orb_net_has_api_key();
    if (!s_status.sntp_synced && time(NULL) >= 1735689600) {
        s_status.sntp_synced = true;
    }
    *out = s_status;
    unlock_state();
}

bool orb_net_get_prov_info(orb_net_prov_info_t *out)
{
    if (!out) return false;
    lock_state();
    *out = s_prov;
    bool active = s_prov.active;
    unlock_state();
    return active;
}

int orb_net_start_provisioning(bool force_reset)
{
    if (!s_inited) {
        int rc = orb_net_init();
        if (rc != ORB_NET_OK) return rc;
    }

    lock_prov();

    if (s_bt_mem_released) {
        unlock_prov();
        if (!force_reset) {
            return ORB_NET_OK;
        }
        /* Clear Wi-Fi NVS credentials so next reboot enters BLE provisioning cleanly */
        esp_wifi_restore();
        ESP_LOGW(TAG, "BLE controller memory already released; reboot required to re-enter BLE provisioning");
        return ORB_NET_ERR_UNSUPPORTED;
    }

    if (s_prov_mgr_inited) {
        wifi_prov_mgr_stop_provisioning();
        wifi_prov_mgr_deinit();
        s_prov_mgr_inited = false;
    }

    wifi_prov_mgr_config_t cfg = {
        .scheme = wifi_prov_scheme_ble,
        /* ESP32-S3 is BLE-only; FREE_BLE releases BLE controller+host memory on deinit */
        .scheme_event_handler = WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BLE,
    };
    esp_err_t err = wifi_prov_mgr_init(cfg);
    if (err != ESP_OK) {
        unlock_prov();
        ESP_LOGE(TAG, "wifi_prov_mgr_init failed: %s", esp_err_to_name(err));
        return ORB_NET_ERR_IO;
    }
    s_prov_mgr_inited = true;

    if (force_reset) {
        wifi_prov_mgr_reset_provisioning();
    }

    bool provisioned = false;
    wifi_prov_mgr_is_provisioned(&provisioned);
    if (provisioned && !force_reset) {
        wifi_prov_mgr_deinit();
        s_prov_mgr_inited = false;
        release_ble_memory_once("already_provisioned");
        unlock_prov();
        esp_wifi_start();
        return ORB_NET_OK;
    }

    /* BLE provisioning primary path: Wi-Fi credentials only (compatible with stock
     * Espressif ESP BLE Provisioning App). Legacy custom endpoint "orb-config" is kept
     * registered strictly as a secondary fallback for esp_prov.py CLI development. */
#ifndef ORB_NET_DISABLE_LEGACY_BLE_KEY_EP
    wifi_prov_mgr_endpoint_create(ORB_CUSTOM_EP);
#endif

    err = wifi_prov_mgr_start_provisioning(
        WIFI_PROV_SECURITY_1,
        (const void *)s_prov.pop,
        s_prov.device_name,
        NULL
    );
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_prov_mgr_start_provisioning failed: %s", esp_err_to_name(err));
        wifi_prov_mgr_deinit();
        s_prov_mgr_inited = false;
        unlock_prov();
        return ORB_NET_ERR_IO;
    }

#ifndef ORB_NET_DISABLE_LEGACY_BLE_KEY_EP
    wifi_prov_mgr_endpoint_register(ORB_CUSTOM_EP, prov_custom_api_key_handler, NULL);
#endif
    unlock_prov();

    lock_state();
    s_prov.active = true;
    s_status.state = ORB_WIFI_PROVISIONING;
    unlock_state();
    ESP_LOGI(TAG, "BLE Provisioning started: %s", s_prov.qr_payload);
    emit_status();
    return ORB_NET_OK;
}

void orb_net_stop_provisioning(void)
{
    lock_prov();
    if (s_prov_mgr_inited) {
        wifi_prov_mgr_stop_provisioning();
        wifi_prov_mgr_deinit();
        s_prov_mgr_inited = false;
        release_ble_memory_once("prov_stop");
    }
    unlock_prov();
    lock_state();
    s_prov.active = false;
    unlock_state();
}

bool orb_net_sntp_sync(uint32_t timeout_ms)
{
    if (time(NULL) >= 1735689600) {
        lock_state();
        s_status.sntp_synced = true;
        unlock_state();
        return true;
    }
    ensure_sntp_started();
    uint64_t deadline = orb_net_now_ms() + (timeout_ms ? timeout_ms : 10000);
    while (orb_net_now_ms() < deadline) {
        if (time(NULL) >= 1735689600) {
            lock_state();
            s_status.sntp_synced = true;
            unlock_state();
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return time(NULL) >= 1735689600;
}

void orb_net_set_status_cb(orb_net_status_cb_t cb, void *user_data)
{
    lock_state();
    s_status_cb = cb;
    s_status_cb_ud = user_data;
    unlock_state();
}

bool orb_net_get_wifi_diag(int *out_rssi, int *out_ps_mode)
{
    int rssi = -127;
    int ps_mode = -1;
    wifi_ap_record_t *ap = (wifi_ap_record_t *)orb_net_calloc(1, sizeof(wifi_ap_record_t));
    if (ap) {
        if (esp_wifi_sta_get_ap_info(ap) == ESP_OK) {
            rssi = (int)ap->rssi;
        }
        orb_net_free(ap);
    }
    wifi_ps_type_t ps = WIFI_PS_NONE;
    if (esp_wifi_get_ps(&ps) == ESP_OK) {
        ps_mode = (int)ps;
    }
    if (out_rssi) *out_rssi = rssi;
    if (out_ps_mode) *out_ps_mode = ps_mode;
    return (ps_mode >= 0);
}

bool orb_net_is_realtime_ps_active(void)
{
    lock_state();
    bool active = (s_rt_ps_refs > 0);
    unlock_state();
    return active;
}

void orb_net_set_realtime_ps(bool enable)
{
    int prev = 0, next = 0;
    lock_state();
    prev = s_rt_ps_refs;
    if (enable) {
        s_rt_ps_refs++;
    } else if (s_rt_ps_refs > 0) {
        s_rt_ps_refs--;
    }
    next = s_rt_ps_refs;
    unlock_state();

    if (prev == 0 && next > 0) {
        esp_err_t err = esp_wifi_set_ps(WIFI_PS_NONE);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Wi-Fi PS -> NONE (realtime voice session active)");
        } else if (err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
            ESP_LOGW(TAG, "esp_wifi_set_ps(NONE) failed: %s", esp_err_to_name(err));
        }
    } else if (prev > 0 && next == 0) {
        esp_err_t err = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Wi-Fi PS -> MIN_MODEM (realtime voice session ended)");
        } else if (err != ESP_ERR_WIFI_NOT_INIT && err != ESP_ERR_WIFI_NOT_STARTED) {
            ESP_LOGW(TAG, "esp_wifi_set_ps(MIN_MODEM) failed: %s", esp_err_to_name(err));
        }
    }
}
