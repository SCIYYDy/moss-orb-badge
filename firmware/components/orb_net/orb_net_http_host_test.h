#pragma once

/**
 * @file orb_net_http_host_test.h
 * @brief High-fidelity host unit-test shim for compiling and directly testing
 *        firmware/components/orb_net/orb_net_http.c on macOS/Linux.
 *
 * Mirrors ESP-IDF v5.5.5 esp_http_client semantics:
 *   - Request header table (`set_header` / `delete_header`) & per-hop capture
 *   - `orig_raw_data` / `raw_data` / `raw_len` cached-body lifecycle & `clear_response_buffer`
 *   - `HTTP_EVENT_ON_HEADER` dispatch for `Location`
 *   - `esp_http_client_set_redirection` HTTPS downgrade enforcement (`ESP_ERR_HTTP_BASE + 13`)
 *   - `-ESP_ERR_HTTP_EAGAIN` return code with `errno == 0` on `fetch_headers` / `read` timeout
 *   - `esp_http_client_write` returning `0` with `errno == 0` on write timeout
 *
 * Included ONLY when ORB_NET_HTTP_HOST_TEST is defined by unit tests.
 * Never included in ESP-IDF firmware builds.
 */

#include "orb_platform_net.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---- Rename orb_http_* symbols only while compiling orb_net_http.c ---- */
#ifdef ORB_NET_HTTP_HOST_TEST_IMPL
#define orb_http_response_free     fw_orb_http_response_free
#define orb_http_post_json         fw_orb_http_post_json
#define orb_http_post_multipart    fw_orb_http_post_multipart
#define orb_http_post_json_stream  fw_orb_http_post_json_stream
#define orb_http_get_to_mem        fw_orb_http_get_to_mem
#define orb_http_get_to_file       fw_orb_http_get_to_file
#endif

/* ---- ESP-IDF v5.5.5 esp_http_client / esp_err / esp_log definitions ---- */

typedef int esp_err_t;
#define ESP_OK                             0
#define ESP_FAIL                          -1
#define ESP_ERR_TIMEOUT                0x107
#define ESP_ERR_HTTP_BASE             0x7000
#define ESP_ERR_HTTP_MAX_REDIRECT     (ESP_ERR_HTTP_BASE + 1)
#define ESP_ERR_HTTP_CONNECT          (ESP_ERR_HTTP_BASE + 2)
#define ESP_ERR_HTTP_WRITE_DATA       (ESP_ERR_HTTP_BASE + 3)
#define ESP_ERR_HTTP_FETCH_HEADER     (ESP_ERR_HTTP_BASE + 4)
#define ESP_ERR_HTTP_EAGAIN           (ESP_ERR_HTTP_BASE + 7)
#define ESP_ERR_HTTP_READ_TIMEOUT     (ESP_ERR_HTTP_BASE + 11)
#define ESP_ERR_HTTP_INCOMPLETE_DATA  (ESP_ERR_HTTP_BASE + 12)
#define ESP_ERR_HTTP_REDIRECT_DOWNGRADE (ESP_ERR_HTTP_BASE + 13)
#define ESP_ERR_ESP_TLS_BASE          0x8000
#define ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT       (ESP_ERR_ESP_TLS_BASE + 0x06)
#define ESP_ERR_ESP_TLS_SERVER_HANDSHAKE_TIMEOUT (ESP_ERR_ESP_TLS_BASE + 0x09)
#define ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED     (ESP_ERR_ESP_TLS_BASE + 0x1A)

static inline const char *esp_err_to_name(esp_err_t e)
{
    switch (e) {
        case ESP_OK: return "ESP_OK";
        case ESP_ERR_TIMEOUT: return "ESP_ERR_TIMEOUT";
        case ESP_ERR_HTTP_CONNECT: return "ESP_ERR_HTTP_CONNECT";
        case ESP_ERR_HTTP_EAGAIN: return "ESP_ERR_HTTP_EAGAIN";
        case ESP_ERR_HTTP_REDIRECT_DOWNGRADE: return "ESP_ERR_HTTP_REDIRECT_DOWNGRADE";
        case ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT: return "ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT";
        case ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED: return "ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED";
        default: return "ESP_FAIL";
    }
}

#define ESP_LOGI(tag, fmt, ...) ((void)(tag))
#define ESP_LOGW(tag, fmt, ...) ((void)(tag))
#define ESP_LOGE(tag, fmt, ...) ((void)(tag))
#define ESP_LOGD(tag, fmt, ...) ((void)(tag))

static inline esp_err_t esp_crt_bundle_attach(void *conf)
{
    (void)conf;
    return ESP_OK;
}

typedef enum {
    HTTP_METHOD_GET = 0,
    HTTP_METHOD_POST,
} esp_http_client_method_t;

typedef enum {
    HTTP_EVENT_ERROR = 0,
    HTTP_EVENT_ON_CONNECTED,
    HTTP_EVENT_HEADER_SENT,
    HTTP_EVENT_ON_HEADER,
    HTTP_EVENT_ON_DATA,
    HTTP_EVENT_ON_FINISH,
    HTTP_EVENT_DISCONNECTED,
} esp_http_client_event_id_t;

typedef struct mock_http_client *esp_http_client_handle_t;

typedef struct {
    esp_http_client_event_id_t event_id;
    esp_http_client_handle_t   client;
    void                      *data;
    int                        data_len;
    void                      *user_data;
    char                      *header_key;
    char                      *header_value;
} esp_http_client_event_t;

typedef esp_err_t (*http_event_handle_cb)(esp_http_client_event_t *evt);

typedef struct {
    const char              *url;
    esp_http_client_method_t method;
    int                      timeout_ms;
    esp_err_t              (*crt_bundle_attach)(void *conf);
    http_event_handle_cb     event_handler;
    void                    *user_data;
    int                      buffer_size;
    int                      buffer_size_tx;
} esp_http_client_config_t;

/* ---- Mock state controlled by test_frame_imagegen.c ---- */

#define MOCK_HTTP_MAX_HOPS    6
#define MOCK_HTTP_MAX_HEADERS 12

typedef struct {
    esp_err_t      open_err;
    esp_err_t      last_tls_err;
    int            last_mbedtls_code;
    int            sock_errno;
    bool           write_return_zero;     /* Simulates esp_http_client_write() returning 0 (timeout) */
    int64_t        content_length;        /* >= 0 fixed length, 0+is_chunked chunked, < 0 error (e.g. -ESP_ERR_HTTP_EAGAIN) */
    bool           is_chunked;
    bool           buffered_with_headers; /* Simulates ESP-IDF caching body in orig_raw_data during fetch_headers */
    int            status_code;
    const uint8_t *body;
    size_t         body_len;
    size_t         truncate_after;        /* If > 0, return 0 early (premature EOF) after delivering this many bytes */
    bool           read_err_enabled;      /* If true, return read_err_ret (default -1) once pos >= read_err_after */
    size_t         read_err_after;
    int            read_err_ret;          /* e.g. -ESP_ERR_HTTP_EAGAIN or -1 (0 treated as -1) */
    int            read_errno;            /* errno to set on early 0 or error */
    size_t         max_chunk_per_read;    /* Optional fragment size (0 = deliver up to requested len) */
    const char    *location;              /* Optional Location response header value for 3xx redirects */
    esp_err_t      redirect_err;          /* Optional explicit override return for esp_http_client_set_redirection */
} mock_http_hop_t;

typedef struct {
    mock_http_hop_t hops[MOCK_HTTP_MAX_HOPS];
    int             hop_count;
    int             cur_hop;
    int             last_buffer_size_rx;
    int             last_buffer_size_tx;
    int             open_calls;
    int             redirect_calls;
    int             clear_buf_calls;
    bool            null_deref_detected;
    char            sent_auth[MOCK_HTTP_MAX_HOPS][128];
    char            sent_proxy_auth[MOCK_HTTP_MAX_HOPS][128];
    char            sent_cookie[MOCK_HTTP_MAX_HOPS][128];
    size_t          realloc_calls;
    size_t          max_alloc_bytes;
} mock_http_ctrl_t;

extern mock_http_ctrl_t g_mock_http;

typedef struct {
    bool used;
    char key[64];
    char val[256];
} mock_http_hdr_slot_t;

struct mock_http_client {
    size_t               pos;
    int                  hop_idx;
    char                 cur_url[512];
    http_event_handle_cb event_handler;
    void                *user_data;
    mock_http_hdr_slot_t headers[MOCK_HTTP_MAX_HEADERS];
    uint8_t             *orig_raw_data;
    uint8_t             *raw_data;
    size_t               raw_len;
    bool                 data_complete;
};

static inline void mock_http_cached_buf_cleanup(struct mock_http_client *c)
{
    if (c && c->orig_raw_data) {
        free(c->orig_raw_data);
        c->orig_raw_data = NULL;
        c->raw_data = NULL;
        c->raw_len = 0;
    }
}

static inline const char *mock_http_find_header(const struct mock_http_client *c, const char *k)
{
    if (!c || !k) return NULL;
    for (int i = 0; i < MOCK_HTTP_MAX_HEADERS; i++) {
        if (c->headers[i].used && strcasecmp(c->headers[i].key, k) == 0) {
            return c->headers[i].val;
        }
    }
    return NULL;
}

static inline esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    if (!cfg || !cfg->url) return NULL;
    g_mock_http.last_buffer_size_rx = cfg->buffer_size;
    g_mock_http.last_buffer_size_tx = cfg->buffer_size_tx;
    struct mock_http_client *c = (struct mock_http_client *)calloc(1, sizeof(*c));
    if (!c) return NULL;
    snprintf(c->cur_url, sizeof(c->cur_url), "%s", cfg->url);
    c->event_handler = cfg->event_handler;
    c->user_data = cfg->user_data;
    return c;
}

static inline esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *k, const char *v)
{
    if (!c || !k) return ESP_FAIL;
    if (!v) {
        for (int i = 0; i < MOCK_HTTP_MAX_HEADERS; i++) {
            if (c->headers[i].used && strcasecmp(c->headers[i].key, k) == 0) {
                c->headers[i].used = false;
                c->headers[i].key[0] = '\0';
                c->headers[i].val[0] = '\0';
            }
        }
        return ESP_OK;
    }
    for (int i = 0; i < MOCK_HTTP_MAX_HEADERS; i++) {
        if (c->headers[i].used && strcasecmp(c->headers[i].key, k) == 0) {
            snprintf(c->headers[i].val, sizeof(c->headers[i].val), "%s", v);
            return ESP_OK;
        }
    }
    for (int i = 0; i < MOCK_HTTP_MAX_HEADERS; i++) {
        if (!c->headers[i].used) {
            c->headers[i].used = true;
            snprintf(c->headers[i].key, sizeof(c->headers[i].key), "%s", k);
            snprintf(c->headers[i].val, sizeof(c->headers[i].val), "%s", v);
            return ESP_OK;
        }
    }
    return ESP_FAIL;
}

static inline esp_err_t esp_http_client_delete_header(esp_http_client_handle_t c, const char *k)
{
    return esp_http_client_set_header(c, k, NULL);
}

static inline esp_err_t esp_http_client_get_url(esp_http_client_handle_t c, char *url, const int len)
{
    if (!c || !url || len <= 0) return ESP_FAIL;
    snprintf(url, (size_t)len, "%s", c->cur_url);
    return ESP_OK;
}

static inline esp_err_t esp_http_client_open(esp_http_client_handle_t c, int write_len)
{
    (void)write_len;
    if (!c) return ESP_FAIL;
    int call_idx = g_mock_http.open_calls;
    g_mock_http.open_calls++;
    c->hop_idx = g_mock_http.cur_hop;
    c->pos = 0;
    c->data_complete = false;

    if (call_idx < MOCK_HTTP_MAX_HOPS) {
        const char *a = mock_http_find_header(c, "Authorization");
        const char *pa = mock_http_find_header(c, "Proxy-Authorization");
        const char *ck = mock_http_find_header(c, "Cookie");
        snprintf(g_mock_http.sent_auth[call_idx], sizeof(g_mock_http.sent_auth[call_idx]), "%s", a ? a : "");
        snprintf(g_mock_http.sent_proxy_auth[call_idx], sizeof(g_mock_http.sent_proxy_auth[call_idx]), "%s", pa ? pa : "");
        snprintf(g_mock_http.sent_cookie[call_idx], sizeof(g_mock_http.sent_cookie[call_idx]), "%s", ck ? ck : "");
    }

    if (c->hop_idx < g_mock_http.hop_count) {
        return g_mock_http.hops[c->hop_idx].open_err;
    }
    return ESP_FAIL;
}

static inline int esp_http_client_write(esp_http_client_handle_t c, const char *buf, int len)
{
    (void)buf;
    if (!c || c->hop_idx >= g_mock_http.hop_count) return ESP_FAIL;
    const mock_http_hop_t *h = &g_mock_http.hops[c->hop_idx];
    if (h->write_return_zero) {
        errno = h->sock_errno;
        return 0;
    }
    return len;
}

static inline int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c)
{
    if (!c || c->hop_idx >= g_mock_http.hop_count) return ESP_FAIL;
    const mock_http_hop_t *h = &g_mock_http.hops[c->hop_idx];
    if (h->content_length < 0) {
        errno = h->sock_errno;
        return h->content_length;
    }
    if (h->location && c->event_handler) {
        esp_http_client_event_t evt;
        memset(&evt, 0, sizeof(evt));
        evt.event_id = HTTP_EVENT_ON_HEADER;
        evt.client = c;
        evt.user_data = c->user_data;
        evt.header_key = (char *)"Location";
        evt.header_value = (char *)h->location;
        c->event_handler(&evt);
    }
    if (h->buffered_with_headers && h->body && h->body_len > 0) {
        /* Faithful to ESP-IDF http_on_body during fetch_headers:
         * caches payload in orig_raw_data/raw_data/raw_len and marks complete. */
        if (c->orig_raw_data == NULL) {
            c->orig_raw_data = (uint8_t *)malloc(h->body_len);
            if (c->orig_raw_data) {
                memcpy(c->orig_raw_data, h->body, h->body_len);
                c->raw_data = c->orig_raw_data;
                c->raw_len = h->body_len;
            }
        }
        c->pos = h->body_len;
        c->data_complete = true;
    } else if (!h->is_chunked && h->content_length == 0) {
        c->data_complete = true;
    }
    return h->content_length;
}

static inline int esp_http_client_get_status_code(esp_http_client_handle_t c)
{
    if (!c || c->hop_idx >= g_mock_http.hop_count) return 0;
    return g_mock_http.hops[c->hop_idx].status_code;
}

static inline bool esp_http_client_is_chunked_response(esp_http_client_handle_t c)
{
    if (!c || c->hop_idx >= g_mock_http.hop_count) return false;
    return g_mock_http.hops[c->hop_idx].is_chunked;
}

static inline bool esp_http_client_is_complete_data_received(esp_http_client_handle_t c)
{
    if (!c || c->hop_idx >= g_mock_http.hop_count) return false;
    const mock_http_hop_t *h = &g_mock_http.hops[c->hop_idx];
    if (c->data_complete) return true;
    if (h->truncate_after > 0 && c->pos <= h->truncate_after && h->truncate_after < h->body_len) {
        return false;
    }
    if (h->is_chunked) {
        return c->pos >= h->body_len;
    }
    if (h->content_length < 0) return false;
    return c->pos == (size_t)h->content_length;
}

static inline int esp_http_client_read(esp_http_client_handle_t c, char *buf, int len)
{
    if (!c || c->hop_idx >= g_mock_http.hop_count || !buf || len <= 0) return -1;

    /* Faithful to ESP-IDF esp_http_client.c:1332: drain cached raw_data FIRST */
    if (c->raw_len > 0) {
        if (!c->raw_data) {
            g_mock_http.null_deref_detected = true;
            return -1;
        }
        size_t take = c->raw_len;
        if (take > (size_t)len) take = (size_t)len;
        memcpy(buf, c->raw_data, take);
        c->raw_data += take;
        c->raw_len -= take;
        if (c->raw_len == 0) {
            mock_http_cached_buf_cleanup(c);
        }
        return (int)take;
    }

    const mock_http_hop_t *h = &g_mock_http.hops[c->hop_idx];
    if (h->read_err_enabled && c->pos >= h->read_err_after) {
        errno = h->read_errno;
        return h->read_err_ret ? h->read_err_ret : -1;
    }
    size_t limit = h->body_len;
    if (h->truncate_after > 0 && h->truncate_after < limit) {
        limit = h->truncate_after;
    }
    if (c->pos >= limit) {
        errno = (h->truncate_after > 0 && h->truncate_after < h->body_len) ? h->read_errno : 0;
        return 0;
    }
    size_t take = limit - c->pos;
    if (take > (size_t)len) take = (size_t)len;
    if (h->max_chunk_per_read > 0 && take > h->max_chunk_per_read) {
        take = h->max_chunk_per_read;
    }
    if (h->read_err_enabled && c->pos < h->read_err_after && c->pos + take > h->read_err_after) {
        take = h->read_err_after - c->pos;
    }
    if (h->body && take > 0) {
        memcpy(buf, h->body + c->pos, take);
    }
    c->pos += take;
    return (int)take;
}

static inline int esp_http_client_get_errno(esp_http_client_handle_t c)
{
    if (!c || c->hop_idx >= g_mock_http.hop_count) return 0;
    const mock_http_hop_t *h = &g_mock_http.hops[c->hop_idx];
    return h->read_errno ? h->read_errno : h->sock_errno;
}

static inline esp_err_t esp_http_client_get_and_clear_last_tls_error(
    esp_http_client_handle_t c, int *esp_tls_error_code, int *esp_tls_flags)
{
    if (esp_tls_error_code) *esp_tls_error_code = 0;
    if (esp_tls_flags) *esp_tls_flags = 0;
    if (!c || c->hop_idx >= g_mock_http.hop_count) return ESP_OK;
    const mock_http_hop_t *h = &g_mock_http.hops[c->hop_idx];
    if (esp_tls_error_code) *esp_tls_error_code = h->last_mbedtls_code;
    return h->last_tls_err;
}

static inline esp_err_t esp_http_client_clear_response_buffer(esp_http_client_handle_t c)
{
    if (!c) return ESP_FAIL;
    g_mock_http.clear_buf_calls++;
    mock_http_cached_buf_cleanup(c);
    return ESP_OK;
}

static inline esp_err_t esp_http_client_set_redirection(esp_http_client_handle_t c)
{
    if (!c || c->hop_idx >= g_mock_http.hop_count) return ESP_FAIL;
    g_mock_http.redirect_calls++;
    const mock_http_hop_t *h = &g_mock_http.hops[c->hop_idx];
    if (h->redirect_err != ESP_OK) return h->redirect_err;
    if (h->location) {
        /* Faithful to ESP-IDF esp_http_client.c:1084: HTTPS origin rejects any Location
         * that does not start with "https://", including relative paths and empty strings. */
        if (strncasecmp(c->cur_url, "https://", 8) == 0 &&
            strncasecmp(h->location, "https://", 8) != 0) {
            return ESP_ERR_HTTP_REDIRECT_DOWNGRADE;
        }
        snprintf(c->cur_url, sizeof(c->cur_url), "%s", h->location);
    }
    if (g_mock_http.cur_hop + 1 < g_mock_http.hop_count) {
        g_mock_http.cur_hop++;
        return ESP_OK;
    }
    return ESP_FAIL;
}

static inline esp_err_t esp_http_client_close(esp_http_client_handle_t c)
{
    (void)c;
    return ESP_OK;
}

static inline esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c)
{
    if (!c) return ESP_OK;
    mock_http_cached_buf_cleanup(c);
    free(c);
    return ESP_OK;
}

/* Forward declarations for direct host tests */
void fw_orb_http_response_free(orb_http_response_t *resp);
int  fw_orb_http_post_json(const char *url, const orb_http_header_t *headers, size_t header_count,
                           const char *json_body, size_t json_len, uint32_t connect_timeout_ms,
                           uint32_t read_timeout_ms, orb_http_response_t *out_resp);
int  fw_orb_http_post_multipart(const char *url, const orb_http_header_t *headers, size_t header_count,
                                const orb_http_multipart_part_t *parts, size_t part_count,
                                uint32_t connect_timeout_ms, uint32_t read_timeout_ms,
                                orb_http_response_t *out_resp);
int  fw_orb_http_post_json_stream(const char *url, const orb_http_header_t *headers, size_t header_count,
                                  const char *json_body, size_t json_len, uint32_t connect_timeout_ms,
                                  uint32_t chunk_timeout_ms, uint32_t total_timeout_ms,
                                  orb_http_stream_cb_t on_chunk, void *user_data,
                                  int *out_status_code);
int  fw_orb_http_get_to_mem(const char *url, const orb_http_header_t *headers, size_t header_count,
                            uint32_t connect_timeout_ms, uint32_t read_timeout_ms,
                            size_t max_bytes, orb_http_response_t *out_resp);
int  fw_orb_http_get_to_file(const char *url, const orb_http_header_t *headers, size_t header_count,
                             uint32_t connect_timeout_ms, uint32_t read_timeout_ms,
                             const char *file_path, int *out_status_code, size_t *out_bytes_written);
