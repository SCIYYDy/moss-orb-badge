#pragma once

/**
 * @file orb_net_http_host_test.h
 * @brief Host unit-test shim for compiling and directly testing
 *        firmware/components/orb_net/orb_net_http.c on macOS/Linux.
 *
 * Included ONLY when ORB_NET_HTTP_HOST_TEST is defined by unit tests.
 * Never included in ESP-IDF firmware builds.
 */

#include "orb_platform_net.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- Rename orb_http_* symbols only while compiling orb_net_http.c ---- */
#ifdef ORB_NET_HTTP_HOST_TEST_IMPL
#define orb_http_response_free     fw_orb_http_response_free
#define orb_http_post_json         fw_orb_http_post_json
#define orb_http_post_multipart    fw_orb_http_post_multipart
#define orb_http_post_json_stream  fw_orb_http_post_json_stream
#define orb_http_get_to_mem        fw_orb_http_get_to_mem
#define orb_http_get_to_file       fw_orb_http_get_to_file
#endif

/* ---- Minimal ESP-IDF esp_http_client / esp_err / esp_log mock definitions ---- */

typedef int esp_err_t;
#define ESP_OK                            0
#define ESP_FAIL                         -1
#define ESP_ERR_TIMEOUT               0x107
#define ESP_ERR_HTTP_BASE            0x7000
#define ESP_ERR_HTTP_CONNECT         (ESP_ERR_HTTP_BASE + 2)
#define ESP_ERR_HTTP_EAGAIN          (ESP_ERR_HTTP_BASE + 7)
#define ESP_ERR_HTTP_REDIRECT_DOWNGRADE (ESP_ERR_HTTP_BASE + 12)
#define ESP_ERR_ESP_TLS_BASE         0x8000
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

typedef struct {
    const char              *url;
    esp_http_client_method_t method;
    int                      timeout_ms;
    esp_err_t              (*crt_bundle_attach)(void *conf);
    int                      buffer_size;
    int                      buffer_size_tx;
} esp_http_client_config_t;

typedef struct mock_http_client *esp_http_client_handle_t;

/* ---- Mock state controlled by test_frame_imagegen.c ---- */

#define MOCK_HTTP_MAX_HOPS 4

typedef struct {
    esp_err_t open_err;
    esp_err_t last_tls_err;
    int       last_mbedtls_code;
    int       sock_errno;
    int64_t   content_length;   /* >= 0 for fixed length, 0 with is_chunked=true for chunked, < 0 for fetch_headers err */
    bool      is_chunked;
    bool      buffered_with_headers; /* Simulates ESP-IDF caching small body inside fetch_headers (is_complete already true at pos=0) */
    int       status_code;
    const uint8_t *body;
    size_t    body_len;
    size_t    truncate_after;   /* If > 0, return 0 early (premature EOF) after delivering this many bytes */
    int       read_err_after;   /* If > 0, return -1 after delivering this many bytes */
    int       read_errno;       /* errno to set on early 0 or -1 */
    size_t    max_chunk_per_read; /* Optional server fragment size (0 = deliver up to requested len) */
    esp_err_t redirect_err;     /* Return value of esp_http_client_set_redirection */
} mock_http_hop_t;

typedef struct {
    mock_http_hop_t hops[MOCK_HTTP_MAX_HOPS];
    int             hop_count;
    int             cur_hop;
    int             last_buffer_size_rx;
    int             last_buffer_size_tx;
    int             open_calls;
    int             redirect_calls;
    size_t          realloc_calls;
    size_t          max_alloc_bytes;
} mock_http_ctrl_t;

extern mock_http_ctrl_t g_mock_http;

struct mock_http_client {
    size_t pos;
    int    hop_idx;
};

static inline esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *cfg)
{
    if (!cfg || !cfg->url) return NULL;
    g_mock_http.last_buffer_size_rx = cfg->buffer_size;
    g_mock_http.last_buffer_size_tx = cfg->buffer_size_tx;
    struct mock_http_client *c = (struct mock_http_client *)calloc(1, sizeof(*c));
    return c;
}

static inline esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *k, const char *v)
{
    (void)c; (void)k; (void)v;
    return ESP_OK;
}

static inline esp_err_t esp_http_client_open(esp_http_client_handle_t c, int write_len)
{
    (void)write_len;
    if (!c) return ESP_FAIL;
    g_mock_http.open_calls++;
    c->hop_idx = g_mock_http.cur_hop;
    c->pos = 0;
    if (c->hop_idx < g_mock_http.hop_count) {
        return g_mock_http.hops[c->hop_idx].open_err;
    }
    return ESP_FAIL;
}

static inline int esp_http_client_write(esp_http_client_handle_t c, const char *buf, int len)
{
    (void)c; (void)buf;
    return len;
}

static inline int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c)
{
    if (!c || c->hop_idx >= g_mock_http.hop_count) return ESP_FAIL;
    const mock_http_hop_t *h = &g_mock_http.hops[c->hop_idx];
    if (h->content_length < 0) {
        errno = h->sock_errno;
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
    if (h->buffered_with_headers) {
        return true;
    }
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
    const mock_http_hop_t *h = &g_mock_http.hops[c->hop_idx];
    if (h->read_err_after > 0 && c->pos >= (size_t)h->read_err_after) {
        errno = h->read_errno;
        return -1;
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
    if (h->read_err_after > 0 && c->pos + take > (size_t)h->read_err_after) {
        take = (size_t)h->read_err_after - c->pos;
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

static inline esp_err_t esp_http_client_flush_response(esp_http_client_handle_t c, int *len)
{
    (void)c;
    if (len) *len = 0;
    return ESP_OK;
}

static inline esp_err_t esp_http_client_set_redirection(esp_http_client_handle_t c)
{
    if (!c || c->hop_idx >= g_mock_http.hop_count) return ESP_FAIL;
    g_mock_http.redirect_calls++;
    esp_err_t rerr = g_mock_http.hops[c->hop_idx].redirect_err;
    if (rerr != ESP_OK) return rerr;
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
int  fw_orb_http_get_to_mem(const char *url, const orb_http_header_t *headers, size_t header_count,
                            uint32_t connect_timeout_ms, uint32_t read_timeout_ms,
                            size_t max_bytes, orb_http_response_t *out_resp);
int  fw_orb_http_get_to_file(const char *url, const orb_http_header_t *headers, size_t header_count,
                             uint32_t connect_timeout_ms, uint32_t read_timeout_ms,
                             const char *file_path, int *out_status_code, size_t *out_bytes_written);
