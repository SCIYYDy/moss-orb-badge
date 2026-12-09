#include "sim_net.h"
#include "orb_platform.h"

#include <curl/curl.h>
#include <jpeglib.h>
#include <libwebsockets.h>
#include <png.h>
#include <pthread.h>

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SIM_API_KEY_KV_NAME "moss_api_key"
#define SIM_DEFAULT_RX_BUF  (64 * 1024)
#define SIM_DEFAULT_TIMEOUT 10000

/* ---- Memory & Time Helpers ---- */

void *orb_net_malloc(size_t size)
{
    return malloc(size ? size : 1);
}

void *orb_net_calloc(size_t nmemb, size_t size)
{
    return calloc(nmemb ? nmemb : 1, size ? size : 1);
}

void *orb_net_realloc(void *ptr, size_t size)
{
    return realloc(ptr, size ? size : 1);
}

void orb_net_free(void *ptr)
{
    free(ptr);
}

uint64_t orb_net_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

void orb_net_sleep_ms(uint32_t ms)
{
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000U);
    req.tv_nsec = (long)((ms % 1000U) * 1000000U);
    nanosleep(&req, NULL);
}

/* ---- Global Net / Wi-Fi / Provisioning / Credentials State ---- */

static pthread_mutex_t     s_net_mu = PTHREAD_MUTEX_INITIALIZER;
static bool                s_net_inited = false;
static orb_net_status_t    s_status = {
    .state = ORB_WIFI_CONNECTED,
    .ssid = "SimWiFi-5G",
    .ip = "192.168.1.42",
    .rssi = -42,
    .sntp_synced = true,
    .has_api_key = false,
};
static orb_net_prov_info_t s_prov = {
    .active = false,
    .device_name = "ORB_SIM01",
    .pop = "orb2026",
    .transport = "ble",
    .qr_payload = "{\"ver\":\"v1\",\"name\":\"ORB_SIM01\",\"pop\":\"orb2026\",\"transport\":\"ble\"}",
};
static orb_net_status_cb_t s_status_cb = NULL;
static void               *s_status_cb_ud = NULL;
static bool                s_api_key_erased = false;

static void notify_status_locked(void)
{
    orb_net_status_cb_t cb = s_status_cb;
    void *ud = s_status_cb_ud;
    orb_net_status_t snap = s_status;
    pthread_mutex_unlock(&s_net_mu);
    if (cb) {
        cb(&snap, ud);
    }
    pthread_mutex_lock(&s_net_mu);
}

static bool load_key_from_secrets_file(char *buf, size_t buf_size)
{
    char path[512];
    const char *override = getenv("ORB_SECRETS_PATH");
    if (override && override[0] != '\0') {
        snprintf(path, sizeof(path), "%s", override);
    } else {
        const char *home = getenv("HOME");
        if (!home || home[0] == '\0') return false;
        snprintf(path, sizeof(path), "%s/.config/orb-badge/secrets.env", home);
    }

    FILE *fp = fopen(path, "r");
    if (!fp) return false;

    char line[512];
    bool found = false;
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0' || *p == '#') continue;
        if (strncmp(p, "export ", 7) == 0) {
            p += 7;
            while (*p && isspace((unsigned char)*p)) p++;
        }
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = p;
        char *kend = eq - 1;
        while (kend >= k && isspace((unsigned char)*kend)) *kend-- = '\0';
        if (strcmp(k, "MOSS_API_KEY") != 0) continue;

        char *v = eq + 1;
        while (*v && isspace((unsigned char)*v)) v++;
        size_t vlen = strlen(v);
        while (vlen > 0 && isspace((unsigned char)v[vlen - 1])) v[--vlen] = '\0';
        if (vlen >= 2 && ((v[0] == '"' && v[vlen - 1] == '"') ||
                          (v[0] == '\'' && v[vlen - 1] == '\''))) {
            v++;
            vlen -= 2;
            v[vlen] = '\0';
        }
        if (vlen > 0 && vlen < buf_size) {
            memcpy(buf, v, vlen + 1);
            found = true;
            break;
        }
    }
    fclose(fp);
    return found;
}

static bool is_host_secrets_disabled(void)
{
    const char *v = getenv("ORB_DISABLE_HOST_SECRETS");
    if (!v || v[0] == '\0') return false;
    return (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0 || strcasecmp(v, "yes") == 0);
}

bool orb_net_get_api_key(char *buf, size_t buf_size)
{
    if (!buf || buf_size < 2) return false;
    buf[0] = '\0';

    /* 1. Check unified KV store */
    if (orb_platform_kv_get_str(SIM_API_KEY_KV_NAME, buf, buf_size) && buf[0] != '\0') {
        return true;
    }

    if (s_api_key_erased || is_host_secrets_disabled()) {
        return false;
    }

    /* 2. Check environment variable */
    const char *env = getenv("MOSS_API_KEY");
    if (env && env[0] != '\0' && strlen(env) < buf_size) {
        snprintf(buf, buf_size, "%s", env);
        return true;
    }

    /* 3. Fallback to ~/.config/orb-badge/secrets.env */
    if (load_key_from_secrets_file(buf, buf_size) && buf[0] != '\0') {
        return true;
    }
    return false;
}

bool orb_net_set_api_key(const char *api_key)
{
    if (!api_key || api_key[0] == '\0') return false;
    s_api_key_erased = false;
    bool ok = orb_platform_kv_set_str(SIM_API_KEY_KV_NAME, api_key);
    pthread_mutex_lock(&s_net_mu);
    s_status.has_api_key = ok || orb_net_has_api_key();
    notify_status_locked();
    pthread_mutex_unlock(&s_net_mu);
    return ok;
}

bool orb_net_has_api_key(void)
{
    char tmp[256];
    bool ok = orb_net_get_api_key(tmp, sizeof(tmp));
    memset(tmp, 0, sizeof(tmp));
    return ok;
}

bool orb_net_clear_api_key(void)
{
#ifdef ORB_SIM_WS_TEST_HOOKS
    bool ok = orb_platform_kv_erase(SIM_API_KEY_KV_NAME);
#else
    orb_kv_err_t er = orb_platform_kv_erase_ex(SIM_API_KEY_KV_NAME);
    bool ok = (er == ORB_KV_OK || er == ORB_KV_NOT_FOUND);
    if (ok) {
        char probe[8];
        orb_kv_err_t gr = orb_platform_kv_get_str_ex(SIM_API_KEY_KV_NAME, probe, sizeof(probe));
        memset(probe, 0, sizeof(probe));
        ok = (gr == ORB_KV_NOT_FOUND);
    }
#endif
    if (!ok) {
        return false;
    }
    pthread_mutex_lock(&s_net_mu);
    s_api_key_erased = true;
    s_status.has_api_key = false;
    notify_status_locked();
    pthread_mutex_unlock(&s_net_mu);
    return true;
}

bool orb_net_clear_wifi(void)
{
    pthread_mutex_lock(&s_net_mu);
    s_prov.active = false;
    s_status.state = ORB_WIFI_DISCONNECTED;
    s_status.ssid[0] = '\0';
    s_status.ip[0] = '\0';
    s_status.rssi = 0;
    notify_status_locked();
    pthread_mutex_unlock(&s_net_mu);
    return true;
}

int orb_net_init(void)
{
    pthread_mutex_lock(&s_net_mu);
    if (!s_net_inited) {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        lws_set_log_level(LLL_ERR, NULL);
        s_net_inited = true;
    }
    s_status.has_api_key = orb_net_has_api_key();
    s_status.sntp_synced = true;
    pthread_mutex_unlock(&s_net_mu);
    return ORB_NET_OK;
}

void orb_net_deinit(void)
{
    pthread_mutex_lock(&s_net_mu);
    if (s_net_inited) {
        curl_global_cleanup();
        s_net_inited = false;
    }
    pthread_mutex_unlock(&s_net_mu);
}

void orb_net_get_status(orb_net_status_t *out)
{
    if (!out) return;
    pthread_mutex_lock(&s_net_mu);
    s_status.has_api_key = orb_net_has_api_key();
    *out = s_status;
    pthread_mutex_unlock(&s_net_mu);
}

bool orb_net_get_prov_info(orb_net_prov_info_t *out)
{
    if (!out) return false;
    pthread_mutex_lock(&s_net_mu);
    *out = s_prov;
    bool active = s_prov.active;
    pthread_mutex_unlock(&s_net_mu);
    return active;
}

int orb_net_start_provisioning(bool force_reset)
{
    (void)force_reset;
    pthread_mutex_lock(&s_net_mu);
    s_prov.active = true;
    s_status.state = ORB_WIFI_PROVISIONING;
    notify_status_locked();
    pthread_mutex_unlock(&s_net_mu);
    return ORB_NET_OK;
}

void orb_net_stop_provisioning(void)
{
    pthread_mutex_lock(&s_net_mu);
    s_prov.active = false;
    if (s_status.state == ORB_WIFI_PROVISIONING) {
        s_status.state = ORB_WIFI_CONNECTED;
    }
    notify_status_locked();
    pthread_mutex_unlock(&s_net_mu);
}

bool orb_net_sntp_sync(uint32_t timeout_ms)
{
    (void)timeout_ms;
    pthread_mutex_lock(&s_net_mu);
    s_status.sntp_synced = true;
    pthread_mutex_unlock(&s_net_mu);
    return true;
}

void orb_net_set_status_cb(orb_net_status_cb_t cb, void *user_data)
{
    pthread_mutex_lock(&s_net_mu);
    s_status_cb = cb;
    s_status_cb_ud = user_data;
    pthread_mutex_unlock(&s_net_mu);
}

void sim_net_set_mock_state(orb_net_wifi_state_t state, const char *ssid, const char *ip)
{
    pthread_mutex_lock(&s_net_mu);
    s_status.state = state;
    s_prov.active = (state == ORB_WIFI_PROVISIONING);
    if (ssid) {
        snprintf(s_status.ssid, sizeof(s_status.ssid), "%s", ssid);
    }
    if (ip) {
        snprintf(s_status.ip, sizeof(s_status.ip), "%s", ip);
    }
    s_status.has_api_key = orb_net_has_api_key();
    notify_status_locked();
    pthread_mutex_unlock(&s_net_mu);
}

/* ---- HTTP(S) Implementation via libcurl ---- */

void orb_http_response_free(orb_http_response_t *resp)
{
    if (!resp) return;
    if (resp->body) {
        orb_net_free(resp->body);
        resp->body = NULL;
    }
    resp->body_len = 0;
}

typedef struct {
    uint8_t *buf;
    size_t   len;
    size_t   cap;
    size_t   max_bytes;
    bool     oom;
} curl_mem_buf_t;

static size_t curl_write_mem_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    size_t n = size * nmemb;
    curl_mem_buf_t *m = (curl_mem_buf_t *)userdata;
    if (n == 0) return 0;
    if (m->max_bytes > 0 && m->len + n > m->max_bytes) {
        m->oom = true;
        return 0;
    }
    if (m->len + n + 1 > m->cap) {
        size_t new_cap = m->cap ? m->cap * 2 : 4096;
        while (new_cap < m->len + n + 1) new_cap *= 2;
        uint8_t *nb = (uint8_t *)orb_net_realloc(m->buf, new_cap);
        if (!nb) {
            m->oom = true;
            return 0;
        }
        m->buf = nb;
        m->cap = new_cap;
    }
    memcpy(m->buf + m->len, ptr, n);
    m->len += n;
    m->buf[m->len] = '\0';
    return n;
}

typedef struct {
    orb_http_stream_cb_t cb;
    void                *ud;
    bool                 aborted;
} curl_stream_ctx_t;

static size_t curl_write_stream_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    size_t n = size * nmemb;
    curl_stream_ctx_t *sc = (curl_stream_ctx_t *)userdata;
    if (n == 0) return 0;
    if (!sc->cb((const uint8_t *)ptr, n, sc->ud)) {
        sc->aborted = true;
        return 0;
    }
    return n;
}

typedef struct {
    FILE  *fp;
    size_t written;
} curl_file_ctx_t;

static size_t curl_write_file_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    curl_file_ctx_t *fc = (curl_file_ctx_t *)userdata;
    size_t n = fwrite(ptr, size, nmemb, fc->fp);
    fc->written += n * size;
    return n * size;
}

static struct curl_slist *build_curl_headers(const orb_http_header_t *headers,
                                             size_t count,
                                             const char *extra_content_type)
{
    struct curl_slist *list = NULL;
    bool has_ct = false;
    for (size_t i = 0; i < count; i++) {
        if (!headers[i].name || !headers[i].value) continue;
        if (strcasecmp(headers[i].name, "Content-Type") == 0) {
            has_ct = true;
        }
        size_t need = strlen(headers[i].name) + strlen(headers[i].value) + 4;
        char *line = (char *)malloc(need);
        if (!line) continue;
        snprintf(line, need, "%s: %s", headers[i].name, headers[i].value);
        list = curl_slist_append(list, line);
        free(line);
    }
    if (extra_content_type && !has_ct) {
        size_t need = strlen(extra_content_type) + 20;
        char *line = (char *)malloc(need);
        if (line) {
            snprintf(line, need, "Content-Type: %s", extra_content_type);
            list = curl_slist_append(list, line);
            free(line);
        }
    }
    return list;
}

static int curl_err_to_orb(CURLcode rc)
{
    switch (rc) {
        case CURLE_OK: return ORB_NET_OK;
        case CURLE_OPERATION_TIMEDOUT: return ORB_NET_ERR_TIMEOUT;
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:
        case CURLE_SSL_CACERT_BADFILE:
            return ORB_NET_ERR_TLS;
        case CURLE_OUT_OF_MEMORY: return ORB_NET_ERR_NOMEM;
        default: return ORB_NET_ERR_IO;
    }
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

    CURL *curl = curl_easy_init();
    if (!curl) return ORB_NET_ERR_NOMEM;

    curl_mem_buf_t mem = {0};
    struct curl_slist *hdrs = build_curl_headers(headers, header_count, "application/json");
    hdrs = curl_slist_append(hdrs, "Expect:");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body ? json_body : "");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)json_len);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_mem_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &mem);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     (long)(connect_timeout_ms ? connect_timeout_ms : SIM_DEFAULT_TIMEOUT));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS,
                     (long)(read_timeout_ms ? read_timeout_ms : 60000));

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    out_resp->status_code = (int)status;
    out_resp->body = mem.buf;
    out_resp->body_len = mem.len;
    out_resp->err = mem.oom ? ORB_NET_ERR_NOMEM : curl_err_to_orb(rc);
    return out_resp->err;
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

    CURL *curl = curl_easy_init();
    if (!curl) return ORB_NET_ERR_NOMEM;

    curl_mime *mime = curl_mime_init(curl);
    for (size_t i = 0; i < part_count; i++) {
        curl_mimepart *p = curl_mime_addpart(mime);
        curl_mime_name(p, parts[i].name);
        if (parts[i].filename) {
            curl_mime_filename(p, parts[i].filename);
        }
        if (parts[i].content_type) {
            curl_mime_type(p, parts[i].content_type);
        }
        curl_mime_data(p, (const char *)parts[i].data, parts[i].len);
    }

    curl_mem_buf_t mem = {0};
    struct curl_slist *hdrs = build_curl_headers(headers, header_count, NULL);
    hdrs = curl_slist_append(hdrs, "Expect:");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_mem_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &mem);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     (long)(connect_timeout_ms ? connect_timeout_ms : SIM_DEFAULT_TIMEOUT));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS,
                     (long)(read_timeout_ms ? read_timeout_ms : 120000));

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

    curl_mime_free(mime);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    out_resp->status_code = (int)status;
    out_resp->body = mem.buf;
    out_resp->body_len = mem.len;
    out_resp->err = mem.oom ? ORB_NET_ERR_NOMEM : curl_err_to_orb(rc);
    return out_resp->err;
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

    CURL *curl = curl_easy_init();
    if (!curl) return ORB_NET_ERR_NOMEM;

    curl_stream_ctx_t sc = {.cb = on_chunk, .ud = user_data, .aborted = false};
    struct curl_slist *hdrs = build_curl_headers(headers, header_count, "application/json");
    hdrs = curl_slist_append(hdrs, "Expect:");
    hdrs = curl_slist_append(hdrs, "Accept: text/event-stream");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body ? json_body : "");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)json_len);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_stream_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sc);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 16384L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     (long)(connect_timeout_ms ? connect_timeout_ms : SIM_DEFAULT_TIMEOUT));
    if (total_timeout_ms > 0) {
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, (long)total_timeout_ms);
    }
    if (chunk_timeout_ms > 0) {
        long sec = (long)((chunk_timeout_ms + 999) / 1000);
        if (sec < 1) sec = 1;
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, sec);
    }

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    if (out_status_code) *out_status_code = (int)status;

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (sc.aborted) return ORB_NET_ERR_ABORTED;
    return curl_err_to_orb(rc);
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

    CURL *curl = curl_easy_init();
    if (!curl) return ORB_NET_ERR_NOMEM;

    curl_mem_buf_t mem = {.max_bytes = max_bytes};
    struct curl_slist *hdrs = build_curl_headers(headers, header_count, NULL);

    curl_easy_setopt(curl, CURLOPT_URL, url);
    if (hdrs) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_mem_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &mem);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     (long)(connect_timeout_ms ? connect_timeout_ms : SIM_DEFAULT_TIMEOUT));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS,
                     (long)(read_timeout_ms ? read_timeout_ms : 60000));

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

    if (hdrs) curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    out_resp->status_code = (int)status;
    out_resp->body = mem.buf;
    out_resp->body_len = mem.len;
    out_resp->err = mem.oom ? ORB_NET_ERR_NOMEM : curl_err_to_orb(rc);
    return out_resp->err;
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

    FILE *fp = fopen(file_path, "wb");
    if (!fp) return ORB_NET_ERR_IO;

    CURL *curl = curl_easy_init();
    if (!curl) {
        fclose(fp);
        return ORB_NET_ERR_NOMEM;
    }

    curl_file_ctx_t fc = {.fp = fp, .written = 0};
    struct curl_slist *hdrs = build_curl_headers(headers, header_count, NULL);

    curl_easy_setopt(curl, CURLOPT_URL, url);
    if (hdrs) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_file_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &fc);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS,
                     (long)(connect_timeout_ms ? connect_timeout_ms : SIM_DEFAULT_TIMEOUT));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS,
                     (long)(read_timeout_ms ? read_timeout_ms : 60000));

    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

    fclose(fp);
    if (hdrs) curl_slist_free_all(hdrs);
    curl_easy_cleanup(curl);

    if (out_status_code) *out_status_code = (int)status;
    if (out_bytes_written) *out_bytes_written = fc.written;
    return curl_err_to_orb(rc);
}

/* ---- WebSocket Client via libwebsockets ---- */

#define SIM_WS_TX_MAX_ITEMS          48U
#define SIM_WS_TX_CTRL_RESERVE_ITEMS 16U
#define SIM_WS_TX_AUDIO_MAX_ITEMS    (SIM_WS_TX_MAX_ITEMS - SIM_WS_TX_CTRL_RESERVE_ITEMS)
#define SIM_WS_TX_MAX_BYTES          (96U * 1024U)
#define SIM_WS_TX_CTRL_RESERVE_BYTES (24U * 1024U)
#define SIM_WS_TX_AUDIO_MAX_BYTES    (SIM_WS_TX_MAX_BYTES - SIM_WS_TX_CTRL_RESERVE_BYTES)

typedef struct ws_tx_node {
    struct ws_tx_node *next;
    uint8_t           *buf;   /* LWS_PRE + payload */
    size_t             len;
    bool               binary;
    orb_ws_tx_class_t  tx_class;
} ws_tx_node_t;

typedef struct {
    char *name_colon;
    char *value;
} ws_hdr_copy_t;

struct orb_ws {
    struct lws_context *ctx;
    struct lws         *wsi;
    pthread_t           thread;
    bool                thread_started;
    pthread_mutex_t     mu;
    pthread_mutex_t     ctx_mu;

    char           host[256];
    char           path[1024];
    int            port;
    bool           use_ssl;
    ws_hdr_copy_t *headers;
    size_t         header_count;
    uint32_t       connect_timeout_ms;

    orb_ws_event_cb_t     on_event;
    orb_ws_tx_result_cb_t on_tx_result;
    void                 *user_data;

    bool     connected;
    bool     closing;
    bool     closed_notified;
    bool     stop_requested;
    bool     destroy_requested;
    bool     close_requested;
    bool     close_frame_sent;
    bool     peer_closed;
    uint16_t req_close_code;
    char     req_close_reason[128];

    uint16_t last_close_code;
    char     last_close_reason[128];

    /* Bounded TX FIFO protected by mu (with reserved CONTROL quota) */
    ws_tx_node_t     *tx_head;
    ws_tx_node_t     *tx_tail;
    size_t            tx_count;
    size_t            tx_audio_count;
    size_t            tx_bytes;
    size_t            tx_audio_bytes;
    orb_ws_tx_stats_t tx_stats;

    /* RX reassembly buffer (accessed only from LWS service thread) */
    uint8_t *rx_buf;
    size_t   rx_cap;
    size_t   rx_len;
    bool     rx_is_binary;
};

static bool parse_ws_url(const char *url, bool *use_ssl, char *host, size_t host_sz,
                         int *port, char *path, size_t path_sz)
{
    const char *p = NULL;
    if (strncmp(url, "wss://", 6) == 0) {
        *use_ssl = true;
        *port = 443;
        p = url + 6;
    } else if (strncmp(url, "ws://", 5) == 0) {
        *use_ssl = false;
        *port = 80;
        p = url + 5;
    } else {
        return false;
    }

    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : (p + strlen(p));
    const char *colon = memchr(p, ':', (size_t)(host_end - p));
    size_t hlen = colon ? (size_t)(colon - p) : (size_t)(host_end - p);
    if (hlen == 0 || hlen >= host_sz) return false;

    memcpy(host, p, hlen);
    host[hlen] = '\0';

    if (colon) {
        *port = atoi(colon + 1);
        if (*port <= 0 || *port > 65535) return false;
    }

    if (slash) {
        snprintf(path, path_sz, "%s", slash);
    } else {
        snprintf(path, path_sz, "/");
    }
    return true;
}

static ws_tx_node_t *ws_detach_tx_queue_locked(orb_ws_t *ws)
{
    ws_tx_node_t *head = ws->tx_head;
    ws->tx_head = ws->tx_tail = NULL;
    ws->tx_count = 0;
    ws->tx_audio_count = 0;
    ws->tx_bytes = 0;
    ws->tx_audio_bytes = 0;
    for (ws_tx_node_t *n = head; n != NULL; n = n->next) {
        ws->tx_stats.dropped_on_close++;
    }
    return head;
}

static void ws_free_detached_tx_queue(orb_ws_t *ws, ws_tx_node_t *n,
                                      orb_ws_tx_result_cb_t tx_cb, void *ud)
{
    while (n) {
        ws_tx_node_t *next = n->next;
        if (tx_cb) {
            orb_ws_tx_result_t res = {
                .tx_class = n->tx_class,
                .binary = n->binary,
                .len = n->len,
                .outcome = ORB_WS_TX_OUTCOME_DROPPED,
                .err_code = ORB_NET_ERR_CLOSED,
            };
            tx_cb(ws, &res, ud);
        }
        free(n->buf);
        free(n);
        n = next;
    }
}

static bool sim_ws_write_ok(int wrote, size_t len)
{
    /* Match lws_write() & ESP-IDF esp_websocket_client_send_*() semantics:
     * negative return OR fewer bytes than requested (including 0 for len > 0)
     * indicates a transport write failure. */
    return wrote >= 0 && (size_t)wrote >= len;
}

#ifdef ORB_SIM_WS_TEST_HOOKS
extern int orb_sim_ws_test_lws_write(struct lws *wsi, unsigned char *buf, size_t len,
                                     enum lws_write_protocol proto);
#define SIM_LWS_WRITE(wsi, buf, len, proto) orb_sim_ws_test_lws_write((wsi), (buf), (len), (proto))
#else
#define SIM_LWS_WRITE(wsi, buf, len, proto) lws_write((wsi), (buf), (len), (proto))
#endif

static void ws_cancel_service_safe(orb_ws_t *ws)
{
    if (!ws) return;
    pthread_mutex_lock(&ws->ctx_mu);
    if (ws->ctx) {
        lws_cancel_service(ws->ctx);
    }
    pthread_mutex_unlock(&ws->ctx_mu);
}

static int lws_client_cb(struct lws *wsi, enum lws_callback_reasons reason,
                         void *user, void *in, size_t len)
{
    (void)user;
    struct lws_context *ctx = lws_get_context(wsi);
    orb_ws_t *ws = ctx ? (orb_ws_t *)lws_context_user(ctx) : NULL;
    if (!ws) return 0;

    switch (reason) {
        case LWS_CALLBACK_CLIENT_APPEND_HANDSHAKE_HEADER: {
            unsigned char **p = (unsigned char **)in;
            unsigned char *end = (*p) + len;
            for (size_t i = 0; i < ws->header_count; i++) {
                if (lws_add_http_header_by_name(
                        wsi,
                        (const unsigned char *)ws->headers[i].name_colon,
                        (const unsigned char *)ws->headers[i].value,
                        (int)strlen(ws->headers[i].value),
                        p, end)) {
                    return -1;
                }
            }
            break;
        }

        case LWS_CALLBACK_CLIENT_ESTABLISHED: {
            pthread_mutex_lock(&ws->mu);
            bool abort_early = ws->closing || ws->stop_requested || ws->destroy_requested;
            if (!abort_early) {
                ws->wsi = wsi;
                ws->connected = true;
            }
            bool has_tx = (!abort_early && (ws->tx_head != NULL || ws->close_requested));
            pthread_mutex_unlock(&ws->mu);

            if (abort_early) {
                return -1;
            }

            if (ws->on_event) {
                orb_ws_event_t ev = {.type = ORB_WS_EVT_CONNECTED};
                ws->on_event(ws, &ev, ws->user_data);
            }
            if (has_tx) {
                lws_callback_on_writable(wsi);
            }
            break;
        }

        case LWS_CALLBACK_CLIENT_WRITEABLE: {
            pthread_mutex_lock(&ws->mu);
            ws_tx_node_t *node = ws->tx_head;
            if (node) {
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
            } else if (ws->close_requested) {
                uint16_t code = ws->req_close_code ? ws->req_close_code : 1000;
                char rsn[128];
                snprintf(rsn, sizeof(rsn), "%s", ws->req_close_reason);
                ws->close_requested = false;
                ws->close_frame_sent = true;
                ws->last_close_code = code;
                snprintf(ws->last_close_reason, sizeof(ws->last_close_reason), "%s", rsn);
                pthread_mutex_unlock(&ws->mu);
                lws_close_reason(wsi, (enum lws_close_status)code,
                                 (unsigned char *)rsn, strlen(rsn));
                return -1;
            }
            bool more = (ws->tx_head != NULL || ws->close_requested);
            pthread_mutex_unlock(&ws->mu);

            if (node) {
                enum lws_write_protocol proto = node->binary ? LWS_WRITE_BINARY : LWS_WRITE_TEXT;
                int wrote = SIM_LWS_WRITE(wsi, node->buf + LWS_PRE, node->len, proto);
                bool ok = sim_ws_write_ok(wrote, node->len);

                pthread_mutex_lock(&ws->mu);
                if (ok) {
                    if (node->tx_class == ORB_WS_TX_AUDIO) ws->tx_stats.sent_audio++;
                    else ws->tx_stats.sent_control++;
                } else {
                    if (node->tx_class == ORB_WS_TX_AUDIO) ws->tx_stats.failed_audio++;
                    else ws->tx_stats.failed_control++;
                    ws->connected = false;
                    ws->closing = false;
                    ws->stop_requested = true;
                    if (ws->last_close_code == 0) {
                        ws->last_close_code = 1006;
                    }
                }
                orb_ws_tx_result_cb_t tx_cb = ws->destroy_requested ? NULL : ws->on_tx_result;
                void *ud = ws->user_data;
                pthread_mutex_unlock(&ws->mu);

                if (tx_cb) {
                    orb_ws_tx_result_t res = {
                        .tx_class = node->tx_class,
                        .binary = node->binary,
                        .len = node->len,
                        .outcome = ok ? ORB_WS_TX_OUTCOME_SENT : ORB_WS_TX_OUTCOME_FAILED,
                        .err_code = ok ? ORB_NET_OK : ORB_NET_ERR_IO,
                    };
                    tx_cb(ws, &res, ud);
                }

                free(node->buf);
                free(node);
                if (!ok) {
                    return -1;
                }
            }
            if (more) {
                lws_callback_on_writable(wsi);
            }
            break;
        }

        case LWS_CALLBACK_CLIENT_RECEIVE: {
            if (lws_is_first_fragment(wsi)) {
                ws->rx_len = 0;
                ws->rx_is_binary = (lws_frame_is_binary(wsi) != 0);
            }
            if (len > 0) {
                if (ws->rx_len + len + 1 > ws->rx_cap) {
                    size_t new_cap = ws->rx_cap ? ws->rx_cap * 2 : SIM_DEFAULT_RX_BUF;
                    while (new_cap < ws->rx_len + len + 1) new_cap *= 2;
                    uint8_t *nb = (uint8_t *)orb_net_realloc(ws->rx_buf, new_cap);
                    if (nb) {
                        ws->rx_buf = nb;
                        ws->rx_cap = new_cap;
                    } else {
                        ws->rx_len = 0;
                        break;
                    }
                }
                memcpy(ws->rx_buf + ws->rx_len, in, len);
                ws->rx_len += len;
            }
            if (lws_is_final_fragment(wsi)) {
                if (ws->rx_buf) {
                    ws->rx_buf[ws->rx_len] = '\0';
                }
                if (ws->on_event) {
                    orb_ws_event_t ev = {
                        .type = ws->rx_is_binary ? ORB_WS_EVT_BINARY : ORB_WS_EVT_TEXT,
                        .data = ws->rx_buf,
                        .len = ws->rx_len,
                    };
                    ws->on_event(ws, &ev, ws->user_data);
                }
                ws->rx_len = 0;
            }
            break;
        }

        case LWS_CALLBACK_WS_PEER_INITIATED_CLOSE: {
            pthread_mutex_lock(&ws->mu);
            ws->peer_closed = true;
            if (in && len >= 2) {
                const uint8_t *b = (const uint8_t *)in;
                ws->last_close_code = (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
                size_t rlen = len - 2;
                if (rlen >= sizeof(ws->last_close_reason)) rlen = sizeof(ws->last_close_reason) - 1;
                memcpy(ws->last_close_reason, b + 2, rlen);
                ws->last_close_reason[rlen] = '\0';
            }
            pthread_mutex_unlock(&ws->mu);
            break;
        }

        case LWS_CALLBACK_CLIENT_CONNECTION_ERROR: {
            char msg[160] = "connection error";
            if (in && len > 0) {
                size_t n = len < sizeof(msg) - 1 ? len : sizeof(msg) - 1;
                memcpy(msg, in, n);
                msg[n] = '\0';
            }
            pthread_mutex_lock(&ws->mu);
            ws->connected = false;
            ws->closing = false;
            ws->wsi = NULL;
            ws_tx_node_t *dropped = ws_detach_tx_queue_locked(ws);
            orb_ws_tx_result_cb_t tx_cb = ws->destroy_requested ? NULL : ws->on_tx_result;
            void *tx_ud = ws->user_data;
            bool should_close = !ws->closed_notified && !ws->destroy_requested;
            ws->closed_notified = true;
            ws->stop_requested = true;
            pthread_mutex_unlock(&ws->mu);

            if (dropped) {
                ws_free_detached_tx_queue(ws, dropped, tx_cb, tx_ud);
            }

            if (ws->on_event) {
                orb_ws_event_t e = {
                    .type = ORB_WS_EVT_ERROR,
                    .err_code = ORB_NET_ERR_IO,
                    .err_msg = msg,
                };
                ws->on_event(ws, &e, ws->user_data);
                if (should_close) {
                    orb_ws_event_t c = {
                        .type = ORB_WS_EVT_CLOSED,
                        .close_code = 1006,
                        .close_reason = msg,
                    };
                    ws->on_event(ws, &c, ws->user_data);
                }
            }
            break;
        }

        case LWS_CALLBACK_CLIENT_CLOSED: {
            pthread_mutex_lock(&ws->mu);
            ws->connected = false;
            ws->closing = false;
            ws->wsi = NULL;
            ws_tx_node_t *dropped = ws_detach_tx_queue_locked(ws);
            orb_ws_tx_result_cb_t tx_cb = ws->destroy_requested ? NULL : ws->on_tx_result;
            void *tx_ud = ws->user_data;
            uint16_t code = ws->last_close_code
                                ? ws->last_close_code
                                : ((ws->close_frame_sent || ws->peer_closed) ? 1000 : 1006);
            char rsn[128];
            snprintf(rsn, sizeof(rsn), "%s", ws->last_close_reason);
            bool notify = !ws->closed_notified && !ws->destroy_requested;
            ws->closed_notified = true;
            ws->stop_requested = true;
            pthread_mutex_unlock(&ws->mu);

            if (dropped) {
                ws_free_detached_tx_queue(ws, dropped, tx_cb, tx_ud);
            }

            if (notify && ws->on_event) {
                orb_ws_event_t c = {
                    .type = ORB_WS_EVT_CLOSED,
                    .close_code = code,
                    .close_reason = rsn,
                };
                ws->on_event(ws, &c, ws->user_data);
            }
            break;
        }

        case LWS_CALLBACK_EVENT_WAIT_CANCELLED: {
            pthread_mutex_lock(&ws->mu);
            struct lws *w = ws->wsi;
            bool need_write = (w && ws->connected && (ws->tx_head != NULL || ws->close_requested));
            pthread_mutex_unlock(&ws->mu);
            if (need_write) {
                lws_callback_on_writable(w);
            }
            break;
        }

        default:
            break;
    }
    return 0;
}

static void sim_ws_notify_closed_once(orb_ws_t *ws, uint16_t code, const char *reason)
{
    if (!ws) return;
    pthread_mutex_lock(&ws->mu);
    ws->connected = false;
    ws->closing = false;
    ws->wsi = NULL;
    bool notify = !ws->closed_notified && !ws->destroy_requested;
    if (notify) {
        ws->closed_notified = true;
    }
    ws_tx_node_t *dropped = ws_detach_tx_queue_locked(ws);
    orb_ws_tx_result_cb_t tx_cb = ws->destroy_requested ? NULL : ws->on_tx_result;
    void *ud = ws->user_data;
    uint16_t final_code = code ? code : (ws->last_close_code ? ws->last_close_code : 1006);
    char rsn[128];
    snprintf(rsn, sizeof(rsn), "%s",
             (reason && reason[0]) ? reason : ws->last_close_reason);
    pthread_mutex_unlock(&ws->mu);

    if (dropped) {
        ws_free_detached_tx_queue(ws, dropped, tx_cb, ud);
    }

    if (notify && ws->on_event) {
        orb_ws_event_t c = {
            .type = ORB_WS_EVT_CLOSED,
            .close_code = final_code,
            .close_reason = rsn,
        };
        ws->on_event(ws, &c, ws->user_data);
    }
}

static void *ws_thread_main(void *arg)
{
    orb_ws_t *ws = (orb_ws_t *)arg;

    struct lws_protocols protocols[] = {
        {
            .name = "orb-ws",
            .callback = lws_client_cb,
            .per_session_data_size = 0,
            .rx_buffer_size = 16384,
        },
        LWS_PROTOCOL_LIST_TERM
    };

    struct lws_context_creation_info info;
    memset(&info, 0, sizeof(info));
    info.port = CONTEXT_PORT_NO_LISTEN;
    info.protocols = protocols;
    info.options = LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
    info.user = ws;

    struct lws_context *ctx = lws_create_context(&info);
    pthread_mutex_lock(&ws->ctx_mu);
    ws->ctx = ctx;
    pthread_mutex_unlock(&ws->ctx_mu);
    if (!ctx) {
        if (ws->on_event) {
            orb_ws_event_t e = {.type = ORB_WS_EVT_ERROR, .err_code = ORB_NET_ERR_IO, .err_msg = "lws_create_context failed"};
            ws->on_event(ws, &e, ws->user_data);
        }
        sim_ws_notify_closed_once(ws, 1006, "lws_create_context failed");
        return NULL;
    }

    struct lws_client_connect_info ccinfo;
    memset(&ccinfo, 0, sizeof(ccinfo));
    ccinfo.context = ctx;
    ccinfo.address = ws->host;
    ccinfo.port = ws->port;
    ccinfo.path = ws->path;
    ccinfo.host = ws->host;
    ccinfo.origin = ws->host;
    ccinfo.protocol = protocols[0].name;
    ccinfo.ssl_connection = ws->use_ssl ? LCCSCF_USE_SSL : 0;

    ws->wsi = lws_client_connect_via_info(&ccinfo);
    if (!ws->wsi) {
        pthread_mutex_lock(&ws->ctx_mu);
        ws->ctx = NULL;
        pthread_mutex_unlock(&ws->ctx_mu);
        lws_context_destroy(ctx);
        if (ws->on_event) {
            orb_ws_event_t e = {.type = ORB_WS_EVT_ERROR, .err_code = ORB_NET_ERR_IO, .err_msg = "lws_client_connect failed"};
            ws->on_event(ws, &e, ws->user_data);
        }
        sim_ws_notify_closed_once(ws, 1006, "lws_client_connect failed");
        return NULL;
    }

    uint64_t t_start = orb_net_now_ms();
    while (true) {
        pthread_mutex_lock(&ws->mu);
        bool stop = ws->stop_requested;
        bool conn = ws->connected;
        bool close_before_conn = (!conn && ws->close_requested);
        struct lws *w = ws->wsi;
        bool need_write = (w && conn && (ws->tx_head != NULL || ws->close_requested));
        pthread_mutex_unlock(&ws->mu);

        if (stop) break;
        if (close_before_conn) {
            sim_ws_notify_closed_once(ws, 1006, "closed before connect");
            break;
        }
        if (!conn && (orb_net_now_ms() - t_start) > ws->connect_timeout_ms) {
            if (ws->on_event) {
                orb_ws_event_t e = {.type = ORB_WS_EVT_ERROR, .err_code = ORB_NET_ERR_TIMEOUT, .err_msg = "connect timeout"};
                ws->on_event(ws, &e, ws->user_data);
            }
            sim_ws_notify_closed_once(ws, 1006, "connect timeout");
            break;
        }
        if (need_write) {
            lws_callback_on_writable(w);
        }
        if (lws_service(ctx, 20) < 0) {
            break;
        }
    }

    pthread_mutex_lock(&ws->ctx_mu);
    ws->ctx = NULL;
    pthread_mutex_unlock(&ws->ctx_mu);
    lws_context_destroy(ctx);
    sim_ws_notify_closed_once(ws, 0, NULL);
    return NULL;
}

orb_ws_t *orb_ws_connect(const orb_ws_config_t *cfg)
{
    if (!cfg || !cfg->url) return NULL;
    orb_net_init();

    orb_ws_t *ws = (orb_ws_t *)calloc(1, sizeof(orb_ws_t));
    if (!ws) return NULL;

    if (!parse_ws_url(cfg->url, &ws->use_ssl, ws->host, sizeof(ws->host),
                      &ws->port, ws->path, sizeof(ws->path))) {
        free(ws);
        return NULL;
    }

    pthread_mutex_init(&ws->mu, NULL);
    pthread_mutex_init(&ws->ctx_mu, NULL);
    ws->on_event = cfg->on_event;
    ws->on_tx_result = cfg->on_tx_result;
    ws->user_data = cfg->user_data;
    ws->connect_timeout_ms = cfg->connect_timeout_ms ? cfg->connect_timeout_ms : SIM_DEFAULT_TIMEOUT;
    ws->rx_cap = cfg->rx_buf_size ? cfg->rx_buf_size : SIM_DEFAULT_RX_BUF;
    ws->rx_buf = (uint8_t *)orb_net_malloc(ws->rx_cap);
    if (!ws->rx_buf) {
        pthread_mutex_destroy(&ws->ctx_mu);
        pthread_mutex_destroy(&ws->mu);
        free(ws);
        return NULL;
    }

    if (cfg->headers && cfg->header_count > 0) {
        ws->headers = (ws_hdr_copy_t *)calloc(cfg->header_count, sizeof(ws_hdr_copy_t));
        if (ws->headers) {
            ws->header_count = cfg->header_count;
            for (size_t i = 0; i < cfg->header_count; i++) {
                const char *n = cfg->headers[i].name ? cfg->headers[i].name : "";
                const char *v = cfg->headers[i].value ? cfg->headers[i].value : "";
                size_t nlen = strlen(n);
                ws->headers[i].name_colon = (char *)malloc(nlen + 2);
                if (ws->headers[i].name_colon) {
                    memcpy(ws->headers[i].name_colon, n, nlen);
                    if (nlen == 0 || n[nlen - 1] != ':') {
                        ws->headers[i].name_colon[nlen] = ':';
                        ws->headers[i].name_colon[nlen + 1] = '\0';
                    } else {
                        ws->headers[i].name_colon[nlen] = '\0';
                    }
                }
                ws->headers[i].value = strdup(v);
            }
        }
    }

    if (pthread_create(&ws->thread, NULL, ws_thread_main, ws) != 0) {
        orb_ws_destroy(ws);
        return NULL;
    }
    ws->thread_started = true;
    return ws;
}

static int ws_enqueue_frame(orb_ws_t *ws, const uint8_t *data, size_t len,
                            bool binary, orb_ws_tx_class_t tx_class)
{
    if (!ws || (!data && len > 0)) return ORB_NET_ERR_INVALID;
    ws_tx_node_t *node = (ws_tx_node_t *)calloc(1, sizeof(ws_tx_node_t));
    if (!node) return ORB_NET_ERR_NOMEM;
    node->buf = (uint8_t *)malloc(LWS_PRE + len + 1);
    if (!node->buf) {
        free(node);
        return ORB_NET_ERR_NOMEM;
    }
    if (len > 0 && data) {
        memcpy(node->buf + LWS_PRE, data, len);
    }
    node->len = len;
    node->binary = binary;
    node->tx_class = tx_class;

    int rc = ORB_NET_OK;
    pthread_mutex_lock(&ws->mu);
    if (!ws->connected || ws->closing || ws->stop_requested || ws->destroy_requested || ws->close_requested) {
        ws->tx_stats.rejected_closed++;
        rc = ORB_NET_ERR_CLOSED;
    } else if (tx_class == ORB_WS_TX_AUDIO) {
        if (ws->tx_count >= SIM_WS_TX_MAX_ITEMS ||
            ws->tx_audio_count >= SIM_WS_TX_AUDIO_MAX_ITEMS ||
            ws->tx_audio_bytes + len > SIM_WS_TX_AUDIO_MAX_BYTES ||
            ws->tx_bytes + len > SIM_WS_TX_MAX_BYTES) {
            ws->tx_stats.rejected_queue_full++;
            rc = ORB_NET_ERR_QUEUE_FULL;
        }
    } else {
        if (ws->tx_count >= SIM_WS_TX_MAX_ITEMS ||
            ws->tx_bytes + len > SIM_WS_TX_MAX_BYTES) {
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
        ws->tx_bytes += len;
        if (tx_class == ORB_WS_TX_AUDIO) {
            ws->tx_audio_count++;
            ws->tx_audio_bytes += len;
            ws->tx_stats.enqueued_audio++;
        } else {
            ws->tx_stats.enqueued_control++;
        }
    }
    pthread_mutex_unlock(&ws->mu);

    if (rc != ORB_NET_OK) {
        free(node->buf);
        free(node);
        return rc;
    }

    ws_cancel_service_safe(ws);
    return ORB_NET_OK;
}

int orb_ws_send_text_ex(orb_ws_t *ws, const char *text, size_t len, orb_ws_tx_class_t tx_class)
{
    if (!text) return ORB_NET_ERR_INVALID;
    return ws_enqueue_frame(ws, (const uint8_t *)text, len, false, tx_class);
}

int orb_ws_send_binary_ex(orb_ws_t *ws, const uint8_t *data, size_t len, orb_ws_tx_class_t tx_class)
{
    if (!data && len > 0) return ORB_NET_ERR_INVALID;
    return ws_enqueue_frame(ws, data, len, true, tx_class);
}

int orb_ws_send_text(orb_ws_t *ws, const char *text, size_t len)
{
    if (!text) return ORB_NET_ERR_INVALID;
    return ws_enqueue_frame(ws, (const uint8_t *)text, len, false, ORB_WS_TX_CONTROL);
}

int orb_ws_send_binary(orb_ws_t *ws, const uint8_t *data, size_t len)
{
    return ws_enqueue_frame(ws, data, len, true, ORB_WS_TX_AUDIO);
}

int orb_ws_close(orb_ws_t *ws, uint16_t close_code, const char *reason)
{
    if (!ws) return ORB_NET_ERR_INVALID;
    pthread_mutex_lock(&ws->mu);
    if (ws->closing || ws->stop_requested || ws->destroy_requested) {
        pthread_mutex_unlock(&ws->mu);
        return ORB_NET_ERR_CLOSED;
    }
    ws->closing = true;
    ws->close_requested = true;
    ws->req_close_code = close_code ? close_code : 1000;
    snprintf(ws->req_close_reason, sizeof(ws->req_close_reason), "%s", reason ? reason : "");
    pthread_mutex_unlock(&ws->mu);

    ws_cancel_service_safe(ws);
    return ORB_NET_OK;
}

void orb_ws_destroy(orb_ws_t *ws)
{
    if (!ws) return;
    pthread_mutex_lock(&ws->mu);
    ws->destroy_requested = true;
    ws->closing = true;
    ws->stop_requested = true;
    pthread_mutex_unlock(&ws->mu);

    ws_cancel_service_safe(ws);
    if (ws->thread_started) {
        pthread_join(ws->thread, NULL);
        ws->thread_started = false;
    }

    ws_tx_node_t *rem = ws_detach_tx_queue_locked(ws);
    ws_free_detached_tx_queue(ws, rem, NULL, NULL);
    if (ws->rx_buf) orb_net_free(ws->rx_buf);
    if (ws->headers) {
        for (size_t i = 0; i < ws->header_count; i++) {
            free(ws->headers[i].name_colon);
            free(ws->headers[i].value);
        }
        free(ws->headers);
    }
    pthread_mutex_destroy(&ws->ctx_mu);
    pthread_mutex_destroy(&ws->mu);
    free(ws);
}

bool orb_ws_is_connected(const orb_ws_t *ws)
{
    if (!ws) return false;
    orb_ws_t *m = (orb_ws_t *)ws;
    pthread_mutex_lock(&m->mu);
    bool c = m->connected;
    pthread_mutex_unlock(&m->mu);
    return c;
}

uint16_t orb_ws_last_close_code(const orb_ws_t *ws)
{
    if (!ws) return 0;
    orb_ws_t *m = (orb_ws_t *)ws;
    pthread_mutex_lock(&m->mu);
    uint16_t code = m->last_close_code;
    pthread_mutex_unlock(&m->mu);
    return code;
}

bool orb_ws_get_tx_stats(const orb_ws_t *ws, orb_ws_tx_stats_t *out)
{
    if (!ws || !out) return false;
    orb_ws_t *m = (orb_ws_t *)ws;
    pthread_mutex_lock(&m->mu);
    *out = m->tx_stats;
    pthread_mutex_unlock(&m->mu);
    return true;
}

/* ---- PNG -> Baseline 4:2:0 JPEG Transcoder (libpng + libjpeg-turbo) ---- */

typedef struct {
    const uint8_t *data;
    size_t         len;
    size_t         off;
} png_mem_reader_t;

static void png_read_mem_fn(png_structp png_ptr, png_bytep out, png_size_t count)
{
    png_mem_reader_t *r = (png_mem_reader_t *)png_get_io_ptr(png_ptr);
    if (!r || r->off + count > r->len) {
        png_error(png_ptr, "PNG EOF");
        return;
    }
    memcpy(out, r->data + r->off, count);
    r->off += count;
}

static void resize_rgb_bilinear(const uint8_t *src, uint32_t sw, uint32_t sh,
                                uint8_t *dst, uint32_t dw, uint32_t dh)
{
    /* Center square crop if aspect differs */
    uint32_t crop = sw < sh ? sw : sh;
    uint32_t ox = (sw - crop) / 2;
    uint32_t oy = (sh - crop) / 2;
    for (uint32_t y = 0; y < dh; y++) {
        float fy = ((float)y + 0.5f) * (float)crop / (float)dh - 0.5f;
        if (fy < 0.0f) fy = 0.0f;
        uint32_t y0 = (uint32_t)fy;
        uint32_t y1 = y0 + 1 < crop ? y0 + 1 : crop - 1;
        float wy = fy - (float)y0;
        for (uint32_t x = 0; x < dw; x++) {
            float fx = ((float)x + 0.5f) * (float)crop / (float)dw - 0.5f;
            if (fx < 0.0f) fx = 0.0f;
            uint32_t x0 = (uint32_t)fx;
            uint32_t x1 = x0 + 1 < crop ? x0 + 1 : crop - 1;
            float wx = fx - (float)x0;
            const uint8_t *p00 = src + ((oy + y0) * sw + (ox + x0)) * 3;
            const uint8_t *p10 = src + ((oy + y0) * sw + (ox + x1)) * 3;
            const uint8_t *p01 = src + ((oy + y1) * sw + (ox + x0)) * 3;
            const uint8_t *p11 = src + ((oy + y1) * sw + (ox + x1)) * 3;
            uint8_t *d = dst + (y * dw + x) * 3;
            for (int c = 0; c < 3; c++) {
                float v0 = (float)p00[c] * (1.0f - wx) + (float)p10[c] * wx;
                float v1 = (float)p01[c] * (1.0f - wx) + (float)p11[c] * wx;
                float v = v0 * (1.0f - wy) + v1 * wy + 0.5f;
                d[c] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
            }
        }
    }
}

static int encode_rgb_to_jpeg(const uint8_t *rgb, uint32_t w, uint32_t h,
                              uint8_t quality, uint8_t **out_buf, size_t *out_len)
{
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    unsigned char *jbuf = NULL;
    unsigned long jsize = 0;
    jpeg_mem_dest(&cinfo, &jbuf, &jsize);

    cinfo.image_width = w;
    cinfo.image_height = h;
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;

    jpeg_set_defaults(&cinfo);
    /* Force baseline 4:2:0 (no progressive) per docs/media-format.md */
    cinfo.comp_info[0].h_samp_factor = 2;
    cinfo.comp_info[0].v_samp_factor = 2;
    cinfo.comp_info[1].h_samp_factor = 1;
    cinfo.comp_info[1].v_samp_factor = 1;
    cinfo.comp_info[2].h_samp_factor = 1;
    cinfo.comp_info[2].v_samp_factor = 1;
    jpeg_set_quality(&cinfo, quality, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = (JSAMPROW)(rgb + (size_t)cinfo.next_scanline * w * 3);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    if (!jbuf || jsize == 0) {
        free(jbuf);
        return ORB_NET_ERR_IO;
    }

    uint8_t *copy = (uint8_t *)orb_net_malloc((size_t)jsize);
    if (!copy) {
        free(jbuf);
        return ORB_NET_ERR_NOMEM;
    }
    memcpy(copy, jbuf, (size_t)jsize);
    free(jbuf);
    *out_buf = copy;
    *out_len = (size_t)jsize;
    return ORB_NET_OK;
}

int orb_net_png_to_jpeg(
    const uint8_t *png_data,
    size_t         png_len,
    uint32_t       target_w,
    uint32_t       target_h,
    uint8_t        quality,
    size_t         max_jpeg_bytes,
    uint8_t      **out_jpeg,
    size_t        *out_jpeg_len)
{
    if (!png_data || png_len < 8 || !out_jpeg || !out_jpeg_len) return ORB_NET_ERR_INVALID;
    *out_jpeg = NULL;
    *out_jpeg_len = 0;
    if (png_sig_cmp((png_const_bytep)png_data, 0, 8) != 0) return ORB_NET_ERR_INVALID;

    png_structp png_ptr = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png_ptr) return ORB_NET_ERR_NOMEM;
    png_infop info_ptr = png_create_info_struct(png_ptr);
    if (!info_ptr) {
        png_destroy_read_struct(&png_ptr, NULL, NULL);
        return ORB_NET_ERR_NOMEM;
    }

    uint8_t *src_rgb = NULL;
    png_bytep *rows = NULL;
    if (setjmp(png_jmpbuf(png_ptr))) {
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        orb_net_free(src_rgb);
        free(rows);
        return ORB_NET_ERR_IO;
    }

    png_mem_reader_t reader = {.data = png_data, .len = png_len, .off = 0};
    png_set_read_fn(png_ptr, &reader, png_read_mem_fn);
    png_read_info(png_ptr, info_ptr);

    png_uint_32 w = png_get_image_width(png_ptr, info_ptr);
    png_uint_32 h = png_get_image_height(png_ptr, info_ptr);
    int bit_depth = png_get_bit_depth(png_ptr, info_ptr);
    int color_type = png_get_color_type(png_ptr, info_ptr);

    if (bit_depth == 16) png_set_strip_16(png_ptr);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png_ptr);
    if (color_type & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png_ptr);
    if (png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS)) png_set_strip_alpha(png_ptr);
    png_read_update_info(png_ptr, info_ptr);

    src_rgb = (uint8_t *)orb_net_malloc((size_t)w * (size_t)h * 3);
    rows = (png_bytep *)malloc((size_t)h * sizeof(png_bytep));
    if (!src_rgb || !rows) {
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        orb_net_free(src_rgb);
        free(rows);
        return ORB_NET_ERR_NOMEM;
    }
    for (png_uint_32 y = 0; y < h; y++) {
        rows[y] = src_rgb + (size_t)y * w * 3;
    }
    png_read_image(png_ptr, rows);
    png_read_end(png_ptr, NULL);
    png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
    free(rows);

    uint32_t out_w = target_w ? target_w : w;
    uint32_t out_h = target_h ? target_h : h;
    uint8_t *final_rgb = src_rgb;
    if (w != out_w || h != out_h) {
        final_rgb = (uint8_t *)orb_net_malloc((size_t)out_w * (size_t)out_h * 3);
        if (!final_rgb) {
            orb_net_free(src_rgb);
            return ORB_NET_ERR_NOMEM;
        }
        resize_rgb_bilinear(src_rgb, w, h, final_rgb, out_w, out_h);
        orb_net_free(src_rgb);
    }

    uint8_t q = quality ? quality : 88;
    int rc = ORB_NET_ERR_IO;
    for (int attempt = 0; attempt < 5; attempt++) {
        uint8_t *jb = NULL;
        size_t jl = 0;
        rc = encode_rgb_to_jpeg(final_rgb, out_w, out_h, q, &jb, &jl);
        if (rc != ORB_NET_OK) break;
        if (max_jpeg_bytes == 0 || jl <= max_jpeg_bytes || q <= 55) {
            *out_jpeg = jb;
            *out_jpeg_len = jl;
            break;
        }
        orb_net_free(jb);
        q = (uint8_t)(q > 10 ? q - 10 : 55);
    }

    orb_net_free(final_rgb);
    return rc;
}

bool orb_net_get_wifi_diag(int *out_rssi, int *out_ps_mode)
{
    if (out_rssi) *out_rssi = -45;
    if (out_ps_mode) *out_ps_mode = 0;
    return true;
}

static int s_sim_rt_ps_refs = 0;

void orb_net_set_realtime_ps(bool enable)
{
    if (enable) s_sim_rt_ps_refs++;
    else if (s_sim_rt_ps_refs > 0) s_sim_rt_ps_refs--;
}

bool orb_net_is_realtime_ps_active(void)
{
    return s_sim_rt_ps_refs > 0;
}
