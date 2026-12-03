#include "sim_web.h"
#include "media/orb_media.h"
#include "orb_platform_fs.h"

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
    pthread_mutex_t            token_mux;
    sim_web_media_updated_cb_t updated_cb;
    void                      *updated_ctx;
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
    if (hlen > 0) {
        (void)send_all(fd, hdr, (size_t)hlen);
    }
    if (body && body_len > 0) {
        (void)send_all(fd, body, body_len);
    }
}

static void send_json_error(int fd, const char *status, const char *err_code, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        const char *fallback = "{\"error\":\"oom\"}";
        send_response(fd, status, "application/json; charset=utf-8", NULL, fallback, strlen(fallback));
        return;
    }
    cJSON_AddStringToObject(root, "error", err_code ? err_code : "error");
    if (message) cJSON_AddStringToObject(root, "message", message);
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json) {
        send_response(fd, status, "application/json; charset=utf-8", NULL, json, strlen(json));
        cJSON_free(json);
    } else {
        const char *fallback = "{\"error\":\"error\"}";
        send_response(fd, status, "application/json; charset=utf-8", NULL, fallback, strlen(fallback));
    }
}

static bool send_host_file(int fd, const char *host_path, const char *content_type)
{
    FILE *fp = fopen(host_path, "rb");
    if (!fp) return false;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return false;
    }
    long sz = ftell(fp);
    if (sz < 0) {
        fclose(fp);
        return false;
    }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        return false;
    }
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

/* ---- Endpoint Handlers ---- */

static void handle_api_info(int fd)
{
    uint64_t total_b = 12ULL * 1024ULL * 1024ULL;
    uint64_t free_b  = 10ULL * 1024ULL * 1024ULL;
    struct statvfs vfs;
    if (statvfs(".", &vfs) == 0) {
        uint64_t avail = (uint64_t)vfs.f_bavail * (uint64_t)vfs.f_frsize;
        if (avail < free_b) free_b = avail;
    }

    orb_media_reader_t reader;
    memset(&reader, 0, sizeof(reader));
    bool has_media = (orb_media_open(&reader, ORB_MEDIA_CURRENT_PATH, false) == ORB_MEDIA_OK);

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        if (has_media) orb_media_close(&reader);
        send_json_error(fd, "500 Internal Server Error", "oom", "OOM");
        return;
    }

    cJSON_AddStringToObject(root, "device_name", "moss-orb-badge-sim");
    cJSON_AddStringToObject(root, "firmware_version", "0.2.0-sim");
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

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json) {
        send_response(fd, "200 OK", "application/json; charset=utf-8", NULL, json, strlen(json));
        cJSON_free(json);
    } else {
        send_json_error(fd, "500 Internal Server Error", "oom", "OOM");
    }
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
        if (orb_platform_fs_write(fp, initial_body, take) != take) {
            io_ok = false;
        } else {
            written += take;
        }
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
        if (n == 0) {
            io_ok = false;
            break;
        }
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

    if (s_sw.one_time_token) {
        pthread_mutex_lock(&s_sw.token_mux);
        generate_token_locked(s_sw.token, sizeof(s_sw.token));
        pthread_mutex_unlock(&s_sw.token_mux);
    }

    orb_media_reader_t summary;
    memset(&summary, 0, sizeof(summary));
    bool has_summary = (orb_media_open(&summary, ORB_MEDIA_CURRENT_PATH, false) == ORB_MEDIA_OK);

    if (s_sw.updated_cb) {
        s_sw.updated_cb(s_sw.updated_ctx);
    }

    cJSON *ok = cJSON_CreateObject();
    if (ok) {
        cJSON_AddBoolToObject(ok, "ok", true);
        cJSON_AddNumberToObject(ok, "file_size", (double)(has_summary ? summary.file_size : content_len));
        cJSON_AddNumberToObject(ok, "frames", has_summary ? summary.header.frame_count : 1);
        cJSON_AddNumberToObject(ok, "fps", has_summary ? (summary.header.fps_x100 / 100.0) : 0.0);
        char *json = cJSON_PrintUnformatted(ok);
        cJSON_Delete(ok);
        if (json) {
            send_response(fd, "200 OK", "application/json; charset=utf-8", NULL, json, strlen(json));
            cJSON_free(json);
        } else {
            const char *fb = "{\"ok\":true}";
            send_response(fd, "200 OK", "application/json; charset=utf-8", NULL, fb, strlen(fb));
        }
    } else {
        const char *fb = "{\"ok\":true}";
        send_response(fd, "200 OK", "application/json; charset=utf-8", NULL, fb, strlen(fb));
    }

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
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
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

    /* Null-terminate header block safely for header parsing (initial_body stays after +4) */
    buf[hdr_len - 2] = '\0'; /* keep final "\r\n" right before NUL */

    if (strcmp(method, "GET") == 0) {
        if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
            char index_path[320];
            snprintf(index_path, sizeof(index_path), "%s/index.html", s_sw.web_dir);
            if (!send_host_file(fd, index_path, "text/html; charset=utf-8")) {
                send_json_error(fd, "500 Internal Server Error", "missing_asset", "web/index.html not found");
            }
        } else if (strcmp(path, "/api/info") == 0) {
            handle_api_info(fd);
        } else if (strncmp(path, "/notes/", 7) == 0) {
            handle_notes_get(fd, path, query);
        } else {
            send_json_error(fd, "404 Not Found", "not_found", "Not found");
        }
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/media") == 0) {
        handle_api_media_post(fd, buf, query, initial_body, initial_len);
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
            /* Fallback to ephemeral port if requested port is busy */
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

void sim_web_stop(void)
{
    if (!atomic_load(&s_sw.running)) return;
    atomic_store(&s_sw.stop_req, true);
    if (s_sw.listen_fd >= 0) {
        shutdown(s_sw.listen_fd, SHUT_RDWR);
    }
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
    if (!atomic_load(&s_sw.running)) {
        out_buf[0] = '\0';
        return;
    }
    snprintf(out_buf, buf_sz, "http://127.0.0.1:%u", (unsigned)s_sw.port);
}

void sim_web_get_upload_url(char *out_buf, size_t buf_sz)
{
    if (!out_buf || buf_sz == 0) return;
    if (!atomic_load(&s_sw.running)) {
        out_buf[0] = '\0';
        return;
    }
    char tok[32] = "";
    sim_web_get_token(tok, sizeof(tok));
    if (tok[0] != '\0') {
        snprintf(out_buf, buf_sz, "http://127.0.0.1:%u/?token=%s", (unsigned)s_sw.port, tok);
    } else {
        snprintf(out_buf, buf_sz, "http://127.0.0.1:%u/", (unsigned)s_sw.port);
    }
}
