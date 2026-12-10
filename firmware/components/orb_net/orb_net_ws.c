#ifdef ORB_NET_WS_HOST_TEST
#include "orb_net_ws_host_test.h"
#else
#include "orb_platform_net.h"

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "orb_net_ws";

#define ORB_WS_DEFAULT_RX_BUF        (64U * 1024U)
#define ORB_WS_TX_MAX_ITEMS          96U
#define ORB_WS_TX_CTRL_RESERVE_ITEMS 16U
#define ORB_WS_TX_AUDIO_MAX_ITEMS    (ORB_WS_TX_MAX_ITEMS - ORB_WS_TX_CTRL_RESERVE_ITEMS) /* 80 (~3.2 s @ 40 ms) */
#define ORB_WS_TX_MAX_BYTES          (160U * 1024U)
#define ORB_WS_TX_CTRL_RESERVE_BYTES (24U * 1024U)
#define ORB_WS_TX_AUDIO_MAX_BYTES    (ORB_WS_TX_MAX_BYTES - ORB_WS_TX_CTRL_RESERVE_BYTES) /* 136 KiB PSRAM */
#define ORB_WS_TX_SEND_TIMEOUT_MS    2000U
/* Give SDK close handshake (>= 1s poll_read + close wait) clean headroom before forced stop */
#define ORB_WS_TX_CLOSE_TIMEOUT_MS   2000U
#define ORB_WS_TX_TASK_STACK        5120U /* Internal SRAM: send errors may dispatch callbacks */
#define ORB_WS_TX_TASK_PRIO          6
#define ORB_WS_TX_TASK_CORE          0

typedef struct orb_ws_tx_node {
    struct orb_ws_tx_node *next;
    uint8_t               *data;
    size_t                 len;
    bool                   binary;
    orb_ws_tx_class_t      tx_class;
} orb_ws_tx_node_t;

struct orb_ws {
    esp_websocket_client_handle_t client;

    /* Strict lock hierarchy: q_mu is ALWAYS a leaf lock and is NEVER held
     * across esp_websocket_client_* calls or user callbacks. RX callbacks only
     * enqueue into q_mu; the dedicated tx_task pops under q_mu, unlocks q_mu,
     * then calls esp_websocket_client_send_* (eliminating client->lock <-> tx_mu
     * inversion). */
    SemaphoreHandle_t q_mu;
    SemaphoreHandle_t tx_sem;
    SemaphoreHandle_t tx_done;
    TaskHandle_t      tx_task;

    orb_ws_event_cb_t     on_event;
    orb_ws_tx_result_cb_t on_tx_result;
    void                 *user_data;

    bool     connected;
    bool     closing;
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

    /* Bounded FIFO TX queue (protected by q_mu) with reserved CONTROL quota */
    orb_ws_tx_node_t *tx_head;
    orb_ws_tx_node_t *tx_tail;
    size_t            tx_count;
    size_t            tx_audio_count;
    size_t            tx_bytes;
    size_t            tx_audio_bytes;
    orb_ws_tx_stats_t tx_stats;

    /* PSRAM frame reassembly buffer (accessed only on WS RX event handler) */
    uint8_t *rx_buf;
    size_t   rx_cap;
    size_t   rx_len;
    size_t   rx_frame_base;
    uint8_t  rx_opcode;
};

static orb_ws_tx_node_t *ws_detach_tx_queue_locked(orb_ws_t *ws)
{
    orb_ws_tx_node_t *head = ws->tx_head;
    ws->tx_head = NULL;
    ws->tx_tail = NULL;
    ws->tx_count = 0;
    ws->tx_audio_count = 0;
    ws->tx_bytes = 0;
    ws->tx_audio_bytes = 0;
    for (orb_ws_tx_node_t *n = head; n != NULL; n = n->next) {
        ws->tx_stats.dropped_on_close++;
    }
    return head;
}

static void ws_free_detached_nodes(orb_ws_t *ws, orb_ws_tx_node_t *head,
                                   orb_ws_tx_result_cb_t tx_cb, void *ud)
{
    while (head) {
        orb_ws_tx_node_t *next = head->next;
        if (tx_cb) {
            bool skip = false;
            if (ws && ws->q_mu) {
                xSemaphoreTake(ws->q_mu, portMAX_DELAY);
                skip = ws->destroying;
                xSemaphoreGive(ws->q_mu);
            }
            if (!skip) {
                orb_ws_tx_result_t res;
                res.tx_class = head->tx_class;
                res.binary = head->binary;
                res.len = head->len;
                res.outcome = ORB_WS_TX_OUTCOME_DROPPED;
                res.err_code = ORB_NET_ERR_CLOSED;
                tx_cb(ws, &res, ud);
            }
        }
        orb_net_free(head->data);
        orb_net_free(head);
        head = next;
    }
}

static void ws_finalize_closed_on_tx(orb_ws_t *ws, uint16_t fallback_code,
                                     const char *fallback_reason)
{
    orb_ws_tx_node_t *dropped = NULL;
    orb_ws_tx_result_cb_t drop_cb = NULL;
    void *drop_ud = NULL;
    orb_ws_event_cb_t ev_cb = NULL;
    void *ev_ud = NULL;
    bool should_notify = false;
    uint16_t code = fallback_code ? fallback_code : 1006;

    xSemaphoreTake(ws->q_mu, portMAX_DELAY);
    ws->connected = false;
    ws->closing = false;
    ws->closed = true;
    ws->close_req = false;
    dropped = ws_detach_tx_queue_locked(ws);
    if (!ws->destroying) {
        drop_cb = ws->on_tx_result;
        drop_ud = ws->user_data;
        if (!ws->closed_notified) {
            ws->closed_notified = true;
            should_notify = true;
            if (ws->last_close_code != 0) {
                code = ws->last_close_code;
                snprintf(ws->notify_close_reason, sizeof(ws->notify_close_reason), "%s",
                         ws->last_close_reason);
            } else {
                ws->last_close_code = code;
                snprintf(ws->notify_close_reason, sizeof(ws->notify_close_reason), "%s",
                         fallback_reason ? fallback_reason : "");
            }
            ev_cb = ws->on_event;
            ev_ud = ws->user_data;
        }
    }
    xSemaphoreGive(ws->q_mu);

    if (dropped) {
        ws_free_detached_nodes(ws, dropped, drop_cb, drop_ud);
    }
    if (should_notify && ev_cb) {
        orb_ws_event_t ev = {
            .type = ORB_WS_EVT_CLOSED,
            .close_code = code,
            .close_reason = ws->notify_close_reason,
        };
        ev_cb(ws, &ev, ev_ud);
    }
}

static void ws_report_node_result(orb_ws_t *ws, const orb_ws_tx_node_t *node,
                                  orb_ws_tx_outcome_t outcome, int err_code)
{
    orb_ws_tx_result_cb_t tx_cb = NULL;
    void *ud = NULL;

    xSemaphoreTake(ws->q_mu, portMAX_DELAY);
    if (outcome == ORB_WS_TX_OUTCOME_SENT) {
        if (node->tx_class == ORB_WS_TX_AUDIO) {
            ws->tx_stats.sent_audio++;
        } else {
            ws->tx_stats.sent_control++;
        }
    } else if (outcome == ORB_WS_TX_OUTCOME_FAILED) {
        if (node->tx_class == ORB_WS_TX_AUDIO) {
            ws->tx_stats.failed_audio++;
        } else {
            ws->tx_stats.failed_control++;
        }
    } else {
        ws->tx_stats.dropped_on_close++;
    }
    if (!ws->destroying) {
        tx_cb = ws->on_tx_result;
        ud = ws->user_data;
    }
    xSemaphoreGive(ws->q_mu);

    if (tx_cb) {
        orb_ws_tx_result_t res;
        res.tx_class = node->tx_class;
        res.binary = node->binary;
        res.len = node->len;
        res.outcome = outcome;
        res.err_code = err_code;
        tx_cb(ws, &res, ud);
    }
}

static void ws_tx_task_fn(void *arg)
{
    orb_ws_t *ws = (orb_ws_t *)arg;

    while (true) {
        xSemaphoreTake(ws->tx_sem, pdMS_TO_TICKS(100));

        while (true) {
            orb_ws_tx_node_t *node = NULL;
            orb_ws_tx_node_t *dropped = NULL;
            orb_ws_tx_result_cb_t drop_cb = NULL;
            void *drop_ud = NULL;
            bool do_close = false;
            bool do_exit = false;
            uint16_t close_code = 1000;

            xSemaphoreTake(ws->q_mu, portMAX_DELAY);
            if (ws->destroying) {
                dropped = ws_detach_tx_queue_locked(ws);
                do_exit = true;
            } else if (ws->closed) {
                dropped = ws_detach_tx_queue_locked(ws);
                ws->close_req = false;
                drop_cb = ws->on_tx_result;
                drop_ud = ws->user_data;
            } else if (ws->tx_head) {
                node = ws->tx_head;
                ws->tx_head = node->next;
                if (!ws->tx_head) ws->tx_tail = NULL;
                if (ws->tx_count > 0) ws->tx_count--;
                if (ws->tx_bytes >= node->len) ws->tx_bytes -= node->len;
                else ws->tx_bytes = 0;
                if (node->tx_class == ORB_WS_TX_AUDIO) {
                    if (ws->tx_audio_count > 0) ws->tx_audio_count--;
                    if (ws->tx_audio_bytes >= node->len) ws->tx_audio_bytes -= node->len;
                    else ws->tx_audio_bytes = 0;
                }
            } else if (ws->close_req) {
                do_close = true;
                ws->close_req = false;
                close_code = ws->req_close_code ? ws->req_close_code : 1000;
                snprintf(ws->tx_close_reason, sizeof(ws->tx_close_reason), "%s", ws->req_close_reason);
            }
            esp_websocket_client_handle_t client = ws->client;
            bool conn = ws->connected && !ws->closed && !ws->destroying;
            xSemaphoreGive(ws->q_mu);

            if (dropped) {
                ws_free_detached_nodes(ws, dropped, do_exit ? NULL : drop_cb, drop_ud);
            }

            if (do_exit) {
                goto exit_task;
            }

            if (node) {
                orb_ws_tx_outcome_t outcome = ORB_WS_TX_OUTCOME_DROPPED;
                int err_code = ORB_NET_ERR_CLOSED;

                if (client && conn && esp_websocket_client_is_connected(client)) {
                    uint64_t tx_t0 = orb_net_now_ms();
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
                    uint32_t tx_dur = (uint32_t)(orb_net_now_ms() - tx_t0);
                    xSemaphoreTake(ws->q_mu, portMAX_DELAY);
                    ws->tx_stats.total_tx_ms += tx_dur;
                    if (tx_dur > ws->tx_stats.max_tx_ms) {
                        ws->tx_stats.max_tx_ms = tx_dur;
                    }
                    xSemaphoreGive(ws->q_mu);
                    /* ESP-IDF esp_websocket_client.c:742-768 returns 0 (and aborts the
                     * connection) when esp_transport_ws_send_raw() writes 0 bytes for a
                     * positive-length frame; treat any return < 0 or short write < len
                     * as a wire-write failure. */
                    if (r < 0 || (size_t)r < node->len) {
                        outcome = ORB_WS_TX_OUTCOME_FAILED;
                        err_code = ORB_NET_ERR_IO;
                        ESP_LOGW(TAG, "WS TX %s/%s (%u B) failed (r=%d)",
                                 node->tx_class == ORB_WS_TX_AUDIO ? "audio" : "ctrl",
                                 node->binary ? "bin" : "text",
                                 (unsigned)node->len, r);
                    } else {
                        outcome = ORB_WS_TX_OUTCOME_SENT;
                        err_code = ORB_NET_OK;
                    }
                }
                ws_report_node_result(ws, node, outcome, err_code);
                orb_net_free(node->data);
                orb_net_free(node);
                continue;
            }

            if (do_close) {
                if (client) {
                    esp_err_t cerr = ESP_FAIL;
                    if (esp_websocket_client_is_connected(client)) {
                        cerr = esp_websocket_client_close_with_code(
                            client,
                            (int)close_code,
                            ws->tx_close_reason,
                            (int)strlen(ws->tx_close_reason),
                            pdMS_TO_TICKS(ORB_WS_TX_CLOSE_TIMEOUT_MS));
                        if (cerr != ESP_OK) {
                            ESP_LOGW(TAG, "WS close_with_code(%u) returned %d",
                                     (unsigned)close_code, (int)cerr);
                        }
                    }
                    if (cerr != ESP_OK) {
                        xSemaphoreTake(ws->q_mu, portMAX_DELAY);
                        bool destroying = ws->destroying;
                        xSemaphoreGive(ws->q_mu);
                        if (!destroying) {
                            (void)esp_websocket_client_stop(client);
                        }
                        ws_finalize_closed_on_tx(ws, 1006, ws->tx_close_reason);
                    } else {
                        ws_finalize_closed_on_tx(ws, close_code, ws->tx_close_reason);
                    }
                } else {
                    ws_finalize_closed_on_tx(ws, 1006, ws->tx_close_reason);
                }
                continue;
            }

            break;
        }
    }

exit_task: {
        SemaphoreHandle_t done = ws->tx_done;
        if (done) {
            xSemaphoreGive(done);
        }
        vTaskDelete(NULL);
    }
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
            bool skip = ws->destroying || ws->closing || ws->closed;
            if (!skip) {
                ws->connected = true;
                ws->closing = false;
                ws->closed = false;
                ws->closed_notified = false;
            }
            xSemaphoreGive(ws->q_mu);

            if (skip) {
                if (ws->tx_sem) {
                    xSemaphoreGive(ws->tx_sem);
                }
                break;
            }

            ws->rx_len = 0;
            ws->rx_frame_base = 0;
            ws->rx_opcode = 0;
            if (ws->on_event) {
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

            xSemaphoreTake(ws->q_mu, portMAX_DELAY);
            bool drop_early = ws->destroying || ws->closed;
            xSemaphoreGive(ws->q_mu);
            if (drop_early) break;

            if (op == 0x01 || op == 0x02) {
                if (data->payload_offset == 0) {
                    ws->rx_opcode = op;
                    ws->rx_len = 0;
                    ws->rx_frame_base = 0;
                }
            } else if (op == 0x00) {
                /* RFC 6455 continuation frame: payload_offset restarts at 0 per frame */
                if (data->payload_offset == 0) {
                    ws->rx_frame_base = ws->rx_len;
                }
            }
            if (ws->rx_opcode != 0x01 && ws->rx_opcode != 0x02) break;

            if (data->data_ptr && data->data_len > 0) {
                size_t write_off = ws->rx_frame_base + (size_t)data->payload_offset;
                size_t need = write_off + (size_t)data->data_len + 1;
                if (need > ws->rx_cap) {
                    size_t new_cap = ws->rx_cap ? ws->rx_cap * 2 : ORB_WS_DEFAULT_RX_BUF;
                    while (new_cap < need) new_cap *= 2;
                    uint8_t *nb = (uint8_t *)orb_net_realloc(ws->rx_buf, new_cap);
                    if (!nb) {
                        ESP_LOGE(TAG, "RX reassembly OOM (%u bytes)", (unsigned)need);
                        ws->rx_len = 0;
                        ws->rx_frame_base = 0;
                        break;
                    }
                    ws->rx_buf = nb;
                    ws->rx_cap = new_cap;
                }
                memcpy(ws->rx_buf + write_off, data->data_ptr, (size_t)data->data_len);
                size_t end_off = write_off + (size_t)data->data_len;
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
                ws->rx_frame_base = 0;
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
            ws->closing = false;
            ws->closed = true;
            if (!ws->closed_notified && !ws->destroying) {
                ws->closed_notified = true;
                should_notify = true;
                if (ws->last_close_code != 0) {
                    code = ws->last_close_code;
                    snprintf(ws->notify_close_reason, sizeof(ws->notify_close_reason), "%s",
                             ws->last_close_reason);
                } else if (data && data->close_status_code > 0) {
                    code = (uint16_t)data->close_status_code;
                    ws->last_close_code = code;
                    snprintf(ws->notify_close_reason, sizeof(ws->notify_close_reason), "%s",
                             ws->last_close_reason);
                } else if (event_id == WEBSOCKET_EVENT_CLOSED) {
                    code = ws->req_close_code ? ws->req_close_code : 1000;
                    ws->last_close_code = code;
                    snprintf(ws->notify_close_reason, sizeof(ws->notify_close_reason), "%s",
                             ws->req_close_reason);
                } else {
                    code = 1006;
                    ws->last_close_code = code;
                    snprintf(ws->notify_close_reason, sizeof(ws->notify_close_reason), "%s",
                             ws->last_close_reason);
                }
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

    ws->q_mu         = xSemaphoreCreateMutex();
    ws->tx_sem       = xSemaphoreCreateBinary();
    ws->tx_done      = xSemaphoreCreateBinary();
    ws->on_event     = cfg->on_event;
    ws->on_tx_result = cfg->on_tx_result;
    ws->user_data    = cfg->user_data;
    ws->rx_cap       = cfg->rx_buf_size ? cfg->rx_buf_size : ORB_WS_DEFAULT_RX_BUF;
    ws->rx_buf       = (uint8_t *)orb_net_malloc(ws->rx_cap);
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
            size_t rem = total;
            for (size_t i = 0; i < cfg->header_count; i++) {
                if (cfg->headers[i].name && cfg->headers[i].value) {
                    int n = snprintf(p, rem, "%s: %s\r\n", cfg->headers[i].name, cfg->headers[i].value);
                    if (n > 0 && (size_t)n < rem) {
                        p += n;
                        rem -= (size_t)n;
                    }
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
        .buffer_size = 16384, /* PSRAM-backed (SPIRAM_MALLOC_ALWAYSINTERNAL=0); fits 9600B-16KB frames in 1 read */
        .task_core_id_set = true,
        .task_core_id = 0,
        .task_prio = 7, /* Above LVGL (4) & orb_ws_tx (6) so downlink audio never starves */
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

static int ws_enqueue_tx(orb_ws_t *ws, const uint8_t *data, size_t len,
                         bool binary, orb_ws_tx_class_t tx_class)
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
    node->tx_class = tx_class;

    int rc = ORB_NET_OK;
    xSemaphoreTake(ws->q_mu, portMAX_DELAY);
    if (!ws->connected || ws->closed || ws->closing || ws->destroying || ws->close_req) {
        ws->tx_stats.rejected_closed++;
        rc = ORB_NET_ERR_CLOSED;
    } else if (tx_class == ORB_WS_TX_AUDIO) {
        if (ws->tx_count >= ORB_WS_TX_MAX_ITEMS ||
            ws->tx_audio_count >= ORB_WS_TX_AUDIO_MAX_ITEMS ||
            ws->tx_audio_bytes + len > ORB_WS_TX_AUDIO_MAX_BYTES ||
            ws->tx_bytes + len > ORB_WS_TX_MAX_BYTES) {
            ws->tx_stats.rejected_queue_full++;
            rc = ORB_NET_ERR_QUEUE_FULL;
        }
    } else {
        if (ws->tx_count >= ORB_WS_TX_MAX_ITEMS ||
            ws->tx_bytes + len > ORB_WS_TX_MAX_BYTES) {
            ws->tx_stats.rejected_queue_full++;
            rc = ORB_NET_ERR_QUEUE_FULL;
        }
    }

    if (rc == ORB_NET_OK) {
        if (ws->tx_tail) {
            ws->tx_tail->next = node;
        } else {
            ws->tx_head = node;
        }
        ws->tx_tail = node;
        ws->tx_count++;
        if (ws->tx_count > ws->tx_stats.max_q_depth) {
            ws->tx_stats.max_q_depth = (uint32_t)ws->tx_count;
        }
        ws->tx_bytes += len;
        if (tx_class == ORB_WS_TX_AUDIO) {
            ws->tx_audio_count++;
            ws->tx_audio_bytes += len;
            ws->tx_stats.enqueued_audio++;
        } else {
            ws->tx_stats.enqueued_control++;
        }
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

int orb_ws_send_text_ex(orb_ws_t *ws, const char *text, size_t len, orb_ws_tx_class_t tx_class)
{
    if (!text) return ORB_NET_ERR_INVALID;
    return ws_enqueue_tx(ws, (const uint8_t *)text, len, false, tx_class);
}

int orb_ws_send_binary_ex(orb_ws_t *ws, const uint8_t *data, size_t len, orb_ws_tx_class_t tx_class)
{
    if (!data && len > 0) return ORB_NET_ERR_INVALID;
    return ws_enqueue_tx(ws, data, len, true, tx_class);
}

int orb_ws_send_text(orb_ws_t *ws, const char *text, size_t len)
{
    if (!text) return ORB_NET_ERR_INVALID;
    return ws_enqueue_tx(ws, (const uint8_t *)text, len, false, ORB_WS_TX_CONTROL);
}

int orb_ws_send_binary(orb_ws_t *ws, const uint8_t *data, size_t len)
{
    if (!data && len > 0) return ORB_NET_ERR_INVALID;
    return ws_enqueue_tx(ws, data, len, true, ORB_WS_TX_AUDIO);
}

int orb_ws_close(orb_ws_t *ws, uint16_t close_code, const char *reason)
{
    if (!ws || !ws->client || !ws->q_mu) return ORB_NET_ERR_INVALID;

    xSemaphoreTake(ws->q_mu, portMAX_DELAY);
    if (ws->closed || ws->closing || ws->destroying) {
        xSemaphoreGive(ws->q_mu);
        return ORB_NET_ERR_CLOSED;
    }
    uint16_t code = close_code ? close_code : 1000;
    ws->closing = true;
    ws->close_req = true;
    ws->req_close_code = code;
    snprintf(ws->req_close_reason, sizeof(ws->req_close_reason), "%s", reason ? reason : "");
    xSemaphoreGive(ws->q_mu);

    if (ws->tx_sem) {
        xSemaphoreGive(ws->tx_sem);
    }
    return ORB_NET_OK;
}

void orb_ws_destroy(orb_ws_t *ws)
{
    if (!ws) return;

    /* Strict teardown order (even under >1s slow-network close / STOPPED wait):
     * 1. Mark destroying and wake TX task so no new callbacks or enqueues occur.
     * 2. Join TX task completely (portMAX_DELAY) before touching ws->client.
     * 3. Stop and destroy SDK client (joins websocket_task so ws_event_handler ends).
     * 4. Flush remaining TX queue, delete sync primitives, and free memory. */
    if (ws->q_mu) {
        xSemaphoreTake(ws->q_mu, portMAX_DELAY);
        ws->destroying = true;
        ws->closing = true;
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
        orb_ws_tx_node_t *rem = ws_detach_tx_queue_locked(ws);
        xSemaphoreGive(ws->q_mu);
        ws_free_detached_nodes(ws, rem, NULL, NULL);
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

bool orb_ws_get_tx_stats(const orb_ws_t *ws, orb_ws_tx_stats_t *out)
{
    if (!ws || !out || !ws->q_mu) return false;
    xSemaphoreTake(ws->q_mu, portMAX_DELAY);
    *out = ws->tx_stats;
    xSemaphoreGive(ws->q_mu);
    return true;
}
