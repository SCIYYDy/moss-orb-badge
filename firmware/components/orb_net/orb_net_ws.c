#include "orb_platform_net.h"

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "orb_net_ws";
#define ORB_WS_DEFAULT_RX_BUF (64 * 1024)

struct orb_ws {
    esp_websocket_client_handle_t client;
    SemaphoreHandle_t             tx_mu;

    orb_ws_event_cb_t on_event;
    void             *user_data;

    bool     connected;
    uint16_t last_close_code;
    char     last_close_reason[128];

    /* PSRAM frame reassembly buffer */
    uint8_t *rx_buf;
    size_t   rx_cap;
    size_t   rx_len;
    uint8_t  rx_opcode;
};

static void ws_event_handler(void *handler_args, esp_event_base_t base,
                             int32_t event_id, void *event_data)
{
    (void)base;
    orb_ws_t *ws = (orb_ws_t *)handler_args;
    const esp_websocket_event_data_t *data = (const esp_websocket_event_data_t *)event_data;
    if (!ws) return;

    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED:
            ws->connected = true;
            ws->rx_len = 0;
            if (ws->on_event) {
                orb_ws_event_t ev = {.type = ORB_WS_EVT_CONNECTED};
                ws->on_event(ws, &ev, ws->user_data);
            }
            break;

        case WEBSOCKET_EVENT_DATA: {
            if (!data) break;
            uint8_t op = data->op_code & 0x0F;

            /* RFC 6455 Close frame: extract 2-byte big-endian close code + reason */
            if (op == 0x08) {
                if (data->data_ptr && data->data_len >= 2) {
                    const uint8_t *b = (const uint8_t *)data->data_ptr;
                    ws->last_close_code = (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
                    size_t rlen = (size_t)data->data_len - 2;
                    if (rlen >= sizeof(ws->last_close_reason)) rlen = sizeof(ws->last_close_reason) - 1;
                    memcpy(ws->last_close_reason, b + 2, rlen);
                    ws->last_close_reason[rlen] = '\0';
                }
                break;
            }
            /* Ignore ping/pong control frames */
            if (op == 0x09 || op == 0x0A) break;

            if (op == 0x01 || op == 0x02) {
                if (data->payload_offset == 0) {
                    ws->rx_opcode = op;
                    ws->rx_len = 0;
                }
            }
            if (ws->rx_opcode != 0x01 && ws->rx_opcode != 0x02) break;

            if (data->data_ptr && data->data_len > 0) {
                size_t need = (size_t)data->payload_offset + (size_t)data->data_len + 1;
                if (need > ws->rx_cap) {
                    size_t new_cap = ws->rx_cap ? ws->rx_cap * 2 : ORB_WS_DEFAULT_RX_BUF;
                    while (new_cap < need) new_cap *= 2;
                    uint8_t *nb = (uint8_t *)orb_net_realloc(ws->rx_buf, new_cap);
                    if (!nb) {
                        ESP_LOGE(TAG, "RX reassembly OOM (%u bytes)", (unsigned)need);
                        ws->rx_len = 0;
                        break;
                    }
                    ws->rx_buf = nb;
                    ws->rx_cap = new_cap;
                }
                memcpy(ws->rx_buf + data->payload_offset, data->data_ptr, (size_t)data->data_len);
                size_t end_off = (size_t)data->payload_offset + (size_t)data->data_len;
                if (end_off > ws->rx_len) ws->rx_len = end_off;
            }

            if (data->fin && (size_t)(data->payload_offset + data->data_len) >= (size_t)data->payload_len) {
                if (ws->rx_buf) {
                    ws->rx_buf[ws->rx_len] = '\0';
                }
                if (ws->on_event) {
                    orb_ws_event_t ev = {
                        .type = (ws->rx_opcode == 0x02) ? ORB_WS_EVT_BINARY : ORB_WS_EVT_TEXT,
                        .data = ws->rx_buf,
                        .len = ws->rx_len,
                    };
                    ws->on_event(ws, &ev, ws->user_data);
                }
                ws->rx_len = 0;
                ws->rx_opcode = 0;
            }
            break;
        }

        case WEBSOCKET_EVENT_ERROR:
            if (ws->on_event) {
                orb_ws_event_t ev = {
                    .type = ORB_WS_EVT_ERROR,
                    .err_code = ORB_NET_ERR_IO,
                    .err_msg = "esp_websocket_client error",
                };
                ws->on_event(ws, &ev, ws->user_data);
            }
            break;

        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED: {
            bool was_conn = ws->connected;
            ws->connected = false;
            if (was_conn || event_id == WEBSOCKET_EVENT_CLOSED) {
                if (ws->on_event) {
                    orb_ws_event_t ev = {
                        .type = ORB_WS_EVT_CLOSED,
                        .close_code = ws->last_close_code ? ws->last_close_code : 1006,
                        .close_reason = ws->last_close_reason,
                    };
                    ws->on_event(ws, &ev, ws->user_data);
                }
            }
            break;
        }

        default:
            break;
    }
}

orb_ws_t *orb_ws_connect(const orb_ws_config_t *cfg)
{
    if (!cfg || !cfg->url) return NULL;

    if (strncmp(cfg->url, "wss://", 6) == 0) {
        orb_net_sntp_sync(cfg->connect_timeout_ms ? cfg->connect_timeout_ms : 10000);
    }

    orb_ws_t *ws = (orb_ws_t *)orb_net_calloc(1, sizeof(orb_ws_t));
    if (!ws) return NULL;

    ws->tx_mu = xSemaphoreCreateMutex();
    ws->on_event = cfg->on_event;
    ws->user_data = cfg->user_data;
    ws->rx_cap = cfg->rx_buf_size ? cfg->rx_buf_size : ORB_WS_DEFAULT_RX_BUF;
    ws->rx_buf = (uint8_t *)orb_net_malloc(ws->rx_cap);
    if (!ws->tx_mu || !ws->rx_buf) {
        orb_ws_destroy(ws);
        return NULL;
    }

    /* Format custom headers as "Key: Value\r\n" */
    char *hdr_block = NULL;
    if (cfg->headers && cfg->header_count > 0) {
        size_t total = 1;
        for (size_t i = 0; i < cfg->header_count; i++) {
            if (cfg->headers[i].name && cfg->headers[i].value) {
                total += strlen(cfg->headers[i].name) + strlen(cfg->headers[i].value) + 4;
            }
        }
        hdr_block = (char *)orb_net_malloc(total);
        if (hdr_block) {
            char *p = hdr_block;
            for (size_t i = 0; i < cfg->header_count; i++) {
                if (cfg->headers[i].name && cfg->headers[i].value) {
                    p += sprintf(p, "%s: %s\r\n", cfg->headers[i].name, cfg->headers[i].value);
                }
            }
            *p = '\0';
        }
    }

    esp_websocket_client_config_t wcfg = {
        .uri = cfg->url,
        .headers = hdr_block,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .network_timeout_ms = (int)(cfg->connect_timeout_ms ? cfg->connect_timeout_ms : 10000),
        .buffer_size = 4096,
        .task_stack = 6144,
        .disable_auto_reconnect = true, /* Reconnect backoff managed by svc_live */
    };

    ws->client = esp_websocket_client_init(&wcfg);
    if (hdr_block) {
        memset(hdr_block, 0, strlen(hdr_block));
        orb_net_free(hdr_block);
    }
    if (!ws->client) {
        orb_ws_destroy(ws);
        return NULL;
    }

    esp_websocket_register_events(ws->client, WEBSOCKET_EVENT_ANY, ws_event_handler, ws);
    if (esp_websocket_client_start(ws->client) != ESP_OK) {
        orb_ws_destroy(ws);
        return NULL;
    }
    return ws;
}

int orb_ws_send_text(orb_ws_t *ws, const char *text, size_t len)
{
    if (!ws || !ws->client || !text) return ORB_NET_ERR_INVALID;
    if (!esp_websocket_client_is_connected(ws->client)) return ORB_NET_ERR_CLOSED;
    xSemaphoreTake(ws->tx_mu, portMAX_DELAY);
    int r = esp_websocket_client_send_text(ws->client, text, (int)len, pdMS_TO_TICKS(5000));
    xSemaphoreGive(ws->tx_mu);
    return (r >= 0) ? ORB_NET_OK : ORB_NET_ERR_IO;
}

int orb_ws_send_binary(orb_ws_t *ws, const uint8_t *data, size_t len)
{
    if (!ws || !ws->client || !data) return ORB_NET_ERR_INVALID;
    if (!esp_websocket_client_is_connected(ws->client)) return ORB_NET_ERR_CLOSED;
    xSemaphoreTake(ws->tx_mu, portMAX_DELAY);
    int r = esp_websocket_client_send_bin(ws->client, (const char *)data, (int)len, pdMS_TO_TICKS(5000));
    xSemaphoreGive(ws->tx_mu);
    return (r >= 0) ? ORB_NET_OK : ORB_NET_ERR_IO;
}

int orb_ws_close(orb_ws_t *ws, uint16_t close_code, const char *reason)
{
    if (!ws || !ws->client) return ORB_NET_ERR_INVALID;
    ws->last_close_code = close_code ? close_code : 1000;
    snprintf(ws->last_close_reason, sizeof(ws->last_close_reason), "%s", reason ? reason : "");
    esp_websocket_client_close_with_code(
        ws->client,
        (int)ws->last_close_code,
        ws->last_close_reason,
        (int)strlen(ws->last_close_reason),
        pdMS_TO_TICKS(3000)
    );
    return ORB_NET_OK;
}

void orb_ws_destroy(orb_ws_t *ws)
{
    if (!ws) return;
    if (ws->client) {
        esp_websocket_client_stop(ws->client);
        esp_websocket_client_destroy(ws->client);
        ws->client = NULL;
    }
    if (ws->tx_mu) {
        vSemaphoreDelete(ws->tx_mu);
        ws->tx_mu = NULL;
    }
    orb_net_free(ws->rx_buf);
    orb_net_free(ws);
}

bool orb_ws_is_connected(const orb_ws_t *ws)
{
    return ws && ws->client && ws->connected && esp_websocket_client_is_connected(ws->client);
}

uint16_t orb_ws_last_close_code(const orb_ws_t *ws)
{
    return ws ? ws->last_close_code : 0;
}
