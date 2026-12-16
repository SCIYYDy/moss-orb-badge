#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_platform_net.h
 * @brief Platform-independent networking, Wi-Fi/BLE provisioning, credentials,
 *        WebSocket, HTTP(S), and image transcode contract for moss-orb-badge.
 *
 * Implemented separately by:
 *   - `firmware/components/orb_net/` (ESP-IDF 5.5.5: esp_websocket_client,
 *     esp_http_client, esp_crt_bundle, wifi_provisioning BLE, SNTP, NVS, PSRAM)
 *   - `sim/src/sim_net.c`            (macOS: libwebsockets, libcurl, libpng,
 *     libjpeg-turbo, KV + ~/.config/orb-badge/secrets.env)
 */

/* ---- Error Codes ---- */
#define ORB_NET_OK               0
#define ORB_NET_ERR_INVALID     -1
#define ORB_NET_ERR_NOMEM       -2
#define ORB_NET_ERR_IO          -3
#define ORB_NET_ERR_TIMEOUT     -4
#define ORB_NET_ERR_TLS         -5
#define ORB_NET_ERR_CLOSED      -6
#define ORB_NET_ERR_ABORTED     -7
#define ORB_NET_ERR_UNSUPPORTED -8
#define ORB_NET_ERR_QUEUE_FULL  -9 /**< Async TX FIFO full (backpressure; caller may retry) */

/* ---- PSRAM-Aware Memory & Time Helpers ---- */

/** Allocate buffer (PSRAM preferred on ESP32-S3, standard heap on macOS). */
void *orb_net_malloc(size_t size);
void *orb_net_calloc(size_t nmemb, size_t size);
void *orb_net_realloc(void *ptr, size_t size);
void  orb_net_free(void *ptr);

/** Monotonic milliseconds (64-bit, never wraps during uptime). */
uint64_t orb_net_now_ms(void);

/** Sleep current thread/task for `ms` milliseconds. */
void orb_net_sleep_ms(uint32_t ms);

/* ---- Wi-Fi, BLE Provisioning & SNTP ---- */

typedef enum {
    ORB_WIFI_DISCONNECTED = 0,
    ORB_WIFI_PROVISIONING,
    ORB_WIFI_CONNECTING,
    ORB_WIFI_CONNECTED,
    ORB_WIFI_FAILED,
} orb_net_wifi_state_t;

typedef struct {
    orb_net_wifi_state_t state;
    char                 ssid[33];
    char                 ip[16];
    int8_t               rssi;
    bool                 sntp_synced;
    bool                 has_api_key;
} orb_net_status_t;

typedef struct {
    bool active;
    char device_name[32];  /**< BLE advertised name, e.g. "ORB_A1B2C3" */
    char pop[32];          /**< Proof-of-Possession PIN for Security 1 */
    char transport[8];     /**< "ble" on ESP32-S3 */
    char qr_payload[256];  /**< Official ESP BLE Provisioning JSON payload */
} orb_net_prov_info_t;

typedef void (*orb_net_status_cb_t)(const orb_net_status_t *status, void *user_data);

/** Initialize network stack, credentials loader, Wi-Fi STA / auto-reconnect. */
int orb_net_init(void);

/** Cleanly shut down networking resources. */
void orb_net_deinit(void);

/** Query current Wi-Fi, IP, SNTP, and API key readiness. */
void orb_net_get_status(orb_net_status_t *out);

/** Query active BLE provisioning session info & QR code JSON payload. */
bool orb_net_get_prov_info(orb_net_prov_info_t *out);

/**
 * Start BLE Wi-Fi provisioning (ESP32-S3 BLE transport + custom `orb-config`
 * endpoint for API key). If `force_reset` is true, erases stored Wi-Fi creds first.
 */
int orb_net_start_provisioning(bool force_reset);

/** Stop provisioning session if active. */
void orb_net_stop_provisioning(void);

/**
 * Synchronize wall clock via SNTP before establishing TLS connections.
 * Returns true if wall clock is valid (>= 2025-01-01).
 */
bool orb_net_sntp_sync(uint32_t timeout_ms);

/** Register a callback notified on Wi-Fi / provisioning / IP / SNTP transitions. */
void orb_net_set_status_cb(orb_net_status_cb_t cb, void *user_data);

/* ---- Unified Credentials Storage ---- */

/**
 * Retrieve MOSS API Key.
 * - Firmware: reads NVS ("orb" namespace, key "moss_api_key").
 * - Simulator: reads KV store first, then falls back to MOSS_API_KEY env var
 *   or `~/.config/orb-badge/secrets.env` (override via ORB_SECRETS_PATH).
 */
bool orb_net_get_api_key(char *buf, size_t buf_size);

/** Persist MOSS API Key to NVS (firmware) or KV store (simulator). */
bool orb_net_set_api_key(const char *api_key);

/** Returns true if a non-empty API key is available. */
bool orb_net_has_api_key(void);

/**
 * Erase stored MOSS API Key from NVS / KV store (idempotent).
 * Returns true if the key was erased or was already absent (ORB_KV_NOT_FOUND)
 * and readback confirms absence; returns false only on KV/NVS I/O error.
 */
bool orb_net_clear_api_key(void);

/** Erase stored Wi-Fi credentials and disconnect STA (used by Factory Reset / Re-provision). */
bool orb_net_clear_wifi(void);

/* ---- HTTP(S) Common Types ---- */

typedef struct {
    const char *name;
    const char *value;
} orb_http_header_t;

typedef struct {
    int      status_code; /**< HTTP status code (e.g. 200), or 0 if transport failed */
    uint8_t *body;        /**< NUL-terminated buffer allocated with orb_net_malloc */
    size_t   body_len;    /**< Payload length in bytes (excluding trailing NUL) */
    int      err;         /**< ORB_NET_OK or negative error code */
} orb_http_response_t;

/** Free response body allocated by orb_http_* calls. */
void orb_http_response_free(orb_http_response_t *resp);

typedef struct {
    const char    *name;         /**< Form field name (required) */
    const char    *filename;     /**< Optional filename (non-NULL for file upload) */
    const char    *content_type; /**< Optional MIME type (e.g. "audio/wav") */
    const uint8_t *data;         /**< Field bytes */
    size_t         len;          /**< Byte length */
} orb_http_multipart_part_t;

/**
 * Streaming HTTP body callback.
 * Return true to continue receiving, false to abort the request cleanly.
 */
typedef bool (*orb_http_stream_cb_t)(const uint8_t *chunk, size_t len, void *user_data);

/* ---- HTTP(S) Client Operations ---- */

/** Perform HTTPS JSON POST and buffer the response body in memory (PSRAM). */
int orb_http_post_json(
    const char              *url,
    const orb_http_header_t *headers,
    size_t                   header_count,
    const char              *json_body,
    size_t                   json_len,
    uint32_t                 connect_timeout_ms,
    uint32_t                 read_timeout_ms,
    orb_http_response_t     *out_resp
);

/** Perform HTTPS multipart/form-data POST (e.g. WAV upload for file ASR). */
int orb_http_post_multipart(
    const char                       *url,
    const orb_http_header_t          *headers,
    size_t                            header_count,
    const orb_http_multipart_part_t  *parts,
    size_t                            part_count,
    uint32_t                          connect_timeout_ms,
    uint32_t                          read_timeout_ms,
    orb_http_response_t              *out_resp
);

/**
 * Perform HTTPS JSON POST with streaming response (SSE / chunked transfer).
 * `chunk_timeout_ms` bounds stalls between chunks; `total_timeout_ms` bounds total call.
 */
int orb_http_post_json_stream(
    const char              *url,
    const orb_http_header_t *headers,
    size_t                   header_count,
    const char              *json_body,
    size_t                   json_len,
    uint32_t                 connect_timeout_ms,
    uint32_t                 chunk_timeout_ms,
    uint32_t                 total_timeout_ms,
    orb_http_stream_cb_t     on_chunk,
    void                    *user_data,
    int                     *out_status_code
);

/** Download URL via HTTPS GET into a memory buffer (PSRAM). */
int orb_http_get_to_mem(
    const char              *url,
    const orb_http_header_t *headers,
    size_t                   header_count,
    uint32_t                 connect_timeout_ms,
    uint32_t                 read_timeout_ms,
    size_t                   max_bytes,
    orb_http_response_t     *out_resp
);

/** Download URL via HTTPS GET directly to a local file path. */
int orb_http_get_to_file(
    const char              *url,
    const orb_http_header_t *headers,
    size_t                   header_count,
    uint32_t                 connect_timeout_ms,
    uint32_t                 read_timeout_ms,
    const char              *file_path,
    int                     *out_status_code,
    size_t                  *out_bytes_written
);

/* ---- WebSocket Client ---- */

typedef struct orb_ws orb_ws_t;

typedef enum {
    ORB_WS_EVT_CONNECTED = 0,
    ORB_WS_EVT_TEXT,
    ORB_WS_EVT_BINARY,
    ORB_WS_EVT_CLOSED,
    ORB_WS_EVT_ERROR,
} orb_ws_event_type_t;

typedef struct {
    orb_ws_event_type_t type;
    const uint8_t      *data;         /**< Complete reassembled frame payload (NUL-terminated for TEXT) */
    size_t              len;          /**< Payload byte length */
    uint16_t            close_code;   /**< RFC 6455 close code (valid on CLOSED) */
    const char         *close_reason; /**< Optional close reason string (valid on CLOSED) */
    int                 err_code;     /**< Error code (valid on ERROR) */
    const char         *err_msg;      /**< Optional error description (valid on ERROR) */
} orb_ws_event_t;

typedef void (*orb_ws_event_cb_t)(orb_ws_t *ws, const orb_ws_event_t *evt, void *user_data);

typedef enum {
    ORB_WS_TX_CONTROL = 0, /**< Protocol control/ACK/stop frame (reserved FIFO quota) */
    ORB_WS_TX_AUDIO   = 1, /**< Realtime audio uplink (binary PCM or Base64 JSON text) */
} orb_ws_tx_class_t;

typedef enum {
    ORB_WS_TX_OUTCOME_SENT = 0, /**< Written out to underlying WebSocket transport */
    ORB_WS_TX_OUTCOME_FAILED,   /**< Underlying transport write failed */
    ORB_WS_TX_OUTCOME_DROPPED,  /**< Dropped from FIFO because socket closed/destroyed */
} orb_ws_tx_outcome_t;

typedef struct {
    orb_ws_tx_class_t   tx_class;
    bool                binary;
    size_t              len;
    orb_ws_tx_outcome_t outcome;
    int                 err_code; /**< ORB_NET_OK on SENT, else negative ORB_NET_ERR_* */
} orb_ws_tx_result_t;

typedef void (*orb_ws_tx_result_cb_t)(orb_ws_t *ws, const orb_ws_tx_result_t *res, void *user_data);

typedef struct {
    uint32_t enqueued_control;
    uint32_t enqueued_audio;
    uint32_t rejected_queue_full;
    uint32_t rejected_closed;
    uint32_t sent_control;
    uint32_t sent_audio;
    uint32_t failed_control;
    uint32_t failed_audio;
    uint32_t dropped_on_close;
    uint32_t dropped_audio_stale; /**< Stale uplink audio evicted to bound TX latency */
    uint32_t max_tx_ms;
    uint32_t total_tx_ms;
    uint32_t max_q_depth;
} orb_ws_tx_stats_t;

typedef struct {
    const char              *url;                /**< ws:// or wss:// URL */
    const orb_http_header_t *headers;            /**< Custom handshake headers (e.g. Authorization) */
    size_t                   header_count;
    uint32_t                 connect_timeout_ms; /**< Default 10000 if 0 */
    size_t                   rx_buf_size;        /**< Max reassembled message size; default 65536 if 0 */
    orb_ws_event_cb_t        on_event;           /**< Invoked from WS network task/thread */
    void                    *user_data;
    orb_ws_tx_result_cb_t    on_tx_result;       /**< Optional: invoked from TX task after write/drop */
    bool                     lossless_audio_tx;  /**< false (default, MOSS Live): drop-oldest audio + ctrl preempts audio;
                                                  *   true (Meeting ASR): backpressure QUEUE_FULL + strict FIFO TX order */
} orb_ws_config_t;

/**
 * Create and start an asynchronous WebSocket connection.
 * Events (CONNECTED, TEXT, BINARY, CLOSED, ERROR) arrive via cfg->on_event.
 */
orb_ws_t *orb_ws_connect(const orb_ws_config_t *cfg);

/**
 * Send a UTF-8 text frame (thread-safe, defaults to ORB_WS_TX_CONTROL).
 * Returns ORB_NET_OK (enqueued), ORB_NET_ERR_QUEUE_FULL (backpressure),
 * ORB_NET_ERR_CLOSED (closing/closed), or another negative error code.
 */
int orb_ws_send_text(orb_ws_t *ws, const char *text, size_t len);

/**
 * Send a UTF-8 text frame with explicit queue traffic class (thread-safe).
 * Use ORB_WS_TX_AUDIO for Base64 text audio frames (e.g. realtime ASR) so they
 * cannot consume the FIFO quota reserved for ORB_WS_TX_CONTROL frames.
 */
int orb_ws_send_text_ex(orb_ws_t *ws, const char *text, size_t len,
                        orb_ws_tx_class_t tx_class);

/**
 * Send a binary frame (thread-safe, defaults to ORB_WS_TX_AUDIO).
 * Returns ORB_NET_OK (enqueued), ORB_NET_ERR_QUEUE_FULL (backpressure),
 * ORB_NET_ERR_CLOSED (closing/closed), or another negative error code.
 */
int orb_ws_send_binary(orb_ws_t *ws, const uint8_t *data, size_t len);

/** Send a binary frame with explicit queue traffic class (thread-safe). */
int orb_ws_send_binary_ex(orb_ws_t *ws, const uint8_t *data, size_t len,
                          orb_ws_tx_class_t tx_class);

/** Initiate graceful RFC 6455 close handshake with close_code (e.g. 1000). */
int orb_ws_close(orb_ws_t *ws, uint16_t close_code, const char *reason);

/** Stop network thread/task and free all WebSocket resources. */
void orb_ws_destroy(orb_ws_t *ws);

/** Returns true while WebSocket is open and connected. */
bool orb_ws_is_connected(const orb_ws_t *ws);

/** Return last observed RFC 6455 close code (0 if none yet). */
uint16_t orb_ws_last_close_code(const orb_ws_t *ws);

/** Snapshot asynchronous TX enqueue / wire-write / drop counters. */
bool orb_ws_get_tx_stats(const orb_ws_t *ws, orb_ws_tx_stats_t *out);

/** Query live Wi-Fi RSSI (dBm) and power-save mode (0=NONE, 1=MIN_MODEM, 2=MAX_MODEM). */
bool orb_net_get_wifi_diag(int *out_rssi, int *out_ps_mode);

/**
 * Refcounted realtime low-latency Wi-Fi mode (WIFI_PS_NONE while >0 active
 * realtime voice sessions such as MOSS Live or Meeting ASR, restored to
 * WIFI_PS_MIN_MODEM when count returns to 0).
 */
void orb_net_set_realtime_ps(bool enable);

/** Returns true if at least one realtime session currently holds WIFI_PS_NONE. */
bool orb_net_is_realtime_ps_active(void);

/* ---- Image Transcode Helper (PNG -> Baseline 4:2:0 JPEG in PSRAM) ---- */

/**
 * Decode an in-memory PNG into PSRAM, center-crop/resize to target_w x target_h
 * if needed, and encode to baseline 4:2:0 JPEG (auto-adjusting quality if
 * max_jpeg_bytes > 0 and output exceeds it).
 * Caller frees `*out_jpeg` via `orb_net_free()`.
 */
int orb_net_png_to_jpeg(
    const uint8_t *png_data,
    size_t         png_len,
    uint32_t       target_w,
    uint32_t       target_h,
    uint8_t        quality,
    size_t         max_jpeg_bytes,
    uint8_t      **out_jpeg,
    size_t        *out_jpeg_len
);

#ifdef __cplusplus
}
#endif
