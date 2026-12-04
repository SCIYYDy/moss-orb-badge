#include "apps/orb_apps.h"
#include "media/orb_media.h"
#include "orb_app.h"
#include "orb_platform.h"
#include "orb_platform_fs.h"
#include "orb_platform_net.h"
#include "orb_platform_ota.h"
#include "orb_power.h"
#include "sim_fonts.h"
#include "sim_net.h"
#include "sim_platform.h"
#include "sim_web.h"
#include "sys/orb_notes_policy.h"
#include "sys/orb_sys_setup.h"

#include "cJSON.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

static int s_passed = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        exit(1); \
    } \
} while (0)

/* ---- Minimal Loopback Mock Server (for GET /v1/models & manifest/OTA URLs) ---- */

typedef struct {
    int             listen_fd;
    uint16_t        port;
    pthread_t       th;
    atomic_bool     stop;
    const uint8_t  *app_bin;
    size_t          app_len;
    const uint8_t  *assets_bin;
    size_t          assets_len;
    char            manifest_json[2048];
    char            manifest_bad_ver_json[2048];
} mock_cloud_t;

static void send_http_raw(int fd, const char *status, const char *ct, const void *body, size_t len)
{
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                     status, ct, len);
    if (n > 0) (void)send(fd, hdr, (size_t)n, 0);
    size_t sent = 0;
    const uint8_t *p = (const uint8_t *)body;
    while (sent < len) {
        ssize_t w = send(fd, p + sent, len - sent, 0);
        if (w <= 0) break;
        sent += (size_t)w;
    }
}

static void *mock_cloud_thread(void *arg)
{
    mock_cloud_t *mc = (mock_cloud_t *)arg;
    while (!atomic_load(&mc->stop)) {
        struct pollfd pfd = { .fd = mc->listen_fd, .events = POLLIN };
        if (poll(&pfd, 1, 100) <= 0) continue;
        int cfd = accept(mc->listen_fd, NULL, NULL);
        if (cfd < 0) continue;

        char req[4096] = {0};
        ssize_t got = recv(cfd, req, sizeof(req) - 1, 0);
        if (got > 0) {
            char method[16] = "", path[256] = "";
            sscanf(req, "%15s %255s", method, path);
            if (strcmp(path, "/v1/models") == 0) {
                if (strstr(req, "Authorization: Bearer sk-valid-test-key-9f2a") != NULL) {
                    const char *ok = "{\"object\":\"list\",\"data\":[{\"id\":\"nex-n2.6\"},{\"id\":\"moss-live-1.0\"}]}";
                    send_http_raw(cfd, "200 OK", "application/json", ok, strlen(ok));
                } else {
                    const char *un = "{\"error\":{\"message\":\"invalid api key\"}}";
                    send_http_raw(cfd, "401 Unauthorized", "application/json", un, strlen(un));
                }
            } else if (strcmp(path, "/manifest.json") == 0) {
                send_http_raw(cfd, "200 OK", "application/json",
                              mc->manifest_json, strlen(mc->manifest_json));
            } else if (strcmp(path, "/manifest_bad_assets_ver.json") == 0) {
                send_http_raw(cfd, "200 OK", "application/json",
                              mc->manifest_bad_ver_json, strlen(mc->manifest_bad_ver_json));
            } else if (strcmp(path, "/orb_badge.bin") == 0) {
                send_http_raw(cfd, "200 OK", "application/octet-stream",
                              mc->app_bin, mc->app_len);
            } else if (strcmp(path, "/assets.bin") == 0) {
                send_http_raw(cfd, "200 OK", "application/octet-stream",
                              mc->assets_bin, mc->assets_len);
            } else {
                send_http_raw(cfd, "404 Not Found", "text/plain", "not found", 9);
            }
        }
        close(cfd);
    }
    return NULL;
}

static void mock_cloud_start(mock_cloud_t *mc)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    CHECK(bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    socklen_t alen = sizeof(addr);
    CHECK(getsockname(fd, (struct sockaddr *)&addr, &alen) == 0);
    CHECK(listen(fd, 8) == 0);
    mc->listen_fd = fd;
    mc->port = ntohs(addr.sin_port);
    atomic_store(&mc->stop, false);
    CHECK(pthread_create(&mc->th, NULL, mock_cloud_thread, mc) == 0);
}

static void mock_cloud_stop(mock_cloud_t *mc)
{
    atomic_store(&mc->stop, true);
    shutdown(mc->listen_fd, SHUT_RDWR);
    pthread_join(mc->th, NULL);
    close(mc->listen_fd);
}

/* ---- Synthetic ESP32-S3 App Binary & ORBA v1 Assets Builders ---- */

static void wr_u16_le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint8_t *make_fake_esp32s3_app(const char *ver, size_t total_len)
{
    CHECK(total_len >= 512);
    uint8_t *b = (uint8_t *)calloc(1, total_len);
    CHECK(b != NULL);
    b[0] = 0xE9u;               /* ESP image magic */
    wr_u16_le(b + 12, 0x0009u); /* ESP32-S3 chip_id */
    wr_u32_le(b + 32, 0xABCD5432u); /* esp_app_desc_t magic_word */
    snprintf((char *)(b + 32 + 16), 32, "%s", ver);
    snprintf((char *)(b + 32 + 48), 32, "orb_badge");
    for (size_t i = 320; i < total_len; i++) b[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
    return b;
}

static uint8_t *make_fake_orba_assets(size_t *out_len, uint32_t *out_crc32)
{
    static const char *kFonts[4] = {
        "orb_font_ui_20.bin",
        "orb_font_ui_26.bin",
        "orb_font_ui_36.bin",
        "orb_font_display_76.bin",
    };
    const size_t hdr_sz = 20;
    const size_t tbl_sz = 4 * 40;
    const size_t payload_start = ((hdr_sz + tbl_sz + 15) & ~15u);
    const size_t font_sz = 64;
    const size_t total = payload_start + 4 * font_sz;
    uint8_t *b = (uint8_t *)calloc(1, total);
    CHECK(b != NULL);

    for (int i = 0; i < 4; i++) {
        uint8_t *e = b + hdr_sz + i * 40;
        snprintf((char *)e, 32, "%s", kFonts[i]);
        uint32_t ofs = (uint32_t)(payload_start + (size_t)i * font_sz);
        wr_u32_le(e + 32, ofs);
        wr_u32_le(e + 36, (uint32_t)font_sz);
        wr_u32_le(b + ofs, 48u);
        memcpy(b + ofs + 4, "head", 4);
    }

    uint32_t crc = orb_media_crc32(b + hdr_sz, total - hdr_sz);
    memcpy(b, "ORBA", 4);
    wr_u32_le(b + 4, 1u);
    wr_u32_le(b + 8, 4u);
    wr_u32_le(b + 12, (uint32_t)total);
    wr_u32_le(b + 16, crc);
    *out_len = total;
    *out_crc32 = crc;
    return b;
}

/* Raw HTTP helper for custom headers + binary body against sim_web */
static int http_raw_request(uint16_t port, const char *method, const char *target,
                            const char *extra_hdrs, const void *body, size_t body_len,
                            char *resp_out, size_t resp_cap)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    CHECK(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    char hdr[1024];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "%s %s HTTP/1.1\r\n"
                        "Host: 127.0.0.1:%u\r\n"
                        "Content-Length: %zu\r\n"
                        "%s"
                        "Connection: close\r\n"
                        "\r\n",
                        method, target, (unsigned)port, body_len,
                        extra_hdrs ? extra_hdrs : "");
    CHECK(send(fd, hdr, (size_t)hlen, 0) == hlen);
    size_t sent = 0;
    const uint8_t *p = (const uint8_t *)body;
    while (sent < body_len) {
        ssize_t w = send(fd, p + sent, body_len - sent, 0);
        CHECK(w > 0);
        sent += (size_t)w;
    }

    static char rx[65536];
    size_t got = 0;
    while (got + 1 < sizeof(rx)) {
        ssize_t r = recv(fd, rx + got, sizeof(rx) - 1 - got, 0);
        if (r <= 0) break;
        got += (size_t)r;
    }
    rx[got] = '\0';
    close(fd);

    int status = 0;
    sscanf(rx, "HTTP/%*s %d", &status);
    char *sep = strstr(rx, "\r\n\r\n");
    if (resp_out && resp_cap > 0) {
        snprintf(resp_out, resp_cap, "%s", sep ? (sep + 4) : rx);
    }
    return status;
}

/* ---- Tests ---- */

static void test_key_masking(void)
{
    char out[32];
    orb_setup_mask_api_key(NULL, out, sizeof(out));
    CHECK(strcmp(out, "") == 0);
    orb_setup_mask_api_key("abc", out, sizeof(out));
    CHECK(strcmp(out, "****") == 0);
    orb_setup_mask_api_key("1234", out, sizeof(out));
    CHECK(strcmp(out, "****") == 0);
    orb_setup_mask_api_key("sk-moss-secret-9f2a", out, sizeof(out));
    CHECK(strcmp(out, "****9f2a") == 0);
    s_passed++;
    printf("[PASS] test_key_masking\n");
}

static void test_notes_retention_and_reclaim(void)
{
    /* 1. Count cap: create 25 notes -> must retain newest 20, prune oldest 5 */
    for (int i = 1; i <= 25; i++) {
        char vp[128];
        snprintf(vp, sizeof(vp), "/media/notes/20261204-0000%02d.md", i);
        orb_fs_file_t *f = orb_platform_fs_open(vp, "wb");
        CHECK(f != NULL);
        char content[64];
        snprintf(content, sizeof(content), "# Note %02d\n", i);
        CHECK(orb_platform_fs_write(f, content, strlen(content)) == strlen(content));
        CHECK(orb_platform_fs_close(f));

        char host[512];
        CHECK(orb_platform_fs_sim_resolve_path(vp, host, sizeof(host)));
        struct utimbuf tb = { .actime = 1764800000 + i * 60, .modtime = 1764800000 + i * 60 };
        CHECK(utime(host, &tb) == 0);
    }

    orb_notes_prune_stats_t st;
    CHECK(orb_meeting_notes_enforce_default_retention(&st));
    CHECK(st.file_count == 20);
    CHECK(st.removed_count == 5);
    CHECK(!orb_platform_fs_exists("/media/notes/20261204-000001.md"));
    CHECK(!orb_platform_fs_exists("/media/notes/20261204-000005.md"));
    CHECK(orb_platform_fs_exists("/media/notes/20261204-000006.md"));
    CHECK(orb_platform_fs_exists("/media/notes/20261204-000025.md"));

    /* Clear all notes */
    CHECK(orb_meeting_notes_enforce_limits(0, 0, &st));
    CHECK(st.file_count == 0);

    /* 2. Byte cap: 5 notes x 300 KB = 1.5 MiB -> must retain newest 3 (900 KB <= 1 MiB) */
    uint8_t *big = (uint8_t *)malloc(300u * 1024u);
    CHECK(big != NULL);
    memset(big, 'A', 300u * 1024u);
    for (int i = 1; i <= 5; i++) {
        char vp[128];
        snprintf(vp, sizeof(vp), "/media/notes/20261204-0100%02d.md", i);
        orb_fs_file_t *f = orb_platform_fs_open(vp, "wb");
        CHECK(f != NULL);
        CHECK(orb_platform_fs_write(f, big, 300u * 1024u) == 300u * 1024u);
        CHECK(orb_platform_fs_close(f));

        char host[512];
        CHECK(orb_platform_fs_sim_resolve_path(vp, host, sizeof(host)));
        struct utimbuf tb = { .actime = 1764810000 + i * 60, .modtime = 1764810000 + i * 60 };
        CHECK(utime(host, &tb) == 0);
    }
    free(big);

    CHECK(orb_meeting_notes_enforce_default_retention(&st));
    CHECK(st.file_count == 3);
    CHECK(st.removed_count == 2);
    CHECK(st.total_bytes == 900u * 1024u);
    CHECK(!orb_platform_fs_exists("/media/notes/20261204-010001.md"));
    CHECK(!orb_platform_fs_exists("/media/notes/20261204-010002.md"));
    CHECK(orb_platform_fs_exists("/media/notes/20261204-010003.md"));

    /* 3. Pre-write reclaim for Frame media: reclaim 500 KB -> deletes 2 oldest (600 KB) */
    size_t deleted = 0;
    size_t freed = orb_meeting_notes_reclaim_bytes(500u * 1024u, &deleted);
    CHECK(deleted == 2);
    CHECK(freed == 600u * 1024u);
    CHECK(!orb_platform_fs_exists("/media/notes/20261204-010003.md"));
    CHECK(!orb_platform_fs_exists("/media/notes/20261204-010004.md"));
    CHECK(orb_platform_fs_exists("/media/notes/20261204-010005.md"));

    s_passed++;
    printf("[PASS] test_notes_retention_and_reclaim\n");
}

static void test_setup_and_ota_http_e2e(void)
{
    size_t app_len = 4096;
    uint8_t *app_bin = make_fake_esp32s3_app("v0.9.0-test", app_len);
    size_t assets_len = 0;
    uint32_t assets_crc = 0;
    uint8_t *assets_bin = make_fake_orba_assets(&assets_len, &assets_crc);

    /* Compute real SHA-256 via sim_ota stream once (or directly) */
    char app_sha[65] = "", assets_sha[65] = "", dummy_ver[32] = "", err[96] = "";
    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_APP, app_len, NULL, NULL, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_write(app_bin, app_len, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_end(dummy_ver, sizeof(dummy_ver), app_sha, sizeof(app_sha), err, sizeof(err)) == ORB_OTA_OK);
    CHECK(strcmp(dummy_ver, "v0.9.0-test") == 0 && strlen(app_sha) == 64);

    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_ASSETS, assets_len, NULL, NULL, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_write(assets_bin, assets_len, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_end(dummy_ver, sizeof(dummy_ver), assets_sha, sizeof(assets_sha), err, sizeof(err)) == ORB_OTA_OK);
    CHECK(strlen(assets_sha) == 64);

    mock_cloud_t mc = {0};
    mc.app_bin = app_bin;
    mc.app_len = app_len;
    mc.assets_bin = assets_bin;
    mc.assets_len = assets_len;
    mock_cloud_start(&mc);

    snprintf(mc.manifest_json, sizeof(mc.manifest_json),
             "{\"schema_version\":1,\"version\":\"v0.9.0-test\",\"min_assets_version\":1,"
             "\"published_at\":\"2026-12-04T08:00:00Z\",\"notes\":\"Test release\","
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"version\":1,\"url\":\"http://127.0.0.1:%u/assets.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, assets_len, assets_sha, (unsigned)assets_crc);

    snprintf(mc.manifest_bad_ver_json, sizeof(mc.manifest_bad_ver_json),
             "{\"schema_version\":1,\"version\":\"v1.0.0-bad\",\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"}}",
             (unsigned)mc.port, app_len, app_sha);

    char base_env[64];
    snprintf(base_env, sizeof(base_env), "http://127.0.0.1:%u", (unsigned)mc.port);
    setenv("ORB_MOSS_API_BASE", base_env, 1);

    CHECK(sim_web_start(0, true, NULL, NULL));
    uint16_t port = sim_web_get_port();
    static char resp[32768];
    char tok[32] = "", hdrs[256] = "";
    resp[0] = '\0';

    /* 1. GET /setup serves HTML */
    int st = http_raw_request(port, "GET", "/setup", NULL, NULL, 0, resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "MOSS API Key") != NULL);

    /* 2. POST /api/setup/key with bad token -> 401 */
    const char *bad_key_body = "{\"api_key\":\"sk-wrong-key-0000\"}";
    st = http_raw_request(port, "POST", "/api/setup/key",
                          "Content-Type: application/json\r\nX-Orb-Token: deadbeef0000\r\n",
                          bad_key_body, strlen(bad_key_body), resp, sizeof(resp));
    CHECK(st == 401);

    /* 3. POST /api/setup/key with valid token + invalid Key -> 422 AND token NOT consumed */
    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "Content-Type: application/json\r\nX-Orb-Token: %s\r\n", tok);
    st = http_raw_request(port, "POST", "/api/setup/key", hdrs,
                          bad_key_body, strlen(bad_key_body), resp, sizeof(resp));
    CHECK(st == 422 && strstr(resp, "401") != NULL);
    char tok_after_fail[32] = "";
    sim_web_get_token(tok_after_fail, sizeof(tok_after_fail));
    CHECK(strcmp(tok, tok_after_fail) == 0);

    /* 4. POST /api/setup/key with SAME token + valid Key -> 200, masked last 4, token rotated */
    const char *good_key_body = "{\"api_key\":\"sk-valid-test-key-9f2a\"}";
    st = http_raw_request(port, "POST", "/api/setup/key", hdrs,
                          good_key_body, strlen(good_key_body), resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "\"ok\":true") != NULL &&
          strstr(resp, "\"****9f2a\"") != NULL && strstr(resp, "sk-valid") == NULL);

    char tok2[32] = "";
    sim_web_get_token(tok2, sizeof(tok2));
    CHECK(strcmp(tok, tok2) != 0);

    /* 5. Reusing old token -> 401 */
    st = http_raw_request(port, "POST", "/api/setup/key", hdrs,
                          good_key_body, strlen(good_key_body), resp, sizeof(resp));
    CHECK(st == 401);

    /* 6. GET /api/setup/status returns masked key only */
    st = http_raw_request(port, "GET", "/api/setup/status", NULL, NULL, 0, resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "\"has_api_key\":true") != NULL &&
          strstr(resp, "\"****9f2a\"") != NULL && strstr(resp, "sk-valid") == NULL);

    /* 7. POST /api/ota with bad SHA256 -> 400 */
    snprintf(hdrs, sizeof(hdrs),
             "X-Orb-Token: %s\r\nX-Orb-Target: app\r\n"
             "X-Orb-Sha256: 0000000000000000000000000000000000000000000000000000000000000000\r\n",
             tok2);
    st = http_raw_request(port, "POST", "/api/ota", hdrs, app_bin, app_len, resp, sizeof(resp));
    CHECK(st == 400 && strstr(resp, "SHA256") != NULL);

    /* 8. POST /api/ota with valid ESP32-S3 bin + valid SHA256 -> 200 + reboot_token */
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: app\r\nX-Orb-Sha256: %s\r\n",
             tok2, app_sha);
    st = http_raw_request(port, "POST", "/api/ota", hdrs, app_bin, app_len, resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "\"ok\":true") != NULL && strstr(resp, "v0.9.0-test") != NULL);

    cJSON *rj = cJSON_Parse(resp);
    CHECK(rj != NULL);
    const cJSON *rbt = cJSON_GetObjectItemCaseSensitive(rj, "reboot_token");
    CHECK(cJSON_IsString(rbt) && strlen(rbt->valuestring) > 0);
    char rb_hdr[128];
    snprintf(rb_hdr, sizeof(rb_hdr), "X-Orb-Token: %s\r\n", rbt->valuestring);
    cJSON_Delete(rj);

    /* 9. POST /api/ota/reboot with reboot_token -> 200 + simulated reboot fires */
    uint32_t rb_before = sim_ota_get_reboot_count();
    st = http_raw_request(port, "POST", "/api/ota/reboot", rb_hdr, NULL, 0, resp, sizeof(resp));
    CHECK(st == 200);
    orb_net_sleep_ms(300);
    CHECK(sim_ota_get_reboot_count() == rb_before + 1);
    char now_ver[32] = "";
    orb_ota_get_version(now_ver, sizeof(now_ver));
    CHECK(strcmp(now_ver, "v0.9.0-test") == 0);

    /* 10. POST /api/ota with corrupted ORBA assets -> 400; valid ORBA assets -> 200 */
    sim_web_get_token(tok2, sizeof(tok2));
    assets_bin[assets_len - 1] ^= 0xFFu;
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: assets\r\n", tok2);
    st = http_raw_request(port, "POST", "/api/ota", hdrs, assets_bin, assets_len, resp, sizeof(resp));
    CHECK(st == 400 && strstr(resp, "CRC32") != NULL);

    assets_bin[assets_len - 1] ^= 0xFFu;
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: assets\r\nX-Orb-Sha256: %s\r\n",
             tok2, assets_sha);
    st = http_raw_request(port, "POST", "/api/ota", hdrs, assets_bin, assets_len, resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "\"target\":\"assets\"") != NULL);

    /* 11. Online manifest version-mismatch rejection (min_assets_version=2, no assets) */
    char bad_man_body[256];
    snprintf(bad_man_body, sizeof(bad_man_body),
             "{\"manifest_url\":\"http://127.0.0.1:%u/manifest_bad_assets_ver.json\"}",
             (unsigned)mc.port);
    st = http_raw_request(port, "POST", "/api/ota/check", "Content-Type: application/json\r\n",
                          bad_man_body, strlen(bad_man_body), resp, sizeof(resp));
    CHECK(st == 502 && strstr(resp, "manifest_check_failed") != NULL);

    /* 12. Online manifest check & apply end-to-end */
    char good_man_body[256];
    snprintf(good_man_body, sizeof(good_man_body),
             "{\"manifest_url\":\"http://127.0.0.1:%u/manifest.json\"}",
             (unsigned)mc.port);
    sim_web_get_token(tok2, sizeof(tok2));
    snprintf(hdrs, sizeof(hdrs), "Content-Type: application/json\r\nX-Orb-Token: %s\r\n", tok2);
    st = http_raw_request(port, "POST", "/api/ota/check", hdrs,
                          good_man_body, strlen(good_man_body), resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "\"version\":\"v0.9.0-test\"") != NULL);

    st = http_raw_request(port, "POST", "/api/ota/apply", hdrs,
                          good_man_body, strlen(good_man_body), resp, sizeof(resp));
    CHECK(st == 202 && strstr(resp, "\"status\":\"started\"") != NULL);

    bool ready = false;
    for (int i = 0; i < 40; i++) {
        orb_net_sleep_ms(50);
        st = http_raw_request(port, "GET", "/api/ota/status", NULL, NULL, 0, resp, sizeof(resp));
        if (st == 200 && strstr(resp, "\"state\":\"ready_reboot\"") != NULL) {
            ready = true;
            break;
        }
    }
    CHECK(ready);

    sim_web_stop();
    mock_cloud_stop(&mc);
    free(app_bin);
    free(assets_bin);

    s_passed++;
    printf("[PASS] test_setup_and_ota_http_e2e\n");
}

static void test_settings_power_and_erase(void)
{
    /* 1. Power KV contract (ui/orb_power.c) */
    CHECK(orb_power_get_screen_off_s() == 60u);
    CHECK(orb_power_get_brightness() == 80u);

    orb_power_set_screen_off_s(30u);
    CHECK(orb_power_get_screen_off_s() == 30u);
    orb_power_set_screen_off_s(300u);
    CHECK(orb_power_get_screen_off_s() == 300u);
    orb_power_set_screen_off_s(0u);
    CHECK(orb_power_get_screen_off_s() == 0u);
    orb_power_set_screen_off_s(999u); /* invalid snaps to nearest allowed value (300) */
    CHECK(orb_power_get_screen_off_s() == 300u);
    orb_power_set_screen_off_s(90u);  /* 46..180 snaps to 60 */
    CHECK(orb_power_get_screen_off_s() == 60u);

    int32_t kv_off = -1;
    CHECK(orb_platform_kv_get_i32("pwr_off_s", &kv_off) && kv_off == 60);

    orb_power_set_brightness(10u); /* clamps to 20 */
    CHECK(orb_power_get_brightness() == 20u);
    orb_power_set_brightness(150u); /* clamps to 100 */
    CHECK(orb_power_get_brightness() == 100u);
    orb_power_set_brightness(65u);
    CHECK(orb_power_get_brightness() == 65u);

    int32_t kv_br = -1;
    CHECK(orb_platform_kv_get_i32("pwr_bright", &kv_br) && kv_br == 65);

    /* 2. Key & Wi-Fi erase */
    CHECK(orb_net_set_api_key("sk-test-erase-1234"));
    CHECK(orb_net_has_api_key());
    CHECK(orb_net_clear_api_key());
    CHECK(!orb_net_has_api_key());

    CHECK(orb_net_clear_wifi());
    orb_net_status_t st;
    orb_net_get_status(&st);
    CHECK(st.state == ORB_WIFI_DISCONNECTED && st.ssid[0] == '\0' && st.ip[0] == '\0');

    /* 3. Settings registered as the 6th (last) app */
    orb_apps_register_all();
    CHECK(orb_app_count() == 6u);
    const orb_app_desc_t *sixth = orb_app_get(5u);
    CHECK(sixth != NULL && strcmp(sixth->id, "settings") == 0 && strcmp(sixth->name, "设置") == 0);

    s_passed++;
    printf("[PASS] test_settings_power_and_erase\n");
}

int main(void)
{
    char tmpdir[] = "/tmp/orb_ota_setup_test_XXXXXX";
    CHECK(mkdtemp(tmpdir) != NULL);

    sim_platform_init(true);
    orb_platform_fs_sim_set_root(tmpdir);
    CHECK(orb_platform_fs_init());
    CHECK(orb_net_init() == ORB_NET_OK);
    orb_ota_init();

    test_key_masking();
    test_notes_retention_and_reclaim();
    test_setup_and_ota_http_e2e();
    test_settings_power_and_erase();

    orb_net_deinit();
    sim_platform_shutdown();
    printf("All %d orb_ota_setup unit & integration tests passed!\n", s_passed);
    return 0;
}
