#ifdef ORB_NET_HTTP_HOST_TEST
#define ORB_NET_HTTP_HOST_TEST_IMPL 1
#include "orb_net_http_host_test.h"
#else
#include "orb_platform_net.h"

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_tls_errors.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#endif

static const char *TAG = "orb_net_http";
#define ORB_HTTP_DEFAULT_CONN_MS  10000
#define ORB_HTTP_CHUNK_READ_SZ    4096U
#define ORB_HTTP_GROW_LINEAR_STEP (64U * 1024U)
#define ORB_HTTP_MAX_REDIRECTS    3
#define ORB_HTTP_GET_TX_BUF_SZ    2048

void orb_http_response_free(orb_http_response_t *resp)
{
    if (!resp) return;
    orb_net_free(resp->body);
    resp->body = NULL;
    resp->body_len = 0;
}

static void apply_headers(esp_http_client_handle_t client,
                          const orb_http_header_t *headers,
                          size_t header_count)
{
    for (size_t i = 0; i < header_count; i++) {
        if (headers[i].name && headers[i].value) {
            esp_http_client_set_header(client, headers[i].name, headers[i].value);
        }
    }
}

static bool is_timeout_errno(int err_no)
{
    return (err_no == ETIMEDOUT || err_no == EAGAIN || err_no == EWOULDBLOCK);
}

static inline esp_err_t read_ret_to_esp_err(int64_t ret)
{
    return (ret == -(int64_t)ESP_ERR_HTTP_EAGAIN) ? ESP_ERR_HTTP_EAGAIN : ESP_FAIL;
}

static int classify_client_err(esp_http_client_handle_t client, esp_err_t esp_err, int saved_errno)
{
    int mbedtls_code = 0;
    int cert_flags = 0;
    esp_err_t tls_err = esp_http_client_get_and_clear_last_tls_error(client, &mbedtls_code, &cert_flags);
    int sock_err = esp_http_client_get_errno(client);
    if (sock_err <= 0) sock_err = saved_errno;

    if (esp_err == ESP_ERR_TIMEOUT || esp_err == ESP_ERR_HTTP_EAGAIN ||
        tls_err == ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT ||
        tls_err == ESP_ERR_ESP_TLS_SERVER_HANDSHAKE_TIMEOUT ||
        is_timeout_errno(sock_err)) {
        return ORB_NET_ERR_TIMEOUT;
    }

    if (esp_err == ESP_ERR_HTTP_REDIRECT_DOWNGRADE ||
        (tls_err >= ESP_ERR_ESP_TLS_BASE + 0x10 && tls_err < ESP_ERR_ESP_TLS_BASE + 0x40) ||
        mbedtls_code != 0 || cert_flags != 0) {
        return ORB_NET_ERR_TLS;
    }

    return ORB_NET_ERR_IO;
}

static bool is_redirect_status(int status)
{
    return (status == 301 || status == 302 || status == 303 ||
            status == 307 || status == 308);
}

typedef struct {
    char location_prefix[16];
    bool saw_location;
} get_redirect_ctx_t;

typedef struct {
    char url_before[512];
    char url_after[512];
    char orig_before[256];
    char orig_after[256];
} redirect_origin_scratch_t;

static esp_err_t get_redirect_event_handler(esp_http_client_event_t *evt)
{
    if (!evt || evt->event_id != HTTP_EVENT_ON_HEADER || !evt->user_data ||
        !evt->header_key || !evt->header_value) {
        return ESP_OK;
    }
    if (strcasecmp(evt->header_key, "Location") == 0) {
        get_redirect_ctx_t *rctx = (get_redirect_ctx_t *)evt->user_data;
        const char *val = evt->header_value;
        while (*val == ' ' || *val == '\t') val++;
        snprintf(rctx->location_prefix, sizeof(rctx->location_prefix), "%s", val);
        rctx->saw_location = true;
    }
    return ESP_OK;
}

/* RFC 3986 URI scheme check: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":" */
static bool has_explicit_uri_scheme(const char *s)
{
    if (!s || !isalpha((unsigned char)s[0])) return false;
    for (size_t i = 1; s[i] != '\0'; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == ':') return true;
        if (!(isalnum(c) || c == '+' || c == '-' || c == '.')) return false;
    }
    return false;
}

/* Normalize URL to lowercase "scheme://host:port" (with default ports 443/80). */
static bool extract_normalized_origin(const char *url, char *out, size_t out_cap)
{
    if (!url || !out || out_cap < 16U) return false;
    const char *sep = strstr(url, "://");
    if (!sep || sep == url) return false;

    size_t scheme_len = (size_t)(sep - url);
    if (scheme_len >= 16U) return false;
    char scheme[16];
    for (size_t i = 0; i < scheme_len; i++) {
        scheme[i] = (char)tolower((unsigned char)url[i]);
    }
    scheme[scheme_len] = '\0';

    const char *auth = sep + 3;
    const char *auth_end = auth;
    while (*auth_end && *auth_end != '/' && *auth_end != '?' && *auth_end != '#') {
        auth_end++;
    }
    if (auth_end == auth) return false;

    /* Skip optional userinfo@ inside authority */
    const char *host_start = auth;
    for (const char *p = auth; p < auth_end; p++) {
        if (*p == '@') host_start = p + 1;
    }
    if (host_start >= auth_end) return false;

    const char *host_end = host_start;
    const char *port_start = NULL;
    if (*host_start == '[') {
        /* IPv6 literal */
        host_end = host_start + 1;
        while (host_end < auth_end && *host_end != ']') host_end++;
        if (host_end >= auth_end || *host_end != ']') return false;
        host_end++; /* include ']' */
        if (host_end < auth_end) {
            if (*host_end != ':') return false;
            port_start = host_end + 1;
        }
    } else {
        while (host_end < auth_end && *host_end != ':') host_end++;
        if (host_end < auth_end && *host_end == ':') {
            port_start = host_end + 1;
        }
    }
    size_t host_len = (size_t)(host_end - host_start);
    if (host_len == 0U) return false;

    unsigned long port = 0;
    if (port_start && port_start < auth_end) {
        for (const char *p = port_start; p < auth_end; p++) {
            if (!isdigit((unsigned char)*p)) return false;
            port = port * 10UL + (unsigned long)(*p - '0');
            if (port > 65535UL) return false;
        }
        if (port == 0UL) return false;
    } else if (strcmp(scheme, "https") == 0) {
        port = 443UL;
    } else if (strcmp(scheme, "http") == 0) {
        port = 80UL;
    } else {
        return false;
    }

    size_t pos = 0;
    if (scheme_len + 3U + host_len + 8U >= out_cap) return false;
    memcpy(out + pos, scheme, scheme_len);
    pos += scheme_len;
    memcpy(out + pos, "://", 3U);
    pos += 3U;
    for (size_t i = 0; i < host_len; i++) {
        out[pos++] = (char)tolower((unsigned char)host_start[i]);
    }
    int pn = snprintf(out + pos, out_cap - pos, ":%lu", port);
    if (pn <= 0 || (size_t)pn >= out_cap - pos) return false;
    return true;
}

static int open_get_follow_redirects(esp_http_client_handle_t client,
                                     get_redirect_ctx_t *rctx,
                                     int64_t *out_content_len,
                                     int *out_status_code)
{
    for (int hop = 0; hop <= ORB_HTTP_MAX_REDIRECTS; hop++) {
        if (rctx) {
            rctx->saw_location = false;
            rctx->location_prefix[0] = '\0';
        }

        errno = 0;
        esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            int rc = classify_client_err(client, err, errno);
            ESP_LOGW(TAG, "GET open failed: %s (rc=%d)", esp_err_to_name(err), rc);
            return rc;
        }

        errno = 0;
        int64_t cl = esp_http_client_fetch_headers(client);
        if (cl < 0) {
            int rc = classify_client_err(client, read_ret_to_esp_err(cl), errno);
            ESP_LOGW(TAG, "GET fetch_headers failed (cl=%lld rc=%d)", (long long)cl, rc);
            return rc;
        }

        int st = esp_http_client_get_status_code(client);
        if (is_redirect_status(st)) {
            /* Always close socket and discard cached 3xx body before next hop:
             * never call esp_http_client_flush_response() (can leave raw_len>0 with raw_data==NULL). */
            esp_http_client_close(client);
            (void)esp_http_client_clear_response_buffer(client);

            if (hop >= ORB_HTTP_MAX_REDIRECTS) {
                ESP_LOGW(TAG, "GET redirect (%d) exceeded max hops (%d)", st, ORB_HTTP_MAX_REDIRECTS);
                return ORB_NET_ERR_IO;
            }

            redirect_origin_scratch_t *sc = (redirect_origin_scratch_t *)orb_net_malloc(sizeof(*sc));
            bool have_before = false;
            if (sc) {
                have_before =
                    (esp_http_client_get_url(client, sc->url_before, (int)sizeof(sc->url_before)) == ESP_OK) &&
                    extract_normalized_origin(sc->url_before, sc->orig_before, sizeof(sc->orig_before));
            }

            esp_err_t rerr = esp_http_client_set_redirection(client);
            if (rerr != ESP_OK) {
                orb_net_free(sc);
                int rc = ORB_NET_ERR_IO;
                if (rerr == ESP_ERR_HTTP_REDIRECT_DOWNGRADE) {
                    /* ESP-IDF returns REDIRECT_DOWNGRADE for any non-https:// Location on an HTTPS
                     * origin, including relative paths or empty Location. Report TLS only when an
                     * explicit non-HTTPS scheme (e.g. http://) is present. */
                    bool is_scheme_downgrade =
                        (!rctx || !rctx->saw_location) ? true
                                                       : has_explicit_uri_scheme(rctx->location_prefix);
                    rc = is_scheme_downgrade ? ORB_NET_ERR_TLS : ORB_NET_ERR_IO;
                }
                ESP_LOGW(TAG, "GET redirect (%d) rejected: %s (rc=%d)", st, esp_err_to_name(rerr), rc);
                return rc;
            }

            bool same_origin = false;
            if (sc && have_before) {
                bool have_after =
                    (esp_http_client_get_url(client, sc->url_after, (int)sizeof(sc->url_after)) == ESP_OK) &&
                    extract_normalized_origin(sc->url_after, sc->orig_after, sizeof(sc->orig_after));
                same_origin = (have_after && strcmp(sc->orig_before, sc->orig_after) == 0);
            }
            orb_net_free(sc);

            /* Strip sensitive auth/session headers on cross-origin redirect (fail closed if origin unknown) */
            if (!same_origin) {
                (void)esp_http_client_delete_header(client, "Authorization");
                (void)esp_http_client_delete_header(client, "Proxy-Authorization");
                (void)esp_http_client_delete_header(client, "Cookie");
            }
            continue;
        }

        if (out_content_len) *out_content_len = cl;
        if (out_status_code) *out_status_code = st;
        return ORB_NET_OK;
    }

    return ORB_NET_ERR_IO;
}

static int read_body_to_mem(esp_http_client_handle_t client,
                            int64_t content_len,
                            size_t max_bytes,
                            orb_http_response_t *out_resp)
{
    if (content_len < 0) {
        int rc = classify_client_err(client, read_ret_to_esp_err(content_len), errno);
        out_resp->err = rc;
        return rc;
    }

    if ((uint64_t)content_len >= (uint64_t)SIZE_MAX - 1U ||
        (uint64_t)content_len >= (uint64_t)INT64_MAX - 1U ||
        (max_bytes > 0 && (uint64_t)content_len > (uint64_t)max_bytes)) {
        ESP_LOGW(TAG, "HTTP body too large (%lld > %u B)",
                 (long long)content_len, (unsigned)max_bytes);
        out_resp->err = ORB_NET_ERR_NOMEM;
        return ORB_NET_ERR_NOMEM;
    }

    bool is_chunked = esp_http_client_is_chunked_response(client);
    /* Allow 1 extra probe byte for chunked responses so body_len == max_bytes can read EOF cleanly
     * while body_len == max_bytes + 1 is reliably rejected as ORB_NET_ERR_NOMEM. */
    size_t chunk_cap_limit = 0;
    if (max_bytes > 0) {
        chunk_cap_limit = (max_bytes <= SIZE_MAX - 2U) ? (max_bytes + 2U) : SIZE_MAX;
    }

    size_t cap;
    if (content_len > 0) {
        /* Exact pre-allocation for known Content-Length: avoids any realloc spike */
        cap = (size_t)content_len + 1U;
    } else if (!is_chunked) {
        cap = 1U;
    } else {
        cap = ORB_HTTP_CHUNK_READ_SZ;
        if (chunk_cap_limit > 0 && cap > chunk_cap_limit) {
            cap = chunk_cap_limit;
        }
    }

    uint8_t *buf = (uint8_t *)orb_net_malloc(cap);
    if (!buf) {
        out_resp->err = ORB_NET_ERR_NOMEM;
        return ORB_NET_ERR_NOMEM;
    }

    size_t total = 0;
    for (;;) {
        if (!is_chunked && content_len >= 0 && total >= (size_t)content_len) {
            break;
        }
        /* Grow ONLY when buffer is genuinely full (never pre-double fixed-size buffers) */
        if (total + 1U >= cap) {
            size_t next_cap;
            if (cap < ORB_HTTP_GROW_LINEAR_STEP) {
                next_cap = cap * 2U;
                if (next_cap < ORB_HTTP_CHUNK_READ_SZ) next_cap = ORB_HTTP_CHUNK_READ_SZ;
            } else {
                next_cap = cap + ORB_HTTP_GROW_LINEAR_STEP;
            }
            if (next_cap < cap) {
                /* Overflow guard */
                next_cap = (chunk_cap_limit > 0) ? chunk_cap_limit : cap;
            }
            if (chunk_cap_limit > 0 && next_cap > chunk_cap_limit) {
                next_cap = chunk_cap_limit;
            }
            if (next_cap <= total + 1U) {
                orb_net_free(buf);
                out_resp->err = ORB_NET_ERR_NOMEM;
                return ORB_NET_ERR_NOMEM;
            }
            uint8_t *nb = (uint8_t *)orb_net_realloc(buf, next_cap);
            if (!nb) {
                orb_net_free(buf);
                out_resp->err = ORB_NET_ERR_NOMEM;
                return ORB_NET_ERR_NOMEM;
            }
            buf = nb;
            cap = next_cap;
        }

        size_t to_read = cap - total - 1U;
        if (to_read > ORB_HTTP_CHUNK_READ_SZ) to_read = ORB_HTTP_CHUNK_READ_SZ;

        errno = 0;
        int r = esp_http_client_read(client, (char *)(buf + total), (int)to_read);
        if (r < 0) {
            int rc = classify_client_err(client, read_ret_to_esp_err(r), errno);
            ESP_LOGW(TAG, "HTTP read error at %u/%lld B (rc=%d)",
                     (unsigned)total, (long long)content_len, rc);
            orb_net_free(buf);
            out_resp->err = rc;
            return rc;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) {
                break;
            }
            int rc = classify_client_err(client, ESP_FAIL, errno);
            ESP_LOGW(TAG, "HTTP premature EOF/timeout at %u/%lld B (rc=%d)",
                     (unsigned)total, (long long)content_len, rc);
            orb_net_free(buf);
            out_resp->err = rc;
            return rc;
        }
        total += (size_t)r;
        if (max_bytes > 0 && total > max_bytes) {
            ESP_LOGW(TAG, "HTTP body exceeded max_bytes (%u > %u B)",
                     (unsigned)total, (unsigned)max_bytes);
            orb_net_free(buf);
            out_resp->err = ORB_NET_ERR_NOMEM;
            return ORB_NET_ERR_NOMEM;
        }
    }

    if (!esp_http_client_is_complete_data_received(client) ||
        (content_len > 0 && total < (size_t)content_len)) {
        ESP_LOGW(TAG, "HTTP incomplete body (%u/%lld B)", (unsigned)total, (long long)content_len);
        orb_net_free(buf);
        out_resp->err = ORB_NET_ERR_IO;
        return ORB_NET_ERR_IO;
    }

    buf[total] = '\0';
    out_resp->body = buf;
    out_resp->body_len = total;
    out_resp->err = ORB_NET_OK;
    return ORB_NET_OK;
}

static int read_response_to_mem(esp_http_client_handle_t client,
                                size_t max_bytes,
                                orb_http_response_t *out_resp)
{
    errno = 0;
    int64_t content_len = esp_http_client_fetch_headers(client);
    if (content_len < 0) {
        int rc = classify_client_err(client, read_ret_to_esp_err(content_len), errno);
        ESP_LOGW(TAG, "HTTP fetch_headers failed (cl=%lld rc=%d)", (long long)content_len, rc);
        out_resp->err = rc;
        return rc;
    }
    out_resp->status_code = esp_http_client_get_status_code(client);
    return read_body_to_mem(client, content_len, max_bytes, out_resp);
}

int orb_http_post_json(
    const char              *url,
    const orb_http_header_t *headers,
    size_t                   header_count,
    const char              *json_body,
    size_t                   json_len,
    uint32_t                 connect_timeout_ms,
    uint32_t                 read_timeout_ms,
    orb_http_response_t     *out_resp)
{
    if (!url || !out_resp) return ORB_NET_ERR_INVALID;
    memset(out_resp, 0, sizeof(*out_resp));

    if (strncmp(url, "https://", 8) == 0) {
        orb_net_sntp_sync(connect_timeout_ms ? connect_timeout_ms : ORB_HTTP_DEFAULT_CONN_MS);
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = (int)(read_timeout_ms ? read_timeout_ms : 60000),
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ORB_NET_ERR_NOMEM;

    esp_http_client_set_header(client, "Content-Type", "application/json");
    apply_headers(client, headers, header_count);

    errno = 0;
    esp_err_t err = esp_http_client_open(client, (int)json_len);
    if (err != ESP_OK) {
        int rc = classify_client_err(client, err, errno);
        ESP_LOGE(TAG, "POST open failed: %s (rc=%d)", esp_err_to_name(err), rc);
        esp_http_client_cleanup(client);
        out_resp->err = rc;
        return rc;
    }

    if (json_len > 0 && json_body) {
        errno = 0;
        int wrote = esp_http_client_write(client, json_body, (int)json_len);
        if (wrote < 0 || (size_t)wrote != json_len) {
            int rc = classify_client_err(client, (wrote == 0) ? ESP_ERR_TIMEOUT : ESP_FAIL, errno);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            out_resp->err = rc;
            return rc;
        }
    }

    int rc = read_response_to_mem(client, 4 * 1024 * 1024, out_resp);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return rc;
}

typedef struct {
    char hdr_scratch[512];
    char ct_val[128];
    char closing[96];
} multipart_scratch_t;

int orb_http_post_multipart(
    const char                      *url,
    const orb_http_header_t         *headers,
    size_t                           header_count,
    const orb_http_multipart_part_t *parts,
    size_t                           part_count,
    uint32_t                         connect_timeout_ms,
    uint32_t                         read_timeout_ms,
    orb_http_response_t             *out_resp)
{
    if (!url || !parts || part_count == 0 || !out_resp) return ORB_NET_ERR_INVALID;
    memset(out_resp, 0, sizeof(*out_resp));

    if (strncmp(url, "https://", 8) == 0) {
        orb_net_sntp_sync(connect_timeout_ms ? connect_timeout_ms : ORB_HTTP_DEFAULT_CONN_MS);
    }

    multipart_scratch_t *sc = (multipart_scratch_t *)orb_net_malloc(sizeof(*sc));
    if (!sc) {
        out_resp->err = ORB_NET_ERR_NOMEM;
        return ORB_NET_ERR_NOMEM;
    }

    static const char *boundary = "----OrbBadgeBoundary7MA4YWxkTrZu0gW";
    /* Compute exact total payload size so we can stream directly without doubling PSRAM */
    size_t total_len = 0;
    for (size_t i = 0; i < part_count; i++) {
        int n = 0;
        if (parts[i].filename) {
            n = snprintf(sc->hdr_scratch, sizeof(sc->hdr_scratch),
                         "--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
                         "Content-Type: %s\r\n\r\n",
                         boundary, parts[i].name, parts[i].filename,
                         parts[i].content_type ? parts[i].content_type : "application/octet-stream");
        } else {
            n = snprintf(sc->hdr_scratch, sizeof(sc->hdr_scratch),
                         "--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n",
                         boundary, parts[i].name);
        }
        if (n < 0 || (size_t)n >= sizeof(sc->hdr_scratch)) {
            orb_net_free(sc);
            out_resp->err = ORB_NET_ERR_INVALID;
            return ORB_NET_ERR_INVALID;
        }
        total_len += (size_t)n + parts[i].len + 2; /* trailing \r\n */
    }
    int closing_len = snprintf(sc->closing, sizeof(sc->closing), "--%s--\r\n", boundary);
    total_len += (size_t)closing_len;

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = (int)(read_timeout_ms ? read_timeout_ms : 120000),
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        orb_net_free(sc);
        out_resp->err = ORB_NET_ERR_NOMEM;
        return ORB_NET_ERR_NOMEM;
    }

    snprintf(sc->ct_val, sizeof(sc->ct_val), "multipart/form-data; boundary=%s", boundary);
    esp_http_client_set_header(client, "Content-Type", sc->ct_val);
    apply_headers(client, headers, header_count);

    errno = 0;
    esp_err_t err = esp_http_client_open(client, (int)total_len);
    if (err != ESP_OK) {
        int rc = classify_client_err(client, err, errno);
        ESP_LOGW(TAG, "Multipart POST open failed: %s (rc=%d)", esp_err_to_name(err), rc);
        esp_http_client_cleanup(client);
        orb_net_free(sc);
        out_resp->err = rc;
        return rc;
    }

    bool write_ok = true;
    int write_errno = 0;
    esp_err_t write_esp_err = ESP_FAIL;
    for (size_t i = 0; i < part_count && write_ok; i++) {
        int n = 0;
        if (parts[i].filename) {
            n = snprintf(sc->hdr_scratch, sizeof(sc->hdr_scratch),
                         "--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
                         "Content-Type: %s\r\n\r\n",
                         boundary, parts[i].name, parts[i].filename,
                         parts[i].content_type ? parts[i].content_type : "application/octet-stream");
        } else {
            n = snprintf(sc->hdr_scratch, sizeof(sc->hdr_scratch),
                         "--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n",
                         boundary, parts[i].name);
        }
        errno = 0;
        int wh = esp_http_client_write(client, sc->hdr_scratch, n);
        if (wh != n) {
            write_errno = errno;
            write_esp_err = (wh == 0) ? ESP_ERR_TIMEOUT : ESP_FAIL;
            write_ok = false;
            break;
        }
        size_t off = 0;
        while (off < parts[i].len && write_ok) {
            size_t chunk = parts[i].len - off;
            if (chunk > 4096) chunk = 4096;
            errno = 0;
            int w = esp_http_client_write(client, (const char *)(parts[i].data + off), (int)chunk);
            if (w <= 0) {
                write_errno = errno;
                write_esp_err = (w == 0) ? ESP_ERR_TIMEOUT : ESP_FAIL;
                write_ok = false;
                break;
            }
            off += (size_t)w;
        }
        if (write_ok) {
            errno = 0;
            int wr = esp_http_client_write(client, "\r\n", 2);
            if (wr != 2) {
                write_errno = errno;
                write_esp_err = (wr == 0) ? ESP_ERR_TIMEOUT : ESP_FAIL;
                write_ok = false;
            }
        }
    }
    if (write_ok) {
        errno = 0;
        int wc = esp_http_client_write(client, sc->closing, closing_len);
        if (wc != closing_len) {
            write_errno = errno;
            write_esp_err = (wc == 0) ? ESP_ERR_TIMEOUT : ESP_FAIL;
            write_ok = false;
        }
    }
    orb_net_free(sc);

    int rc = ORB_NET_ERR_IO;
    if (write_ok) {
        rc = read_response_to_mem(client, 2 * 1024 * 1024, out_resp);
    } else {
        rc = classify_client_err(client, write_esp_err, write_errno);
        out_resp->err = rc;
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return rc;
}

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
    int                     *out_status_code)
{
    if (!url || !on_chunk) return ORB_NET_ERR_INVALID;
    if (out_status_code) *out_status_code = 0;

    if (strncmp(url, "https://", 8) == 0) {
        orb_net_sntp_sync(connect_timeout_ms ? connect_timeout_ms : ORB_HTTP_DEFAULT_CONN_MS);
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = (int)(chunk_timeout_ms ? chunk_timeout_ms : 30000),
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ORB_NET_ERR_NOMEM;

    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "Accept", "text/event-stream");
    apply_headers(client, headers, header_count);

    uint64_t t0 = orb_net_now_ms();
    errno = 0;
    esp_err_t err = esp_http_client_open(client, (int)json_len);
    if (err != ESP_OK) {
        int rc = classify_client_err(client, err, errno);
        esp_http_client_cleanup(client);
        return rc;
    }

    if (json_len > 0 && json_body) {
        errno = 0;
        int wrote = esp_http_client_write(client, json_body, (int)json_len);
        if (wrote != (int)json_len) {
            int rc = classify_client_err(client, (wrote == 0) ? ESP_ERR_TIMEOUT : ESP_FAIL, errno);
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return rc;
        }
    }

    errno = 0;
    int64_t cl = esp_http_client_fetch_headers(client);
    if (cl < 0) {
        int rc = classify_client_err(client, read_ret_to_esp_err(cl), errno);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return rc;
    }
    if (out_status_code) {
        *out_status_code = esp_http_client_get_status_code(client);
    }

    uint8_t *buf = (uint8_t *)orb_net_malloc(ORB_HTTP_CHUNK_READ_SZ);
    if (!buf) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ORB_NET_ERR_NOMEM;
    }

    int rc = ORB_NET_OK;
    for (;;) {
        if (total_timeout_ms > 0 && (orb_net_now_ms() - t0) > total_timeout_ms) {
            rc = ORB_NET_ERR_TIMEOUT;
            break;
        }
        errno = 0;
        int r = esp_http_client_read(client, (char *)buf, ORB_HTTP_CHUNK_READ_SZ);
        if (r < 0) {
            rc = classify_client_err(client, read_ret_to_esp_err(r), errno);
            break;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) break;
            rc = classify_client_err(client, ESP_FAIL, errno);
            break;
        }
        if (!on_chunk(buf, (size_t)r, user_data)) {
            rc = ORB_NET_ERR_ABORTED;
            break;
        }
    }

    orb_net_free(buf);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return rc;
}

int orb_http_get_to_mem(
    const char              *url,
    const orb_http_header_t *headers,
    size_t                   header_count,
    uint32_t                 connect_timeout_ms,
    uint32_t                 read_timeout_ms,
    size_t                   max_bytes,
    orb_http_response_t     *out_resp)
{
    if (!url || !out_resp) return ORB_NET_ERR_INVALID;
    memset(out_resp, 0, sizeof(*out_resp));

    if (strncmp(url, "https://", 8) == 0) {
        orb_net_sntp_sync(connect_timeout_ms ? connect_timeout_ms : ORB_HTTP_DEFAULT_CONN_MS);
    }

    get_redirect_ctx_t rctx = {0};
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = (int)(read_timeout_ms ? read_timeout_ms : 60000),
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = get_redirect_event_handler,
        .user_data = &rctx,
        .buffer_size = 4096,
        .buffer_size_tx = ORB_HTTP_GET_TX_BUF_SZ,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ORB_NET_ERR_NOMEM;

    apply_headers(client, headers, header_count);

    int64_t content_len = 0;
    int status_code = 0;
    int rc = open_get_follow_redirects(client, &rctx, &content_len, &status_code);
    out_resp->status_code = status_code;
    if (rc != ORB_NET_OK) {
        out_resp->err = rc;
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return rc;
    }

    rc = read_body_to_mem(client, content_len, max_bytes, out_resp);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return rc;
}

int orb_http_get_to_file(
    const char              *url,
    const orb_http_header_t *headers,
    size_t                   header_count,
    uint32_t                 connect_timeout_ms,
    uint32_t                 read_timeout_ms,
    const char              *file_path,
    int                     *out_status_code,
    size_t                  *out_bytes_written)
{
    if (!url || !file_path) return ORB_NET_ERR_INVALID;
    if (out_status_code) *out_status_code = 0;
    if (out_bytes_written) *out_bytes_written = 0;

    if (strncmp(url, "https://", 8) == 0) {
        orb_net_sntp_sync(connect_timeout_ms ? connect_timeout_ms : ORB_HTTP_DEFAULT_CONN_MS);
    }

    FILE *fp = fopen(file_path, "wb");
    if (!fp) return ORB_NET_ERR_IO;

    get_redirect_ctx_t rctx = {0};
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = (int)(read_timeout_ms ? read_timeout_ms : 60000),
        .crt_bundle_attach = esp_crt_bundle_attach,
        .event_handler = get_redirect_event_handler,
        .user_data = &rctx,
        .buffer_size = 4096,
        .buffer_size_tx = ORB_HTTP_GET_TX_BUF_SZ,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        fclose(fp);
        return ORB_NET_ERR_NOMEM;
    }

    apply_headers(client, headers, header_count);

    int64_t content_len = 0;
    int status_code = 0;
    int rc = open_get_follow_redirects(client, &rctx, &content_len, &status_code);
    if (out_status_code) *out_status_code = status_code;
    if (rc != ORB_NET_OK) {
        fclose(fp);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return rc;
    }

    uint8_t *buf = (uint8_t *)orb_net_malloc(ORB_HTTP_CHUNK_READ_SZ);
    if (!buf) {
        fclose(fp);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ORB_NET_ERR_NOMEM;
    }

    bool is_chunked = esp_http_client_is_chunked_response(client);
    size_t total = 0;
    for (;;) {
        if (!is_chunked && content_len >= 0 && total >= (size_t)content_len) {
            break;
        }
        errno = 0;
        int r = esp_http_client_read(client, (char *)buf, ORB_HTTP_CHUNK_READ_SZ);
        if (r < 0) {
            rc = classify_client_err(client, read_ret_to_esp_err(r), errno);
            break;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) break;
            rc = classify_client_err(client, ESP_FAIL, errno);
            break;
        }
        if (fwrite(buf, 1, (size_t)r, fp) != (size_t)r) {
            rc = ORB_NET_ERR_IO;
            break;
        }
        total += (size_t)r;
    }

    if (rc == ORB_NET_OK &&
        (!esp_http_client_is_complete_data_received(client) ||
         (content_len > 0 && total < (size_t)content_len))) {
        rc = ORB_NET_ERR_IO;
    }

    orb_net_free(buf);
    if (fclose(fp) != 0 && rc == ORB_NET_OK) {
        rc = ORB_NET_ERR_IO;
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (out_bytes_written) *out_bytes_written = total;
    return rc;
}
