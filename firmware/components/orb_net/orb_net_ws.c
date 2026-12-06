#include "orb_platform_net.h"

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "orb_net_ws";

#define ORB_WS_DEFAULT_RX_BUF       (64U * 1024U)
#define ORB_WS_TX_MAX_ITEMS         48U
#define ORB_WS_TX_BIN_MAX_ITEMS     32U  /* Reserve 16 slots exclusively for TEXT control frames */
#define ORB_WS_TX_MAX_BYTES         (96U * 1024U)
#define ORB_WS_TX_SEND_TIMEOUT_MS   2000U
#define ORB_WS_TX_CLOSE_TIMEOUT_MS  1000U
#define ORB_WS_TX_TASK_STACK        5120U /* Internal SRAM: send errors may dispatch callbacks */
#define ORB_WS_TX_TASK_PRIO         5
#define ORB_WS_TX_TASK_CORE         0

typedef struct orb_ws_tx_node {
    struct orb_ws_tx_node *next;
    uint8_t               *data;
    size_t                 len;
    bool                   binary;
} orb_ws_tx_node_t;

struct orb_ws {
    esp_websocket_client_handle_t client;

    /* Strict lock hierarchy: q_mu is ALWAYS a leaf lock and is NEVER held
     * across esp_websocket_client_* calls. RX callbacks only enqueue into q_mu;
     * the dedicated tx_task pops under q_mu, unlocks q_mu, then calls
     * esp_websocket_client_send_* (eliminating client->lock <-> tx_mu inversion). */
    SemaphoreHandle_t q_mu;
    SemaphoreHandle_t tx_sem;
    SemaphoreHandle_t tx_done;
    TaskHandle_t      tx_task;

    orb_ws_event_cb_t on_event;
    void             *user_data;

    bool     connected;
    bool     closed;
    bool     closed_notified;
    bool     destroying;
    bool     close_req;
    uint16_t req_close_code;
    char     req_close_reason[128];
    char     tx_close_reason[128];

    uint16_t last_close_code;
    char     last_close_reason[128];
    char     notify_close_reason[128];

    /* Bounded FIFO TX queue (protected by q_mu) */
    orb_ws_tx_node_t *tx_head;
    orb_ws_tx_node_t *tx_tail;
    size_t            tx_count;
    size_t            tx_bin_count;
    size_t            tx_bytes;

    /* PSRAM frame reassembly buffer (accessed only on WS RX event handler) */
    uint8_t *rx_buf;
    size_t   rx_cap;
    size_t   rx_len;
    uint8_t  rx_opcode;
};

static void ws_flush_tx_queue_locked(orb_ws_t *ws)
{
    orb_ws_tx_node_t *n = ws->tx_head;
    ws->tx_head = NULL;
    ws->tx_tail = NULL;
    ws->tx_count = 0;
    ws->tx_bin_count = 0;
    ws->tx_bytes = 0;
    while (n) {
        orb_ws_tx_node_t *next = n->next;
        orb_net_free(n->data);
        orb_net_free(n);
        n = next;
    }
}

static void ws_tx_task_fn(void *arg)
{
    orb_ws_t *ws = (orb_ws_t *)arg;

    while (true) {
        xSemaphoreTake(ws->tx_sem, pdMS_TO_TICKS(100));

        while (true) {
            orb_ws_tx_node_t *node = NULL;
            bool do_close = false;
            bool do_exit = false;
            uint16_t close_code = 1000;

            xSemaphoreTake(ws->q_mu, portMAX_DELAY);
            if (ws->destroying) {
                ws_flush_tx_queue_locked(ws);
                do_exit = true;
            } else if (ws->closed) {
                ws_flush_tx_queue_locked(ws);
            } else if (ws->tx_head) {
                node = ws->tx_head;
                ws->tx_head = node->next;
                if (!ws->tx_head) ws->tx_tail = NULL;
                if (ws->tx_count > 0) ws->tx_count--;
                if (node->binary && ws->tx_bin_count > 0) ws->tx_bin_count--;
                if (ws->tx_bytes >= node->len) ws->tx_bytes -= node->len;
                else ws->tx_bytes = 0;
            } else if (ws->close_req) {
                do_close = true;
                ws->close_req = false;
                close_code = ws->req_close_code ? ws->req_close_code : 1000;
                snprintf(ws->tx_close_reason, sizeof(ws->tx_close_reason), "%s", ws->req_close_reason);
            }
            esp_websocket_client_handle_t client = ws->client;
            bool conn = ws->connected && !ws->closed && !ws->destroying;
            xSemaphoreGive(ws->q_mu);

            if (do_exit) {
                goto exit_task;
            }

            if (node) {
                if (client && conn && esp_websocket_client_is_connected(client)) {
                    int r;
                    if (node->binary) {
                        r = esp_websocket_client_send_bin(
                            client, (const char *)node->data, (int)node->len,
                            pdMS_TO_TICKS(ORB_WS_TX_SEND_TIMEOUT_MS));
                    } else {
                        r = esp_websocket_client_send_text(
                            client, (const char *)node->data, (int)node->len,
                            pdMS_TO_TICKS(ORB_WS_TX_SEND_TIMEOUT_MS));
                    }
                    if (r < 0) {
                        ESP_LOGW(TAG, "WS TX %s (%u B) failed (r=%d)",
                                 node->binary ? "bin" : "text",
                                 (unsigned)node->len, r);
                    }
                }
                orb_net_free(node->data);
                orb_net_free(node);
                continue;
            }

            if (do_close) {
                if (client && esp_websocket_client_is_connected(client)) {
                    esp_websocket_client_close_with_code(
                        client,
                        (int)close_code,
                        ws->tx_close_reason,
                        (int)strlen(ws->tx_close_reason),
                        pdMS_TO_TICKS(ORB_WS_TX_CLOSE_TIMEOUT_MS));
                }
                continue;
            }

            break;
        }
    }

exit_task:
    if (ws->tx_done) {
        xSemaphoreGive(ws->tx_done);
    }
    vTaskDelete(NULL);
}

static void ws_event_handler(void *handler_args, esp_event_base_t base,
                             int32_t event_id, void *event_data)
{
    (void)base;
    orb_ws_t *ws = (orb_ws_t *)handler_args;
    const esp_websocket_event_data_t *data = (const esp_websocket_event_data_t *)event_data;
    if (!ws) return;

    switch (event_id) {
        case WEBSOCKET_EVENT_CONNECTED: {
            xSemaphoreTake(ws->q_mu, portMAX_DELAY);
            bool destroying = ws->destroying;
            if (!destroying) {
                ws->connected = true;
                ws->closed = false;
                ws->closed_notified = false;
            }
            xSemaphoreGive(ws->q_mu);

            ws->rx_len = 0;
            ws->rx_opcode = 0;
            if (!destroying && ws->on_event) {
                orb_ws_event_t ev = {.type = ORB_WS_EVT_CONNECTED};
                ws->on_event(ws, &ev, ws->user_data);
            }
            break;
        }

        case WEBSOCKET_EVENT_DATA: {
            if (!data) break;
            uint8_t op = data->op_code & 0x0F;

            /* RFC 6455 Close frame: extract 2-byte big-endian close code + reason */
            if (op == 0x08) {
                if (data->data_ptr && data->data_len >= 2) {
                    const uint8_t *b = (const uint8_t *)data->data_ptr;
                    uint16_t code = (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
                    size_t rlen = (size_t)data->data_len - 2;
                    xSemaphoreTake(ws->q_mu, portMAX_DELAY);
                    ws->last_close_code = code;
                    if (rlen >= sizeof(ws->last_close_reason)) rlen = sizeof(ws->last_close_reason) - 1;
                    memcpy(ws->last_close_reason, b + 2, rlen);
                    ws->last_close_reason[rlen] = '\0';
                    xSemaphoreGive(ws->q_mu);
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
                xSemaphoreTake(ws->q_mu, portMAX_DELAY);
                bool drop = ws->destroying || ws->closed;
                xSemaphoreGive(ws->q_mu);
                if (!drop && ws->on_event) {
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

        case WEBSOCKET_EVENT_ERROR: {
            xSemaphoreTake(ws->q_mu, portMAX_DELAY);
            bool drop = ws->destroying;
            xSemaphoreGive(ws->q_mu);
            if (!drop && ws->on_event) {
                orb_ws_event_t ev = {
                    .type = ORB_WS_EVT_ERROR,
                    .err_code = ORB_NET_ERR_IO,
                    .err_msg = "esp_websocket_client error",
                };
                ws->on_event(ws, &ev, ws->user_data);
            }
            break;
        }

        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
        case WEBSOCKET_EVENT_FINISH: {
            uint16_t code = 1006;
            bool should_notify = false;

            xSemaphoreTake(ws->q_mu, portMAX_DELAY);
            ws->connected = false;
            ws->closed = true;
            if (!ws->closed_notified && !ws->destroying) {
                ws->closed_notified = true;
                should_notify = true;
                if (ws->last_close_code != 0) {
                    code = ws->last_close_code;
                } else if (data && data->close_status_code > 0) {
                    code = (uint16_t)data->close_status_code;
                    ws->last_close_code = code;
                } else if (event_id == WEBSOCKET_EVENT_CLOSED) {
                    code = 1000;
                } else {
                    code = 1006;
                }
                snprintf(ws->notify_close_reason, sizeof(ws->notify_close_reason), "%s",
                         ws->last_close_reason);
            }
            xSemaphoreGive(ws->q_mu);

            if (ws->tx_sem) {
                xSemaphoreGive(ws->tx_sem);
            }

            if (should_notify && ws->on_event) {
                orb_ws_event_t ev = {
                    .type = ORB_WS_EVT_CLOSED,
                    .close_code = code,
                    .close_reason = ws->notify_close_reason,
                };
                ws->on_event(ws, &ev, ws->user_data);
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

    ws->q_mu    = xSemaphoreCreateMutex();
    ws->tx_sem  = xSemaphoreCreateBinary();
    ws->tx_done = xSemaphoreCreateBinary();
    ws->on_event = cfg->on_event;
    ws->user_data = cfg->user_data;
    ws->rx_cap = cfg->rx_buf_size ? cfg->rx_buf_size : ORB_WS_DEFAULT_RX_BUF;
    ws->rx_buf = (uint8_t *)orb_net_malloc(ws->rx_cap);
    if (!ws->q_mu || !ws->tx_sem || !ws->tx_done || !ws->rx_buf) {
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

    BaseType_t tok = xTaskCreatePinnedToCore(
        ws_tx_task_fn, "orb_ws_tx",
        ORB_WS_TX_TASK_STACK, ws,
        ORB_WS_TX_TASK_PRIO, &ws->tx_task,
        ORB_WS_TX_TASK_CORE
    );
    if (tok != pdPASS) {
        ws->tx_task = NULL;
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

static int ws_enqueue_tx(orb_ws_t *ws, const uint8_t *data, size_t len, bool binary)
{
    if (!ws || !ws->client || !ws->q_mu || (!data && len > 0)) return ORB_NET_ERR_INVALID;

    orb_ws_tx_node_t *node = (orb_ws_tx_node_t *)orb_net_calloc(1, sizeof(orb_ws_tx_node_t));
    if (!node) return ORB_NET_ERR_NOMEM;

    if (len > 0) {
        node->data = (uint8_t *)orb_net_malloc(len);
        if (!node->data) {
            orb_net_free(node);
            return ORB_NET_ERR_NOMEM;
        }
        memcpy(node->data, data, len);
    }
    node->len = len;
    node->binary = binary;

    int rc = ORB_NET_OK;
    xSemaphoreTake(ws->q_mu, portMAX_DELAY);
    if (!ws->connected || ws->closed || ws->destroying || ws->close_req) {
        rc = ORB_NET_ERR_CLOSED;
    } else if (ws->tx_count >= ORB_WS_TX_MAX_ITEMS ||
               (binary && ws->tx_bin_count >= ORB_WS_TX_BIN_MAX_ITEMS) ||
               (ws->tx_bytes + len > ORB_WS_TX_MAX_BYTES && binary)) {
        rc = ORB_NET_ERR_TIMEOUT;
    } else {
        if (ws->tx_tail) {
            ws->tx_tail->next = node;
        } else {
            ws->tx_head = node;
        }
        ws->tx_tail = node;
        ws->tx_count++;
        if (binary) ws->tx_bin_count++;
        ws->tx_bytes += len;
    }
    xSemaphoreGive(ws->q_mu);

    if (rc != ORB_NET_OK) {
        orb_net_free(node->data);
        orb_net_free(node);
        return rc;
    }

    if (ws->tx_sem) {
        xSemaphoreGive(ws->tx_sem);
    }
    return ORB_NET_OK;
}

int orb_ws_send_text(orb_ws_t *ws, const char *text, size_t len)
{
    if (!text) return ORB_NET_ERR_INVALID;
    return ws_enqueue_tx(ws, (const uint8_t *)text, len, false);
}

int orb_ws_send_binary(orb_ws_t *ws, const uint8_t *data, size_t len)
{
    if (!data && len > 0) return ORB_NET_ERR_INVALID;
    return ws_enqueue_tx(ws, data, len, true);
}

int orb_ws_close(orb_ws_t *ws, uint16_t close_code, const char *reason)
{
    if (!ws || !ws->client || !ws->q_mu) return ORB_NET_ERR_INVALID;

    xSemaphoreTake(ws->q_mu, portMAX_DELAY);
    if (ws->closed || ws->destroying) {
        xSemaphoreGive(ws->q_mu);
        return ORB_NET_ERR_CLOSED;
    }
    uint16_t code = close_code ? close_code : 1000;
    ws->close_req = true;
    ws->req_close_code = code;
    snprintf(ws->req_close_reason, sizeof(ws->req_close_reason), "%s", reason ? reason : "");
    ws->last_close_code = code;
    snprintf(ws->last_close_reason, sizeof(ws->last_close_reason), "%s", reason ? reason : "");
    xSemaphoreGive(ws->q_mu);

    if (ws->tx_sem) {
        xSemaphoreGive(ws->tx_sem);
    }
    return ORB_NET_OK;
}

void orb_ws_destroy(orb_ws_t *ws)
{
    if (!ws) return;

    if (ws->q_mu) {
        xSemaphoreTake(ws->q_mu, portMAX_DELAY);
        ws->destroying = true;
        ws->closed = true;
        ws->connected = false;
        xSemaphoreGive(ws->q_mu);
    }
    if (ws->tx_sem) {
        xSemaphoreGive(ws->tx_sem);
    }
    if (ws->tx_task) {
        if (ws->tx_done) {
            xSemaphoreTake(ws->tx_done, portMAX_DELAY);
        }
        ws->tx_task = NULL;
    }

    if (ws->client) {
        esp_websocket_client_stop(ws->client);
        esp_websocket_client_destroy(ws->client);
        ws->client = NULL;
    }

    if (ws->q_mu) {
        xSemaphoreTake(ws->q_mu, portMAX_DELAY);
        ws_flush_tx_queue_locked(ws);
        xSemaphoreGive(ws->q_mu);
        vSemaphoreDelete(ws->q_mu);
        ws->q_mu = NULL;
    }
    if (ws->tx_sem) {
        vSemaphoreDelete(ws->tx_sem);
        ws->tx_sem = NULL;
    }
    if (ws->tx_done) {
        vSemaphoreDelete(ws->tx_done);
        ws->tx_done = NULL;
    }
    orb_net_free(ws->rx_buf);
    orb_net_free(ws);
}

bool orb_ws_is_connected(const orb_ws_t *ws)
{
    if (!ws || !ws->client || !ws->q_mu) return false;
    xSemaphoreTake(ws->q_mu, portMAX_DELAY);
    bool conn = ws->connected && !ws->closed && !ws->destroying;
    xSemaphoreGive(ws->q_mu);
    return conn && esp_websocket_client_is_connected(ws->client);
}

uint16_t orb_ws_last_close_code(const orb_ws_t *ws)
{
    if (!ws || !ws->q_mu) return 0;
    xSemaphoreTake(ws->q_mu, portMAX_DELAY);
    uint16_t code = ws->last_close_code;
    xSemaphoreGive(ws->q_mu);
    return code;
}
