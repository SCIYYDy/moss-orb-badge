#include "orb_platform_net.h"

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "orb_net_http";
#define ORB_HTTP_DEFAULT_CONN_MS 10000
#define ORB_HTTP_CHUNK_READ_SZ   4096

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

static int read_response_to_mem(esp_http_client_handle_t client,
                                size_t max_bytes,
                                orb_http_response_t *out_resp)
{
    int64_t content_len = esp_http_client_fetch_headers(client);
    out_resp->status_code = esp_http_client_get_status_code(client);

    size_t cap = (content_len > 0 && content_len < (int64_t)(4 * 1024 * 1024))
                 ? (size_t)content_len + 1
                 : 4096;
    if (max_bytes > 0 && cap > max_bytes + 1) cap = max_bytes + 1;

    uint8_t *buf = (uint8_t *)orb_net_malloc(cap);
    if (!buf) {
        out_resp->err = ORB_NET_ERR_NOMEM;
        return ORB_NET_ERR_NOMEM;
    }

    size_t total = 0;
    while (true) {
        if (total + ORB_HTTP_CHUNK_READ_SZ + 1 > cap) {
            size_t next_cap = cap * 2;
            if (max_bytes > 0 && next_cap > max_bytes + 1) {
                next_cap = max_bytes + 1;
            }
            if (next_cap <= total + 1) {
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
        size_t to_read = cap - total - 1;
        if (to_read > ORB_HTTP_CHUNK_READ_SZ) to_read = ORB_HTTP_CHUNK_READ_SZ;
        int r = esp_http_client_read(client, (char *)(buf + total), (int)to_read);
        if (r < 0) {
            orb_net_free(buf);
            out_resp->err = ORB_NET_ERR_IO;
            return ORB_NET_ERR_IO;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) break;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        total += (size_t)r;
    }

    buf[total] = '\0';
    out_resp->body = buf;
    out_resp->body_len = total;
    out_resp->err = ORB_NET_OK;
    return ORB_NET_OK;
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

    esp_err_t err = esp_http_client_open(client, (int)json_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "POST open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        out_resp->err = ORB_NET_ERR_IO;
        return ORB_NET_ERR_IO;
    }

    if (json_len > 0 && json_body) {
        int wrote = esp_http_client_write(client, json_body, (int)json_len);
        if (wrote < 0 || (size_t)wrote != json_len) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            out_resp->err = ORB_NET_ERR_IO;
            return ORB_NET_ERR_IO;
        }
    }

    int rc = read_response_to_mem(client, 4 * 1024 * 1024, out_resp);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return rc;
}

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

    static const char *boundary = "----OrbBadgeBoundary7MA4YWxkTrZu0gW";
    /* Compute exact total payload size so we can stream directly without doubling PSRAM */
    size_t total_len = 0;
    char hdr_scratch[512];
    for (size_t i = 0; i < part_count; i++) {
        int n = 0;
        if (parts[i].filename) {
            n = snprintf(hdr_scratch, sizeof(hdr_scratch),
                         "--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
                         "Content-Type: %s\r\n\r\n",
                         boundary, parts[i].name, parts[i].filename,
                         parts[i].content_type ? parts[i].content_type : "application/octet-stream");
        } else {
            n = snprintf(hdr_scratch, sizeof(hdr_scratch),
                         "--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n",
                         boundary, parts[i].name);
        }
        total_len += (size_t)n + parts[i].len + 2; /* trailing \r\n */
    }
    char closing[96];
    int closing_len = snprintf(closing, sizeof(closing), "--%s--\r\n", boundary);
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
    if (!client) return ORB_NET_ERR_NOMEM;

    char ct_val[128];
    snprintf(ct_val, sizeof(ct_val), "multipart/form-data; boundary=%s", boundary);
    esp_http_client_set_header(client, "Content-Type", ct_val);
    apply_headers(client, headers, header_count);

    esp_err_t err = esp_http_client_open(client, (int)total_len);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        out_resp->err = ORB_NET_ERR_IO;
        return ORB_NET_ERR_IO;
    }

    bool write_ok = true;
    for (size_t i = 0; i < part_count && write_ok; i++) {
        int n = 0;
        if (parts[i].filename) {
            n = snprintf(hdr_scratch, sizeof(hdr_scratch),
                         "--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\n"
                         "Content-Type: %s\r\n\r\n",
                         boundary, parts[i].name, parts[i].filename,
                         parts[i].content_type ? parts[i].content_type : "application/octet-stream");
        } else {
            n = snprintf(hdr_scratch, sizeof(hdr_scratch),
                         "--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n",
                         boundary, parts[i].name);
        }
        if (esp_http_client_write(client, hdr_scratch, n) != n) write_ok = false;
        size_t off = 0;
        while (off < parts[i].len && write_ok) {
            size_t chunk = parts[i].len - off;
            if (chunk > 4096) chunk = 4096;
            int w = esp_http_client_write(client, (const char *)(parts[i].data + off), (int)chunk);
            if (w <= 0) {
                write_ok = false;
                break;
            }
            off += (size_t)w;
        }
        if (write_ok && esp_http_client_write(client, "\r\n", 2) != 2) write_ok = false;
    }
    if (write_ok && esp_http_client_write(client, closing, closing_len) != closing_len) {
        write_ok = false;
    }

    int rc = ORB_NET_ERR_IO;
    if (write_ok) {
        rc = read_response_to_mem(client, 2 * 1024 * 1024, out_resp);
    } else {
        out_resp->err = ORB_NET_ERR_IO;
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
    esp_err_t err = esp_http_client_open(client, (int)json_len);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return ORB_NET_ERR_IO;
    }

    if (json_len > 0 && json_body) {
        if (esp_http_client_write(client, json_body, (int)json_len) != (int)json_len) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return ORB_NET_ERR_IO;
        }
    }

    (void)esp_http_client_fetch_headers(client);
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
    while (true) {
        if (total_timeout_ms > 0 && (orb_net_now_ms() - t0) > total_timeout_ms) {
            rc = ORB_NET_ERR_TIMEOUT;
            break;
        }
        int r = esp_http_client_read(client, (char *)buf, ORB_HTTP_CHUNK_READ_SZ);
        if (r < 0) {
            rc = ORB_NET_ERR_IO;
            break;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) break;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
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

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = (int)(read_timeout_ms ? read_timeout_ms : 60000),
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ORB_NET_ERR_NOMEM;

    apply_headers(client, headers, header_count);
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        out_resp->err = ORB_NET_ERR_IO;
        return ORB_NET_ERR_IO;
    }

    int rc = read_response_to_mem(client, max_bytes, out_resp);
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

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = (int)(read_timeout_ms ? read_timeout_ms : 60000),
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        fclose(fp);
        return ORB_NET_ERR_NOMEM;
    }

    apply_headers(client, headers, header_count);
    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        fclose(fp);
        esp_http_client_cleanup(client);
        return ORB_NET_ERR_IO;
    }

    (void)esp_http_client_fetch_headers(client);
    if (out_status_code) {
        *out_status_code = esp_http_client_get_status_code(client);
    }

    uint8_t *buf = (uint8_t *)orb_net_malloc(ORB_HTTP_CHUNK_READ_SZ);
    if (!buf) {
        fclose(fp);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ORB_NET_ERR_NOMEM;
    }

    int rc = ORB_NET_OK;
    size_t total = 0;
    while (true) {
        int r = esp_http_client_read(client, (char *)buf, ORB_HTTP_CHUNK_READ_SZ);
        if (r < 0) {
            rc = ORB_NET_ERR_IO;
            break;
        }
        if (r == 0) {
            if (esp_http_client_is_complete_data_received(client)) break;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        if (fwrite(buf, 1, (size_t)r, fp) != (size_t)r) {
            rc = ORB_NET_ERR_IO;
            break;
        }
        total += (size_t)r;
    }

    orb_net_free(buf);
    fclose(fp);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    if (out_bytes_written) *out_bytes_written = total;
    return rc;
}
