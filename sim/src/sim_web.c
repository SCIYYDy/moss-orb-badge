#include "sim_web.h"
#include "media/orb_media.h"
#include "orb_platform_fs.h"
#include "orb_platform_net.h"
#include "orb_platform_ota.h"
#include "sys/orb_notes_policy.h"
#include "sys/orb_sys_setup.h"

#include "cJSON.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define SIM_WEB_TOKEN_LEN       12
#define SIM_WEB_MAX_HDR_BYTES   16384
#define SIM_WEB_MAX_UPLOAD_SIZE (16u * 1024u * 1024u)
#define SIM_WEB_MAX_JSON_BODY   4096
#define SIM_WEB_IO_BUF_SIZE     8192

static struct {
    pthread_t                  thread;
    bool                       thread_started;
    atomic_bool                running;
    atomic_bool                stop_req;
    atomic_bool                uploading;
    int                        listen_fd;
    uint16_t                   port;
    bool                       one_time_token;
    char                       web_dir[256];
    char                       token[SIM_WEB_TOKEN_LEN + 1];
    char                       reboot_token[SIM_WEB_TOKEN_LEN + 1];
    pthread_mutex_t            token_mux;
    sim_web_media_updated_cb_t updated_cb;
    sim_web_key_updated_cb_t   key_updated_cb;
    sim_web_key_failed_cb_t    key_failed_cb;
    void                      *updated_ctx;
    void                      *key_updated_ctx;
    void                      *key_failed_ctx;
} s_sw = {
    .listen_fd = -1,
    .token_mux = PTHREAD_MUTEX_INITIALIZER,
};

/* ---- Utilities ---- */

static bool dir_exists(const char *path)
{
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
}

static void resolve_web_dir(void)
{
    if (dir_exists("web")) {
        snprintf(s_sw.web_dir, sizeof(s_sw.web_dir), "web");
    } else if (dir_exists("../web")) {
        snprintf(s_sw.web_dir, sizeof(s_sw.web_dir), "../web");
    } else if (dir_exists("../../web")) {
        snprintf(s_sw.web_dir, sizeof(s_sw.web_dir), "../../web");
    } else {
        snprintf(s_sw.web_dir, sizeof(s_sw.web_dir), "web");
    }
}

static void generate_token_locked(char *dst, size_t dst_sz)
{
    static const char kHex[] = "0123456789abcdef";
    uint8_t rnd[SIM_WEB_TOKEN_LEN / 2];
    bool got = false;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, rnd, sizeof(rnd));
        close(fd);
        got = (n == (ssize_t)sizeof(rnd));
    }
    if (!got) {
        unsigned int seed = (unsigned int)time(NULL) ^ (unsigned int)getpid();
        for (size_t i = 0; i < sizeof(rnd); i++) {
            rnd[i] = (uint8_t)(rand_r(&seed) & 0xFF);
        }
    }
    size_t pos = 0;
    for (size_t i = 0; i < sizeof(rnd) && pos + 2 < dst_sz; i++) {
        dst[pos++] = kHex[(rnd[i] >> 4) & 0x0F];
        dst[pos++] = kHex[rnd[i] & 0x0F];
    }
    dst[pos] = '\0';
}

static bool const_time_eq(const char *a, const char *b)
{
    if (!a || !b) return false;
    size_t la = strlen(a), lb = strlen(b);
    if (la == 0 || la != lb) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < la; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

static bool is_valid_note_id(const char *id, size_t len)
{
    if (len == 0 || len > 64) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)id[i];
        if (!isalnum(c) && c != '_' && c != '-') return false;
    }
    return true;
}

static const char *ota_state_str(orb_ota_state_t st)
{
    switch (st) {
        case ORB_OTA_STATE_CHECKING:     return "checking";
        case ORB_OTA_STATE_DOWNLOADING:  return "downloading";
        case ORB_OTA_STATE_VERIFYING:    return "verifying";
        case ORB_OTA_STATE_FLASHING:     return "flashing";
        case ORB_OTA_STATE_READY_REBOOT: return "ready_reboot";
        case ORB_OTA_STATE_ERROR:        return "error";
        case ORB_OTA_STATE_IDLE:
        default:                         return "idle";
    }
}

static bool send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static void send_response(int fd, const char *status, const char *content_type,
                          const char *extra_hdrs, const void *body, size_t body_len)
{
    char hdr[1024];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 %s\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %zu\r\n"
                        "Cache-Control: no-store\r\n"
                        "Connection: close\r\n"
                        "%s"
                        "\r\n",
                        status, content_type, body_len,
                        extra_hdrs ? extra_hdrs : "");
    if (hlen > 0) (void)send_all(fd, hdr, (size_t)hlen);
    if (body && body_len > 0) (void)send_all(fd, body, body_len);
}

static void send_json_obj(int fd, const char *status, cJSON *root)
{
    char *json = root ? cJSON_PrintUnformatted(root) : NULL;
    if (root) cJSON_Delete(root);
    const char *body = json ? json : "{}";
    send_response(fd, status ? status : "200 OK", "application/json; charset=utf-8",
                  NULL, body, strlen(body));
    if (json) cJSON_free(json);
}

static void send_json_error(int fd, const char *status, const char *err_code, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        const char *fallback = "{\"ok\":false,\"error\":\"oom\"}";
        send_response(fd, status, "application/json; charset=utf-8", NULL, fallback, strlen(fallback));
        return;
    }
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", err_code ? err_code : "error");
    if (message) cJSON_AddStringToObject(root, "message", message);
    send_json_obj(fd, status, root);
}

static bool send_host_file(int fd, const char *host_path, const char *content_type)
{
    FILE *fp = fopen(host_path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    long sz = ftell(fp);
    if (sz < 0) { fclose(fp); return false; }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return false; }
    size_t got = (sz > 0) ? fread(buf, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    send_response(fd, "200 OK", content_type, NULL, buf, got);
    free(buf);
    return true;
}

static bool extract_query_param(const char *query, const char *key, char *out, size_t out_sz)
{
    if (!query || !key || !out || out_sz == 0) return false;
    out[0] = '\0';
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > klen + 1 && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t vlen = seg_len - klen - 1;
            if (vlen >= out_sz) vlen = out_sz - 1;
            memcpy(out, p + klen + 1, vlen);
            out[vlen] = '\0';
            return out[0] != '\0';
        }
        if (!amp) break;
        p = amp + 1;
    }
    return false;
}

static bool extract_header_value(const char *hdr_block, const char *hdr_name, char *out, size_t out_sz)
{
    if (!hdr_block || !hdr_name || !out || out_sz == 0) return false;
    out[0] = '\0';
    size_t nlen = strlen(hdr_name);
    const char *line = strstr(hdr_block, "\r\n");
    if (!line) return false;
    line += 2;

    while (*line && !(line[0] == '\r' && line[1] == '\n')) {
        const char *eol = strstr(line, "\r\n");
        size_t llen = eol ? (size_t)(eol - line) : strlen(line);
        if (llen > nlen + 1 && strncasecmp(line, hdr_name, nlen) == 0 && line[nlen] == ':') {
            const char *val = line + nlen + 1;
            while (val < line + llen && (*val == ' ' || *val == '\t')) val++;
            size_t vlen = (size_t)((line + llen) - val);
            while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) vlen--;
            if (vlen >= out_sz) vlen = out_sz - 1;
            memcpy(out, val, vlen);
            out[vlen] = '\0';
            return true;
        }
        if (!eol) break;
        line = eol + 2;
    }
    return false;
}

static bool verify_token_from_req(const char *hdr_block, const char *query)
{
    char provided[64] = "";
    if (!extract_header_value(hdr_block, "X-Orb-Token", provided, sizeof(provided)) || provided[0] == '\0') {
        if (!extract_query_param(query, "token", provided, sizeof(provided))) {
            return false;
        }
    }
    bool ok = false;
    pthread_mutex_lock(&s_sw.token_mux);
    ok = const_time_eq(provided, s_sw.token);
    pthread_mutex_unlock(&s_sw.token_mux);
    return ok;
}

static bool consume_reboot_or_main_token(const char *hdr_block, const char *query)
{
    char provided[64] = "";
    if (!extract_header_value(hdr_block, "X-Orb-Token", provided, sizeof(provided)) || provided[0] == '\0') {
        if (!extract_query_param(query, "token", provided, sizeof(provided))) {
            return false;
        }
    }
    bool ok = false;
    pthread_mutex_lock(&s_sw.token_mux);
    if (s_sw.reboot_token[0] != '\0' && const_time_eq(provided, s_sw.reboot_token)) {
        s_sw.reboot_token[0] = '\0';
        ok = true;
    } else if (const_time_eq(provided, s_sw.token)) {
        if (s_sw.one_time_token) generate_token_locked(s_sw.token, sizeof(s_sw.token));
        ok = true;
    }
    pthread_mutex_unlock(&s_sw.token_mux);
    return ok;
}

static void rotate_token_if_one_time(void)
{
    if (!s_sw.one_time_token) return;
    pthread_mutex_lock(&s_sw.token_mux);
    generate_token_locked(s_sw.token, sizeof(s_sw.token));
    pthread_mutex_unlock(&s_sw.token_mux);
}

static void issue_reboot_token(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    pthread_mutex_lock(&s_sw.token_mux);
    generate_token_locked(s_sw.reboot_token, sizeof(s_sw.reboot_token));
    snprintf(out, out_sz, "%s", s_sw.reboot_token);
    pthread_mutex_unlock(&s_sw.token_mux);
}

static char *read_request_body_small(int fd, const char *hdr_block,
                                     const uint8_t *initial_body, size_t initial_len,
                                     size_t max_len)
{
    char cl_str[32] = "";
    if (!extract_header_value(hdr_block, "Content-Length", cl_str, sizeof(cl_str))) {
        return NULL;
    }
    long long cl = strtoll(cl_str, NULL, 10);
    if (cl < 0 || (size_t)cl > max_len) return NULL;
    size_t want = (size_t)cl;
    char *buf = (char *)calloc(1, want + 1);
    if (!buf) return NULL;

    size_t got = 0;
    if (initial_len > 0) {
        size_t cp = initial_len < want ? initial_len : want;
        memcpy(buf, initial_body, cp);
        got = cp;
    }
    while (got < want) {
        ssize_t n = recv(fd, buf + got, want - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            return NULL;
        }
        if (n == 0) { free(buf); return NULL; }
        got += (size_t)n;
    }
    buf[got] = '\0';
    return buf;
}

/* ---- Endpoint Handlers ---- */

static void handle_api_info(int fd)
{
    uint64_t total_b = 6500ULL * 1024ULL;
    uint64_t free_b  = 6000ULL * 1024ULL;
    struct statvfs vfs;
    if (statvfs(".", &vfs) == 0) {
        uint64_t avail = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
        if (avail < free_b) free_b = avail;
    }

    orb_media_reader_t reader;
    memset(&reader, 0, sizeof(reader));
    bool has_media = (orb_media_open(&reader, ORB_MEDIA_CURRENT_PATH, false) == ORB_MEDIA_OK);

    char ver[32] = "";
    orb_ota_get_version(ver, sizeof(ver));

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        if (has_media) orb_media_close(&reader);
        send_json_error(fd, "500 Internal Server Error", "oom", "OOM");
        return;
    }

    cJSON_AddStringToObject(root, "device_name", "moss-orb-badge-sim");
    cJSON_AddStringToObject(root, "firmware_version", ver[0] ? ver : "dev-sim");
    cJSON_AddNumberToObject(root, "free_bytes", (double)free_b);
    cJSON_AddNumberToObject(root, "total_bytes", (double)total_b);
    cJSON_AddBoolToObject(root, "has_media", has_media);
    cJSON_AddBoolToObject(root, "busy", atomic_load(&s_sw.uploading));
    cJSON_AddBoolToObject(root, "auth_required", true);

    if (has_media) {
        cJSON *m = cJSON_AddObjectToObject(root, "media");
        if (m) {
            cJSON_AddNumberToObject(m, "version", reader.header.version);
            cJSON_AddNumberToObject(m, "frames", reader.header.frame_count);
            cJSON_AddNumberToObject(m, "width", reader.header.width);
            cJSON_AddNumberToObject(m, "height", reader.header.height);
            cJSON_AddNumberToObject(m, "fps", reader.header.fps_x100 / 100.0);
            cJSON_AddNumberToObject(m, "file_size", (double)reader.file_size);
            char meta_buf[4096];
            size_t mlen = orb_media_format_meta_json(&reader.meta, meta_buf, sizeof(meta_buf));
            if (mlen > 0) {
                cJSON *parsed = cJSON_Parse(meta_buf);
                if (parsed) cJSON_AddItemToObject(m, "meta", parsed);
            }
        }
        orb_media_close(&reader);
    } else {
        cJSON_AddNullToObject(root, "media");
    }

    send_json_obj(fd, "200 OK", root);
}

static void handle_api_setup_status(int fd)
{
    orb_net_status_t nst;
    orb_net_get_status(&nst);
    orb_ota_status_t ost;
    orb_ota_get_status(&ost);

    char raw_key[256] = "";
    char masked[16] = "";
    bool has_key = orb_net_get_api_key(raw_key, sizeof(raw_key));
    if (has_key) orb_setup_mask_api_key(raw_key, masked, sizeof(masked));
    memset(raw_key, 0, sizeof(raw_key));

    char murl[256] = "";
    orb_ota_get_manifest_url(murl, sizeof(murl));

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        send_json_error(fd, "500 Internal Server Error", "oom", "OOM");
        return;
    }
    cJSON_AddStringToObject(root, "device_name", "moss-orb-badge-sim");
    cJSON_AddStringToObject(root, "firmware_version", ost.running_version);
    cJSON_AddStringToObject(root, "ssid", nst.ssid);
    cJSON_AddStringToObject(root, "ip", nst.ip);
    cJSON_AddBoolToObject(root, "has_api_key", has_key);
    cJSON_AddStringToObject(root, "api_key_masked", masked);
    cJSON_AddStringToObject(root, "ota_running_partition", ost.running_slot);
    cJSON_AddBoolToObject(root, "ota_pending_verify", ost.pending_verify);
    cJSON_AddStringToObject(root, "ota_state", ota_state_str(ost.state));
    cJSON_AddNumberToObject(root, "ota_progress", ost.progress_pct);
    cJSON_AddStringToObject(root, "ota_stage", ost.stage);
    cJSON_AddStringToObject(root, "ota_error", ost.error);
    cJSON_AddBoolToObject(root, "ota_reboot_required", ost.reboot_required);
    cJSON_AddBoolToObject(root, "assets_valid", ost.assets_valid);
    cJSON_AddNumberToObject(root, "assets_version", ost.assets_version);
    cJSON_AddNumberToObject(root, "assets_crc32", (double)ost.assets_crc32);
    cJSON_AddStringToObject(root, "manifest_url", murl);
    cJSON_AddNumberToObject(root, "free_bytes", (double)(6000ULL * 1024ULL));
    cJSON_AddNumberToObject(root, "total_bytes", (double)(6500ULL * 1024ULL));
    send_json_obj(fd, "200 OK", root);
}

static void handle_api_setup_key_post(int fd, const char *hdr_block, const char *query,
                                      const uint8_t *initial_body, size_t initial_len)
{
    if (!verify_token_from_req(hdr_block, query)) {
        send_json_error(fd, "401 Unauthorized", "unauthorized", "访问令牌无效或已过期，请重新扫码");
        return;
    }

    char *body = read_request_body_small(fd, hdr_block, initial_body, initial_len, SIM_WEB_MAX_JSON_BODY);
    if (!body) {
        send_json_error(fd, "400 Bad Request", "invalid_body", "请求体无效");
        return;
    }
    cJSON *j = cJSON_Parse(body);
    memset(body, 0, strlen(body));
    free(body);
    if (!j || !cJSON_IsObject(j)) {
        if (j) cJSON_Delete(j);
        send_json_error(fd, "400 Bad Request", "invalid_json", "JSON 解析失败");
        return;
    }

    const cJSON *jk = cJSON_GetObjectItemCaseSensitive(j, "api_key");
    if (!cJSON_IsString(jk) || !jk->valuestring || !jk->valuestring[0]) {
        cJSON_Delete(j);
        send_json_error(fd, "400 Bad Request", "missing_key", "请填写 API Key");
        return;
    }

    char candidate[256] = "";
    snprintf(candidate, sizeof(candidate), "%s", jk->valuestring);
    cJSON_Delete(j);

    int http_status = 0, models_count = 0;
    char err_msg[128] = "";
    int vrc = orb_setup_validate_api_key(candidate, &http_status, &models_count,
                                         err_msg, sizeof(err_msg));
    if (vrc != ORB_NET_OK) {
        memset(candidate, 0, sizeof(candidate));
        const char *reason = err_msg[0] ? err_msg : "API Key 校验失败";
        if (s_sw.key_failed_cb) {
            s_sw.key_failed_cb(reason, s_sw.key_failed_ctx);
        }
        const char *st = (http_status == 401 || http_status == 403)
                         ? "422 Unprocessable Entity" : "502 Bad Gateway";
        send_json_error(fd, st, "key_validation_failed", reason);
        return;
    }

    bool saved = orb_net_set_api_key(candidate);
    char masked[16] = "";
    orb_setup_mask_api_key(candidate, masked, sizeof(masked));
    memset(candidate, 0, sizeof(candidate));

    if (!saved) {
        send_json_error(fd, "500 Internal Server Error", "kv_write_failed", "保存 API Key 失败");
        return;
    }

    rotate_token_if_one_time();
    if (s_sw.key_updated_cb) {
        s_sw.key_updated_cb(masked, s_sw.key_updated_ctx);
    }

    cJSON *ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", true);
    cJSON_AddStringToObject(ok, "key_masked", masked);
    cJSON_AddNumberToObject(ok, "models_count", models_count);
    send_json_obj(fd, "200 OK", ok);
}

static void handle_api_ota_post(int fd, const char *hdr_block, const char *query,
                                const uint8_t *initial_body, size_t initial_len)
{
    if (!verify_token_from_req(hdr_block, query)) {
        send_json_error(fd, "401 Unauthorized", "unauthorized", "访问令牌无效或已过期");
        return;
    }

    bool expected_false = false;
    if (!atomic_compare_exchange_strong(&s_sw.uploading, &expected_false, true)) {
        send_json_error(fd, "409 Conflict", "busy", "正在进行其他上传或升级任务");
        return;
    }

    char cl_str[32] = "";
    if (!extract_header_value(hdr_block, "Content-Length", cl_str, sizeof(cl_str))) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_length", "缺少 Content-Length");
        return;
    }
    long long cl_ll = strtoll(cl_str, NULL, 10);
    if (cl_ll < 64 || (uint64_t)cl_ll > SIM_WEB_MAX_UPLOAD_SIZE) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_length", "升级包长度异常");
        return;
    }
    size_t content_len = (size_t)cl_ll;

    char expect_hdr[64] = "";
    if (extract_header_value(hdr_block, "Expect", expect_hdr, sizeof(expect_hdr)) &&
        strcasecmp(expect_hdr, "100-continue") == 0) {
        const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
        (void)send_all(fd, cont, strlen(cont));
    }

    char target_hdr[24] = "app";
    (void)extract_header_value(hdr_block, "X-Orb-Target", target_hdr, sizeof(target_hdr));
    orb_ota_target_t target = (strcasecmp(target_hdr, "assets") == 0)
                              ? ORB_OTA_TARGET_ASSETS : ORB_OTA_TARGET_APP;

    char expect_sha[80] = "";
    (void)extract_header_value(hdr_block, "X-Orb-Sha256", expect_sha, sizeof(expect_sha));
    char expect_ver[40] = "";
    (void)extract_header_value(hdr_block, "X-Orb-Expected-Version", expect_ver, sizeof(expect_ver));

    char err_msg[96] = "";
    int rc = orb_ota_stream_begin(target, content_len,
                                  expect_sha[0] ? expect_sha : NULL,
                                  expect_ver[0] ? expect_ver : NULL,
                                  err_msg, sizeof(err_msg));
    if (rc != ORB_OTA_OK) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "ota_begin_failed", err_msg);
        return;
    }

    size_t written = 0;
    if (initial_len > 0) {
        size_t take = initial_len < content_len ? initial_len : content_len;
        rc = orb_ota_stream_write(initial_body, take, err_msg, sizeof(err_msg));
        if (rc != ORB_OTA_OK) {
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, "400 Bad Request", "ota_write_failed", err_msg);
            return;
        }
        written += take;
    }

    uint8_t rx_buf[SIM_WEB_IO_BUF_SIZE];
    while (written < content_len) {
        size_t want = content_len - written;
        if (want > sizeof(rx_buf)) want = sizeof(rx_buf);
        ssize_t n = recv(fd, rx_buf, want, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            orb_ota_stream_abort();
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, "400 Bad Request", "recv_aborted", "接收数据中断");
            return;
        }
        if (n == 0) {
            orb_ota_stream_abort();
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, "400 Bad Request", "recv_aborted", "连接意外关闭");
            return;
        }
        rc = orb_ota_stream_write(rx_buf, (size_t)n, err_msg, sizeof(err_msg));
        if (rc != ORB_OTA_OK) {
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, "400 Bad Request", "ota_write_failed", err_msg);
            return;
        }
        written += (size_t)n;
    }

    char new_ver[32] = "";
    char got_sha[65] = "";
    rc = orb_ota_stream_end(new_ver, sizeof(new_ver), got_sha, sizeof(got_sha),
                            err_msg, sizeof(err_msg));
    if (rc != ORB_OTA_OK) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "ota_verify_failed", err_msg);
        return;
    }

    rotate_token_if_one_time();
    char rb_tok[SIM_WEB_TOKEN_LEN + 1] = "";
    issue_reboot_token(rb_tok, sizeof(rb_tok));

    cJSON *ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", true);
    cJSON_AddStringToObject(ok, "target", target == ORB_OTA_TARGET_ASSETS ? "assets" : "app");
    cJSON_AddStringToObject(ok, "version", new_ver);
    cJSON_AddStringToObject(ok, "sha256", got_sha);
    cJSON_AddBoolToObject(ok, "reboot_required", true);
    cJSON_AddStringToObject(ok, "reboot_token", rb_tok);
    send_json_obj(fd, "200 OK", ok);
    atomic_store(&s_sw.uploading, false);
}

static void handle_api_ota_status(int fd)
{
    orb_ota_status_t st;
    orb_ota_get_status(&st);
    char murl[256] = "";
    orb_ota_get_manifest_url(murl, sizeof(murl));

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "state", ota_state_str(st.state));
    cJSON_AddStringToObject(root, "target", st.target == ORB_OTA_TARGET_ASSETS ? "assets" : "app");
    cJSON_AddNumberToObject(root, "progress_pct", st.progress_pct);
    cJSON_AddNumberToObject(root, "bytes_done", (double)st.bytes_done);
    cJSON_AddNumberToObject(root, "bytes_total", (double)st.bytes_total);
    cJSON_AddStringToObject(root, "stage", st.stage);
    cJSON_AddStringToObject(root, "error", st.error);
    cJSON_AddStringToObject(root, "running_version", st.running_version);
    cJSON_AddStringToObject(root, "target_version", st.target_version);
    cJSON_AddStringToObject(root, "running_slot", st.running_slot);
    cJSON_AddBoolToObject(root, "pending_verify", st.pending_verify);
    cJSON_AddBoolToObject(root, "reboot_required", st.reboot_required);
    cJSON_AddStringToObject(root, "manifest_url", murl);
    send_json_obj(fd, "200 OK", root);
}

static void handle_api_ota_check_post(int fd, const char *hdr_block, const char *query,
                                      const uint8_t *initial_body, size_t initial_len)
{
    char custom_url[256] = "";
    char *body = read_request_body_small(fd, hdr_block, initial_body, initial_len, SIM_WEB_MAX_JSON_BODY);
    if (body) {
        cJSON *j = cJSON_Parse(body);
        free(body);
        if (j) {
            const cJSON *ju = cJSON_GetObjectItemCaseSensitive(j, "manifest_url");
            if (cJSON_IsString(ju) && ju->valuestring && ju->valuestring[0]) {
                snprintf(custom_url, sizeof(custom_url), "%s", ju->valuestring);
            }
            cJSON_Delete(j);
        }
    }

    if (custom_url[0] != '\0' && verify_token_from_req(hdr_block, query)) {
        (void)orb_ota_set_manifest_url(custom_url);
    }

    orb_ota_manifest_t man;
    char err_msg[96] = "";
    int rc = orb_ota_check_manifest(custom_url[0] ? custom_url : NULL, &man, err_msg, sizeof(err_msg));
    if (rc != ORB_OTA_OK) {
        send_json_error(fd, "502 Bad Gateway", "manifest_check_failed", err_msg);
        return;
    }

    char cur_ver[32] = "";
    orb_ota_get_version(cur_ver, sizeof(cur_ver));
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "current_version", cur_ver);
    cJSON_AddStringToObject(root, "version", man.version);
    cJSON_AddStringToObject(root, "published_at", man.published_at);
    cJSON_AddStringToObject(root, "notes", man.notes);
    cJSON_AddBoolToObject(root, "update_available", man.update_available);
    cJSON_AddBoolToObject(root, "has_assets", man.has_assets);
    cJSON_AddBoolToObject(root, "assets_update_needed", man.assets_update_needed);
    cJSON_AddNumberToObject(root, "min_assets_version", man.min_assets_version);
    cJSON_AddNumberToObject(root, "app_size", (double)man.app_size);
    send_json_obj(fd, "200 OK", root);
}

static void handle_api_ota_apply_post(int fd, const char *hdr_block, const char *query,
                                      const uint8_t *initial_body, size_t initial_len)
{
    if (!verify_token_from_req(hdr_block, query)) {
        send_json_error(fd, "401 Unauthorized", "unauthorized", "访问令牌无效或已过期");
        return;
    }

    char custom_url[256] = "";
    char *body = read_request_body_small(fd, hdr_block, initial_body, initial_len, SIM_WEB_MAX_JSON_BODY);
    if (body) {
        cJSON *j = cJSON_Parse(body);
        free(body);
        if (j) {
            const cJSON *ju = cJSON_GetObjectItemCaseSensitive(j, "manifest_url");
            if (cJSON_IsString(ju) && ju->valuestring && ju->valuestring[0]) {
                snprintf(custom_url, sizeof(custom_url), "%s", ju->valuestring);
                (void)orb_ota_set_manifest_url(custom_url);
            }
            cJSON_Delete(j);
        }
    }

    char err_msg[96] = "";
    int rc = orb_ota_start_online_update(custom_url[0] ? custom_url : NULL, err_msg, sizeof(err_msg));
    if (rc != ORB_OTA_OK) {
        send_json_error(fd, "409 Conflict", "ota_start_failed", err_msg);
        return;
    }

    rotate_token_if_one_time();
    char rb_tok[SIM_WEB_TOKEN_LEN + 1] = "";
    issue_reboot_token(rb_tok, sizeof(rb_tok));

    cJSON *ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", true);
    cJSON_AddStringToObject(ok, "status", "started");
    cJSON_AddStringToObject(ok, "reboot_token", rb_tok);
    send_json_obj(fd, "202 Accepted", ok);
}

static void handle_api_ota_reboot_post(int fd, const char *hdr_block, const char *query)
{
    if (!consume_reboot_or_main_token(hdr_block, query)) {
        send_json_error(fd, "401 Unauthorized", "unauthorized", "重启令牌无效");
        return;
    }
    cJSON *ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", true);
    cJSON_AddStringToObject(ok, "message", "模拟器正在模拟重启");
    send_json_obj(fd, "200 OK", ok);
    orb_ota_request_reboot(150);
}

static void handle_api_media_post(int fd, const char *hdr_block, const char *query,
                                  const uint8_t *initial_body, size_t initial_len)
{
    if (!verify_token_from_req(hdr_block, query)) {
        send_json_error(fd, "401 Unauthorized", "unauthorized", "访问令牌无效或已过期");
        return;
    }

    bool expected_false = false;
    if (!atomic_compare_exchange_strong(&s_sw.uploading, &expected_false, true)) {
        send_json_error(fd, "409 Conflict", "busy", "正在接收另一个上传");
        return;
    }

    char cl_str[32] = "";
    if (!extract_header_value(hdr_block, "Content-Length", cl_str, sizeof(cl_str))) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_length", "缺少 Content-Length");
        return;
    }
    long long cl_ll = strtoll(cl_str, NULL, 10);
    if (cl_ll < 28 || (uint64_t)cl_ll > SIM_WEB_MAX_UPLOAD_SIZE) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_length", "ORBM 文件长度异常");
        return;
    }
    size_t content_len = (size_t)cl_ll;

    char expect_hdr[64] = "";
    if (extract_header_value(hdr_block, "Expect", expect_hdr, sizeof(expect_hdr)) &&
        strcasecmp(expect_hdr, "100-continue") == 0) {
        const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
        (void)send_all(fd, cont, strlen(cont));
    }

    /* Enforce virtual 6.5 MB media partition budget in sim: reclaim oldest notes if needed */
    size_t cur_sz = 0;
    (void)orb_platform_fs_size(ORB_MEDIA_CURRENT_PATH, &cur_sz);
    const size_t sim_quota = 6500u * 1024u;
    if (cur_sz + content_len + 32768u > sim_quota) {
        (void)orb_meeting_notes_reclaim_bytes(cur_sz + content_len + 32768u - sim_quota, NULL);
    }

    orb_fs_file_t *fp = orb_platform_fs_open(ORB_MEDIA_INCOMING_PATH, "wb");
    if (!fp) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "500 Internal Server Error", "fs_open_failed", "无法写入媒体文件");
        return;
    }

    size_t written = 0;
    bool io_ok = true;
    if (initial_len > 0) {
        size_t take = initial_len < content_len ? initial_len : content_len;
        if (orb_platform_fs_write(fp, initial_body, take) != take) io_ok = false;
        else written += take;
    }

    uint8_t rx_buf[SIM_WEB_IO_BUF_SIZE];
    while (io_ok && written < content_len) {
        size_t want = content_len - written;
        if (want > sizeof(rx_buf)) want = sizeof(rx_buf);
        ssize_t n = recv(fd, rx_buf, want, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            io_ok = false;
            break;
        }
        if (n == 0) { io_ok = false; break; }
        if (orb_platform_fs_write(fp, rx_buf, (size_t)n) != (size_t)n) {
            io_ok = false;
            break;
        }
        written += (size_t)n;
    }
    bool closed = orb_platform_fs_close(fp);

    if (!io_ok || !closed || written != content_len) {
        orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "recv_aborted", "接收数据中断");
        return;
    }

    orb_media_err_t verr = orb_media_verify_file(ORB_MEDIA_INCOMING_PATH);
    if (verr != ORB_MEDIA_OK) {
        orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_orbm", "ORBM 校验失败");
        return;
    }

    if (!orb_platform_fs_atomic_replace(ORB_MEDIA_INCOMING_PATH, ORB_MEDIA_CURRENT_PATH, NULL, NULL)) {
        orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "500 Internal Server Error", "rename_failed", "替换挂画文件失败");
        return;
    }

    rotate_token_if_one_time();

    orb_media_reader_t summary;
    memset(&summary, 0, sizeof(summary));
    bool has_summary = (orb_media_open(&summary, ORB_MEDIA_CURRENT_PATH, false) == ORB_MEDIA_OK);

    if (s_sw.updated_cb) {
        s_sw.updated_cb(s_sw.updated_ctx);
    }

    cJSON *ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", true);
    cJSON_AddNumberToObject(ok, "file_size", (double)(has_summary ? summary.file_size : content_len));
    cJSON_AddNumberToObject(ok, "frames", has_summary ? summary.header.frame_count : 1);
    cJSON_AddNumberToObject(ok, "fps", has_summary ? (summary.header.fps_x100 / 100.0) : 0.0);
    send_json_obj(fd, "200 OK", ok);

    if (has_summary) orb_media_close(&summary);
    atomic_store(&s_sw.uploading, false);
}

static void handle_notes_get(int fd, const char *path, const char *query)
{
    const char *prefix = "/notes/";
    size_t plen = strlen(prefix);
    if (strncmp(path, prefix, plen) != 0) {
        send_json_error(fd, "404 Not Found", "not_found", NULL);
        return;
    }

    const char *tail = path + plen;
    size_t tail_len = strlen(tail);
    bool is_md = false;
    size_t id_len = tail_len;
    if (tail_len > 3 && memcmp(tail + tail_len - 3, ".md", 3) == 0) {
        is_md = true;
        id_len = tail_len - 3;
    }

    if (!is_valid_note_id(tail, id_len)) {
        send_json_error(fd, "400 Bad Request", "invalid_note_id", "Invalid note ID");
        return;
    }

    char note_id[65];
    memcpy(note_id, tail, id_len);
    note_id[id_len] = '\0';

    char md_vpath[128];
    snprintf(md_vpath, sizeof(md_vpath), "/media/notes/%s.md", note_id);
    if (!orb_platform_fs_exists(md_vpath)) {
        send_json_error(fd, "404 Not Found", "note_not_found", "未找到该会议纪要");
        return;
    }

    if (!is_md) {
        char html_path[320];
        snprintf(html_path, sizeof(html_path), "%s/notes.html", s_sw.web_dir);
        if (!send_host_file(fd, html_path, "text/html; charset=utf-8")) {
            send_json_error(fd, "500 Internal Server Error", "missing_asset", "web/notes.html not found");
        }
        return;
    }

    size_t md_sz = 0;
    if (!orb_platform_fs_size(md_vpath, &md_sz)) {
        send_json_error(fd, "404 Not Found", "note_not_found", NULL);
        return;
    }

    orb_fs_file_t *fp = orb_platform_fs_open(md_vpath, "rb");
    if (!fp) {
        send_json_error(fd, "404 Not Found", "note_not_found", NULL);
        return;
    }
    uint8_t *buf = (uint8_t *)malloc(md_sz + 1);
    if (!buf) {
        orb_platform_fs_close(fp);
        send_json_error(fd, "500 Internal Server Error", "oom", "OOM");
        return;
    }
    size_t got = (md_sz > 0) ? orb_platform_fs_read(fp, buf, md_sz) : 0;
    orb_platform_fs_close(fp);

    bool raw_mode = (query && strstr(query, "raw=1") != NULL);
    char extra[160] = "";
    if (!raw_mode) {
        snprintf(extra, sizeof(extra), "Content-Disposition: attachment; filename=\"%s.md\"\r\n", note_id);
    }
    send_response(fd, "200 OK", "text/markdown; charset=utf-8", extra[0] ? extra : NULL, buf, got);
    free(buf);
}

static void handle_client(int fd)
{
    struct timeval tv = { .tv_sec = 15, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

    char *buf = (char *)malloc(SIM_WEB_MAX_HDR_BYTES + 1);
    if (!buf) return;

    size_t total = 0;
    char *hdr_end = NULL;
    while (total < SIM_WEB_MAX_HDR_BYTES) {
        ssize_t n = recv(fd, buf + total, SIM_WEB_MAX_HDR_BYTES - total, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        total += (size_t)n;
        buf[total] = '\0';
        hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) break;
    }

    if (!hdr_end) {
        free(buf);
        return;
    }

    size_t hdr_len = (size_t)((hdr_end + 4) - buf);
    const uint8_t *initial_body = (const uint8_t *)(hdr_end + 4);
    size_t initial_len = (total > hdr_len) ? (total - hdr_len) : 0;

    char method[16] = "";
    char target[512] = "";
    if (sscanf(buf, "%15s %511s", method, target) != 2) {
        send_json_error(fd, "400 Bad Request", "bad_request", "Malformed HTTP request");
        free(buf);
        return;
    }

    char path[512];
    const char *query = NULL;
    char *qmark = strchr(target, '?');
    if (qmark) {
        size_t plen = (size_t)(qmark - target);
        if (plen >= sizeof(path)) plen = sizeof(path) - 1;
        memcpy(path, target, plen);
        path[plen] = '\0';
        query = qmark + 1;
    } else {
        snprintf(path, sizeof(path), "%s", target);
    }

    buf[hdr_len - 2] = '\0';

    if (strcmp(method, "GET") == 0) {
        if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
            char index_path[320];
            snprintf(index_path, sizeof(index_path), "%s/index.html", s_sw.web_dir);
            if (!send_host_file(fd, index_path, "text/html; charset=utf-8")) {
                send_json_error(fd, "500 Internal Server Error", "missing_asset", "web/index.html not found");
            }
        } else if (strcmp(path, "/setup") == 0 || strcmp(path, "/setup.html") == 0) {
            char setup_path[320];
            snprintf(setup_path, sizeof(setup_path), "%s/setup.html", s_sw.web_dir);
            if (!send_host_file(fd, setup_path, "text/html; charset=utf-8")) {
                send_json_error(fd, "500 Internal Server Error", "missing_asset", "web/setup.html not found");
            }
        } else if (strcmp(path, "/api/info") == 0) {
            handle_api_info(fd);
        } else if (strcmp(path, "/api/setup/status") == 0) {
            handle_api_setup_status(fd);
        } else if (strcmp(path, "/api/ota/status") == 0) {
            handle_api_ota_status(fd);
        } else if (strncmp(path, "/notes/", 7) == 0) {
            handle_notes_get(fd, path, query);
        } else {
            send_json_error(fd, "404 Not Found", "not_found", "Not found");
        }
    } else if (strcmp(method, "POST") == 0) {
        if (strcmp(path, "/api/media") == 0) {
            handle_api_media_post(fd, buf, query, initial_body, initial_len);
        } else if (strcmp(path, "/api/setup/key") == 0) {
            handle_api_setup_key_post(fd, buf, query, initial_body, initial_len);
        } else if (strcmp(path, "/api/ota") == 0) {
            handle_api_ota_post(fd, buf, query, initial_body, initial_len);
        } else if (strcmp(path, "/api/ota/check") == 0) {
            handle_api_ota_check_post(fd, buf, query, initial_body, initial_len);
        } else if (strcmp(path, "/api/ota/apply") == 0) {
            handle_api_ota_apply_post(fd, buf, query, initial_body, initial_len);
        } else if (strcmp(path, "/api/ota/reboot") == 0) {
            handle_api_ota_reboot_post(fd, buf, query);
        } else {
            send_json_error(fd, "404 Not Found", "not_found", "Not found");
        }
    } else {
        send_json_error(fd, "405 Method Not Allowed", "method_not_allowed", "Method not allowed");
    }

    free(buf);
}

static void *sim_web_thread_main(void *arg)
{
    (void)arg;
    while (!atomic_load(&s_sw.stop_req)) {
        struct pollfd pfd = { .fd = s_sw.listen_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 150);
        if (pr <= 0) continue;
        if (pfd.revents & POLLIN) {
            struct sockaddr_in peer;
            socklen_t plen = sizeof(peer);
            int cfd = accept(s_sw.listen_fd, (struct sockaddr *)&peer, &plen);
            if (cfd >= 0) {
                handle_client(cfd);
                close(cfd);
            }
        }
    }
    return NULL;
}

/* ---- Public API ---- */

bool sim_web_start(uint16_t port,
                   bool one_time_token,
                   sim_web_media_updated_cb_t on_media_updated,
                   void *user_ctx)
{
    if (atomic_load(&s_sw.running)) return true;

    signal(SIGPIPE, SIG_IGN);
    resolve_web_dir();
    orb_platform_fs_init();

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = htons(port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (port != 0) {
            addr.sin_port = 0;
            if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
                close(fd);
                return false;
            }
        } else {
            close(fd);
            return false;
        }
    }

    socklen_t alen = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &alen) != 0) {
        close(fd);
        return false;
    }

    if (listen(fd, 8) != 0) {
        close(fd);
        return false;
    }

    s_sw.listen_fd      = fd;
    s_sw.port           = ntohs(addr.sin_port);
    s_sw.one_time_token = one_time_token;
    s_sw.updated_cb     = on_media_updated;
    s_sw.updated_ctx    = user_ctx;
    atomic_store(&s_sw.stop_req, false);
    atomic_store(&s_sw.uploading, false);

    pthread_mutex_lock(&s_sw.token_mux);
    generate_token_locked(s_sw.token, sizeof(s_sw.token));
    s_sw.reboot_token[0] = '\0';
    pthread_mutex_unlock(&s_sw.token_mux);

    if (pthread_create(&s_sw.thread, NULL, sim_web_thread_main, NULL) != 0) {
        close(fd);
        s_sw.listen_fd = -1;
        return false;
    }

    s_sw.thread_started = true;
    atomic_store(&s_sw.running, true);
    printf("[sim_web] listening on http://127.0.0.1:%u (web_dir=%s, one_time_token=%d)\n",
           (unsigned)s_sw.port, s_sw.web_dir, (int)one_time_token);
    return true;
}

void sim_web_set_key_updated_cb(sim_web_key_updated_cb_t cb, void *user_ctx)
{
    s_sw.key_updated_cb  = cb;
    s_sw.key_updated_ctx = user_ctx;
}

void sim_web_set_key_failed_cb(sim_web_key_failed_cb_t cb, void *user_ctx)
{
    s_sw.key_failed_cb  = cb;
    s_sw.key_failed_ctx = user_ctx;
}

void sim_web_stop(void)
{
    if (!atomic_load(&s_sw.running)) return;
    atomic_store(&s_sw.stop_req, true);
    if (s_sw.listen_fd >= 0) shutdown(s_sw.listen_fd, SHUT_RDWR);
    if (s_sw.thread_started) {
        pthread_join(s_sw.thread, NULL);
        s_sw.thread_started = false;
    }
    if (s_sw.listen_fd >= 0) {
        close(s_sw.listen_fd);
        s_sw.listen_fd = -1;
    }
    atomic_store(&s_sw.running, false);
}

bool sim_web_is_running(void)
{
    return atomic_load(&s_sw.running);
}

uint16_t sim_web_get_port(void)
{
    return s_sw.port;
}

void sim_web_get_token(char *out_buf, size_t buf_sz)
{
    if (!out_buf || buf_sz == 0) return;
    pthread_mutex_lock(&s_sw.token_mux);
    snprintf(out_buf, buf_sz, "%s", s_sw.token);
    pthread_mutex_unlock(&s_sw.token_mux);
}

void sim_web_get_base_url(char *out_buf, size_t buf_sz)
{
    if (!out_buf || buf_sz == 0) return;
    if (!atomic_load(&s_sw.running)) { out_buf[0] = '\0'; return; }
    snprintf(out_buf, buf_sz, "http://127.0.0.1:%u", (unsigned)s_sw.port);
}

void sim_web_get_upload_url(char *out_buf, size_t buf_sz)
{
    if (!out_buf || buf_sz == 0) return;
    if (!atomic_load(&s_sw.running)) { out_buf[0] = '\0'; return; }
    char tok[32] = "";
    sim_web_get_token(tok, sizeof(tok));
    if (tok[0] != '\0') {
        snprintf(out_buf, buf_sz, "http://127.0.0.1:%u/?token=%s", (unsigned)s_sw.port, tok);
    } else {
        snprintf(out_buf, buf_sz, "http://127.0.0.1:%u/", (unsigned)s_sw.port);
    }
}

void sim_web_get_setup_url(char *out_buf, size_t buf_sz)
{
    if (!out_buf || buf_sz == 0) return;
    if (!atomic_load(&s_sw.running)) { out_buf[0] = '\0'; return; }
    char tok[32] = "";
    sim_web_get_token(tok, sizeof(tok));
    if (tok[0] != '\0') {
        snprintf(out_buf, buf_sz, "http://127.0.0.1:%u/setup?token=%s", (unsigned)s_sw.port, tok);
    } else {
        snprintf(out_buf, buf_sz, "http://127.0.0.1:%u/setup", (unsigned)s_sw.port);
    }
}
