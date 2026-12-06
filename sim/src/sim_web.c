#include "sim_web.h"
#include "media/orb_media.h"
#include "orb_platform_fs.h"
#include "orb_platform_net.h"
#include "orb_platform_ota.h"
#include "sys/orb_notes_policy.h"
#include "sys/orb_ota_ext.h"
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
#include <time.h>
#include <unistd.h>

#define SIM_WEB_TOKEN_LEN               12
#define SIM_WEB_MAX_HDR_BYTES           16384
#define SIM_WEB_MAX_UPLOAD_SIZE         (16u * 1024u * 1024u)
#define SIM_WEB_MAX_JSON_BODY           2048
#define SIM_WEB_IO_BUF_SIZE             8192
#define SIM_WEB_HDR_TIMEOUT_MS          10000LL
#define SIM_WEB_JSON_TIMEOUT_MS         10000LL
#define SIM_WEB_UPLOAD_TOTAL_TIMEOUT_MS 180000LL
#define SIM_WEB_UPLOAD_IDLE_TIMEOUT_MS  30000LL
#define SIM_WEB_MEDIA_MEM_PREVERIFY_MAX (3u * 1024u * 1024u)
#define SIM_WEB_MEDIA_MARGIN_BYTES      32768ULL

static atomic_size_t s_sim_preverify_cap = 0;

void sim_web_test_set_preverify_cap(size_t max_bytes)
{
    atomic_store(&s_sim_preverify_cap, max_bytes);
}

typedef enum {
    SIM_BODY_OK = 0,
    SIM_BODY_EMPTY,
    SIM_BODY_TOO_LARGE,
    SIM_BODY_TIMEOUT,
    SIM_BODY_INVALID_LEN,
    SIM_BODY_IO_ERR,
    SIM_BODY_OOM,
    SIM_BODY_RESETTING,
} sim_body_recv_err_t;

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
    sim_web_token_rotated_cb_t token_rotated_cb;
    void                      *updated_ctx;
    void                      *key_updated_ctx;
    void                      *key_failed_ctx;
    void                      *token_rotated_ctx;
} s_sw = {
    .listen_fd = -1,
    .token_mux = PTHREAD_MUTEX_INITIALIZER,
};

/* ---- Utilities ---- */

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static inline uint16_t rd_u16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static bool is_valid_sha256_hex(const char *s)
{
    if (!s || strlen(s) != 64) return false;
    for (size_t i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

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

static void notify_token_rotated(const char *new_token)
{
    sim_web_token_rotated_cb_t cb = s_sw.token_rotated_cb;
    void *ctx = s_sw.token_rotated_ctx;
    if (cb) {
        cb(new_token ? new_token : "", ctx);
    }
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

static void send_reset_in_progress(int fd)
{
    send_json_error(fd, "503 Service Unavailable", "factory_reset_in_progress",
                    "设备正在恢复出厂设置，已暂停写入");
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

static bool parse_content_length_strict(const char *str, size_t *out_val)
{
    if (!str || str[0] == '\0') return false;
    for (const char *p = str; *p; p++) {
        if (!isdigit((unsigned char)*p)) return false;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(str, &end, 10);
    if (errno != 0 || !end || *end != '\0') return false;
    if (out_val) *out_val = (size_t)v;
    return true;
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

static bool verify_reboot_or_main_token_no_consume(const char *hdr_block, const char *query)
{
    char provided[64] = "";
    if (!extract_header_value(hdr_block, "X-Orb-Token", provided, sizeof(provided)) || provided[0] == '\0') {
        if (!extract_query_param(query, "token", provided, sizeof(provided))) {
            return false;
        }
    }
    bool ok = false;
    pthread_mutex_lock(&s_sw.token_mux);
    if ((s_sw.reboot_token[0] != '\0' && const_time_eq(provided, s_sw.reboot_token)) ||
        const_time_eq(provided, s_sw.token)) {
        ok = true;
    }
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
    bool main_rotated = false;
    char new_tok[SIM_WEB_TOKEN_LEN + 1] = "";
    pthread_mutex_lock(&s_sw.token_mux);
    if (s_sw.reboot_token[0] != '\0' && const_time_eq(provided, s_sw.reboot_token)) {
        s_sw.reboot_token[0] = '\0';
        ok = true;
    } else if (const_time_eq(provided, s_sw.token)) {
        if (s_sw.one_time_token) {
            generate_token_locked(s_sw.token, sizeof(s_sw.token));
            snprintf(new_tok, sizeof(new_tok), "%s", s_sw.token);
            main_rotated = true;
        }
        ok = true;
    }
    pthread_mutex_unlock(&s_sw.token_mux);
    if (main_rotated) {
        notify_token_rotated(new_tok);
    }
    return ok;
}

static void rotate_token_if_one_time(void)
{
    if (!s_sw.one_time_token) return;
    char new_tok[SIM_WEB_TOKEN_LEN + 1] = "";
    pthread_mutex_lock(&s_sw.token_mux);
    generate_token_locked(s_sw.token, sizeof(s_sw.token));
    snprintf(new_tok, sizeof(new_tok), "%s", s_sw.token);
    pthread_mutex_unlock(&s_sw.token_mux);
    notify_token_rotated(new_tok);
}

static void issue_reboot_token(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    pthread_mutex_lock(&s_sw.token_mux);
    generate_token_locked(s_sw.reboot_token, sizeof(s_sw.reboot_token));
    snprintf(out, out_sz, "%s", s_sw.reboot_token);
    pthread_mutex_unlock(&s_sw.token_mux);
}

static ssize_t recv_with_deadline(int fd, void *buf, size_t len, int64_t deadline_ms,
                                  bool abort_on_reset, bool *out_timed_out, bool *out_resetting)
{
    if (out_timed_out) *out_timed_out = false;
    if (out_resetting) *out_resetting = false;
    while (true) {
        if (abort_on_reset && orb_reset_barrier_active()) {
            if (out_resetting) *out_resetting = true;
            return -1;
        }
        int64_t rem = deadline_ms - now_ms();
        if (rem <= 0) {
            if (out_timed_out) *out_timed_out = true;
            return -1;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
        int wait_ms = (rem > 100) ? 100 : (int)rem;
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (pr == 0) continue;
        ssize_t n = recv(fd, buf, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -1;
        }
        return n;
    }
}

static bool recv_exact_stream(int fd,
                              const uint8_t **init_ptr, size_t *init_rem,
                              uint8_t *dst, size_t len,
                              int64_t total_deadline_ms, int64_t idle_timeout_ms,
                              bool abort_on_reset,
                              bool *out_timed_out, bool *out_resetting)
{
    if (out_timed_out) *out_timed_out = false;
    if (out_resetting) *out_resetting = false;
    size_t got = 0;
    if (init_ptr && *init_ptr && init_rem && *init_rem > 0) {
        size_t take = *init_rem < len ? *init_rem : len;
        memcpy(dst, *init_ptr, take);
        *init_ptr += take;
        *init_rem -= take;
        got += take;
    }
    int64_t last_progress = now_ms();
    while (got < len) {
        if (abort_on_reset && orb_reset_barrier_active()) {
            if (out_resetting) *out_resetting = true;
            return false;
        }
        int64_t idle_dl = last_progress + idle_timeout_ms;
        int64_t dl = total_deadline_ms < idle_dl ? total_deadline_ms : idle_dl;
        bool to = false, rst = false;
        ssize_t n = recv_with_deadline(fd, dst + got, len - got, dl, abort_on_reset, &to, &rst);
        if (rst) {
            if (out_resetting) *out_resetting = true;
            return false;
        }
        if (to) {
            if (out_timed_out) *out_timed_out = true;
            return false;
        }
        if (n <= 0) return false;
        got += (size_t)n;
        last_progress = now_ms();
    }
    return true;
}

static sim_body_recv_err_t read_request_body_small(int fd, const char *hdr_block,
                                                   const uint8_t *initial_body, size_t initial_len,
                                                   size_t max_len, int64_t timeout_ms,
                                                   char **out_buf, size_t *out_len)
{
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0;

    char te_str[64] = "";
    if (extract_header_value(hdr_block, "Transfer-Encoding", te_str, sizeof(te_str)) && te_str[0] != '\0') {
        return SIM_BODY_INVALID_LEN;
    }

    char cl_str[32] = "";
    if (!extract_header_value(hdr_block, "Content-Length", cl_str, sizeof(cl_str))) {
        return (initial_len == 0) ? SIM_BODY_EMPTY : SIM_BODY_INVALID_LEN;
    }
    size_t want = 0;
    if (!parse_content_length_strict(cl_str, &want)) {
        return SIM_BODY_INVALID_LEN;
    }
    if (want == 0) {
        return SIM_BODY_EMPTY;
    }
    if (want > max_len) {
        return SIM_BODY_TOO_LARGE;
    }

    char *buf = (char *)calloc(1, want + 1);
    if (!buf) return SIM_BODY_OOM;

    const uint8_t *ip = initial_body;
    size_t irem = initial_len;
    bool timed_out = false, resetting = false;
    int64_t dl = now_ms() + timeout_ms;
    if (!recv_exact_stream(fd, &ip, &irem, (uint8_t *)buf, want, dl, timeout_ms, true,
                           &timed_out, &resetting)) {
        memset(buf, 0, want);
        free(buf);
        if (resetting) return SIM_BODY_RESETTING;
        return timed_out ? SIM_BODY_TIMEOUT : SIM_BODY_IO_ERR;
    }
    buf[want] = '\0';
    if (out_buf) *out_buf = buf;
    else free(buf);
    if (out_len) *out_len = want;
    return SIM_BODY_OK;
}

static bool parse_optional_manifest_url_body(int fd, const char *hdr_block,
                                             const uint8_t *initial_body, size_t initial_len,
                                             char *out_url, size_t out_url_sz,
                                             bool *out_has_custom)
{
    if (out_url && out_url_sz > 0) out_url[0] = '\0';
    if (out_has_custom) *out_has_custom = false;

    char *body = NULL;
    size_t blen = 0;
    sim_body_recv_err_t berr = read_request_body_small(fd, hdr_block, initial_body, initial_len,
                                                       SIM_WEB_MAX_JSON_BODY, SIM_WEB_JSON_TIMEOUT_MS,
                                                       &body, &blen);
    if (berr == SIM_BODY_EMPTY) {
        return true;
    }
    if (berr == SIM_BODY_RESETTING) {
        send_reset_in_progress(fd);
        return false;
    }
    if (berr == SIM_BODY_TOO_LARGE) {
        send_json_error(fd, "413 Payload Too Large", "payload_too_large", "请求体超过最大限制");
        return false;
    }
    if (berr == SIM_BODY_TIMEOUT) {
        send_json_error(fd, "408 Request Timeout", "recv_timeout", "接收请求体超时");
        return false;
    }
    if (berr == SIM_BODY_OOM) {
        send_json_error(fd, "500 Internal Server Error", "oom", "OOM");
        return false;
    }
    if (berr != SIM_BODY_OK || !body) {
        send_json_error(fd, "400 Bad Request", "invalid_body", "请求体无效");
        return false;
    }

    cJSON *j = cJSON_Parse(body);
    free(body);
    if (!j || !cJSON_IsObject(j)) {
        if (j) cJSON_Delete(j);
        send_json_error(fd, "400 Bad Request", "invalid_json", "JSON 解析失败或格式无效");
        return false;
    }

    if (cJSON_HasObjectItem(j, "manifest_url")) {
        const cJSON *ju = cJSON_GetObjectItemCaseSensitive(j, "manifest_url");
        if (cJSON_IsNull(ju)) {
            /* Explicit null -> default */
        } else if (!cJSON_IsString(ju) || !ju->valuestring) {
            cJSON_Delete(j);
            send_json_error(fd, "400 Bad Request", "invalid_manifest_url", "manifest_url 必须为字符串");
            return false;
        } else {
            const char *s = ju->valuestring;
            while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
            size_t slen = strlen(s);
            while (slen > 0 && (s[slen - 1] == ' ' || s[slen - 1] == '\t' ||
                                s[slen - 1] == '\r' || s[slen - 1] == '\n')) {
                slen--;
            }
            if (slen > 0) {
                if (slen >= out_url_sz) {
                    cJSON_Delete(j);
                    send_json_error(fd, "400 Bad Request", "invalid_manifest_url", "manifest_url 长度超限");
                    return false;
                }
                memcpy(out_url, s, slen);
                out_url[slen] = '\0';
                if (out_has_custom) *out_has_custom = true;
            }
        }
    }

    cJSON_Delete(j);
    return true;
}

/* ---- ORBM pre-reclaim validation helpers ---- */

static bool validate_orbm_header_raw(const uint8_t raw[ORBM_HEADER_SIZE], size_t file_size,
                                     orb_media_header_t *out_hdr)
{
    if (!raw || file_size < (size_t)ORBM_HEADER_SIZE + 8u + (size_t)ORBM_CRC_SIZE) {
        return false;
    }
    if (raw[0] != ORBM_MAGIC_0 || raw[1] != ORBM_MAGIC_1 ||
        raw[2] != ORBM_MAGIC_2 || raw[3] != ORBM_MAGIC_3) {
        return false;
    }

    orb_media_header_t h;
    h.version     = rd_u16_le(raw + 4);
    h.frame_count = rd_u16_le(raw + 6);
    h.width       = rd_u16_le(raw + 8);
    h.height      = rd_u16_le(raw + 10);
    h.fps_x100    = rd_u16_le(raw + 12);
    h.reserved    = rd_u16_le(raw + 14);
    h.meta_len    = rd_u32_le(raw + 16);

    if (h.version != ORBM_VERSION) return false;
    if (h.frame_count < 1 || h.frame_count > ORBM_MAX_FRAMES) return false;
    if (h.width != ORBM_CANVAS_W || h.height != ORBM_CANVAS_H) return false;
    if (h.frame_count > 1 && (h.fps_x100 < 100 || h.fps_x100 > 3000)) return false;
    if (h.meta_len > ORBM_MAX_META_BYTES) return false;

    size_t min_size = (size_t)ORBM_HEADER_SIZE + (size_t)h.meta_len
                    + (size_t)h.frame_count * 8u + (size_t)ORBM_CRC_SIZE;
    if (file_size < min_size) return false;

    if (out_hdr) *out_hdr = h;
    return true;
}

static bool validate_orbm_full_buffer(const uint8_t *buf, size_t len)
{
    orb_media_header_t hdr;
    if (!validate_orbm_header_raw(buf, len, &hdr)) return false;

    if (hdr.meta_len > 0) {
        orb_media_meta_t *tmp_meta = (orb_media_meta_t *)malloc(sizeof(orb_media_meta_t));
        if (!tmp_meta) return false;
        orb_media_err_t merr = orb_media_parse_meta_json((const char *)(buf + ORBM_HEADER_SIZE),
                                                         hdr.meta_len, tmp_meta);
        free(tmp_meta);
        if (merr != ORB_MEDIA_OK) return false;
    }

    const uint8_t *idx_ptr = buf + ORBM_HEADER_SIZE + hdr.meta_len;
    size_t data_min = (size_t)ORBM_HEADER_SIZE + (size_t)hdr.meta_len
                    + (size_t)hdr.frame_count * 8u;
    size_t data_max = len - ORBM_CRC_SIZE;
    for (uint16_t i = 0; i < hdr.frame_count; i++) {
        uint32_t off = rd_u32_le(idx_ptr + (size_t)i * 8u);
        uint32_t sz  = rd_u32_le(idx_ptr + (size_t)i * 8u + 4u);
        if (sz == 0 || sz > ORBM_MAX_FRAME_BYTES ||
            (size_t)off < data_min || (size_t)off > data_max ||
            (size_t)sz > (data_max - (size_t)off)) {
            return false;
        }
    }

    uint32_t expected_crc = rd_u32_le(buf + len - ORBM_CRC_SIZE);
    uint32_t actual_crc   = orb_media_crc32(buf, len - ORBM_CRC_SIZE);
    return (actual_crc == expected_crc);
}

/* ---- Endpoint Handlers ---- */

static void handle_api_info(int fd)
{
    uint64_t total_b = 0, free_b = 0;
    (void)sim_fs_get_space(&total_b, &free_b);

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
    cJSON_AddNumberToObject(root, "ota_protocol_version", orb_ota_get_txn_protocol_version());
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

    uint64_t total_b = 0, free_b = 0;
    (void)sim_fs_get_space(&total_b, &free_b);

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
    cJSON_AddNumberToObject(root, "ota_protocol_version", orb_ota_get_txn_protocol_version());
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
    cJSON_AddNumberToObject(root, "free_bytes", (double)free_b);
    cJSON_AddNumberToObject(root, "total_bytes", (double)total_b);
    send_json_obj(fd, "200 OK", root);
}

static void handle_api_setup_key_post(int fd, const char *hdr_block, const char *query,
                                      const uint8_t *initial_body, size_t initial_len)
{
    if (orb_reset_barrier_active()) {
        send_reset_in_progress(fd);
        return;
    }
    uint32_t req_epoch = orb_reset_barrier_epoch();
    if (!verify_token_from_req(hdr_block, query)) {
        send_json_error(fd, "401 Unauthorized", "unauthorized", "访问令牌无效或已过期，请重新扫码");
        return;
    }

    char *body = NULL;
    size_t blen = 0;
    sim_body_recv_err_t berr = read_request_body_small(fd, hdr_block, initial_body, initial_len,
                                                       SIM_WEB_MAX_JSON_BODY, SIM_WEB_JSON_TIMEOUT_MS,
                                                       &body, &blen);
    if (berr == SIM_BODY_RESETTING) {
        send_reset_in_progress(fd);
        return;
    }
    if (berr == SIM_BODY_TOO_LARGE) {
        send_json_error(fd, "413 Payload Too Large", "payload_too_large", "请求体过大");
        return;
    }
    if (berr == SIM_BODY_TIMEOUT) {
        send_json_error(fd, "408 Request Timeout", "recv_timeout", "接收请求体超时");
        return;
    }
    if (berr == SIM_BODY_OOM) {
        send_json_error(fd, "500 Internal Server Error", "oom", "OOM");
        return;
    }
    if (berr != SIM_BODY_OK || !body) {
        send_json_error(fd, "400 Bad Request", "invalid_body", "请求体无效");
        return;
    }

    cJSON *j = cJSON_Parse(body);
    memset(body, 0, blen);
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

    /* Validate outbound WITHOUT holding writer lock so factory reset is never stalled */
    int http_status = 0, models_count = 0;
    char err_msg[128] = "";
    int vrc = orb_setup_validate_api_key(candidate, &http_status, &models_count,
                                         err_msg, sizeof(err_msg));
    if (vrc != ORB_NET_OK) {
        memset(candidate, 0, sizeof(candidate));
        const char *reason = err_msg[0] ? err_msg : "API Key 校验失败";
        if (s_sw.key_failed_cb && !orb_reset_barrier_active() &&
            orb_reset_barrier_epoch() == req_epoch) {
            s_sw.key_failed_cb(reason, s_sw.key_failed_ctx);
        }
        const char *st = (http_status == 401 || http_status == 403)
                         ? "422 Unprocessable Entity" : "502 Bad Gateway";
        send_json_error(fd, st, "key_validation_failed", reason);
        return;
    }

    /* Atomic epoch check before persisting Key */
    if (!orb_reset_writer_try_enter(req_epoch)) {
        memset(candidate, 0, sizeof(candidate));
        send_reset_in_progress(fd);
        return;
    }

    bool saved = orb_net_set_api_key(candidate);
    char masked[16] = "";
    orb_setup_mask_api_key(candidate, masked, sizeof(masked));
    memset(candidate, 0, sizeof(candidate));

    if (!saved) {
        orb_reset_writer_leave();
        send_json_error(fd, "500 Internal Server Error", "kv_write_failed", "保存 API Key 失败");
        return;
    }

    rotate_token_if_one_time();
    orb_reset_writer_leave();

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
    if (orb_reset_barrier_active()) {
        send_reset_in_progress(fd);
        return;
    }
    uint32_t req_epoch = orb_reset_barrier_epoch();
    if (!verify_token_from_req(hdr_block, query)) {
        send_json_error(fd, "401 Unauthorized", "unauthorized", "访问令牌无效或已过期");
        return;
    }

    bool expected_false = false;
    if (!atomic_compare_exchange_strong(&s_sw.uploading, &expected_false, true)) {
        send_json_error(fd, "409 Conflict", "busy", "正在进行其他上传或升级任务");
        return;
    }

    if (!orb_reset_writer_try_enter(req_epoch)) {
        atomic_store(&s_sw.uploading, false);
        send_reset_in_progress(fd);
        return;
    }

    char cl_str[32] = "";
    size_t content_len = 0;
    if (!extract_header_value(hdr_block, "Content-Length", cl_str, sizeof(cl_str)) ||
        !parse_content_length_strict(cl_str, &content_len)) {
        orb_reset_writer_leave();
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_length", "缺少或无效的 Content-Length");
        return;
    }
    if (content_len < 64 || content_len > SIM_WEB_MAX_UPLOAD_SIZE) {
        orb_reset_writer_leave();
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_length", "升级包长度异常");
        return;
    }

    char target_hdr[24] = "app";
    if (!extract_header_value(hdr_block, "X-Orb-Target", target_hdr, sizeof(target_hdr))) {
        snprintf(target_hdr, sizeof(target_hdr), "app");
    }
    orb_ota_target_t target = ORB_OTA_TARGET_APP;
    if (strcasecmp(target_hdr, "assets") == 0) {
        target = ORB_OTA_TARGET_ASSETS;
    } else if (strcasecmp(target_hdr, "app") != 0) {
        orb_reset_writer_leave();
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_target", "未知的升级目标");
        return;
    }

    /* Mandatory 64-hex SHA-256 contract */
    char expect_sha[80] = "";
    if (!extract_header_value(hdr_block, "X-Orb-Sha256", expect_sha, sizeof(expect_sha)) ||
        expect_sha[0] == '\0') {
        orb_reset_writer_leave();
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "missing_sha256", "缺少 X-Orb-Sha256 摘要头");
        return;
    }
    if (!is_valid_sha256_hex(expect_sha)) {
        orb_reset_writer_leave();
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_sha256", "X-Orb-Sha256 须为 64 位十六进制摘要");
        return;
    }

    char expect_ver[40] = "";
    (void)extract_header_value(hdr_block, "X-Orb-Expected-Version", expect_ver, sizeof(expect_ver));

    char err_msg[96] = "";
    orb_ota_txn_handle_t ota_handle = ORB_OTA_TXN_HANDLE_INVALID;
    int rc = orb_ota_stream_begin_ex(target, content_len,
                                     expect_sha,
                                     expect_ver[0] ? expect_ver : NULL,
                                     &ota_handle,
                                     err_msg, sizeof(err_msg));
    if (rc != ORB_OTA_OK) {
        orb_reset_writer_leave();
        atomic_store(&s_sw.uploading, false);
        const char *st = (rc == ORB_OTA_ERR_SPACE) ? "507 Insufficient Storage"
                       : (rc == ORB_OTA_ERR_BUSY)  ? "409 Conflict"
                                                   : "400 Bad Request";
        const char *ec = (rc == ORB_OTA_ERR_SPACE) ? "insufficient_space"
                       : (rc == ORB_OTA_ERR_BUSY)  ? "busy"
                                                   : "ota_begin_failed";
        send_json_error(fd, st, ec, err_msg);
        return;
    }

    char expect_hdr[64] = "";
    if (extract_header_value(hdr_block, "Expect", expect_hdr, sizeof(expect_hdr)) &&
        strcasecmp(expect_hdr, "100-continue") == 0) {
        const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
        (void)send_all(fd, cont, strlen(cont));
    }

    size_t written = 0;
    if (initial_len > 0) {
        size_t take = initial_len < content_len ? initial_len : content_len;
        rc = orb_ota_stream_write_ex(ota_handle, initial_body, take, err_msg, sizeof(err_msg));
        if (rc != ORB_OTA_OK) {
            orb_reset_writer_leave();
            atomic_store(&s_sw.uploading, false);
            const char *st = (rc == ORB_OTA_ERR_SPACE) ? "507 Insufficient Storage"
                           : (rc == ORB_OTA_ERR_BUSY)  ? "503 Service Unavailable"
                                                       : "400 Bad Request";
            const char *ec = (rc == ORB_OTA_ERR_SPACE) ? "insufficient_space"
                           : (rc == ORB_OTA_ERR_BUSY)  ? "factory_reset_in_progress"
                                                       : "ota_write_failed";
            send_json_error(fd, st, ec, err_msg);
            return;
        }
        written += take;
    }

    uint8_t rx_buf[SIM_WEB_IO_BUF_SIZE];
    int64_t total_deadline = now_ms() + SIM_WEB_UPLOAD_TOTAL_TIMEOUT_MS;
    int64_t last_progress  = now_ms();
    while (written < content_len) {
        if (orb_reset_barrier_active() || orb_reset_barrier_epoch() != req_epoch) {
            orb_ota_stream_abort_ex(ota_handle);
            orb_reset_writer_leave();
            atomic_store(&s_sw.uploading, false);
            send_reset_in_progress(fd);
            return;
        }
        int64_t idle_dl = last_progress + SIM_WEB_UPLOAD_IDLE_TIMEOUT_MS;
        int64_t dl = total_deadline < idle_dl ? total_deadline : idle_dl;
        size_t want = content_len - written;
        if (want > sizeof(rx_buf)) want = sizeof(rx_buf);
        bool to = false, rst = false;
        ssize_t n = recv_with_deadline(fd, rx_buf, want, dl, true, &to, &rst);
        if (rst) {
            orb_ota_stream_abort_ex(ota_handle);
            orb_reset_writer_leave();
            atomic_store(&s_sw.uploading, false);
            send_reset_in_progress(fd);
            return;
        }
        if (to) {
            orb_ota_stream_abort_ex(ota_handle);
            orb_reset_writer_leave();
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, "408 Request Timeout", "recv_timeout", "接收升级包超时");
            return;
        }
        if (n <= 0) {
            orb_ota_stream_abort_ex(ota_handle);
            orb_reset_writer_leave();
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, "400 Bad Request", "recv_aborted", "接收数据中断");
            return;
        }
        last_progress = now_ms();
        rc = orb_ota_stream_write_ex(ota_handle, rx_buf, (size_t)n, err_msg, sizeof(err_msg));
        if (rc != ORB_OTA_OK) {
            orb_reset_writer_leave();
            atomic_store(&s_sw.uploading, false);
            const char *st = (rc == ORB_OTA_ERR_SPACE) ? "507 Insufficient Storage"
                           : (rc == ORB_OTA_ERR_BUSY)  ? "503 Service Unavailable"
                                                       : "400 Bad Request";
            const char *ec = (rc == ORB_OTA_ERR_SPACE) ? "insufficient_space"
                           : (rc == ORB_OTA_ERR_BUSY)  ? "factory_reset_in_progress"
                                                       : "ota_write_failed";
            send_json_error(fd, st, ec, err_msg);
            return;
        }
        written += (size_t)n;
    }

    if (orb_reset_barrier_active() || orb_reset_barrier_epoch() != req_epoch) {
        orb_ota_stream_abort_ex(ota_handle);
        orb_reset_writer_leave();
        atomic_store(&s_sw.uploading, false);
        send_reset_in_progress(fd);
        return;
    }

    char new_ver[32] = "";
    char got_sha[65] = "";
    rc = orb_ota_stream_end_ex(ota_handle, new_ver, sizeof(new_ver), got_sha, sizeof(got_sha),
                               err_msg, sizeof(err_msg));
    if (rc != ORB_OTA_OK) {
        orb_reset_writer_leave();
        atomic_store(&s_sw.uploading, false);
        const char *st = (rc == ORB_OTA_ERR_SPACE) ? "507 Insufficient Storage"
                       : (rc == ORB_OTA_ERR_BUSY)  ? "503 Service Unavailable"
                                                   : "400 Bad Request";
        const char *ec = (rc == ORB_OTA_ERR_SPACE) ? "insufficient_space"
                       : (rc == ORB_OTA_ERR_BUSY)  ? "factory_reset_in_progress"
                                                   : "ota_verify_failed";
        send_json_error(fd, st, ec, err_msg);
        return;
    }

    rotate_token_if_one_time();
    char rb_tok[SIM_WEB_TOKEN_LEN + 1] = "";
    issue_reboot_token(rb_tok, sizeof(rb_tok));
    orb_reset_writer_leave();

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
    cJSON_AddNumberToObject(root, "ota_protocol_version", orb_ota_get_txn_protocol_version());
    cJSON_AddBoolToObject(root, "pending_verify", st.pending_verify);
    cJSON_AddBoolToObject(root, "reboot_required", st.reboot_required);
    cJSON_AddStringToObject(root, "manifest_url", murl);
    send_json_obj(fd, "200 OK", root);
}

static void handle_api_ota_check_post(int fd, const char *hdr_block, const char *query,
                                      const uint8_t *initial_body, size_t initial_len)
{
    uint32_t req_epoch = orb_reset_barrier_epoch();
    char custom_url[240] = "";
    bool has_custom = false;
    if (!parse_optional_manifest_url_body(fd, hdr_block, initial_body, initial_len,
                                          custom_url, sizeof(custom_url), &has_custom)) {
        return;
    }

    char cur_url[256] = "";
    orb_ota_get_manifest_url(cur_url, sizeof(cur_url));
    bool is_custom_diff = (has_custom && custom_url[0] != '\0' && strcmp(custom_url, cur_url) != 0);

    if (is_custom_diff) {
        if (orb_reset_barrier_active()) {
            send_reset_in_progress(fd);
            return;
        }
        if (!verify_token_from_req(hdr_block, query)) {
            send_json_error(fd, "401 Unauthorized", "unauthorized",
                            "自定义更新地址需要有效访问令牌，请重新扫码");
            return;
        }
        if (!orb_ota_is_url_allowed(custom_url)) {
            send_json_error(fd, "400 Bad Request", "invalid_manifest_url",
                            "仅允许合法的 HTTPS 更新地址");
            return;
        }
        if (!orb_reset_writer_try_enter(req_epoch)) {
            send_reset_in_progress(fd);
            return;
        }
        (void)orb_ota_set_manifest_url(custom_url);
        orb_reset_writer_leave();
    }

    orb_ota_manifest_t man;
    char err_msg[96] = "";
    int rc = orb_ota_check_manifest(is_custom_diff ? custom_url : NULL, &man, err_msg, sizeof(err_msg));
    if (rc != ORB_OTA_OK) {
        const char *st = (rc == ORB_OTA_ERR_INVALID) ? "400 Bad Request" : "502 Bad Gateway";
        send_json_error(fd, st, "manifest_check_failed", err_msg);
        return;
    }

    char cur_ver[32] = "";
    orb_ota_get_version(cur_ver, sizeof(cur_ver));
    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "current_version", cur_ver);
    cJSON_AddNumberToObject(root, "ota_protocol_version", orb_ota_get_txn_protocol_version());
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
    if (orb_reset_barrier_active()) {
        send_reset_in_progress(fd);
        return;
    }
    uint32_t req_epoch = orb_reset_barrier_epoch();
    if (!verify_token_from_req(hdr_block, query)) {
        send_json_error(fd, "401 Unauthorized", "unauthorized", "访问令牌无效或已过期");
        return;
    }

    char custom_url[240] = "";
    bool has_custom = false;
    if (!parse_optional_manifest_url_body(fd, hdr_block, initial_body, initial_len,
                                          custom_url, sizeof(custom_url), &has_custom)) {
        return;
    }

    if (has_custom && custom_url[0] != '\0' && !orb_ota_is_url_allowed(custom_url)) {
        send_json_error(fd, "400 Bad Request", "invalid_manifest_url",
                        "仅允许合法的 HTTPS 更新地址");
        return;
    }

    if (!orb_reset_writer_try_enter(req_epoch)) {
        send_reset_in_progress(fd);
        return;
    }

    if (has_custom && custom_url[0] != '\0') {
        (void)orb_ota_set_manifest_url(custom_url);
    }

    char err_msg[96] = "";
    int rc = orb_ota_start_online_update(has_custom ? custom_url : NULL, err_msg, sizeof(err_msg));
    if (rc != ORB_OTA_OK) {
        orb_reset_writer_leave();
        const char *st = (rc == ORB_OTA_ERR_INVALID) ? "400 Bad Request" : "409 Conflict";
        send_json_error(fd, st, "ota_start_failed", err_msg);
        return;
    }

    rotate_token_if_one_time();
    char rb_tok[SIM_WEB_TOKEN_LEN + 1] = "";
    issue_reboot_token(rb_tok, sizeof(rb_tok));
    orb_reset_writer_leave();

    cJSON *ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", true);
    cJSON_AddStringToObject(ok, "status", "started");
    cJSON_AddStringToObject(ok, "reboot_token", rb_tok);
    send_json_obj(fd, "202 Accepted", ok);
}

static void handle_api_ota_reboot_post(int fd, const char *hdr_block, const char *query)
{
    if (orb_reset_barrier_active()) {
        send_reset_in_progress(fd);
        return;
    }
    uint32_t req_epoch = orb_reset_barrier_epoch();
    if (!verify_reboot_or_main_token_no_consume(hdr_block, query)) {
        send_json_error(fd, "401 Unauthorized", "unauthorized", "重启令牌无效");
        return;
    }
    if (!orb_reset_writer_try_enter(req_epoch)) {
        send_reset_in_progress(fd);
        return;
    }
    if (!orb_ota_can_reboot()) {
        orb_reset_writer_leave();
        send_json_error(fd, "409 Conflict", "ota_not_ready", "升级尚未全部完成，暂不可重启");
        return;
    }
    if (!orb_ota_commit_reboot(150)) {
        bool still_ready = orb_ota_can_reboot();
        orb_reset_writer_leave();
        if (still_ready) {
            send_json_error(fd, "500 Internal Server Error", "ota_commit_failed",
                            "切换启动分区或提交事务失败，请重试或取消");
        } else {
            send_json_error(fd, "409 Conflict", "ota_not_ready", "升级状态已变更，暂不可重启");
        }
        return;
    }
    (void)consume_reboot_or_main_token(hdr_block, query);
    orb_reset_writer_leave();
    cJSON *ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", true);
    cJSON_AddStringToObject(ok, "message", "模拟器正在模拟重启");
    send_json_obj(fd, "200 OK", ok);
}

static void handle_api_ota_cancel_post(int fd, const char *hdr_block, const char *query)
{
    if (orb_reset_barrier_active()) {
        send_reset_in_progress(fd);
        return;
    }
    uint32_t req_epoch = orb_reset_barrier_epoch();
    if (!verify_reboot_or_main_token_no_consume(hdr_block, query)) {
        send_json_error(fd, "401 Unauthorized", "unauthorized", "访问令牌无效");
        return;
    }
    if (!orb_reset_writer_try_enter(req_epoch)) {
        send_reset_in_progress(fd);
        return;
    }
    if (!orb_ota_cancel_pending()) {
        orb_reset_writer_leave();
        send_json_error(fd, "409 Conflict", "cannot_cancel", "当前无可安全取消的待重启升级");
        return;
    }
    (void)consume_reboot_or_main_token(hdr_block, query);
    orb_reset_writer_leave();
    cJSON *ok = cJSON_CreateObject();
    cJSON_AddBoolToObject(ok, "ok", true);
    cJSON_AddBoolToObject(ok, "cancelled", true);
    send_json_obj(fd, "200 OK", ok);
}

static void handle_api_media_post(int fd, const char *hdr_block, const char *query,
                                  const uint8_t *initial_body, size_t initial_len)
{
    if (orb_reset_barrier_active()) {
        send_reset_in_progress(fd);
        return;
    }
    uint32_t req_epoch = orb_reset_barrier_epoch();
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
    size_t content_len = 0;
    if (!extract_header_value(hdr_block, "Content-Length", cl_str, sizeof(cl_str)) ||
        !parse_content_length_strict(cl_str, &content_len)) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_length", "缺少或无效的 Content-Length");
        return;
    }
    if (content_len < (size_t)(ORBM_HEADER_SIZE + 8u + ORBM_CRC_SIZE) ||
        content_len > SIM_WEB_MAX_UPLOAD_SIZE) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_length", "ORBM 文件长度异常");
        return;
    }

    /* 1. Pre-check storage capacity BEFORE deleting any meeting notes */
    uint64_t total_b = 0, free_b = 0;
    if (!sim_fs_get_space(&total_b, &free_b) || total_b == 0) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "507 Insufficient Storage", "fs_unavailable", "媒体存储不可用");
        return;
    }
    size_t notes_bytes = 0;
    (void)orb_meeting_notes_total_bytes(NULL, &notes_bytes);
    const uint64_t need_b = (uint64_t)content_len + SIM_WEB_MEDIA_MARGIN_BYTES;
    if ((uint64_t)content_len > total_b || need_b > free_b + (uint64_t)notes_bytes) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "413 Payload Too Large", "insufficient_space", "挂画体积超过板端可用空间");
        return;
    }

    char expect_hdr[64] = "";
    if (extract_header_value(hdr_block, "Expect", expect_hdr, sizeof(expect_hdr)) &&
        strcasecmp(expect_hdr, "100-continue") == 0) {
        const char *cont = "HTTP/1.1 100 Continue\r\n\r\n";
        (void)send_all(fd, cont, strlen(cont));
    }

    /* 2. Receive and validate ORBM 20-byte header BEFORE opening disk or reclaiming notes */
    const uint8_t *ip = initial_body;
    size_t irem = initial_len;
    int64_t total_deadline = now_ms() + SIM_WEB_UPLOAD_TOTAL_TIMEOUT_MS;
    uint8_t hdr_raw[ORBM_HEADER_SIZE];
    bool timed_out = false, resetting = false;
    if (!recv_exact_stream(fd, &ip, &irem, hdr_raw, ORBM_HEADER_SIZE,
                           total_deadline, SIM_WEB_UPLOAD_IDLE_TIMEOUT_MS, true,
                           &timed_out, &resetting)) {
        atomic_store(&s_sw.uploading, false);
        if (resetting) {
            send_reset_in_progress(fd);
        } else {
            send_json_error(fd, timed_out ? "408 Request Timeout" : "400 Bad Request",
                            timed_out ? "recv_timeout" : "recv_aborted",
                            timed_out ? "接收数据超时" : "接收数据中断");
        }
        return;
    }

    orb_media_header_t hdr;
    if (!validate_orbm_header_raw(hdr_raw, content_len, &hdr)) {
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_orbm", "非有效 ORBM 挂画文件");
        return;
    }

    bool writer_entered = false;
    bool need_post_margin_reclaim = false;
    orb_notes_reclaim_txn_t *reclaim_txn = NULL;
    if (free_b >= need_b) {
        /* Plenty of free space -> stream directly under tracked writer guard */
        if (!orb_reset_writer_try_enter(req_epoch)) {
            atomic_store(&s_sw.uploading, false);
            send_reset_in_progress(fd);
            return;
        }
        writer_entered = true;

        orb_fs_file_t *fp = orb_platform_fs_open(ORB_MEDIA_INCOMING_PATH, "wb");
        if (!fp) {
            orb_reset_writer_leave();
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, "500 Internal Server Error", "fs_open_failed", "无法写入媒体文件");
            return;
        }
        bool io_ok = (orb_platform_fs_write(fp, hdr_raw, ORBM_HEADER_SIZE) == ORBM_HEADER_SIZE);
        int werr = io_ok ? 0 : errno;
        size_t written = io_ok ? ORBM_HEADER_SIZE : 0;

        if (io_ok && irem > 0) {
            size_t take = irem < (content_len - written) ? irem : (content_len - written);
            if (orb_platform_fs_write(fp, ip, take) != take) {
                io_ok = false;
                werr = errno;
            } else {
                written += take;
            }
        }

        uint8_t rx_buf[SIM_WEB_IO_BUF_SIZE];
        int64_t last_progress = now_ms();
        while (io_ok && written < content_len) {
            if (orb_reset_barrier_active() || orb_reset_barrier_epoch() != req_epoch) {
                resetting = true;
                io_ok = false;
                break;
            }
            int64_t idle_dl = last_progress + SIM_WEB_UPLOAD_IDLE_TIMEOUT_MS;
            int64_t dl = total_deadline < idle_dl ? total_deadline : idle_dl;
            size_t want = content_len - written;
            if (want > sizeof(rx_buf)) want = sizeof(rx_buf);
            bool to = false, rst = false;
            ssize_t n = recv_with_deadline(fd, rx_buf, want, dl, true, &to, &rst);
            if (rst) {
                resetting = true;
                io_ok = false;
                break;
            }
            if (to) {
                timed_out = true;
                io_ok = false;
                break;
            }
            if (n <= 0) {
                io_ok = false;
                break;
            }
            last_progress = now_ms();
            if (orb_platform_fs_write(fp, rx_buf, (size_t)n) != (size_t)n) {
                werr = errno;
                io_ok = false;
                break;
            }
            written += (size_t)n;
        }
        bool closed = orb_platform_fs_close(fp);
        if (!io_ok || !closed || written != content_len) {
            orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
            orb_reset_writer_leave();
            atomic_store(&s_sw.uploading, false);
            if (resetting) {
                send_reset_in_progress(fd);
            } else if (timed_out) {
                send_json_error(fd, "408 Request Timeout", "recv_timeout", "接收数据超时");
            } else if (werr == ENOSPC) {
                send_json_error(fd, "507 Insufficient Storage", "insufficient_space", "存储空间已满");
            } else {
                send_json_error(fd, "400 Bad Request", "recv_aborted", "接收数据中断");
            }
            return;
        }
    } else {
        /* Tight free space -> NEVER delete meeting notes unless entire ORBM fits in RAM
         * pre-verify cap and passes full header + index + CRC32 verification! */
        size_t cap = atomic_load(&s_sim_preverify_cap);
        if (cap == 0) cap = SIM_WEB_MEDIA_MEM_PREVERIFY_MAX;
        uint8_t *mem_buf = NULL;
        if (content_len <= cap) {
            mem_buf = (uint8_t *)malloc(content_len);
        }
        if (!mem_buf) {
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, "507 Insufficient Storage", "insufficient_space",
                            "剩余空间不足且大文件无法预先完整校验，已保留会议纪要，请清理空间或缩小文件后重试");
            return;
        }
        memcpy(mem_buf, hdr_raw, ORBM_HEADER_SIZE);
        if (!recv_exact_stream(fd, &ip, &irem, mem_buf + ORBM_HEADER_SIZE,
                               content_len - ORBM_HEADER_SIZE,
                               total_deadline, SIM_WEB_UPLOAD_IDLE_TIMEOUT_MS, true,
                               &timed_out, &resetting)) {
            free(mem_buf);
            atomic_store(&s_sw.uploading, false);
            if (resetting) {
                send_reset_in_progress(fd);
            } else {
                send_json_error(fd, timed_out ? "408 Request Timeout" : "400 Bad Request",
                                timed_out ? "recv_timeout" : "recv_aborted",
                                timed_out ? "接收数据超时" : "接收数据中断");
            }
            return;
        }
        if (!validate_orbm_full_buffer(mem_buf, content_len)) {
            free(mem_buf);
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, "400 Bad Request", "invalid_orbm", "ORBM 校验失败，已保留原数据与会议纪要");
            return;
        }

        if (!orb_reset_writer_try_enter(req_epoch)) {
            free(mem_buf);
            atomic_store(&s_sw.uploading, false);
            send_reset_in_progress(fd);
            return;
        }
        writer_entered = true;

        /* Blocker 2: Two-Tier recoverable reclaim before writing incoming.orbm */
        if (!sim_fs_get_space(&total_b, &free_b) || total_b == 0) {
            free(mem_buf);
            orb_reset_writer_leave();
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, "507 Insufficient Storage", "fs_unavailable", "媒体存储不可用");
            return;
        }
        if (need_b > free_b) {
            size_t cur_notes_bytes = 0;
            if (!orb_meeting_notes_total_bytes(NULL, &cur_notes_bytes) ||
                free_b + (uint64_t)cur_notes_bytes < need_b) {
                free(mem_buf);
                orb_reset_writer_leave();
                atomic_store(&s_sw.uploading, false);
                send_json_error(fd, "507 Insufficient Storage", "insufficient_space",
                                "可回收空间不足，已保留会议纪要");
                return;
            }
            need_post_margin_reclaim = true;
        }
        const uint64_t write_min_b = (uint64_t)content_len + 4096ULL;
        if (free_b < write_min_b) {
            reclaim_txn = orb_notes_reclaim_txn_begin((size_t)(write_min_b - free_b), NULL, NULL);
            if (!reclaim_txn) {
                free(mem_buf);
                orb_reset_writer_leave();
                atomic_store(&s_sw.uploading, false);
                send_json_error(fd, "507 Insufficient Storage", "insufficient_space",
                                "无法安全留出暂存空间，已保留会议纪要");
                return;
            }
            (void)sim_fs_get_space(&total_b, &free_b);
            if ((uint64_t)content_len > free_b) {
                free(mem_buf);
                (void)orb_notes_reclaim_txn_rollback(reclaim_txn);
                orb_reset_writer_leave();
                atomic_store(&s_sw.uploading, false);
                send_json_error(fd, "507 Insufficient Storage", "insufficient_space",
                                "板端剩余存储空间不足，已保留会议纪要");
                return;
            }
        }

        orb_fs_file_t *fp = orb_platform_fs_open(ORB_MEDIA_INCOMING_PATH, "wb");
        if (!fp) {
            free(mem_buf);
            (void)orb_notes_reclaim_txn_rollback(reclaim_txn);
            orb_reset_writer_leave();
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, "500 Internal Server Error", "fs_open_failed", "无法写入媒体文件");
            return;
        }
        size_t off = 0;
        bool io_ok = true;
        int werr = 0;
        while (off < content_len) {
            size_t chunk = content_len - off;
            if (chunk > SIM_WEB_IO_BUF_SIZE) chunk = SIM_WEB_IO_BUF_SIZE;
            if (orb_platform_fs_write(fp, mem_buf + off, chunk) != chunk) {
                io_ok = false;
                werr = errno;
                break;
            }
            off += chunk;
        }
        bool closed = orb_platform_fs_close(fp);
        free(mem_buf);
        if (!io_ok || !closed) {
            orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
            (void)orb_notes_reclaim_txn_rollback(reclaim_txn);
            orb_reset_writer_leave();
            atomic_store(&s_sw.uploading, false);
            send_json_error(fd, werr == ENOSPC ? "507 Insufficient Storage" : "500 Internal Server Error",
                            werr == ENOSPC ? "insufficient_space" : "write_failed",
                            werr == ENOSPC ? "存储空间已满" : "写入文件失败");
            return;
        }
    }

    if (orb_reset_barrier_active() || orb_reset_barrier_epoch() != req_epoch) {
        orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
        (void)orb_notes_reclaim_txn_rollback(reclaim_txn);
        if (writer_entered) orb_reset_writer_leave();
        atomic_store(&s_sw.uploading, false);
        send_reset_in_progress(fd);
        return;
    }

    orb_media_err_t verr = orb_media_verify_file(ORB_MEDIA_INCOMING_PATH);
    if (verr != ORB_MEDIA_OK) {
        orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
        (void)orb_notes_reclaim_txn_rollback(reclaim_txn);
        if (writer_entered) orb_reset_writer_leave();
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "400 Bad Request", "invalid_orbm", "ORBM 校验失败");
        return;
    }

    if (!orb_platform_fs_atomic_replace(ORB_MEDIA_INCOMING_PATH, ORB_MEDIA_CURRENT_PATH, NULL, NULL)) {
        orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
        (void)orb_notes_reclaim_txn_rollback(reclaim_txn);
        if (writer_entered) orb_reset_writer_leave();
        atomic_store(&s_sw.uploading, false);
        send_json_error(fd, "500 Internal Server Error", "rename_failed", "替换挂画文件失败");
        return;
    }

    /* Commit succeeded: finalize deferred eviction and enforce post-commit headroom */
    orb_notes_reclaim_txn_commit(reclaim_txn);
    reclaim_txn = NULL;
    if (need_post_margin_reclaim &&
        sim_fs_get_space(&total_b, &free_b) &&
        free_b < SIM_WEB_MEDIA_MARGIN_BYTES) {
        (void)orb_meeting_notes_reclaim_bytes((size_t)(SIM_WEB_MEDIA_MARGIN_BYTES - free_b), NULL);
    }

    rotate_token_if_one_time();
    if (writer_entered) orb_reset_writer_leave();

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
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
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
    int64_t hdr_deadline = now_ms() + SIM_WEB_HDR_TIMEOUT_MS;
    bool hdr_timed_out = false;
    while (total < SIM_WEB_MAX_HDR_BYTES) {
        ssize_t n = recv_with_deadline(fd, buf + total, SIM_WEB_MAX_HDR_BYTES - total,
                                       hdr_deadline, false, &hdr_timed_out, NULL);
        if (hdr_timed_out || n <= 0) break;
        total += (size_t)n;
        buf[total] = '\0';
        hdr_end = strstr(buf, "\r\n\r\n");
        if (hdr_end) break;
    }

    if (!hdr_end) {
        if (hdr_timed_out) {
            send_json_error(fd, "408 Request Timeout", "recv_timeout", "Header timeout");
        }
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
        } else if (strcmp(path, "/api/ota/cancel") == 0) {
            handle_api_ota_cancel_post(fd, buf, query);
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
                /* RFC 7230 §6.6 graceful half-close: avoid TCP RST discarding early 4xx/5xx responses */
                shutdown(cfd, SHUT_WR);
                struct pollfd dpfd = { .fd = cfd, .events = POLLIN, .revents = 0 };
                char dbuf[4096];
                size_t drained = 0;
                while (drained < 512u * 1024u && poll(&dpfd, 1, 50) > 0) {
                    ssize_t dn = recv(cfd, dbuf, sizeof(dbuf), 0);
                    if (dn <= 0) break;
                    drained += (size_t)dn;
                }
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

void sim_web_set_token_rotated_cb(sim_web_token_rotated_cb_t cb, void *user_ctx)
{
    s_sw.token_rotated_cb  = cb;
    s_sw.token_rotated_ctx = user_ctx;
}

void sim_web_rotate_token(char *out_buf, size_t buf_sz)
{
    char new_tok[SIM_WEB_TOKEN_LEN + 1] = "";
    pthread_mutex_lock(&s_sw.token_mux);
    generate_token_locked(s_sw.token, sizeof(s_sw.token));
    snprintf(new_tok, sizeof(new_tok), "%s", s_sw.token);
    if (out_buf && buf_sz > 0) {
        snprintf(out_buf, buf_sz, "%s", s_sw.token);
    }
    pthread_mutex_unlock(&s_sw.token_mux);
    notify_token_rotated(new_tok);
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
