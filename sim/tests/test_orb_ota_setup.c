#include "apps/orb_apps.h"
#include "apps/settings/orb_settings.h"
#include "media/orb_media.h"
#include "orb_app.h"
#include "orb_feedback.h"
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
#include "sys/orb_ota_ext.h"
#include "sys/orb_sys_setup.h"

#include "cJSON.h"

#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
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

/* ---- Portable Pure-C SHA-256 Helper for Test Fixtures ---- */

static uint32_t sha_rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

static void test_sha256_hex(const uint8_t *data, size_t len, char out_hex[65])
{
    static const uint32_t K[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t H[8] = {
        0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,
        0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u
    };
    size_t total = ((len + 9u + 63u) / 64u) * 64u;
    uint8_t *buf = (uint8_t *)calloc(1, total);
    CHECK(buf != NULL);
    if (len > 0) memcpy(buf, data, len);
    buf[len] = 0x80u;
    uint64_t bitlen = (uint64_t)len * 8ULL;
    for (int i = 0; i < 8; i++) {
        buf[total - 1u - (size_t)i] = (uint8_t)((bitlen >> (i * 8)) & 0xFFu);
    }
    for (size_t off = 0; off < total; off += 64u) {
        uint32_t W[64];
        for (int i = 0; i < 16; i++) {
            const uint8_t *p = buf + off + (size_t)i * 4u;
            W[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                   ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = sha_rotr(W[i - 15], 7) ^ sha_rotr(W[i - 15], 18) ^ (W[i - 15] >> 3);
            uint32_t s1 = sha_rotr(W[i - 2], 17) ^ sha_rotr(W[i - 2], 19) ^ (W[i - 2] >> 10);
            W[i] = W[i - 16] + s0 + W[i - 7] + s1;
        }
        uint32_t a = H[0], b = H[1], c = H[2], d = H[3], e = H[4], f = H[5], g = H[6], h = H[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = sha_rotr(e, 6) ^ sha_rotr(e, 11) ^ sha_rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = h + S1 + ch + K[i] + W[i];
            uint32_t S0 = sha_rotr(a, 2) ^ sha_rotr(a, 13) ^ sha_rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        H[0] += a; H[1] += b; H[2] += c; H[3] += d;
        H[4] += e; H[5] += f; H[6] += g; H[7] += h;
    }
    free(buf);
    for (int i = 0; i < 8; i++) {
        snprintf(out_hex + i * 8, 9, "%08x", H[i]);
    }
    out_hex[64] = '\0';
}

/* ---- Loopback Mock Server (GET /v1/models, manifests, redirects, slow app, errors) ---- */

typedef struct {
    int             listen_fd;
    uint16_t        port;
    pthread_t       th;
    atomic_bool     stop;
    atomic_uint     manifest_hits;
    const uint8_t  *app_bin;
    size_t          app_len;
    const uint8_t  *assets_bin;
    size_t          assets_len;
    const uint8_t  *assets_v2_bin;
    size_t          assets_v2_len;
    char            manifest_json[2048];
    char            manifest_v2_json[2048];
    char            manifest_bad_ver_json[2048];
    char            manifest_lying_ver_json[2048];
    char            manifest_bad_crc_json[2048];
    char            manifest_app_404_json[2048];
    char            manifest_app_bad_sha_json[2048];
    char            manifest_slow_app_json[2048];
    char            manifest_optional_assets_json[2048];
    char            manifest_long_redirect_json[2048];
    atomic_int      slow_app_delay_ms;
    atomic_bool     slow_app_entered;
    atomic_int      models_delay_ms;
    atomic_bool     models_entered;
} mock_cloud_t;

static void send_http_raw_extra(int fd, const char *status, const char *ct,
                                const char *extra_hdrs, const void *body, size_t len)
{
    char hdr[4096];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%sConnection: close\r\n\r\n",
                     status, ct, len, extra_hdrs ? extra_hdrs : "");
    if (n > 0) (void)send(fd, hdr, (size_t)n, 0);
    size_t sent = 0;
    const uint8_t *p = (const uint8_t *)body;
    while (sent < len) {
        ssize_t w = send(fd, p + sent, len - sent, 0);
        if (w <= 0) break;
        sent += (size_t)w;
    }
}

static void send_http_raw(int fd, const char *status, const char *ct, const void *body, size_t len)
{
    send_http_raw_extra(fd, status, ct, NULL, body, len);
}

static void *mock_cloud_thread(void *arg)
{
    mock_cloud_t *mc = (mock_cloud_t *)arg;
    while (!atomic_load(&mc->stop)) {
        struct pollfd pfd = { .fd = mc->listen_fd, .events = POLLIN };
        if (poll(&pfd, 1, 50) <= 0) continue;
        int cfd = accept(mc->listen_fd, NULL, NULL);
        if (cfd < 0) continue;

        char req[4096] = {0};
        ssize_t got = recv(cfd, req, sizeof(req) - 1, 0);
        if (got > 0) {
            char method[16] = "";
            char path[3072] = "";
            sscanf(req, "%15s %3071s", method, path);
            if (strcmp(path, "/v1/models") == 0) {
                atomic_store(&mc->models_entered, true);
                int mdelay = atomic_load(&mc->models_delay_ms);
                while (mdelay > 0 && !atomic_load(&mc->stop)) {
                    uint32_t step = mdelay > 20 ? 20u : (uint32_t)mdelay;
                    orb_net_sleep_ms(step);
                    mdelay -= (int)step;
                }
                if (strstr(req, "Authorization: Bearer sk-valid-test-key-9f2a") != NULL) {
                    const char *ok = "{\"object\":\"list\",\"data\":[{\"id\":\"nex-n2.6\"},{\"id\":\"moss-live-1.0\"}]}";
                    send_http_raw(cfd, "200 OK", "application/json", ok, strlen(ok));
                } else {
                    const char *un = "{\"error\":{\"message\":\"invalid api key\"}}";
                    send_http_raw(cfd, "401 Unauthorized", "application/json", un, strlen(un));
                }
            } else if (strcmp(path, "/manifest.json") == 0) {
                atomic_fetch_add(&mc->manifest_hits, 1u);
                send_http_raw(cfd, "200 OK", "application/json",
                              mc->manifest_json, strlen(mc->manifest_json));
            } else if (strcmp(path, "/manifest_v2.json") == 0) {
                atomic_fetch_add(&mc->manifest_hits, 1u);
                send_http_raw(cfd, "200 OK", "application/json",
                              mc->manifest_v2_json, strlen(mc->manifest_v2_json));
            } else if (strcmp(path, "/manifest_optional_assets.json") == 0) {
                atomic_fetch_add(&mc->manifest_hits, 1u);
                send_http_raw(cfd, "200 OK", "application/json",
                              mc->manifest_optional_assets_json, strlen(mc->manifest_optional_assets_json));
            } else if (strcmp(path, "/manifest_bad_assets_ver.json") == 0) {
                atomic_fetch_add(&mc->manifest_hits, 1u);
                send_http_raw(cfd, "200 OK", "application/json",
                              mc->manifest_bad_ver_json, strlen(mc->manifest_bad_ver_json));
            } else if (strcmp(path, "/manifest_lying_ver.json") == 0) {
                atomic_fetch_add(&mc->manifest_hits, 1u);
                send_http_raw(cfd, "200 OK", "application/json",
                              mc->manifest_lying_ver_json, strlen(mc->manifest_lying_ver_json));
            } else if (strcmp(path, "/manifest_bad_crc.json") == 0) {
                atomic_fetch_add(&mc->manifest_hits, 1u);
                send_http_raw(cfd, "200 OK", "application/json",
                              mc->manifest_bad_crc_json, strlen(mc->manifest_bad_crc_json));
            } else if (strcmp(path, "/manifest_app_404.json") == 0) {
                atomic_fetch_add(&mc->manifest_hits, 1u);
                send_http_raw(cfd, "200 OK", "application/json",
                              mc->manifest_app_404_json, strlen(mc->manifest_app_404_json));
            } else if (strcmp(path, "/manifest_app_bad_sha.json") == 0) {
                atomic_fetch_add(&mc->manifest_hits, 1u);
                send_http_raw(cfd, "200 OK", "application/json",
                              mc->manifest_app_bad_sha_json, strlen(mc->manifest_app_bad_sha_json));
            } else if (strcmp(path, "/manifest_slow_app.json") == 0) {
                atomic_fetch_add(&mc->manifest_hits, 1u);
                send_http_raw(cfd, "200 OK", "application/json",
                              mc->manifest_slow_app_json, strlen(mc->manifest_slow_app_json));
            } else if (strcmp(path, "/redirect_good") == 0) {
                char loc[128];
                snprintf(loc, sizeof(loc), "Location: http://127.0.0.1:%u/manifest.json\r\n", (unsigned)mc->port);
                send_http_raw_extra(cfd, "302 Found", "text/plain", loc, "", 0);
            } else if (strcmp(path, "/redirect_long_manifest") == 0) {
                char sig[360];
                memset(sig, 'a', sizeof(sig) - 1);
                sig[sizeof(sig) - 1] = '\0';
                char loc[640];
                snprintf(loc, sizeof(loc),
                         "Location: http://127.0.0.1:%u/long_signed_manifest?X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Signature=%s\r\n",
                         (unsigned)mc->port, sig);
                send_http_raw_extra(cfd, "302 Found", "text/plain", loc, "", 0);
            } else if (strncmp(path, "/long_signed_manifest?", 22) == 0) {
                atomic_fetch_add(&mc->manifest_hits, 1u);
                const char *body = mc->manifest_long_redirect_json[0] ? mc->manifest_long_redirect_json : mc->manifest_json;
                send_http_raw(cfd, "200 OK", "application/json", body, strlen(body));
            } else if (strcmp(path, "/redirect_long_app") == 0) {
                char sig[360];
                memset(sig, 'b', sizeof(sig) - 1);
                sig[sizeof(sig) - 1] = '\0';
                char loc[640];
                snprintf(loc, sizeof(loc),
                         "Location: http://127.0.0.1:%u/long_signed_app?X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Signature=%s\r\n",
                         (unsigned)mc->port, sig);
                send_http_raw_extra(cfd, "302 Found", "text/plain", loc, "", 0);
            } else if (strncmp(path, "/long_signed_app?", 17) == 0) {
                send_http_raw(cfd, "200 OK", "application/octet-stream",
                              mc->app_bin, mc->app_len);
            } else if (strcmp(path, "/redirect_oversize") == 0) {
                char pad[2150];
                memset(pad, 'z', sizeof(pad) - 1);
                pad[sizeof(pad) - 1] = '\0';
                char loc[2300];
                snprintf(loc, sizeof(loc), "Location: http://127.0.0.1:%u/oversize?p=%s\r\n",
                         (unsigned)mc->port, pad);
                send_http_raw_extra(cfd, "302 Found", "text/plain", loc, "", 0);
            } else if (strcmp(path, "/redirect_bad_scheme") == 0) {
                send_http_raw_extra(cfd, "302 Found", "text/plain",
                                    "Location: http://example.com/evil.json\r\n", "", 0);
            } else if (strcmp(path, "/redirect_loop") == 0) {
                char loc[128];
                snprintf(loc, sizeof(loc), "Location: http://127.0.0.1:%u/redirect_loop\r\n", (unsigned)mc->port);
                send_http_raw_extra(cfd, "302 Found", "text/plain", loc, "", 0);
            } else if (strcmp(path, "/orb_badge.bin") == 0) {
                send_http_raw(cfd, "200 OK", "application/octet-stream",
                              mc->app_bin, mc->app_len);
            } else if (strcmp(path, "/orb_badge_slow.bin") == 0) {
                atomic_store(&mc->slow_app_entered, true);
                int delay = atomic_load(&mc->slow_app_delay_ms);
                while (delay > 0 && !atomic_load(&mc->stop)) {
                    uint32_t step = delay > 20 ? 20u : (uint32_t)delay;
                    orb_net_sleep_ms(step);
                    delay -= (int)step;
                }
                send_http_raw(cfd, "200 OK", "application/octet-stream",
                              mc->app_bin, mc->app_len);
            } else if (strcmp(path, "/assets.bin") == 0) {
                send_http_raw(cfd, "200 OK", "application/octet-stream",
                              mc->assets_bin, mc->assets_len);
            } else if (strcmp(path, "/assets_v2.bin") == 0) {
                send_http_raw(cfd, "200 OK", "application/octet-stream",
                              mc->assets_v2_bin, mc->assets_v2_len);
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
    CHECK(listen(fd, 16) == 0);
    mc->listen_fd = fd;
    mc->port = ntohs(addr.sin_port);
    atomic_store(&mc->stop, false);
    atomic_store(&mc->manifest_hits, 0u);
    CHECK(pthread_create(&mc->th, NULL, mock_cloud_thread, mc) == 0);
}

static void mock_cloud_stop(mock_cloud_t *mc)
{
    atomic_store(&mc->stop, true);
    shutdown(mc->listen_fd, SHUT_RDWR);
    pthread_join(mc->th, NULL);
    close(mc->listen_fd);
}

/* ---- Synthetic ESP32-S3 App, ORBA Assets, and ORBM Frame Builders ---- */

static void wr_u16_le(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint8_t *make_fake_esp32s3_app(const char *ver, size_t total_len, uint8_t salt)
{
    CHECK(total_len >= 512);
    uint8_t *b = (uint8_t *)calloc(1, total_len);
    CHECK(b != NULL);
    b[0] = 0xE9u;                   /* ESP image magic */
    wr_u16_le(b + 12, 0x0009u);     /* ESP32-S3 chip_id */
    wr_u32_le(b + 32, 0xABCD5432u); /* esp_app_desc_t magic_word */
    snprintf((char *)(b + 32 + 16), 32, "%s", ver);
    snprintf((char *)(b + 32 + 48), 32, "orb_badge");
    for (size_t i = 320; i < total_len; i++) {
        b[i] = (uint8_t)((i * 37u + 13u + salt) & 0xFFu);
    }
    return b;
}

static uint8_t *make_fake_orba_assets_ex(uint32_t format_ver, uint32_t res_ver,
                                         bool include_meta, size_t font_sz, uint8_t fill_byte,
                                         size_t *out_len, uint32_t *out_crc32)
{
    static const char *kFonts[4] = {
        "orb_font_ui_20.bin",
        "orb_font_ui_26.bin",
        "orb_font_ui_36.bin",
        "orb_font_display_76.bin",
    };
    char meta_json[128] = "";
    size_t meta_len = 0;
    uint32_t fcnt = 4u;
    if (include_meta) {
        snprintf(meta_json, sizeof(meta_json),
                 "{\"format_version\":%u,\"resource_version\":%u}",
                 (unsigned)format_ver, (unsigned)res_ver);
        meta_len = strlen(meta_json);
        fcnt = 5u;
    }

    const size_t hdr_sz = 20u;
    const size_t tbl_sz = (size_t)fcnt * 40u;
    const size_t payload_start = ((hdr_sz + tbl_sz + 15u) & ~15u);
    const size_t meta_aligned = include_meta ? ((meta_len + 15u) & ~15u) : 0u;
    const size_t total = payload_start + 4u * font_sz + meta_aligned;
    uint8_t *b = (uint8_t *)calloc(1, total);
    CHECK(b != NULL);

    for (int i = 0; i < 4; i++) {
        uint8_t *e = b + hdr_sz + (size_t)i * 40u;
        snprintf((char *)e, 32, "%s", kFonts[i]);
        uint32_t ofs = (uint32_t)(payload_start + (size_t)i * font_sz);
        wr_u32_le(e + 32, ofs);
        wr_u32_le(e + 36, (uint32_t)font_sz);
        memset(b + ofs, (int)(fill_byte + (uint8_t)i), font_sz);
        wr_u32_le(b + ofs, 48u);
        memcpy(b + ofs + 4, "head", 4);
    }

    if (include_meta) {
        uint8_t *e = b + hdr_sz + 4u * 40u;
        snprintf((char *)e, 32, "%s", ORB_ORBA_META_ENTRY_NAME);
        uint32_t ofs = (uint32_t)(payload_start + 4u * font_sz);
        wr_u32_le(e + 32, ofs);
        wr_u32_le(e + 36, (uint32_t)meta_len);
        memcpy(b + ofs, meta_json, meta_len);
    }

    uint32_t crc = orb_media_crc32(b + hdr_sz, total - hdr_sz);
    memcpy(b, "ORBA", 4);
    wr_u32_le(b + 4, format_ver);
    wr_u32_le(b + 8, fcnt);
    wr_u32_le(b + 12, (uint32_t)total);
    wr_u32_le(b + 16, crc);
    if (out_len) *out_len = total;
    if (out_crc32) *out_crc32 = crc;
    return b;
}

static uint8_t *make_fake_orbm_bytes(size_t frame_sz, uint8_t fill_byte, size_t *out_len)
{
    const char *meta = "{\"source\":\"upload\",\"title\":\"Test Frame\"}";
    size_t meta_len = strlen(meta);
    size_t data_off = (size_t)ORBM_HEADER_SIZE + meta_len + 8u;
    size_t total = data_off + frame_sz + (size_t)ORBM_CRC_SIZE;
    uint8_t *b = (uint8_t *)calloc(1, total);
    CHECK(b != NULL);

    b[0] = ORBM_MAGIC_0; b[1] = ORBM_MAGIC_1; b[2] = ORBM_MAGIC_2; b[3] = ORBM_MAGIC_3;
    wr_u16_le(b + 4, ORBM_VERSION);
    wr_u16_le(b + 6, 1u);
    wr_u16_le(b + 8, ORBM_CANVAS_W);
    wr_u16_le(b + 10, ORBM_CANVAS_H);
    wr_u16_le(b + 12, 0u);
    wr_u16_le(b + 14, 0u);
    wr_u32_le(b + 16, (uint32_t)meta_len);
    memcpy(b + ORBM_HEADER_SIZE, meta, meta_len);
    wr_u32_le(b + ORBM_HEADER_SIZE + meta_len, (uint32_t)data_off);
    wr_u32_le(b + ORBM_HEADER_SIZE + meta_len + 4u, (uint32_t)frame_sz);
    memset(b + data_off, fill_byte, frame_sz);
    if (frame_sz >= 4) {
        b[data_off] = 0xFFu; b[data_off + 1] = 0xD8u;
        b[data_off + frame_sz - 2] = 0xFFu; b[data_off + frame_sz - 1] = 0xD9u;
    }
    uint32_t crc = orb_media_crc32(b, total - ORBM_CRC_SIZE);
    wr_u32_le(b + total - ORBM_CRC_SIZE, crc);
    if (out_len) *out_len = total;
    return b;
}

static void create_dummy_note(const char *name, size_t size_bytes, time_t mtime)
{
    char vp[128];
    snprintf(vp, sizeof(vp), "/media/notes/%s", name);
    orb_fs_file_t *f = orb_platform_fs_open(vp, "wb");
    CHECK(f != NULL);
    uint8_t *buf = (uint8_t *)malloc(size_bytes);
    CHECK(buf != NULL);
    memset(buf, 'N', size_bytes);
    CHECK(orb_platform_fs_write(f, buf, size_bytes) == size_bytes);
    CHECK(orb_platform_fs_close(f));
    free(buf);

    char host[512];
    CHECK(orb_platform_fs_sim_resolve_path(vp, host, sizeof(host)));
    struct utimbuf tb = { .actime = mtime, .modtime = mtime };
    CHECK(utime(host, &tb) == 0);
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
        if (w <= 0) break; /* Server may reject early with 413/400 and close socket */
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

static void wait_ota_terminal_state(orb_ota_status_t *out)
{
    for (int i = 0; i < 120; i++) {
        orb_ota_get_status(out);
        if (out->state == ORB_OTA_STATE_READY_REBOOT ||
            out->state == ORB_OTA_STATE_ERROR ||
            out->state == ORB_OTA_STATE_IDLE) {
            break;
        }
        orb_net_sleep_ms(25);
    }
}

/* Token rotation callback tracker */
static atomic_uint s_tok_rot_count = 0;
static char        s_tok_rot_last[32] = "";
static pthread_mutex_t s_tok_rot_mu = PTHREAD_MUTEX_INITIALIZER;

static void on_test_token_rotated(const char *new_token, void *user_ctx)
{
    (void)user_ctx;
    pthread_mutex_lock(&s_tok_rot_mu);
    snprintf(s_tok_rot_last, sizeof(s_tok_rot_last), "%s", new_token ? new_token : "");
    pthread_mutex_unlock(&s_tok_rot_mu);
    atomic_fetch_add(&s_tok_rot_count, 1u);
}

/* ---- Existing Unit Tests ---- */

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
    for (int i = 1; i <= 25; i++) {
        char name[64];
        snprintf(name, sizeof(name), "20261204-0000%02d.md", i);
        create_dummy_note(name, 16, 1764800000 + i * 60);
    }

    orb_notes_prune_stats_t st;
    CHECK(orb_meeting_notes_enforce_default_retention(&st));
    CHECK(st.file_count == 20);
    CHECK(st.removed_count == 5);
    CHECK(!orb_platform_fs_exists("/media/notes/20261204-000001.md"));
    CHECK(!orb_platform_fs_exists("/media/notes/20261204-000005.md"));
    CHECK(orb_platform_fs_exists("/media/notes/20261204-000006.md"));
    CHECK(orb_platform_fs_exists("/media/notes/20261204-000025.md"));

    CHECK(orb_meeting_notes_enforce_limits(0, 0, &st));
    CHECK(st.file_count == 0);

    for (int i = 1; i <= 5; i++) {
        char name[64];
        snprintf(name, sizeof(name), "20261204-0100%02d.md", i);
        create_dummy_note(name, 300u * 1024u, 1764810000 + i * 60);
    }

    CHECK(orb_meeting_notes_enforce_default_retention(&st));
    CHECK(st.file_count == 3);
    CHECK(st.removed_count == 2);
    CHECK(st.total_bytes == 900u * 1024u);

    size_t deleted = 0;
    size_t freed = orb_meeting_notes_reclaim_bytes(500u * 1024u, &deleted);
    CHECK(deleted == 2);
    CHECK(freed == 600u * 1024u);
    CHECK(orb_platform_fs_exists("/media/notes/20261204-010005.md"));
    CHECK(orb_meeting_notes_wipe_all());

    s_passed++;
    printf("[PASS] test_notes_retention_and_reclaim\n");
}

static void test_setup_and_ota_http_e2e(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);

    size_t app_len = 4096;
    uint8_t *app_bin = make_fake_esp32s3_app("v0.9.0-test", app_len, 1);
    size_t assets_len = 0;
    uint32_t assets_crc = 0;
    uint8_t *assets_bin = make_fake_orba_assets_ex(1u, 1u, false, 64, 0x31, &assets_len, &assets_crc);
    sim_ota_test_reset("v0.2.0-init", assets_bin, assets_len);

    char app_sha[65], assets_sha[65];
    test_sha256_hex(app_bin, app_len, app_sha);
    test_sha256_hex(assets_bin, assets_len, assets_sha);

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

    /* 1. GET /setup serves HTML */
    int st = http_raw_request(port, "GET", "/setup", NULL, NULL, 0, resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "MOSS API Key") != NULL);

    /* 2. POST /api/setup/key with bad token -> 401 */
    const char *bad_key_body = "{\"api_key\":\"sk-wrong-key-0000\"}";
    st = http_raw_request(port, "POST", "/api/setup/key",
                          "Content-Type: application/json\r\nX-Orb-Token: deadbeef0000\r\n",
                          bad_key_body, strlen(bad_key_body), resp, sizeof(resp));
    CHECK(st == 401);

    /* 3. Valid token + invalid Key -> 422 AND token NOT consumed */
    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "Content-Type: application/json\r\nX-Orb-Token: %s\r\n", tok);
    st = http_raw_request(port, "POST", "/api/setup/key", hdrs,
                          bad_key_body, strlen(bad_key_body), resp, sizeof(resp));
    CHECK(st == 422 && strstr(resp, "401") != NULL);
    char tok_after_fail[32] = "";
    sim_web_get_token(tok_after_fail, sizeof(tok_after_fail));
    CHECK(strcmp(tok, tok_after_fail) == 0);

    /* 4. Same token + valid Key -> 200, masked last 4, token rotated */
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

    /* Confirm boot self-test so running slot leaves PENDING_VERIFY */
    orb_ota_self_test_t pass_chk = {
        .display_ok = true, .ui_ok = true, .fonts_ok = true,
        .net_init_ok = true, .tasks_alive = true, .min_internal_free_bytes = 0
    };
    CHECK(orb_ota_run_boot_self_test(&pass_chk));

    /* 10. POST /api/ota with corrupted ORBA assets (with matching SHA of corrupted bytes) -> 400 CRC32 */
    sim_web_get_token(tok2, sizeof(tok2));
    assets_bin[assets_len - 1] ^= 0xFFu;
    char bad_assets_sha[65];
    test_sha256_hex(assets_bin, assets_len, bad_assets_sha);
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: assets\r\nX-Orb-Sha256: %s\r\n",
             tok2, bad_assets_sha);
    st = http_raw_request(port, "POST", "/api/ota", hdrs, assets_bin, assets_len, resp, sizeof(resp));
    CHECK(st == 400 && strstr(resp, "CRC32") != NULL);

    assets_bin[assets_len - 1] ^= 0xFFu;
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: assets\r\nX-Orb-Sha256: %s\r\n",
             tok2, assets_sha);
    st = http_raw_request(port, "POST", "/api/ota", hdrs, assets_bin, assets_len, resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "\"target\":\"assets\"") != NULL);

    /* 11. Authenticated online manifest version-mismatch rejection (min_assets_version=2, no assets) */
    sim_web_get_token(tok2, sizeof(tok2));
    char bad_man_body[256];
    snprintf(bad_man_body, sizeof(bad_man_body),
             "{\"manifest_url\":\"http://127.0.0.1:%u/manifest_bad_assets_ver.json\"}",
             (unsigned)mc.port);
    snprintf(hdrs, sizeof(hdrs), "Content-Type: application/json\r\nX-Orb-Token: %s\r\n", tok2);
    st = http_raw_request(port, "POST", "/api/ota/check", hdrs,
                          bad_man_body, strlen(bad_man_body), resp, sizeof(resp));
    CHECK(st == 502 && strstr(resp, "manifest_check_failed") != NULL);

    /* 12. READY_REBOOT lock blocks new online OTA until reboot or explicit cancel */
    char good_man_body[256];
    snprintf(good_man_body, sizeof(good_man_body),
             "{\"manifest_url\":\"http://127.0.0.1:%u/manifest.json\"}",
             (unsigned)mc.port);
    st = http_raw_request(port, "POST", "/api/ota/check", hdrs,
                          good_man_body, strlen(good_man_body), resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "\"version\":\"v0.9.0-test\"") != NULL);

    st = http_raw_request(port, "POST", "/api/ota/apply", hdrs,
                          good_man_body, strlen(good_man_body), resp, sizeof(resp));
    CHECK(st == 409 && orb_ota_get_owner() == ORB_OTA_OWNER_READY_REBOOT);
    CHECK(orb_ota_cancel_pending());
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_NONE);

    /* Online manifest apply end-to-end after explicit safe cancel */
    st = http_raw_request(port, "POST", "/api/ota/apply", hdrs,
                          good_man_body, strlen(good_man_body), resp, sizeof(resp));
    CHECK(st == 202 && strstr(resp, "\"status\":\"started\"") != NULL);

    bool ready = false;
    for (int i = 0; i < 60; i++) {
        orb_net_sleep_ms(40);
        st = http_raw_request(port, "GET", "/api/ota/status", NULL, NULL, 0, resp, sizeof(resp));
        if (st == 200 && strstr(resp, "\"state\":\"ready_reboot\"") != NULL &&
            strstr(resp, "\"reboot_required\":true") != NULL) {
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

/* ---- Regression Test: Blocker 3 (Combined OTA Atomicity, Slot-bound Rollback & ORBA Version Cross-check) ---- */

static void test_blocker3_combined_ota_atomicity_and_rollback(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);

    size_t app_len = 4096;
    uint8_t *app_v2 = make_fake_esp32s3_app("v2.0.0-new", app_len, 2);
    size_t assets_v1_len = 0, assets_v2_len = 0;
    uint32_t assets_v1_crc = 0, assets_v2_crc = 0;
    uint8_t *assets_v1 = make_fake_orba_assets_ex(1u, 1u, false, 64, 0x11, &assets_v1_len, &assets_v1_crc);
    uint8_t *assets_v2 = make_fake_orba_assets_ex(1u, 2u, true, 96, 0x22, &assets_v2_len, &assets_v2_crc);

    sim_ota_test_reset("v1.0.0-old", assets_v1, assets_v1_len);

    uint32_t orig_fmt = 0, orig_ver = 0, orig_crc = 0;
    CHECK(sim_ota_test_inspect_assets_partition(&orig_fmt, &orig_ver, &orig_crc));
    CHECK(orig_fmt == 1u && orig_ver == 1u && orig_crc == assets_v1_crc);

    char app_sha[65], as1_sha[65], as2_sha[65];
    test_sha256_hex(app_v2, app_len, app_sha);
    test_sha256_hex(assets_v1, assets_v1_len, as1_sha);
    test_sha256_hex(assets_v2, assets_v2_len, as2_sha);

    mock_cloud_t mc = {0};
    mc.app_bin = app_v2;
    mc.app_len = app_len;
    mc.assets_bin = assets_v1;
    mc.assets_len = assets_v1_len;
    mc.assets_v2_bin = assets_v2;
    mc.assets_v2_len = assets_v2_len;
    atomic_store(&mc.slow_app_delay_ms, 350);
    mock_cloud_start(&mc);

    /* Combined v2 manifest (ORBA format v1, resource v2, min_assets_version=2) */
    snprintf(mc.manifest_v2_json, sizeof(mc.manifest_v2_json),
             "{\"schema_version\":1,\"version\":\"v2.0.0-new\",\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"version\":2,\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, assets_v2_len, as2_sha, (unsigned)assets_v2_crc);

    /* Slow app combined manifest (assets finishes fast, app sleeps 350ms) */
    snprintf(mc.manifest_slow_app_json, sizeof(mc.manifest_slow_app_json),
             "{\"schema_version\":1,\"version\":\"v2.0.0-new\",\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge_slow.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"version\":2,\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, assets_v2_len, as2_sha, (unsigned)assets_v2_crc);

    /* Combined manifest where assets succeeds but app returns 404 */
    snprintf(mc.manifest_app_404_json, sizeof(mc.manifest_app_404_json),
             "{\"schema_version\":1,\"version\":\"v2.0.0-new\",\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/missing_app.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"version\":2,\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, assets_v2_len, as2_sha, (unsigned)assets_v2_crc);

    /* Lying manifest: declares assets version 2 but points at resource v1 pack */
    snprintf(mc.manifest_lying_ver_json, sizeof(mc.manifest_lying_ver_json),
             "{\"schema_version\":1,\"version\":\"v2.0.0-new\",\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"version\":2,\"url\":\"http://127.0.0.1:%u/assets.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, assets_v1_len, as1_sha, (unsigned)assets_v1_crc);

    /* Wrong assets CRC32 manifest */
    snprintf(mc.manifest_bad_crc_json, sizeof(mc.manifest_bad_crc_json),
             "{\"schema_version\":1,\"version\":\"v2.0.0-new\",\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"version\":2,\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x12345678\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, assets_v2_len, as2_sha);

    CHECK(sim_web_start(0, true, NULL, NULL));
    uint16_t port = sim_web_get_port();
    static char resp[16384];
    char tok[32], hdrs[256], body[256], err[96];

    /* 3a. Mid-transaction premature reboot MUST be rejected with 409 and state MUST NOT be ready_reboot */
    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "Content-Type: application/json\r\nX-Orb-Token: %s\r\n", tok);
    snprintf(body, sizeof(body), "{\"manifest_url\":\"http://127.0.0.1:%u/manifest_slow_app.json\"}", (unsigned)mc.port);
    int st = http_raw_request(port, "POST", "/api/ota/apply", hdrs, body, strlen(body), resp, sizeof(resp));
    CHECK(st == 202);
    cJSON *aj = cJSON_Parse(resp);
    CHECK(aj != NULL);
    const cJSON *rbt = cJSON_GetObjectItemCaseSensitive(aj, "reboot_token");
    CHECK(cJSON_IsString(rbt) && strlen(rbt->valuestring) > 0);
    char rb_hdr[128];
    snprintf(rb_hdr, sizeof(rb_hdr), "X-Orb-Token: %s\r\n", rbt->valuestring);
    cJSON_Delete(aj);

    /* Sleep 80ms: assets already staged, app still downloading */
    orb_net_sleep_ms(80);
    CHECK(!orb_ota_can_reboot());
    orb_ota_status_t mid_st;
    orb_ota_get_status(&mid_st);
    CHECK(mid_st.state != ORB_OTA_STATE_READY_REBOOT && !mid_st.reboot_required);

    st = http_raw_request(port, "POST", "/api/ota/reboot", rb_hdr, NULL, 0, resp, sizeof(resp));
    CHECK(st == 409 && strstr(resp, "ota_not_ready") != NULL);

    /* Wait for full combined OTA to finish -> NOW reboot succeeds with SAME preserved reboot_token */
    wait_ota_terminal_state(&mid_st);
    CHECK(mid_st.state == ORB_OTA_STATE_READY_REBOOT && mid_st.reboot_required && orb_ota_can_reboot());
    st = http_raw_request(port, "POST", "/api/ota/reboot", rb_hdr, NULL, 0, resp, sizeof(resp));
    CHECK(st == 200);
    orb_net_sleep_ms(260);
    orb_ota_status_t booted_st;
    orb_ota_get_status(&booted_st);
    CHECK(strcmp(booted_st.running_slot, "ota_1") == 0);
    CHECK(strcmp(booted_st.running_version, "v2.0.0-new") == 0);
    CHECK(booted_st.pending_verify);
    CHECK(booted_st.assets_valid && booted_st.assets_version == 2u && booted_st.assets_crc32 == assets_v2_crc);
    /* Self-test passes -> confirms image, removes backup & clears txn */
    orb_ota_self_test_t pass_chk = {
        .display_ok = true, .ui_ok = true, .fonts_ok = true,
        .net_init_ok = true, .tasks_alive = true, .min_internal_free_bytes = 0
    };
    CHECK(orb_ota_run_boot_self_test(&pass_chk));
    orb_ota_get_status(&booted_st);
    CHECK(!booted_st.pending_verify);
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));

    /* 3b. Combined OTA where app download returns 404 -> assets NOT applied on old slot */
    sim_ota_test_reset("v1.0.0-old", assets_v1, assets_v1_len);
    CHECK(sim_ota_test_inspect_assets_partition(&orig_fmt, &orig_ver, &orig_crc));
    char url[256];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/manifest_app_404.json", (unsigned)mc.port);
    CHECK(orb_ota_start_online_update(url, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&mid_st);
    CHECK(mid_st.state == ORB_OTA_STATE_ERROR && !mid_st.reboot_required && !orb_ota_can_reboot());
    CHECK(!orb_platform_fs_exists("/media/.ota_assets.bin"));
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&booted_st);
    CHECK(strcmp(booted_st.running_slot, "ota_0") == 0);
    CHECK(booted_st.assets_version == 1u && booted_st.assets_crc32 == orig_crc);

    /* 3c. Power cut AFTER assets staged, BEFORE app finishes */
    sim_ota_test_reset("v1.0.0-old", assets_v1, assets_v1_len);
    CHECK(sim_ota_test_inspect_assets_partition(&orig_fmt, &orig_ver, &orig_crc));
    sim_ota_test_set_fault(SIM_OTA_FAULT_POWER_CUT_AFTER_ASSETS_STAGE);
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/manifest_v2.json", (unsigned)mc.port);
    CHECK(orb_ota_start_online_update(url, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&mid_st);
    CHECK(mid_st.state == ORB_OTA_STATE_ERROR && !orb_ota_can_reboot());
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&booted_st);
    CHECK(strcmp(booted_st.running_slot, "ota_0") == 0);
    CHECK(booted_st.assets_version == 1u && booted_st.assets_crc32 == orig_crc);
    CHECK(!orb_platform_fs_exists("/media/.ota_assets.bin"));

    /* 3d. Power cut AFTER TXN_COMMITTED, BEFORE boot slot switch (occurs during commit_reboot) */
    sim_ota_test_reset("v1.0.0-old", assets_v1, assets_v1_len);
    CHECK(sim_ota_test_inspect_assets_partition(&orig_fmt, &orig_ver, &orig_crc));
    sim_ota_test_set_fault(SIM_OTA_FAULT_POWER_CUT_BEFORE_SLOT_SWITCH);
    CHECK(orb_ota_start_online_update(url, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&mid_st);
    CHECK(mid_st.state == ORB_OTA_STATE_READY_REBOOT && orb_ota_can_reboot());
    CHECK(!sim_ota_test_commit_without_reboot());
    orb_ota_get_status(&mid_st);
    CHECK(mid_st.state == ORB_OTA_STATE_ERROR && !orb_ota_can_reboot());
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&booted_st);
    CHECK(strcmp(booted_st.running_slot, "ota_0") == 0);
    CHECK(booted_st.assets_version == 1u && booted_st.assets_crc32 == orig_crc);

    /* 3e. Power cut MID assets flash on new slot -> bootloader rolls back to ota_0 -> restores old v1 assets */
    sim_ota_test_reset("v1.0.0-old", assets_v1, assets_v1_len);
    CHECK(sim_ota_test_inspect_assets_partition(&orig_fmt, &orig_ver, &orig_crc));
    CHECK(orb_ota_start_online_update(url, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&mid_st);
    CHECK(mid_st.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());
    sim_ota_test_set_fault(SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_FLASH);
    /* First boot enters ota_1 PENDING_VERIFY, backs up v1 assets, then power-cuts mid-flash */
    sim_ota_test_simulate_boot();
    /* Unconfirmed PENDING_VERIFY image did not cancel rollback -> next boot rolls back to ota_0 & restores backup! */
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&booted_st);
    CHECK(strcmp(booted_st.running_slot, "ota_0") == 0);
    CHECK(strcmp(booted_st.running_version, "v1.0.0-old") == 0);
    CHECK(booted_st.assets_valid && booted_st.assets_version == 1u && booted_st.assets_crc32 == orig_crc);
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));

    /* 3f. Power cut DURING rollback restore -> next boot retries and restores v1 assets cleanly */
    sim_ota_test_reset("v1.0.0-old", assets_v1, assets_v1_len);
    CHECK(sim_ota_test_inspect_assets_partition(&orig_fmt, &orig_ver, &orig_crc));
    CHECK(orb_ota_start_online_update(url, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&mid_st);
    CHECK(mid_st.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());
    sim_ota_test_set_fault(SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_FLASH);
    sim_ota_test_simulate_boot(); /* ota_1 crashes mid-flash */
    sim_ota_test_set_fault(SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_RESTORE);
    sim_ota_test_simulate_boot(); /* ota_0 rolls back, crashes mid-restore -> backup MUST be preserved! */
    CHECK(orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));
    sim_ota_test_simulate_boot(); /* ota_0 boots again -> retries restore and succeeds! */
    orb_ota_get_status(&booted_st);
    CHECK(strcmp(booted_st.running_slot, "ota_0") == 0);
    CHECK(booted_st.assets_valid && booted_st.assets_version == 1u && booted_st.assets_crc32 == orig_crc);
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));

    /* 3g. ORBA format version vs resource version cross-validation */
    sim_ota_test_reset("v1.0.0-old", assets_v1, assets_v1_len);
    /* Reject unsupported ORBA format version 2 */
    size_t bad_fmt_len = 0;
    uint32_t bad_fmt_crc = 0;
    uint8_t *bad_fmt = make_fake_orba_assets_ex(2u, 2u, true, 64, 0x44, &bad_fmt_len, &bad_fmt_crc);
    char bad_fmt_sha[65];
    test_sha256_hex(bad_fmt, bad_fmt_len, bad_fmt_sha);
    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_ASSETS, bad_fmt_len, bad_fmt_sha, NULL, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_write(bad_fmt, bad_fmt_len, err, sizeof(err)) != ORB_OTA_OK);
    CHECK(strstr(err, "格式版本") != NULL);
    free(bad_fmt);

    /* Reject lying manifest claiming resource_version=2 when actual pack is resource_version=1 */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/manifest_lying_ver.json", (unsigned)mc.port);
    CHECK(orb_ota_start_online_update(url, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&mid_st);
    CHECK(mid_st.state == ORB_OTA_STATE_ERROR && !orb_ota_can_reboot());
    CHECK(strstr(mid_st.error, "版本") != NULL);

    /* Reject manifest with wrong CRC32 against actual pack */
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/manifest_bad_crc.json", (unsigned)mc.port);
    CHECK(orb_ota_start_online_update(url, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&mid_st);
    CHECK(mid_st.state == ORB_OTA_STATE_ERROR && !orb_ota_can_reboot());
    CHECK(strstr(mid_st.error, "CRC32") != NULL);

    sim_web_stop();
    mock_cloud_stop(&mc);
    free(app_v2);
    free(assets_v1);
    free(assets_v2);

    s_passed++;
    printf("[PASS] test_blocker3_combined_ota_atomicity_and_rollback\n");
}

/* ---- Regression Test: Blocker 4 (No In-Place Assets Overwrite When Persistent Staging Space Unavailable) ---- */

static void test_blocker4_no_inplace_assets_overwrite(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);

    size_t v1_len = 0;
    uint32_t v1_crc = 0;
    uint8_t *v1_as = make_fake_orba_assets_ex(1u, 1u, false, 64, 0x33, &v1_len, &v1_crc);
    sim_ota_test_reset("v1.0.0-old", v1_as, v1_len);
    free(v1_as);

    uint8_t orig_assets[4096];
    size_t orig_len = sim_ota_test_read_assets_partition(orig_assets, sizeof(orig_assets));
    CHECK(orig_len == v1_len);
    uint32_t orig_fmt = 0, orig_ver = 0, orig_crc = 0;
    CHECK(sim_ota_test_inspect_assets_partition(&orig_fmt, &orig_ver, &orig_crc));
    CHECK(orig_fmt == 1u && orig_ver == 1u && orig_crc == v1_crc);

    size_t big_as_len = 0;
    uint32_t big_as_crc = 0;
    /* ~48 KB assets pack (4 x 12 KB fonts) */
    uint8_t *big_as = make_fake_orba_assets_ex(1u, 2u, true, 12u * 1024u, 0x55, &big_as_len, &big_as_crc);
    char big_as_sha[65], err[96];
    test_sha256_hex(big_as, big_as_len, big_as_sha);

    CHECK(sim_web_start(0, true, NULL, NULL));
    uint16_t port = sim_web_get_port();
    static char resp[8192];
    char tok[32], hdrs[256];

    /* 4a. /media unavailable -> ORB_OTA_ERR_SPACE & HTTP 507, installed assets 100% untouched */
    sim_fs_set_available(false);
    int rc = orb_ota_stream_begin(ORB_OTA_TARGET_ASSETS, big_as_len, big_as_sha, NULL, err, sizeof(err));
    CHECK(rc == ORB_OTA_ERR_SPACE);

    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: assets\r\nX-Orb-Sha256: %s\r\n",
             tok, big_as_sha);
    int st = http_raw_request(port, "POST", "/api/ota", hdrs, big_as, big_as_len, resp, sizeof(resp));
    CHECK(st == 507 && strstr(resp, "insufficient_space") != NULL);

    uint8_t check_assets[4096];
    CHECK(sim_ota_test_read_assets_partition(check_assets, sizeof(check_assets)) == orig_len);
    CHECK(memcmp(check_assets, orig_assets, orig_len) == 0);

    /* 4b. /media quota too small even with notes -> ORB_OTA_ERR_SPACE, 0 notes deleted, assets untouched */
    sim_fs_set_available(true);
    CHECK(orb_meeting_notes_wipe_all());
    create_dummy_note("20261206-100001.md", 16u * 1024u, 1765000001);
    sim_fs_set_quota(32u * 1024u); /* Total quota 32 KB < ~48 KB + margin */
    rc = orb_ota_stream_begin(ORB_OTA_TARGET_ASSETS, big_as_len, big_as_sha, NULL, err, sizeof(err));
    CHECK(rc == ORB_OTA_ERR_SPACE);
    CHECK(orb_platform_fs_exists("/media/notes/20261206-100001.md")); /* 0 notes deleted! */
    CHECK(sim_ota_test_read_assets_partition(check_assets, sizeof(check_assets)) == orig_len);
    CHECK(memcmp(check_assets, orig_assets, orig_len) == 0);

    /* 4c. Tight quota checks:
     *     - When free < payload + 4 KiB (cannot fit without pre-deleting notes): MUST return
     *       ORB_OTA_ERR_SPACE and delete 0 notes!
     *     - When payload + 4 KiB <= free < need <= free + notes:
     *       * Corrupted assets upload MUST fail WITHOUT deleting any notes!
     *       * Valid assets upload stages FIRST without touching notes, then reclaims oldest
     *         note ONLY after rename commits to restore margin (running partition untouched)! */
    CHECK(orb_meeting_notes_wipe_all());
    sim_fs_set_quota(0);
    create_dummy_note("20261206-100001.md", 40u * 1024u, 1765000001);
    create_dummy_note("20261206-100002.md", 40u * 1024u, 1765000002);
    /* Total notes = 80 KB; quota = 128 KB -> free = 48 KB < ~49.4 KB + 4 KB -> refuse with SPACE! */
    sim_fs_set_quota(128u * 1024u);
    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_ASSETS, big_as_len, big_as_sha, NULL, err, sizeof(err)) == ORB_OTA_ERR_SPACE);
    CHECK(orb_platform_fs_exists("/media/notes/20261206-100001.md"));
    CHECK(orb_platform_fs_exists("/media/notes/20261206-100002.md"));

    /* Quota = 160 KB -> free = 80 KB >= ~53.4 KB, < need (~113.4 KB), free + notes = 160 KB >= need */
    sim_fs_set_quota(160u * 1024u);

    big_as[big_as_len - 1] ^= 0xAAu;
    char bad_sha[65];
    test_sha256_hex(big_as, big_as_len, bad_sha);
    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_ASSETS, big_as_len, bad_sha, NULL, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_write(big_as, big_as_len, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_end(NULL, 0, NULL, 0, err, sizeof(err)) == ORB_OTA_ERR_ASSETS_CRC);
    /* BOTH notes MUST still exist! */
    CHECK(orb_platform_fs_exists("/media/notes/20261206-100001.md"));
    CHECK(orb_platform_fs_exists("/media/notes/20261206-100002.md"));

    /* Restore valid CRC -> now succeeds, stages first then reclaims oldest note after commit */
    big_as[big_as_len - 1] ^= 0xAAu;
    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_ASSETS, big_as_len, big_as_sha, NULL, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_write(big_as, big_as_len, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_end(NULL, 0, NULL, 0, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_platform_fs_exists("/media/.ota_assets.bin"));
    CHECK(!orb_platform_fs_exists("/media/notes/20261206-100001.md")); /* Oldest reclaimed post-commit */
    CHECK(orb_platform_fs_exists("/media/notes/20261206-100002.md"));  /* Newest kept */
    CHECK(sim_ota_test_read_assets_partition(check_assets, sizeof(check_assets)) == orig_len);
    CHECK(memcmp(check_assets, orig_assets, orig_len) == 0); /* Active mmap partition still untouched! */

    sim_fs_set_quota(0);
    sim_fs_set_available(true);
    CHECK(orb_meeting_notes_wipe_all());
    sim_web_stop();
    free(big_as);

    s_passed++;
    printf("[PASS] test_blocker4_no_inplace_assets_overwrite\n");
}

/* ---- Regression Test: Blocker 5 (HAL/Display/Touch Init Fail Rollback & Boot Self-Test) ---- */

static void test_blocker5_boot_selftest_rollback(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);

    size_t v1_len = 0;
    uint32_t v1_crc = 0;
    uint8_t *v1_as = make_fake_orba_assets_ex(1u, 1u, false, 64, 0x66, &v1_len, &v1_crc);
    sim_ota_test_reset("v1.0.0-good", v1_as, v1_len);
    free(v1_as);

    uint32_t orig_fmt = 0, orig_ver = 0, orig_crc = 0;
    CHECK(sim_ota_test_inspect_assets_partition(&orig_fmt, &orig_ver, &orig_crc));
    CHECK(orig_fmt == 1u && orig_ver == 1u && orig_crc == v1_crc);

    size_t app_len = 4096;
    uint8_t *app_bad = make_fake_esp32s3_app("v2.0.0-baddisp", app_len, 9);
    size_t as2_len = 0;
    uint32_t as2_crc = 0;
    uint8_t *as2 = make_fake_orba_assets_ex(1u, 2u, true, 64, 0x77, &as2_len, &as2_crc);
    char app_sha[65], as2_sha[65], err[96];
    test_sha256_hex(app_bad, app_len, app_sha);
    test_sha256_hex(as2, as2_len, as2_sha);

    mock_cloud_t mc = {0};
    mc.app_bin = app_bad;
    mc.app_len = app_len;
    mc.assets_v2_bin = as2;
    mc.assets_v2_len = as2_len;
    mock_cloud_start(&mc);
    snprintf(mc.manifest_v2_json, sizeof(mc.manifest_v2_json),
             "{\"schema_version\":1,\"version\":\"v2.0.0-baddisp\",\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"version\":2,\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, as2_len, as2_sha, (unsigned)as2_crc);

    char url[256];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u/manifest_v2.json", (unsigned)mc.port);

    /* 5a. Display/touch HAL init failure on PENDING_VERIFY -> rolls back app AND restores v1 assets */
    CHECK(orb_ota_start_online_update(url, err, sizeof(err)) == ORB_OTA_OK);
    orb_ota_status_t ost;
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());

    sim_ota_test_simulate_boot();
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_1") == 0 && ost.pending_verify);
    CHECK(ost.assets_version == 2u);

    uint32_t rb_before = sim_ota_get_reboot_count();
    orb_ota_self_test_t hal_fail = {
        .display_ok = false, .ui_ok = false, .fonts_ok = false,
        .net_init_ok = false, .tasks_alive = false
    };
    CHECK(!orb_ota_run_boot_self_test(&hal_fail));
    CHECK(sim_ota_get_reboot_count() == rb_before + 1u);

    /* Boot after rollback -> back on ota_0 with original v1 assets restored! */
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0);
    CHECK(strcmp(ost.running_version, "v1.0.0-good") == 0);
    CHECK(!ost.pending_verify);
    CHECK(ost.assets_valid && ost.assets_version == 1u && ost.assets_crc32 == orig_crc);

    /* 5b. LVGL probe timeout (tasks_alive=false) on PENDING_VERIFY -> also rolls back cleanly */
    CHECK(orb_ota_start_online_update(url, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_1") == 0 && ost.pending_verify);

    orb_ota_self_test_t probe_timeout = {
        .display_ok = true, .ui_ok = true, .fonts_ok = true,
        .net_init_ok = true, .tasks_alive = false
    };
    CHECK(!orb_ota_run_boot_self_test(&probe_timeout));
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0);
    CHECK(ost.assets_valid && ost.assets_version == 1u && ost.assets_crc32 == orig_crc);

    /* 5c. Boot assets apply failure forces self-test rollback even if caller passes all-true checks */
    CHECK(orb_ota_start_online_update(url, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());
    sim_ota_test_set_fault(SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_FLASH);
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_1") == 0 && ost.pending_verify);
    orb_ota_self_test_t all_ok = {
        .display_ok = true, .ui_ok = true, .fonts_ok = true,
        .net_init_ok = true, .tasks_alive = true, .min_internal_free_bytes = 0
    };
    CHECK(!orb_ota_run_boot_self_test(&all_ok));
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0);
    CHECK(ost.assets_valid && ost.assets_version == 1u && ost.assets_crc32 == orig_crc);

    mock_cloud_stop(&mc);
    free(app_bad);
    free(as2);

    s_passed++;
    printf("[PASS] test_blocker5_boot_selftest_rollback\n");
}

/* ---- Regression Test: Blocker 6 (Factory Reset Write Barrier, Invalidation Epoch & Complete KV/File Cleanup) ---- */

static void test_blocker6_factory_reset_barrier_and_cleanup(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    orb_meeting_persist_barrier_end();
    orb_reset_barrier_end();
    orb_media_write_barrier_end();

    /* 1. Populate every persisted state across all modules */
    CHECK(orb_net_set_api_key("sk-factory-reset-test-9999"));
    CHECK(orb_ota_set_manifest_url("https://custom.example.com/manifest.json"));
    CHECK(orb_platform_kv_set_i32(ORB_POWER_KV_SCREEN_OFF_S, 300));
    CHECK(orb_platform_kv_set_i32(ORB_POWER_KV_BRIGHTNESS, 42));
    orb_feedback_set_muted(true);
    CHECK(orb_platform_kv_set_i32("hg_min", 25));
    CHECK(orb_platform_kv_set_i32("snake_best", 77));
    CHECK(orb_platform_kv_set_i32("moss_duplex_tip", 1));
    CHECK(orb_platform_kv_set_str("mtg_last_t", "旧会议纪要"));
    CHECK(orb_platform_kv_set_str("mtg_last_tm", "12:00"));
    CHECK(orb_platform_kv_set_str("mtg_last_url", "http://127.0.0.1/notes/old"));
    CHECK(orb_platform_kv_set_str("mtg_last_b0", "要点一"));

    /* Create Frame media files, Meeting note, and staged OTA assets file */
    size_t orbm_len = 0;
    uint8_t *orbm = make_fake_orbm_bytes(128, 0xAB, &orbm_len);
    orb_fs_file_t *fp = orb_platform_fs_open(ORB_MEDIA_CURRENT_PATH, "wb");
    CHECK(fp != NULL && orb_platform_fs_write(fp, orbm, orbm_len) == orbm_len && orb_platform_fs_close(fp));
    fp = orb_platform_fs_open("/media/extra_frame.orbm", "wb");
    CHECK(fp != NULL && orb_platform_fs_write(fp, orbm, orbm_len) == orbm_len && orb_platform_fs_close(fp));
    free(orbm);

    create_dummy_note("20261206-111111.md", 128, 1765001111);
    fp = orb_platform_fs_open("/media/.ota_assets.bin", "wb");
    CHECK(fp != NULL && orb_platform_fs_write(fp, "ORBA", 4) == 4 && orb_platform_fs_close(fp));

    /* Capture pre-reset persistence epoch (simulating an in-flight meeting worker!) */
    uint32_t old_epoch = orb_meeting_persist_epoch();

    /* 2. Execute factory reset and assert complete verified cleanup */
    orb_factory_reset_result_t res;
    CHECK(orb_settings_execute_factory_reset(&res));
    CHECK(res.ok && res.failed_mask == 0);
    CHECK(res.api_key_ok && res.wifi_ok && res.media_ok && res.notes_ok && res.ota_ok && res.kv_ok);
    CHECK(orb_meeting_persist_barrier_active());
    CHECK(orb_reset_barrier_active());
    CHECK(orb_media_write_barrier_active());
    CHECK(orb_meeting_persist_epoch() > old_epoch);

    /* Assert ALL personal/device KV & files are gone */
    CHECK(!orb_net_has_api_key());
    CHECK(!orb_platform_fs_exists(ORB_MEDIA_CURRENT_PATH));
    CHECK(!orb_platform_fs_exists("/media/extra_frame.orbm"));
    CHECK(!orb_platform_fs_exists("/media/notes/20261206-111111.md"));
    CHECK(!orb_platform_fs_exists("/media/.ota_assets.bin"));

    int32_t iv = 0;
    char sv[256] = "";
    CHECK(!orb_platform_kv_get_i32(ORB_POWER_KV_SCREEN_OFF_S, &iv));
    CHECK(!orb_platform_kv_get_i32(ORB_POWER_KV_BRIGHTNESS, &iv));
    CHECK(!orb_platform_kv_get_i32("fb_mute", &iv));
    CHECK(!orb_platform_kv_get_i32("hg_min", &iv));
    CHECK(!orb_platform_kv_get_i32("snake_best", &iv));
    CHECK(!orb_platform_kv_get_i32("moss_duplex_tip", &iv));
    CHECK(!orb_platform_kv_get_str("ota_manifest", sv, sizeof(sv)));
    CHECK(!orb_platform_kv_get_str("mtg_last_t", sv, sizeof(sv)));
    CHECK(!orb_platform_kv_get_str("mtg_last_b0", sv, sizeof(sv)));
    char murl[256] = "";
    orb_ota_get_manifest_url(murl, sizeof(murl));
    CHECK(strstr(murl, "custom.example.com") == NULL);

    /* 3. Blocker 6: late meeting completion message from pre-reset worker MUST be rejected
     *    BOTH while barrier is active (800ms pre-reboot window) AND after barrier release! */
    const char *stale_md = "# 旧会议\n正文内容\n";
    CHECK(!orb_meeting_live_test_dispatch_summary(old_epoch, "20261206-old001", "旧会议不应落盘",
                                                  stale_md, strlen(stale_md)));
    size_t note_cnt = 99, note_bytes = 99;
    CHECK(orb_meeting_notes_total_bytes(&note_cnt, &note_bytes) && note_cnt == 0 && note_bytes == 0);
    CHECK(!orb_platform_kv_get_str("mtg_last_t", sv, sizeof(sv)));

    /* Even if barrier is released, pre-reset epoch MUST STILL be rejected! */
    orb_meeting_persist_barrier_end();
    orb_reset_barrier_end();
    orb_media_write_barrier_end();
    CHECK(!orb_meeting_live_test_dispatch_summary(old_epoch, "20261206-old002", "旧代次仍应拒收",
                                                  stale_md, strlen(stale_md)));
    CHECK(orb_meeting_notes_total_bytes(&note_cnt, &note_bytes) && note_cnt == 0);

    /* Fresh post-reset meeting with current epoch succeeds normally */
    uint32_t new_epoch = orb_meeting_persist_epoch();
    const char *fresh_md = "# 重置后新会议\n新正文\n";
    CHECK(orb_meeting_live_test_dispatch_summary(new_epoch, "20261206-new001", "重置后新会议",
                                                 fresh_md, strlen(fresh_md)));
    CHECK(orb_meeting_notes_total_bytes(&note_cnt, &note_bytes) && note_cnt == 1);
    CHECK(orb_meeting_notes_wipe_all());

    /* 4. Fault-injected factory reset MUST report failure & NOT silently succeed */
    sim_fs_set_available(false);
    orb_factory_reset_result_t fail_res;
    CHECK(!orb_settings_execute_factory_reset(&fail_res));
    CHECK(!fail_res.ok && fail_res.failed_mask != 0);
    CHECK(!fail_res.media_ok && !fail_res.notes_ok && !fail_res.ota_ok);
    CHECK(fail_res.error_summary[0] != '\0');
    CHECK(!orb_meeting_persist_barrier_active()); /* Released on failure so user can retry */
    CHECK(!orb_reset_barrier_active());
    CHECK(!orb_media_write_barrier_active());
    sim_fs_set_available(true);

    s_passed++;
    printf("[PASS] test_blocker6_factory_reset_barrier_and_cleanup\n");
}

/* ---- Regression Test: Important Web/Media/Token/JSON/HTML Hardening ---- */

static void test_important_web_hardening_media_tokens_and_html(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    sim_ota_test_reset("v1.0.0", NULL, 0);
    CHECK(orb_meeting_notes_wipe_all());
    CHECK(orb_media_wipe_all());

    size_t app_len = 4096;
    uint8_t *app_bin = make_fake_esp32s3_app("v1.1.0", app_len, 3);
    char app_sha[65];
    test_sha256_hex(app_bin, app_len, app_sha);

    mock_cloud_t mc = {0};
    mc.app_bin = app_bin;
    mc.app_len = app_len;
    mock_cloud_start(&mc);
    snprintf(mc.manifest_json, sizeof(mc.manifest_json),
             "{\"schema_version\":1,\"version\":\"v1.1.0\",\"min_assets_version\":1,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"}}",
             (unsigned)mc.port, app_len, app_sha);
    snprintf(mc.manifest_app_404_json, sizeof(mc.manifest_app_404_json),
             "{\"schema_version\":1,\"version\":\"v1.1.0\",\"min_assets_version\":1,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/no_such_app.bin\",\"size\":%zu,\"sha256\":\"%s\"}}",
             (unsigned)mc.port, app_len, app_sha);

    CHECK(sim_web_start(0, true, NULL, NULL));
    atomic_store(&s_tok_rot_count, 0u);
    sim_web_set_token_rotated_cb(on_test_token_rotated, NULL);
    uint16_t port = sim_web_get_port();
    static char resp[65536];
    char tok[32], hdrs[256], body[4096];

    /* 1. Failed /api/media uploads MUST NOT delete meeting notes! */
    create_dummy_note("20261206-200001.md", 40u * 1024u, 1765002001);
    create_dummy_note("20261206-200002.md", 40u * 1024u, 1765002002);
    create_dummy_note("20261206-200003.md", 40u * 1024u, 1765002003);
    /* Notes = 120 KB; quota = 160 KB -> free = 40 KB */
    sim_fs_set_quota(160u * 1024u);

    /* 1a. Oversized upload (200 KB > 160 KB total quota) -> 413, 0 notes deleted */
    size_t huge_len = 0;
    uint8_t *huge_orbm = make_fake_orbm_bytes(200u * 1024u, 0x11, &huge_len);
    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\n", tok);
    int st = http_raw_request(port, "POST", "/api/media", hdrs, huge_orbm, huge_len, resp, sizeof(resp));
    CHECK(st == 413);
    free(huge_orbm);
    size_t ncnt = 0;
    CHECK(orb_meeting_notes_total_bytes(&ncnt, NULL) && ncnt == 3u);

    /* 1b. Invalid magic upload under tight space (60 KB > 40 KB free) -> 400, 0 notes deleted */
    size_t med_len = 0;
    uint8_t *med_orbm = make_fake_orbm_bytes(60u * 1024u, 0x22, &med_len);
    med_orbm[0] = 'X';
    st = http_raw_request(port, "POST", "/api/media", hdrs, med_orbm, med_len, resp, sizeof(resp));
    CHECK(st == 400 && strstr(resp, "invalid_orbm") != NULL);
    CHECK(orb_meeting_notes_total_bytes(&ncnt, NULL) && ncnt == 3u);

    /* 1b-2. Valid ORBM when free (40 KB) < 60 KB + 4 KB (cannot fit without pre-deleting notes) -> 507, 0 notes deleted */
    med_orbm[0] = ORBM_MAGIC_0;
    st = http_raw_request(port, "POST", "/api/media", hdrs, med_orbm, med_len, resp, sizeof(resp));
    CHECK(st == 507 && strstr(resp, "insufficient_space") != NULL);
    CHECK(orb_meeting_notes_total_bytes(&ncnt, NULL) && ncnt == 3u);

    /* Quota = 200 KB -> free = 80 KB >= 64 KB (fits without pre-deleting), < need = 92 KB */
    sim_fs_set_quota(200u * 1024u);

    /* 1c. Valid header + corrupted CRC32 under tight space -> 400, 0 notes deleted */
    med_orbm[med_len - 1] ^= 0xFFu;
    st = http_raw_request(port, "POST", "/api/media", hdrs, med_orbm, med_len, resp, sizeof(resp));
    CHECK(st == 400 && strstr(resp, "invalid_orbm") != NULL);
    CHECK(orb_meeting_notes_total_bytes(&ncnt, NULL) && ncnt == 3u);

    /* 1d. Valid ORBM under tight space (fits without pre-deleting) -> 200, reclaims oldest note AFTER commit and rotates token! */
    med_orbm[med_len - 1] ^= 0xFFu;
    unsigned rot_before = atomic_load(&s_tok_rot_count);
    st = http_raw_request(port, "POST", "/api/media", hdrs, med_orbm, med_len, resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "\"ok\":true") != NULL);
    CHECK(orb_meeting_notes_total_bytes(&ncnt, NULL) && ncnt < 3u);
    CHECK(atomic_load(&s_tok_rot_count) == rot_before + 1u);
    free(med_orbm);
    sim_fs_set_quota(0);

    /* 2. Custom /api/ota/check URL crosses token boundary & protocol/redirect validation */
    atomic_store(&mc.manifest_hits, 0u);
    snprintf(body, sizeof(body), "{\"manifest_url\":\"http://127.0.0.1:%u/manifest.json\"}", (unsigned)mc.port);
    /* Unauthenticated custom URL -> 401 AND mock server NEVER hit */
    st = http_raw_request(port, "POST", "/api/ota/check", "Content-Type: application/json\r\n",
                          body, strlen(body), resp, sizeof(resp));
    CHECK(st == 401 && atomic_load(&mc.manifest_hits) == 0u);

    /* Authenticated with disallowed schemes -> 400 */
    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "Content-Type: application/json\r\nX-Orb-Token: %s\r\n", tok);
    const char *evil_file = "{\"manifest_url\":\"file:///etc/passwd\"}";
    st = http_raw_request(port, "POST", "/api/ota/check", hdrs, evil_file, strlen(evil_file), resp, sizeof(resp));
    CHECK(st == 400);
    const char *evil_http = "{\"manifest_url\":\"http://example.com/manifest.json\"}";
    st = http_raw_request(port, "POST", "/api/ota/check", hdrs, evil_http, strlen(evil_http), resp, sizeof(resp));
    CHECK(st == 400);

    /* Redirect to disallowed non-loopback HTTP -> rejected */
    snprintf(body, sizeof(body), "{\"manifest_url\":\"http://127.0.0.1:%u/redirect_bad_scheme\"}", (unsigned)mc.port);
    st = http_raw_request(port, "POST", "/api/ota/check", hdrs, body, strlen(body), resp, sizeof(resp));
    CHECK(st == 502 || st == 400);

    /* Infinite redirect loop (> max 5 hops) -> rejected */
    snprintf(body, sizeof(body), "{\"manifest_url\":\"http://127.0.0.1:%u/redirect_loop\"}", (unsigned)mc.port);
    st = http_raw_request(port, "POST", "/api/ota/check", hdrs, body, strlen(body), resp, sizeof(resp));
    CHECK(st == 502 || st == 400);

    /* Valid 302 redirect to loopback manifest -> 200 */
    snprintf(body, sizeof(body), "{\"manifest_url\":\"http://127.0.0.1:%u/redirect_good\"}", (unsigned)mc.port);
    st = http_raw_request(port, "POST", "/api/ota/check", hdrs, body, strlen(body), resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "\"version\":\"v1.1.0\"") != NULL);

    /* Unauthenticated check of ALREADY-CONFIGURED default URL (empty body) -> 200 */
    st = http_raw_request(port, "POST", "/api/ota/check", NULL, NULL, 0, resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "\"version\":\"v1.1.0\"") != NULL);

    /* 3. Strict JSON validation: oversized -> 413, malformed/non-object -> 400 (NEVER falls through) */
    memset(body, 'a', 3000);
    body[0] = '{'; body[2999] = '}';
    st = http_raw_request(port, "POST", "/api/ota/check", hdrs, body, 3000, resp, sizeof(resp));
    CHECK(st == 413);
    st = http_raw_request(port, "POST", "/api/ota/apply", hdrs, body, 3000, resp, sizeof(resp));
    CHECK(st == 413);
    st = http_raw_request(port, "POST", "/api/setup/key", hdrs, body, 3000, resp, sizeof(resp));
    CHECK(st == 413);

    const char *bad_json = "{not-valid-json";
    st = http_raw_request(port, "POST", "/api/ota/check", hdrs, bad_json, strlen(bad_json), resp, sizeof(resp));
    CHECK(st == 400 && strstr(resp, "invalid_json") != NULL);
    st = http_raw_request(port, "POST", "/api/ota/apply", hdrs, bad_json, strlen(bad_json), resp, sizeof(resp));
    CHECK(st == 400 && strstr(resp, "invalid_json") != NULL);

    const char *arr_json = "[1,2,3]";
    st = http_raw_request(port, "POST", "/api/ota/check", hdrs, arr_json, strlen(arr_json), resp, sizeof(resp));
    CHECK(st == 400 && strstr(resp, "invalid_json") != NULL);
    st = http_raw_request(port, "POST", "/api/ota/apply", hdrs, arr_json, strlen(arr_json), resp, sizeof(resp));
    CHECK(st == 400 && strstr(resp, "invalid_json") != NULL);

    /* 4. Mandatory SHA-256 on /api/ota and orb_ota_stream_begin */
    char err[96];
    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_APP, app_len, NULL, NULL, err, sizeof(err)) == ORB_OTA_ERR_INVALID);
    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_APP, app_len, "", NULL, err, sizeof(err)) == ORB_OTA_ERR_INVALID);
    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_APP, app_len, "deadbeef", NULL, err, sizeof(err)) == ORB_OTA_ERR_INVALID);

    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: app\r\n", tok);
    st = http_raw_request(port, "POST", "/api/ota", hdrs, app_bin, app_len, resp, sizeof(resp));
    CHECK(st == 400 && strstr(resp, "missing_sha256") != NULL);

    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: app\r\nX-Orb-Sha256: not64hex\r\n", tok);
    st = http_raw_request(port, "POST", "/api/ota", hdrs, app_bin, app_len, resp, sizeof(resp));
    CHECK(st == 400 && strstr(resp, "invalid_sha256") != NULL);

    /* 5. Unified token rotation callback fires on POST /api/ota/apply (even if download later fails!) */
    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "Content-Type: application/json\r\nX-Orb-Token: %s\r\n", tok);
    snprintf(body, sizeof(body), "{\"manifest_url\":\"http://127.0.0.1:%u/manifest_app_404.json\"}", (unsigned)mc.port);
    rot_before = atomic_load(&s_tok_rot_count);
    st = http_raw_request(port, "POST", "/api/ota/apply", hdrs, body, strlen(body), resp, sizeof(resp));
    CHECK(st == 202);
    CHECK(atomic_load(&s_tok_rot_count) == rot_before + 1u);
    char cur_tok[32] = "";
    sim_web_get_token(cur_tok, sizeof(cur_tok));
    CHECK(strcmp(cur_tok, tok) != 0);
    pthread_mutex_lock(&s_tok_rot_mu);
    CHECK(strcmp(s_tok_rot_last, cur_tok) == 0);
    pthread_mutex_unlock(&s_tok_rot_mu);

    orb_ota_status_t ost;
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_ERROR);

    /* Force-rotate also fires callback */
    rot_before = atomic_load(&s_tok_rot_count);
    char forced_tok[32] = "";
    sim_web_rotate_token(forced_tok, sizeof(forced_tok));
    CHECK(atomic_load(&s_tok_rot_count) == rot_before + 1u);
    pthread_mutex_lock(&s_tok_rot_mu);
    CHECK(strcmp(s_tok_rot_last, forced_tok) == 0);
    pthread_mutex_unlock(&s_tok_rot_mu);

    /* 6. Verify web/setup.html keeps auto SHA separated from manual #shaInput & always sends header */
    st = http_raw_request(port, "GET", "/setup", NULL, NULL, 0, resp, sizeof(resp));
    CHECK(st == 200);
    CHECK(strstr(resp, "$('shaInput').value = computedSha256") == NULL);
    CHECK(strstr(resp, "fileSeq") != NULL);
    CHECK(strstr(resp, "xhr.setRequestHeader('X-Orb-Sha256', sendSha)") != NULL);
    CHECK(strstr(resp, "d.state === 'ready_reboot' && d.reboot_required") != NULL);

    sim_web_set_token_rotated_cb(NULL, NULL);
    sim_web_stop();
    mock_cloud_stop(&mc);
    free(app_bin);

    s_passed++;
    printf("[PASS] test_important_web_hardening_media_tokens_and_html\n");
}

static void test_settings_power_and_erase(void)
{
    CHECK(orb_power_get_screen_off_s() == 60u);
    CHECK(orb_power_get_brightness() == 80u);

    orb_power_set_screen_off_s(30u);
    CHECK(orb_power_get_screen_off_s() == 30u);
    orb_power_set_screen_off_s(300u);
    CHECK(orb_power_get_screen_off_s() == 300u);
    orb_power_set_screen_off_s(0u);
    CHECK(orb_power_get_screen_off_s() == 0u);
    orb_power_set_screen_off_s(999u);
    CHECK(orb_power_get_screen_off_s() == 300u);
    orb_power_set_screen_off_s(90u);
    CHECK(orb_power_get_screen_off_s() == 60u);

    int32_t kv_off = -1;
    CHECK(orb_platform_kv_get_i32("pwr_off_s", &kv_off) && kv_off == 60);

    orb_power_set_brightness(10u);
    CHECK(orb_power_get_brightness() == 20u);
    orb_power_set_brightness(150u);
    CHECK(orb_power_get_brightness() == 100u);
    orb_power_set_brightness(65u);
    CHECK(orb_power_get_brightness() == 65u);

    int32_t kv_br = -1;
    CHECK(orb_platform_kv_get_i32("pwr_bright", &kv_br) && kv_br == 65);

    CHECK(orb_net_set_api_key("sk-test-erase-1234"));
    CHECK(orb_net_has_api_key());
    CHECK(orb_net_clear_api_key());
    CHECK(!orb_net_has_api_key());

    CHECK(orb_net_clear_wifi());
    orb_net_status_t st;
    orb_net_get_status(&st);
    CHECK(st.state == ORB_WIFI_DISCONNECTED && st.ssid[0] == '\0' && st.ip[0] == '\0');

    orb_apps_register_all();
    CHECK(orb_app_count() == 6u);
    const orb_app_desc_t *sixth = orb_app_get(5u);
    CHECK(sixth != NULL && strcmp(sixth->id, "settings") == 0 && strcmp(sixth->name, "设置") == 0);

    s_passed++;
    printf("[PASS] test_settings_power_and_erase\n");
}

/* ============================================================================
 * Round-5 Regression Tests (3 Blockers + 5 Important — fail-before / pass-after)
 * ============================================================================ */

static void test_r5_blocker1_ota_unified_ownership(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    orb_reset_barrier_end();

    size_t as_v1_len = 0, as_v2_len = 0;
    uint32_t as_v1_crc = 0, as_v2_crc = 0;
    uint8_t *as_v1 = make_fake_orba_assets_ex(1u, 1u, true, 1024u, 0x11u, &as_v1_len, &as_v1_crc);
    uint8_t *as_v2 = make_fake_orba_assets_ex(1u, 2u, true, 1024u, 0x22u, &as_v2_len, &as_v2_crc);
    size_t app_len = 4096u;
    uint8_t *app_bin = make_fake_esp32s3_app("v2.1.0-own", app_len, 0x55u);

    char app_sha[65], as_v2_sha[65];
    test_sha256_hex(app_bin, app_len, app_sha);
    test_sha256_hex(as_v2, as_v2_len, as_v2_sha);

    sim_ota_test_reset("v1.0.0-own", as_v1, as_v1_len);

    mock_cloud_t mc;
    memset(&mc, 0, sizeof(mc));
    mc.app_bin = app_bin; mc.app_len = app_len;
    mc.assets_bin = as_v1; mc.assets_len = as_v1_len;
    mc.assets_v2_bin = as_v2; mc.assets_v2_len = as_v2_len;
    atomic_store(&mc.slow_app_delay_ms, 500);
    atomic_store(&mc.slow_app_entered, false);
    mock_cloud_start(&mc);

    snprintf(mc.manifest_slow_app_json, sizeof(mc.manifest_slow_app_json),
             "{\"schema_version\":1,\"ota_protocol_version\":2,\"version\":\"v2.1.0-own\","
             "\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge_slow.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"format_version\":1,\"resource_version\":2,"
             "\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, as_v2_len, as_v2_sha, (unsigned)as_v2_crc);

    CHECK(sim_web_start(0, true, NULL, NULL));
    uint16_t port = sim_web_get_port();

    /* 1. Reviewer probe: start slow combined online OTA; once assets are staged and
     *    app download is in DOWNLOADING, manual assets stream MUST return ORB_OTA_ERR_BUSY! */
    char murl[256], err[96];
    snprintf(murl, sizeof(murl), "http://127.0.0.1:%u/manifest_slow_app.json", (unsigned)mc.port);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);

    bool in_slow_app = false;
    for (int i = 0; i < 100; i++) {
        if (atomic_load(&mc.slow_app_entered)) {
            in_slow_app = true;
            break;
        }
        orb_net_sleep_ms(10);
    }
    CHECK(in_slow_app);
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_ONLINE);
    CHECK(orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH)); /* Assets staged in gap */

    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_ASSETS, as_v1_len, as_v2_sha, NULL,
                               err, sizeof(err)) == ORB_OTA_ERR_BUSY);
    orb_ota_txn_handle_t bad_h = 9999u;
    CHECK(orb_ota_stream_begin_ex(ORB_OTA_TARGET_ASSETS, as_v1_len, as_v2_sha, NULL,
                                  &bad_h, err, sizeof(err)) == ORB_OTA_ERR_BUSY);
    CHECK(bad_h == ORB_OTA_TXN_HANDLE_INVALID);
    /* Legacy abort & wrong handle MUST NOT disturb active ONLINE owner */
    orb_ota_stream_abort();
    orb_ota_stream_abort_ex(12345u);
    CHECK(orb_ota_stream_write_ex(12345u, as_v1, 32, err, sizeof(err)) == ORB_OTA_ERR_INVALID);
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_ONLINE);

    /* Wait for online OTA to commit -> READY_REBOOT lock engages */
    orb_ota_status_t ost;
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT && ost.reboot_required);
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_READY_REBOOT);
    CHECK(orb_ota_can_reboot());

    /* 2. In READY_REBOOT, both manual streams AND new online updates MUST return BUSY */
    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_APP, app_len, app_sha, NULL,
                               err, sizeof(err)) == ORB_OTA_ERR_BUSY);
    CHECK(orb_ota_stream_begin(ORB_OTA_TARGET_ASSETS, as_v2_len, as_v2_sha, NULL,
                               err, sizeof(err)) == ORB_OTA_ERR_BUSY);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_ERR_BUSY);

    /* 3. Explicit safe cancel via POST /api/ota/cancel reverts boot slot & releases READY_REBOOT */
    char tok[32] = "", hdrs[256], resp[2048];
    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\n", tok);
    int st = http_raw_request(port, "POST", "/api/ota/cancel", hdrs, NULL, 0, resp, sizeof(resp));
    CHECK(st == 200 && strstr(resp, "\"cancelled\":true") != NULL);
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_NONE);
    CHECK(!orb_ota_can_reboot());
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));

    /* Booting after cancel MUST remain on v1.0.0-own (ota_0), NOT v2.1.0-own! */
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_version, "v1.0.0-own") == 0);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0);

    /* 4. Handle-scoped manual stream rejects wrong handle and releases cleanly on abort_ex */
    orb_ota_txn_handle_t mh = ORB_OTA_TXN_HANDLE_INVALID;
    CHECK(orb_ota_stream_begin_ex(ORB_OTA_TARGET_APP, app_len, app_sha, NULL,
                                  &mh, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(mh != ORB_OTA_TXN_HANDLE_INVALID);
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_MANUAL);
    CHECK(orb_ota_stream_write_ex(mh + 1u, app_bin, 64, err, sizeof(err)) == ORB_OTA_ERR_INVALID);
    orb_ota_stream_abort_ex(mh);
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_NONE);

    /* 5. orb_ota_factory_reset() during slow online OTA cancels & stops worker cleanly */
    atomic_store(&mc.slow_app_delay_ms, 2000);
    atomic_store(&mc.slow_app_entered, false);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    in_slow_app = false;
    for (int i = 0; i < 100; i++) {
        if (atomic_load(&mc.slow_app_entered)) { in_slow_app = true; break; }
        orb_net_sleep_ms(10);
    }
    CHECK(in_slow_app);
    CHECK(orb_ota_factory_reset());
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_NONE);
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));
    orb_ota_get_status(&ost);
    CHECK(ost.state == ORB_OTA_STATE_IDLE);

    sim_web_stop();
    mock_cloud_stop(&mc);
    free(as_v1); free(as_v2); free(app_bin);

    s_passed++;
    printf("[PASS] test_r5_blocker1_ota_unified_ownership\n");
}

static void test_r5_blocker2_boot_apply_persistence_and_mount(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);

    size_t as_v1_len = 0, as_v2_len = 0;
    uint32_t as_v1_crc = 0, as_v2_crc = 0;
    uint8_t *as_v1 = make_fake_orba_assets_ex(1u, 1u, true, 1024u, 0x31u, &as_v1_len, &as_v1_crc);
    uint8_t *as_v2 = make_fake_orba_assets_ex(1u, 2u, true, 1024u, 0x42u, &as_v2_len, &as_v2_crc);
    size_t app_len = 4096u;
    uint8_t *app_bin = make_fake_esp32s3_app("v2.2.0-blk2", app_len, 0x77u);
    char app_sha[65], as_v2_sha[65];
    test_sha256_hex(app_bin, app_len, app_sha);
    test_sha256_hex(as_v2, as_v2_len, as_v2_sha);

    mock_cloud_t mc;
    memset(&mc, 0, sizeof(mc));
    mc.app_bin = app_bin; mc.app_len = app_len;
    mc.assets_bin = as_v1; mc.assets_len = as_v1_len;
    mc.assets_v2_bin = as_v2; mc.assets_v2_len = as_v2_len;
    mock_cloud_start(&mc);
    snprintf(mc.manifest_v2_json, sizeof(mc.manifest_v2_json),
             "{\"schema_version\":1,\"ota_protocol_version\":2,\"version\":\"v2.2.0-blk2\","
             "\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"format_version\":1,\"resource_version\":2,"
             "\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, as_v2_len, as_v2_sha, (unsigned)as_v2_crc);

    char murl[256], err[96];
    snprintf(murl, sizeof(murl), "http://127.0.0.1:%u/manifest_v2.json", (unsigned)mc.port);
    orb_ota_self_test_t all_ok = {
        .display_ok = true, .ui_ok = true, .fonts_ok = true,
        .net_init_ok = true, .tasks_alive = true, .min_internal_free_bytes = 0
    };
    orb_ota_status_t ost;
    uint32_t fmt = 0, res = 0, crc = 0;

    /* 2a. Inject NVS WRITE_IO failure on "ota_txn" when persisting APPLYING on boot ->
     *     MUST abort BEFORE erasing/modifying assets partition, and self-test MUST roll back! */
    sim_ota_test_reset("v1.0.0-blk2", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());

    sim_kv_test_set_fault(SIM_KV_FAULT_WRITE_IO, "ota_txn", 0, 1);
    sim_ota_test_simulate_boot();
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);

    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);
    CHECK(!orb_ota_run_boot_self_test(&all_ok)); /* Must NOT confirm new app! */
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0 && strcmp(ost.running_version, "v1.0.0-blk2") == 0);
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);

    /* 2b. Inject NVS COMMIT_IO (silent drop) on "ota_txn" -> readback check MUST catch it
     *     BEFORE touching assets partition, and self-test MUST roll back! */
    sim_ota_test_reset("v1.0.0-blk2", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());

    sim_kv_test_set_fault(SIM_KV_FAULT_COMMIT_IO, "ota_txn", 0, 1);
    sim_ota_test_simulate_boot();
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);

    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);
    CHECK(!orb_ota_run_boot_self_test(&all_ok));
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0);

    /* 2c. /media staging partition unavailable on PENDING_VERIFY boot ->
     *     allow_format MUST be false, AND self-test MUST fail (cannot falsely confirm app!) */
    sim_ota_test_reset("v1.0.0-blk2", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());

    sim_fs_set_available(false);
    sim_ota_test_simulate_boot();
    CHECK(!sim_fs_get_last_allow_format());
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);
    CHECK(!orb_ota_run_boot_self_test(&all_ok));
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0);
    sim_fs_set_available(true);

    /* 2d. /media unavailable on rollback recovery boot -> MUST NOT auto-format away backup;
     *     when /media becomes available again, backup restores v1 assets cleanly! */
    sim_ota_test_reset("v1.0.0-blk2", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());

    sim_ota_test_set_fault(SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_FLASH);
    sim_ota_test_simulate_boot(); /* Torn assets partition, APPLYING + backup persisted */
    CHECK(!sim_ota_test_inspect_assets_partition(&fmt, &res, &crc));

    sim_fs_set_available(false);
    sim_ota_test_simulate_boot(); /* Rolls back to ota_0 while /media unavailable */
    CHECK(!sim_fs_get_last_allow_format()); /* Backup protected from auto-format! */
    sim_fs_set_available(true);
    CHECK(orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));

    sim_ota_test_simulate_boot(); /* Recovery succeeds once /media is back */
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));

    /* 2e. NVS READ_IO error on boot -> allow_format MUST be false & self-test MUST fail */
    sim_ota_test_reset("v1.0.0-blk2", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(sim_ota_test_commit_without_reboot());
    sim_kv_test_set_fault(SIM_KV_FAULT_READ_IO, "ota_txn", 0, 1);
    sim_ota_test_simulate_boot();
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    CHECK(!sim_fs_get_last_allow_format());
    CHECK(!orb_ota_run_boot_self_test(&all_ok));

    mock_cloud_stop(&mc);
    free(as_v1); free(as_v2); free(app_bin);

    s_passed++;
    printf("[PASS] test_r5_blocker2_boot_apply_persistence_and_mount\n");
}

static void test_r5_blocker3_ota_protocol_version_gate(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    orb_reset_barrier_end();

    size_t as_v1_len = 0, as_v2_len = 0;
    uint32_t as_v1_crc = 0, as_v2_crc = 0;
    uint8_t *as_v1 = make_fake_orba_assets_ex(1u, 1u, true, 1024u, 0x51u, &as_v1_len, &as_v1_crc);
    uint8_t *as_v2 = make_fake_orba_assets_ex(1u, 2u, true, 1024u, 0x62u, &as_v2_len, &as_v2_crc);
    size_t app_len = 4096u;
    uint8_t *app_bin = make_fake_esp32s3_app("v2.3.0-proto", app_len, 0x88u);
    char app_sha[65], as_v2_sha[65];
    test_sha256_hex(app_bin, app_len, app_sha);
    test_sha256_hex(as_v2, as_v2_len, as_v2_sha);

    sim_ota_test_reset("v1.0.0-proto", as_v1, as_v1_len);
    CHECK(orb_ota_get_txn_protocol_version() == 2u);

    mock_cloud_t mc;
    memset(&mc, 0, sizeof(mc));
    mc.app_bin = app_bin; mc.app_len = app_len;
    mc.assets_bin = as_v1; mc.assets_len = as_v1_len;
    mc.assets_v2_bin = as_v2; mc.assets_v2_len = as_v2_len;
    mock_cloud_start(&mc);

    /* Manifest A: requires min_assets_version = 2 (combined OTA mandatory) */
    snprintf(mc.manifest_v2_json, sizeof(mc.manifest_v2_json),
             "{\"schema_version\":1,\"ota_protocol_version\":2,\"version\":\"v2.3.0-proto\","
             "\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"format_version\":1,\"resource_version\":2,"
             "\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, as_v2_len, as_v2_sha, (unsigned)as_v2_crc);

    /* Manifest B: min_assets_version = 1 with optional v2 assets */
    snprintf(mc.manifest_optional_assets_json, sizeof(mc.manifest_optional_assets_json),
             "{\"schema_version\":1,\"ota_protocol_version\":2,\"version\":\"v2.3.0-proto\","
             "\"min_assets_version\":1,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"format_version\":1,\"resource_version\":2,"
             "\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, as_v2_len, as_v2_sha, (unsigned)as_v2_crc);

    /* 1. Verify Web status endpoints advertise ota_protocol_version == 2 */
    CHECK(sim_web_start(0, false, NULL, NULL));
    uint16_t port = sim_web_get_port();
    char resp[4096];
    CHECK(http_raw_request(port, "GET", "/api/setup/status", NULL, NULL, 0, resp, sizeof(resp)) == 200 &&
          strstr(resp, "\"ota_protocol_version\":2") != NULL);
    CHECK(http_raw_request(port, "GET", "/api/ota/status", NULL, NULL, 0, resp, sizeof(resp)) == 200 &&
          strstr(resp, "\"ota_protocol_version\":2") != NULL);
    CHECK(http_raw_request(port, "GET", "/api/info", NULL, NULL, 0, resp, sizeof(resp)) == 200 &&
          strstr(resp, "\"ota_protocol_version\":2") != NULL);
    sim_web_stop();

    /* 2. Protocol v1 running firmware MUST reject mandatory combined OTA (min_assets=2) */
    sim_ota_test_set_txn_protocol_version(1u);
    CHECK(orb_ota_get_txn_protocol_version() == 1u);

    char url_v2[256], url_opt[256], err[96];
    snprintf(url_v2, sizeof(url_v2), "http://127.0.0.1:%u/manifest_v2.json", (unsigned)mc.port);
    snprintf(url_opt, sizeof(url_opt), "http://127.0.0.1:%u/manifest_optional_assets.json", (unsigned)mc.port);

    orb_ota_manifest_t man;
    CHECK(orb_ota_check_manifest(url_v2, &man, err, sizeof(err)) == ORB_OTA_ERR_VERSION_MATCH);

    /* 3. Protocol v1 with optional assets MUST downgrade to app-only (no assets touched!) */
    CHECK(orb_ota_check_manifest(url_opt, &man, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(man.update_available && !man.assets_update_needed);

    CHECK(orb_ota_start_online_update(url_opt, err, sizeof(err)) == ORB_OTA_OK);
    orb_ota_status_t ost;
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));
    CHECK(sim_ota_test_commit_without_reboot());
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_version, "v2.3.0-proto") == 0);
    uint32_t fmt = 0, res = 0, crc = 0;
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);

    /* 4. Restoring protocol v2 allows full combined app + assets v2 OTA */
    sim_ota_test_reset("v1.0.0-proto", as_v1, as_v1_len);
    CHECK(orb_ota_get_txn_protocol_version() == 2u);
    CHECK(orb_ota_check_manifest(url_v2, &man, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(man.assets_update_needed);
    CHECK(orb_ota_start_online_update(url_v2, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());
    sim_ota_test_simulate_boot();
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 2u && crc == as_v2_crc);

    mock_cloud_stop(&mc);
    free(as_v1); free(as_v2); free(app_bin);

    s_passed++;
    printf("[PASS] test_r5_blocker3_ota_protocol_version_gate\n");
}

static void test_r5_important1_long_https_redirect(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    orb_reset_barrier_end();

    /* 1. Direct URL policy: signed GitHub/S3 HTTPS redirect (>340 chars) accepted by redirect
     *    validator while config URL still capped at 240; oversize (>=2048) & plain HTTP rejected. */
    char long_https[512];
    char sig[340];
    memset(sig, 'f', sizeof(sig) - 1);
    sig[sizeof(sig) - 1] = '\0';
    snprintf(long_https, sizeof(long_https),
             "https://objects.githubusercontent.com/github-production-release-asset/orb_badge.bin?X-Amz-Signature=%s",
             sig);
    CHECK(strlen(long_https) > 400u);
    CHECK(!orb_ota_is_url_allowed(long_https));
    CHECK(orb_ota_is_redirect_url_allowed(long_https));

    char huge_https[ORB_OTA_REDIRECT_URL_MAX + 64];
    strcpy(huge_https, "https://objects.githubusercontent.com/a?");
    memset(huge_https + strlen(huge_https), 'x', ORB_OTA_REDIRECT_URL_MAX);
    huge_https[ORB_OTA_REDIRECT_URL_MAX + 32] = '\0';
    CHECK(!orb_ota_is_redirect_url_allowed(huge_https));
    CHECK(!orb_ota_is_redirect_url_allowed("http://example.com/downgrade.bin"));

    /* 2. End-to-end 302 with >380-char Location for BOTH manifest check AND binary download */
    size_t as_v1_len = 0;
    uint32_t as_v1_crc = 0;
    uint8_t *as_v1 = make_fake_orba_assets_ex(1u, 1u, true, 1024u, 0x19u, &as_v1_len, &as_v1_crc);
    size_t app_len = 4096u;
    uint8_t *app_bin = make_fake_esp32s3_app("v2.4.0-redir", app_len, 0x99u);
    char app_sha[65];
    test_sha256_hex(app_bin, app_len, app_sha);

    sim_ota_test_reset("v1.0.0-redir", as_v1, as_v1_len);

    mock_cloud_t mc;
    memset(&mc, 0, sizeof(mc));
    mc.app_bin = app_bin; mc.app_len = app_len;
    mock_cloud_start(&mc);
    snprintf(mc.manifest_long_redirect_json, sizeof(mc.manifest_long_redirect_json),
             "{\"schema_version\":1,\"ota_protocol_version\":2,\"version\":\"v2.4.0-redir\","
             "\"min_assets_version\":1,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/redirect_long_app\",\"size\":%zu,\"sha256\":\"%s\"}}",
             (unsigned)mc.port, app_len, app_sha);

    char url_long[256], url_huge[256], err[96];
    snprintf(url_long, sizeof(url_long), "http://127.0.0.1:%u/redirect_long_manifest", (unsigned)mc.port);
    snprintf(url_huge, sizeof(url_huge), "http://127.0.0.1:%u/redirect_oversize", (unsigned)mc.port);

    orb_ota_manifest_t man;
    CHECK(orb_ota_check_manifest(url_long, &man, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(strcmp(man.version, "v2.4.0-redir") == 0);

    CHECK(orb_ota_start_online_update(url_long, err, sizeof(err)) == ORB_OTA_OK);
    orb_ota_status_t ost;
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT && strcmp(ost.target_version, "v2.4.0-redir") == 0);
    CHECK(orb_ota_cancel_pending());

    /* 3. Oversize (>= 2 KiB) redirect Location MUST be detected as truncated and rejected */
    CHECK(orb_ota_check_manifest(url_huge, &man, err, sizeof(err)) == ORB_OTA_ERR_NET);

    mock_cloud_stop(&mc);
    free(as_v1); free(app_bin);

    s_passed++;
    printf("[PASS] test_r5_important1_long_https_redirect\n");
}

static void test_r5_important2_real_fonts_resource_v2_tooling(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    orb_reset_barrier_end();

    /* Locate repo root (works from repo root or sim/build) */
    const char *repo_prefix = NULL;
    struct stat st;
    if (stat("tools/fonts/pack_assets.py", &st) == 0 && stat("assets/fonts/orb_font_ui_20.bin", &st) == 0) {
        repo_prefix = ".";
    } else if (stat("../tools/fonts/pack_assets.py", &st) == 0 && stat("../assets/fonts/orb_font_ui_20.bin", &st) == 0) {
        repo_prefix = "..";
    } else if (stat("../../tools/fonts/pack_assets.py", &st) == 0 && stat("../../assets/fonts/orb_font_ui_20.bin", &st) == 0) {
        repo_prefix = "../..";
    }
    CHECK(repo_prefix != NULL);

    char workdir[] = "/tmp/orb_r5_tools_XXXXXX";
    CHECK(mkdtemp(workdir) != NULL);

    char app_path[384], a1_path[384], a2_path[384], m1_path[384], m2_path[384];
    snprintf(app_path, sizeof(app_path), "%s/orb_badge.bin", workdir);
    snprintf(a1_path, sizeof(a1_path), "%s/assets_v1.bin", workdir);
    snprintf(a2_path, sizeof(a2_path), "%s/assets_v2.bin", workdir);
    snprintf(m1_path, sizeof(m1_path), "%s/manifest_bad.json", workdir);
    snprintf(m2_path, sizeof(m2_path), "%s/manifest_v2.json", workdir);

    /* Write synthetic valid ESP32-S3 app image for make_manifest.py */
    size_t app_len = 4096u;
    uint8_t *app_bin = make_fake_esp32s3_app("v2.5.0-tool", app_len, 0x33u);
    FILE *af = fopen(app_path, "wb");
    CHECK(af != NULL && fwrite(app_bin, 1, app_len, af) == app_len && fclose(af) == 0);
    free(app_bin);

    /* 1. Pack REAL fonts as resource_version=1 -> make_manifest --min-assets-version 2 MUST FAIL */
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "python3 %s/tools/fonts/pack_assets.py --in-dir %s/assets/fonts --out %s "
             "--partitions-csv %s/firmware/partitions.csv --resource-version 1 >/dev/null",
             repo_prefix, repo_prefix, a1_path, repo_prefix);
    CHECK(system(cmd) == 0);

    snprintf(cmd, sizeof(cmd),
             "python3 %s/tools/release/make_manifest.py --app %s --assets %s "
             "--min-assets-version 2 --out %s >/dev/null 2>&1",
             repo_prefix, app_path, a1_path, m1_path);
    CHECK(system(cmd) != 0);

    /* 2. Pack REAL fonts as resource_version=2 -> make_manifest --min-assets-version 2 + --verify MUST PASS */
    snprintf(cmd, sizeof(cmd),
             "python3 %s/tools/fonts/pack_assets.py --in-dir %s/assets/fonts --out %s "
             "--partitions-csv %s/firmware/partitions.csv --resource-version 2 >/dev/null",
             repo_prefix, repo_prefix, a2_path, repo_prefix);
    CHECK(system(cmd) == 0);

    snprintf(cmd, sizeof(cmd),
             "python3 %s/tools/release/make_manifest.py --app %s --assets %s "
             "--min-assets-version 2 --out %s >/dev/null",
             repo_prefix, app_path, a2_path, m2_path);
    CHECK(system(cmd) == 0);

    snprintf(cmd, sizeof(cmd),
             "python3 %s/tools/release/make_manifest.py --verify %s >/dev/null",
             repo_prefix, m2_path);
    CHECK(system(cmd) == 0);

    /* 3. Inspect generated manifest.json fields */
    FILE *mf = fopen(m2_path, "rb");
    CHECK(mf != NULL);
    fseek(mf, 0, SEEK_END);
    long msz = ftell(mf);
    rewind(mf);
    char *mbuf = (char *)calloc(1, (size_t)msz + 1);
    CHECK(mbuf != NULL && fread(mbuf, 1, (size_t)msz, mf) == (size_t)msz);
    fclose(mf);

    cJSON *mj = cJSON_Parse(mbuf);
    free(mbuf);
    CHECK(mj != NULL);
    const cJSON *jp = cJSON_GetObjectItemCaseSensitive(mj, "ota_protocol_version");
    const cJSON *ja = cJSON_GetObjectItemCaseSensitive(mj, "assets");
    CHECK(cJSON_IsNumber(jp) && (int)jp->valuedouble == 2);
    CHECK(cJSON_IsObject(ja));
    const cJSON *jf = cJSON_GetObjectItemCaseSensitive(ja, "format_version");
    const cJSON *jr = cJSON_GetObjectItemCaseSensitive(ja, "resource_version");
    const cJSON *js = cJSON_GetObjectItemCaseSensitive(ja, "sha256");
    CHECK(cJSON_IsNumber(jf) && (int)jf->valuedouble == 1);
    CHECK(cJSON_IsNumber(jr) && (int)jr->valuedouble == 2);
    CHECK(cJSON_IsString(js) && strlen(js->valuestring) == 64);

    char a2_sha[65];
    snprintf(a2_sha, sizeof(a2_sha), "%s", js->valuestring);
    cJSON_Delete(mj);

    /* 4. Stream REAL resource_version=2 assets.bin through OTA pipeline & boot-apply! */
    FILE *pf = fopen(a2_path, "rb");
    CHECK(pf != NULL);
    fseek(pf, 0, SEEK_END);
    long a2_sz = ftell(pf);
    rewind(pf);
    uint8_t *a2_buf = (uint8_t *)malloc((size_t)a2_sz);
    CHECK(a2_buf != NULL && fread(a2_buf, 1, (size_t)a2_sz, pf) == (size_t)a2_sz);
    fclose(pf);

    sim_ota_test_reset("v1.0.0-tool", NULL, 0);
    orb_ota_txn_handle_t h = ORB_OTA_TXN_HANDLE_INVALID;
    char err[96] = "", new_ver[32] = "", got_sha[65] = "";
    CHECK(orb_ota_stream_begin_ex(ORB_OTA_TARGET_ASSETS, (size_t)a2_sz, a2_sha, NULL,
                                  &h, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_write_ex(h, a2_buf, (size_t)a2_sz, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_end_ex(h, new_ver, sizeof(new_ver), got_sha, sizeof(got_sha),
                                err, sizeof(err)) == ORB_OTA_OK);
    CHECK(strcmp(new_ver, "assets-v2") == 0);
    CHECK(sim_ota_test_commit_without_reboot());
    sim_ota_test_simulate_boot();
    uint32_t fmt = 0, res = 0, crc = 0;
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && fmt == 1u && res == 2u);

    free(a2_buf);
    unlink(app_path); unlink(a1_path); unlink(a2_path); unlink(m1_path); unlink(m2_path);
    rmdir(workdir);

    s_passed++;
    printf("[PASS] test_r5_important2_real_fonts_resource_v2_tooling\n");
}

static void test_r5_important3_large_upload_and_assets_reclaim_safety(void)
{
    sim_fs_set_available(true);
    sim_fs_set_write_fail(false);
    orb_reset_barrier_end();
    orb_media_write_barrier_end();

    /* 6a. Tight /media + upload exceeding RAM pre-verify cap -> MUST return 507 and delete 0 notes! */
    (void)orb_meeting_notes_wipe_all();
    orb_platform_fs_remove(ORB_MEDIA_CURRENT_PATH);
    orb_platform_fs_remove(ORB_MEDIA_INCOMING_PATH);
    sim_fs_set_quota(128u * 1024u);
    create_dummy_note("20261206-r5n1.md", 40u * 1024u, 1765000001);
    create_dummy_note("20261206-r5n2.md", 40u * 1024u, 1765000002);
    /* Used = 80 KiB, Free = 48 KiB. Upload 60 KiB ORBM (needs 92 KiB > 48 KiB free,
     * fits in 48 + 80 = 128 KiB, but exceeds pre-verify cap 16 KiB!). */
    sim_web_test_set_preverify_cap(16u * 1024u);

    CHECK(sim_web_start(0, false, NULL, NULL));
    uint16_t port = sim_web_get_port();
    char tok[32] = "";
    sim_web_get_token(tok, sizeof(tok));

    size_t big_orbm_len = 0;
    uint8_t *big_orbm = make_fake_orbm_bytes(60u * 1024u, 0xCCu, &big_orbm_len);
    /* Corrupt body / or even valid body: cannot pre-verify in RAM -> must refuse with 507, 0 notes deleted */
    char hdrs[256], resp[2048];
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\n", tok);
    int st = http_raw_request(port, "POST", "/api/media", hdrs, big_orbm, big_orbm_len, resp, sizeof(resp));
    CHECK(st == 507 && strstr(resp, "insufficient_space") != NULL);

    size_t ncnt = 0, nbytes = 0;
    CHECK(orb_meeting_notes_total_bytes(&ncnt, &nbytes) && ncnt == 2u && nbytes == 80u * 1024u);
    sim_web_test_set_preverify_cap(0);
    sim_web_stop();
    free(big_orbm);

    /* 6b. Assets OTA reclaimable-total pre-check: free shrinks before stream_end so
     *     free + notes < required -> MUST return ORB_OTA_ERR_SPACE and delete 0 notes! */
    (void)orb_meeting_notes_wipe_all();
    sim_fs_set_quota(200u * 1024u);
    create_dummy_note("20261206-r5a1.md", 40u * 1024u, 1765000010);
    create_dummy_note("20261206-r5a2.md", 40u * 1024u, 1765000011);

    size_t as_v1_len = 0, as_v2_len = 0;
    uint32_t as_v1_crc = 0, as_v2_crc = 0;
    uint8_t *as_v1 = make_fake_orba_assets_ex(1u, 1u, true, 4096u, 0x11u, &as_v1_len, &as_v1_crc);
    uint8_t *as_v2 = make_fake_orba_assets_ex(1u, 2u, true, 18u * 1024u, 0x22u, &as_v2_len, &as_v2_crc);
    /* as_v2_len ~ 72 KiB, required ~ 136 KiB; free = 120 KiB < 136 KiB -> verify_buf_mode = true! */
    char as_v2_sha[65];
    test_sha256_hex(as_v2, as_v2_len, as_v2_sha);
    sim_ota_test_reset("v1.0.0-rec", as_v1, as_v1_len);

    orb_ota_txn_handle_t h = ORB_OTA_TXN_HANDLE_INVALID;
    char err[96] = "", ver[32] = "", sha[65] = "";
    CHECK(orb_ota_stream_begin_ex(ORB_OTA_TARGET_ASSETS, as_v2_len, as_v2_sha, NULL,
                                  &h, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_write_ex(h, as_v2, as_v2_len, err, sizeof(err)) == ORB_OTA_OK);

    /* Consume 80 KiB non-note space mid-stream so free (40 KiB) + notes (80 KiB) = 120 KiB < 136 KiB */
    orb_fs_file_t *filler = orb_platform_fs_open("/media/filler.bin", "wb");
    CHECK(filler != NULL);
    uint8_t *zbuf = (uint8_t *)calloc(1, 80u * 1024u);
    CHECK(zbuf != NULL && orb_platform_fs_write(filler, zbuf, 80u * 1024u) == 80u * 1024u);
    CHECK(orb_platform_fs_close(filler));
    free(zbuf);

    CHECK(orb_ota_stream_end_ex(h, ver, sizeof(ver), sha, sizeof(sha),
                                err, sizeof(err)) == ORB_OTA_ERR_SPACE);
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_NONE);
    CHECK(orb_meeting_notes_total_bytes(&ncnt, &nbytes) && ncnt == 2u); /* 0 notes deleted! */
    orb_platform_fs_remove("/media/filler.bin");

    /* 6c. Assets OTA post-reclaim disk write failure -> clean abort, no tmp file, owner released */
    CHECK(orb_ota_stream_begin_ex(ORB_OTA_TARGET_ASSETS, as_v2_len, as_v2_sha, NULL,
                                  &h, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_write_ex(h, as_v2, as_v2_len, err, sizeof(err)) == ORB_OTA_OK);
    sim_fs_set_write_fail(true);
    CHECK(orb_ota_stream_end_ex(h, ver, sizeof(ver), sha, sizeof(sha),
                                err, sizeof(err)) == ORB_OTA_ERR_IO);
    sim_fs_set_write_fail(false);
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_NONE);
    CHECK(!orb_platform_fs_exists("/media/.ota_assets.tmp"));
    CHECK(orb_meeting_notes_total_bytes(&ncnt, &nbytes) && ncnt == 2u && nbytes == 80u * 1024u);
    uint32_t fmt = 0, res = 0, crc = 0;
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);

    (void)orb_meeting_notes_wipe_all();
    sim_fs_set_quota(0);
    free(as_v1); free(as_v2);

    s_passed++;
    printf("[PASS] test_r5_important3_large_upload_and_assets_reclaim_safety\n");
}

typedef struct {
    uint16_t port;
    char     token[32];
    int      http_status;
    char     resp[1024];
} async_key_req_t;

static void *async_post_key_thread(void *arg)
{
    async_key_req_t *a = (async_key_req_t *)arg;
    char hdrs[128];
    snprintf(hdrs, sizeof(hdrs), "Content-Type: application/json\r\nX-Orb-Token: %s\r\n", a->token);
    const char *body = "{\"api_key\":\"sk-valid-test-key-9f2a\"}";
    a->http_status = http_raw_request(a->port, "POST", "/api/setup/key", hdrs,
                                      body, strlen(body), a->resp, sizeof(a->resp));
    return NULL;
}

static void test_r5_important4_factory_reset_freezes_web_and_ota(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    orb_reset_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_media_write_barrier_end();

    size_t as_v1_len = 0, as_v2_len = 0;
    uint32_t as_v1_crc = 0, as_v2_crc = 0;
    uint8_t *as_v1 = make_fake_orba_assets_ex(1u, 1u, true, 1024u, 0x11u, &as_v1_len, &as_v1_crc);
    uint8_t *as_v2 = make_fake_orba_assets_ex(1u, 2u, true, 1024u, 0x22u, &as_v2_len, &as_v2_crc);
    size_t app_len = 4096u;
    uint8_t *app_bin = make_fake_esp32s3_app("v2.6.0-rst", app_len, 0x44u);
    char app_sha[65], as_v2_sha[65];
    test_sha256_hex(app_bin, app_len, app_sha);
    test_sha256_hex(as_v2, as_v2_len, as_v2_sha);

    sim_ota_test_reset("v1.0.0-rst", as_v1, as_v1_len);
    CHECK(orb_net_clear_api_key());

    mock_cloud_t mc;
    memset(&mc, 0, sizeof(mc));
    mc.app_bin = app_bin; mc.app_len = app_len;
    mc.assets_bin = as_v1; mc.assets_len = as_v1_len;
    mc.assets_v2_bin = as_v2; mc.assets_v2_len = as_v2_len;
    atomic_store(&mc.models_delay_ms, 350);
    atomic_store(&mc.models_entered, false);
    mock_cloud_start(&mc);

    char base_url[128];
    snprintf(base_url, sizeof(base_url), "http://127.0.0.1:%u", (unsigned)mc.port);
    setenv("ORB_MOSS_API_BASE", base_url, 1);

    snprintf(mc.manifest_slow_app_json, sizeof(mc.manifest_slow_app_json),
             "{\"schema_version\":1,\"ota_protocol_version\":2,\"version\":\"v2.6.0-rst\","
             "\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge_slow.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"format_version\":1,\"resource_version\":2,"
             "\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, as_v2_len, as_v2_sha, (unsigned)as_v2_crc);

    CHECK(sim_web_start(0, false, NULL, NULL));
    uint16_t port = sim_web_get_port();

    /* 7a. In-flight POST /api/setup/key waiting on slow /v1/models MUST be rejected by
     *     reset generation epoch EVEN IF barrier is released before /v1/models returns! */
    async_key_req_t kreq;
    memset(&kreq, 0, sizeof(kreq));
    kreq.port = port;
    sim_web_get_token(kreq.token, sizeof(kreq.token));
    pthread_t kth;
    CHECK(pthread_create(&kth, NULL, async_post_key_thread, &kreq) == 0);

    bool in_models = false;
    for (int i = 0; i < 100; i++) {
        if (atomic_load(&mc.models_entered)) { in_models = true; break; }
        orb_net_sleep_ms(10);
    }
    CHECK(in_models);

    orb_factory_reset_result_t res;
    CHECK(orb_settings_execute_factory_reset(&res));
    CHECK(res.ok);
    /* Release freeze BEFORE /v1/models finishes so we prove pure epoch check rejects it too! */
    orb_reset_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_media_write_barrier_end();

    pthread_join(kth, NULL);
    CHECK(kreq.http_status == 503 && strstr(kreq.resp, "factory_reset_in_progress") != NULL);
    CHECK(!orb_net_has_api_key()); /* Late validated key MUST NOT be written! */

    /* 7b. While reset barrier is active, ALL Web mutating endpoints return 503 */
    (void)orb_reset_barrier_begin();
    char hdrs[256], resp[1024], tok[32];
    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "Content-Type: application/json\r\nX-Orb-Token: %s\r\n", tok);
    const char *kbody = "{\"api_key\":\"sk-valid-test-key-9f2a\"}";
    CHECK(http_raw_request(port, "POST", "/api/setup/key", hdrs, kbody, strlen(kbody), resp, sizeof(resp)) == 503);
    CHECK(http_raw_request(port, "POST", "/api/ota/apply", hdrs, "{}", 2, resp, sizeof(resp)) == 503);
    CHECK(http_raw_request(port, "POST", "/api/ota/reboot", hdrs, NULL, 0, resp, sizeof(resp)) == 503);
    CHECK(http_raw_request(port, "POST", "/api/ota/cancel", hdrs, NULL, 0, resp, sizeof(resp)) == 503);
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: app\r\nX-Orb-Sha256: %s\r\n", tok, app_sha);
    CHECK(http_raw_request(port, "POST", "/api/ota", hdrs, app_bin, app_len, resp, sizeof(resp)) == 503);
    size_t orbm_len = 0;
    uint8_t *orbm = make_fake_orbm_bytes(128, 0xAA, &orbm_len);
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\n", tok);
    CHECK(http_raw_request(port, "POST", "/api/media", hdrs, orbm, orbm_len, resp, sizeof(resp)) == 503);
    free(orbm);
    orb_reset_barrier_end();

    /* 7c. Active slow online OTA worker is stopped & wiped cleanly by factory reset */
    atomic_store(&mc.slow_app_delay_ms, 2000);
    atomic_store(&mc.slow_app_entered, false);
    char murl[256], err[96];
    snprintf(murl, sizeof(murl), "http://127.0.0.1:%u/manifest_slow_app.json", (unsigned)mc.port);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    bool in_app = false;
    for (int i = 0; i < 100; i++) {
        if (atomic_load(&mc.slow_app_entered)) { in_app = true; break; }
        orb_net_sleep_ms(10);
    }
    CHECK(in_app);
    CHECK(orb_settings_execute_factory_reset(&res));
    CHECK(res.ok && res.ota_ok);
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_NONE);
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));
    orb_ota_status_t ost;
    orb_ota_get_status(&ost);
    CHECK(ost.state == ORB_OTA_STATE_IDLE);

    /* 7d. /media writer blocked while orb_media_write_barrier_active() */
    CHECK(orb_media_write_barrier_active());
    uint8_t fake_jpg[16] = { 0xFF, 0xD8, 0xFF, 0xE0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xD9 };
    CHECK(orb_media_save_current_single(NULL, fake_jpg, sizeof(fake_jpg)) == ORB_MEDIA_ERR_IO);
    orb_media_write_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_reset_barrier_end();
    CHECK(orb_media_save_current_single(NULL, fake_jpg, sizeof(fake_jpg)) == ORB_MEDIA_OK);
    CHECK(orb_media_wipe_all());

    unsetenv("ORB_MOSS_API_BASE");
    sim_web_stop();
    mock_cloud_stop(&mc);
    free(as_v1); free(as_v2); free(app_bin);

    s_passed++;
    printf("[PASS] test_r5_important4_factory_reset_freezes_web_and_ota\n");
}

static void test_r5_important5_kv_io_error_vs_not_found(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    orb_reset_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_media_write_barrier_end();

    /* 1. Direct KV _ex API distinguishes NOT_FOUND vs ERR_IO */
    int32_t iv = 0;
    char sv[32] = "";
    uint8_t bv[16];
    size_t bsz = sizeof(bv);
    CHECK(orb_platform_kv_get_i32_ex("nonexist_k", &iv) == ORB_KV_NOT_FOUND);
    CHECK(orb_platform_kv_get_str_ex("nonexist_k", sv, sizeof(sv)) == ORB_KV_NOT_FOUND);
    CHECK(orb_platform_kv_get_blob_ex("nonexist_k", bv, &bsz) == ORB_KV_NOT_FOUND);

    sim_kv_test_set_fault(SIM_KV_FAULT_READ_IO, "nonexist_k", 0, 3);
    CHECK(orb_platform_kv_get_i32_ex("nonexist_k", &iv) == ORB_KV_ERR_IO);
    CHECK(orb_platform_kv_get_str_ex("nonexist_k", sv, sizeof(sv)) == ORB_KV_ERR_IO);
    bsz = sizeof(bv);
    CHECK(orb_platform_kv_get_blob_ex("nonexist_k", bv, &bsz) == ORB_KV_ERR_IO);
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);

    /* 2. KV READ_IO on settings key ("hg_min") during factory reset MUST report kv_ok == false! */
    orb_factory_reset_result_t res;
    sim_kv_test_set_fault(SIM_KV_FAULT_READ_IO, "hg_min", 0, -1);
    CHECK(!orb_settings_execute_factory_reset(&res));
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    CHECK(!res.ok && !res.kv_ok && (res.failed_mask & (1u << 5)) != 0);
    CHECK(strstr(res.error_summary, "KV") != NULL);

    /* 3. KV READ_IO on "moss_api_key" MUST report api_key_ok == false! */
    sim_kv_test_set_fault(SIM_KV_FAULT_READ_IO, "moss_api_key", 0, -1);
    CHECK(!orb_settings_execute_factory_reset(&res));
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    CHECK(!res.ok && !res.api_key_ok && (res.failed_mask & (1u << 0)) != 0);
    CHECK(strstr(res.error_summary, "Key") != NULL);

    /* 4. KV READ_IO on "ota_manifest" MUST report ota_ok == false! */
    sim_kv_test_set_fault(SIM_KV_FAULT_READ_IO, "ota_manifest", 0, -1);
    CHECK(!orb_settings_execute_factory_reset(&res));
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    CHECK(!res.ok && !res.ota_ok && (res.failed_mask & (1u << 4)) != 0);
    CHECK(strstr(res.error_summary, "OTA") != NULL);

    /* 5. KV READ_IO on "mtg_last_t" MUST report notes_ok == false! */
    sim_kv_test_set_fault(SIM_KV_FAULT_READ_IO, "mtg_last_t", 0, -1);
    CHECK(!orb_settings_execute_factory_reset(&res));
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    CHECK(!res.ok && !res.notes_ok && (res.failed_mask & (1u << 3)) != 0);
    CHECK(strstr(res.error_summary, "Notes") != NULL);

    /* Clean pass once faults cleared */
    CHECK(orb_settings_execute_factory_reset(&res));
    CHECK(res.ok && res.failed_mask == 0);
    orb_reset_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_media_write_barrier_end();

    s_passed++;
    printf("[PASS] test_r5_important5_kv_io_error_vs_not_found\n");
}

/* ---- R8 Blocker 1: Deferred otadata Switch, Cancel Two-Sector Semantics & Power-Cut Regression ---- */

static void test_r8_blocker1_cancel_otadata_two_sector_and_powercut(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    sim_ota_test_set_otadata_write_fail(false);
    orb_reset_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_media_write_barrier_end();

    size_t as_v1_len = 0, as_v2_len = 0;
    uint32_t as_v1_crc = 0, as_v2_crc = 0;
    uint8_t *as_v1 = make_fake_orba_assets_ex(1u, 1u, true, 1024u, 0x1Au, &as_v1_len, &as_v1_crc);
    uint8_t *as_v2 = make_fake_orba_assets_ex(1u, 2u, true, 1024u, 0x2Bu, &as_v2_len, &as_v2_crc);
    size_t app_len = 4096u;
    uint8_t *app_v2 = make_fake_esp32s3_app("v2.8.0-r8b1", app_len, 0x5Au);
    uint8_t *app_v3 = make_fake_esp32s3_app("v3.0.0-r8b1", app_len, 0x6Bu);
    char app_v2_sha[65], app_v3_sha[65], as_v2_sha[65];
    test_sha256_hex(app_v2, app_len, app_v2_sha);
    test_sha256_hex(app_v3, app_len, app_v3_sha);
    test_sha256_hex(as_v2, as_v2_len, as_v2_sha);

    mock_cloud_t mc;
    memset(&mc, 0, sizeof(mc));
    mc.app_bin = app_v2; mc.app_len = app_len;
    mc.assets_bin = as_v1; mc.assets_len = as_v1_len;
    mc.assets_v2_bin = as_v2; mc.assets_v2_len = as_v2_len;
    mock_cloud_start(&mc);
    snprintf(mc.manifest_v2_json, sizeof(mc.manifest_v2_json),
             "{\"schema_version\":1,\"ota_protocol_version\":2,\"version\":\"v2.8.0-r8b1\","
             "\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"format_version\":1,\"resource_version\":2,"
             "\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_v2_sha,
             (unsigned)mc.port, as_v2_len, as_v2_sha, (unsigned)as_v2_crc);

    char murl[256], err[96];
    snprintf(murl, sizeof(murl), "http://127.0.0.1:%u/manifest_v2.json", (unsigned)mc.port);

    orb_ota_self_test_t all_ok = {
        .display_ok = true, .ui_ok = true, .fonts_ok = true,
        .net_init_ok = true, .tasks_alive = true, .min_internal_free_bytes = 0
    };
    orb_ota_status_t ost;
    sim_ota_otadata_entry_t two[2];
    int boot_slot = -1;

    /* 1. Deferred boot-slot switch: READY_REBOOT MUST NOT switch otadata before orb_ota_commit_reboot().
     *    Unexpected power-cut during READY_REBOOT stays on ota_0 VALID and cleans staged files. */
    sim_ota_test_reset("v1.0.0-r8b1", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT && orb_ota_can_reboot());
    CHECK(orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));

    sim_ota_test_get_otadata(two, &boot_slot);
    CHECK(boot_slot == 0);
    CHECK(two[0].crc_valid && two[0].ota_state == SIM_OTA_IMG_VALID);
    CHECK(!two[1].crc_valid); /* Inactive sector untouched / erased */

    /* Simulate sudden power-cut without user confirming reboot */
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0 && strcmp(ost.running_version, "v1.0.0-r8b1") == 0);
    CHECK(!ost.pending_verify);
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH)); /* Orphan stage cleaned */
    uint32_t fmt = 0, res = 0, crc = 0;
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);

    /* 2. Cancel -> Reboot #1 (power-cut before self-test) -> Reboot #2 MUST stay on ota_0 VALID,
     *    NEVER booting cancelled ota_1! */
    sim_ota_test_reset("v1.0.0-r8b1", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(orb_ota_cancel_pending());
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_NONE && !orb_ota_can_reboot());
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));

    sim_ota_test_get_otadata(two, &boot_slot);
    CHECK(boot_slot == 0);
    CHECK(two[0].crc_valid && two[0].ota_state == SIM_OTA_IMG_VALID && !two[1].crc_valid);

    /* Reboot #1 without confirming self-test (power cut during boot) */
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0 && !ost.pending_verify);
    /* Reboot #2 after power cut -> MUST STILL boot ota_0 VALID, NEVER cancelled ota_1! */
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0 && strcmp(ost.running_version, "v1.0.0-r8b1") == 0);
    CHECK(!ost.pending_verify);

    /* 3. Two-slot history (ota_0 -> ota_1 VALID, then OTA to ota_0 -> cancel -> reboot -> power-cut -> reboot) */
    sim_ota_test_reset("v1.0.0-r8b1", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_1") == 0 && ost.pending_verify);
    CHECK(orb_ota_run_boot_self_test(&all_ok));
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_1") == 0 && !ost.pending_verify);

    /* Now stage v3 into ota_0, cancel it, then reboot twice with power-cut */
    orb_ota_txn_handle_t h3 = ORB_OTA_TXN_HANDLE_INVALID;
    char v3_out[32] = "", sha3_out[65] = "";
    CHECK(orb_ota_stream_begin_ex(ORB_OTA_TARGET_APP, app_len, app_v3_sha, NULL,
                                  &h3, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_write_ex(h3, app_v3, app_len, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_end_ex(h3, v3_out, sizeof(v3_out), sha3_out, sizeof(sha3_out),
                                err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_can_reboot());
    CHECK(orb_ota_cancel_pending());

    sim_ota_test_simulate_boot(); /* Power-cut #1 */
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_1") == 0 && strcmp(ost.running_version, "v2.8.0-r8b1") == 0);
    CHECK(!ost.pending_verify);
    sim_ota_test_simulate_boot(); /* Power-cut #2 */
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_1") == 0 && strcmp(ost.running_version, "v2.8.0-r8b1") == 0);
    CHECK(!ost.pending_verify);

    /* 4. Defensive early boot-slot switch + otadata write failure:
     *    - Simulate an early boot switch leaving ota_1 as NEW in sector 1 + ota_txn persisted.
     *    - While otadata writes fail, BOTH orb_ota_cancel_pending() AND orb_ota_factory_reset()
     *      MUST return false and MUST NOT clear ota_txn, staged assets, or READY_REBOOT lock!
     *    - Once otadata writes recover, cancel succeeds, restores ota_0=VALID and erases ota_1,
     *      so reboot + power-cut NEVER boots cancelled ota_1! */
    sim_ota_test_reset("v1.0.0-r8b1", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_force_early_boot_switch());
    sim_ota_test_get_otadata(two, &boot_slot);
    CHECK(boot_slot == 1); /* Candidate ota_1 is now active NEW in otadata! */

    uint8_t txn_probe[256];
    size_t txn_sz = sizeof(txn_probe);
    CHECK(orb_platform_kv_get_blob_ex("ota_txn", txn_probe, &txn_sz) == ORB_KV_OK);

    sim_ota_test_set_otadata_write_fail(true);
    CHECK(!orb_ota_cancel_pending());
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_READY_REBOOT);
    CHECK(orb_ota_can_reboot());
    CHECK(orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));
    txn_sz = sizeof(txn_probe);
    CHECK(orb_platform_kv_get_blob_ex("ota_txn", txn_probe, &txn_sz) == ORB_KV_OK);

    CHECK(!orb_ota_factory_reset());
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_READY_REBOOT);
    CHECK(orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));
    txn_sz = sizeof(txn_probe);
    CHECK(orb_platform_kv_get_blob_ex("ota_txn", txn_probe, &txn_sz) == ORB_KV_OK);

    /* Clear otadata write failure -> defensive cancel MUST revert to ota_0=VALID AND invalidate ota_1! */
    sim_ota_test_set_otadata_write_fail(false);
    CHECK(orb_ota_cancel_pending());
    CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_NONE && !orb_ota_can_reboot());
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));
    txn_sz = sizeof(txn_probe);
    CHECK(orb_platform_kv_get_blob_ex("ota_txn", txn_probe, &txn_sz) == ORB_KV_NOT_FOUND);

    sim_ota_test_get_otadata(two, &boot_slot);
    CHECK(boot_slot == 0);
    /* Verify running ota_0 is VALID (never left as NEW) and cancelled ota_1 sector is invalidated */
    int valid_cnt = 0;
    for (int i = 0; i < 2; i++) {
        if (two[i].crc_valid && two[i].ota_state != SIM_OTA_IMG_INVALID &&
            two[i].ota_state != SIM_OTA_IMG_ABORTED) {
            CHECK(((two[i].ota_seq - 1u) % 2u) == 0u);
            CHECK(two[i].ota_state == SIM_OTA_IMG_VALID);
            valid_cnt++;
        }
    }
    CHECK(valid_cnt == 1);

    /* Reboot #1 (power-cut before self-test) + Reboot #2 MUST stay on ota_0 VALID! */
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0 && !ost.pending_verify);
    sim_ota_test_simulate_boot();
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0 && strcmp(ost.running_version, "v1.0.0-r8b1") == 0);
    CHECK(!ost.pending_verify);

    /* 5. Commit-time otadata write failure via HTTP POST /api/ota/reboot:
     *    - Returns 500, does NOT burn reboot_token, rolls back ota_txn, stays READY_REBOOT.
     *    - Retrying with the SAME reboot_token after fault clears returns 200 and boots v2! */
    sim_ota_test_reset("v1.0.0-r8b1", as_v1, as_v1_len);
    CHECK(sim_web_start(0, false, NULL, NULL));
    uint16_t port = sim_web_get_port();
    char tok[32] = "", hdrs[256], resp[4096];
    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: app\r\nX-Orb-Sha256: %s\r\n",
             tok, app_v2_sha);
    int st = http_raw_request(port, "POST", "/api/ota", hdrs, app_v2, app_len, resp, sizeof(resp));
    CHECK(st == 200);
    cJSON *rj = cJSON_Parse(resp);
    CHECK(rj != NULL);
    const cJSON *rbt = cJSON_GetObjectItemCaseSensitive(rj, "reboot_token");
    CHECK(cJSON_IsString(rbt) && rbt->valuestring[0] != '\0');
    char rb_hdr[128];
    snprintf(rb_hdr, sizeof(rb_hdr), "X-Orb-Token: %s\r\n", rbt->valuestring);
    cJSON_Delete(rj);

    uint32_t rb_before = sim_ota_get_reboot_count();
    sim_ota_test_set_otadata_write_fail(true);
    st = http_raw_request(port, "POST", "/api/ota/reboot", rb_hdr, NULL, 0, resp, sizeof(resp));
    CHECK(st == 500 && strstr(resp, "ota_commit_failed") != NULL);
    CHECK(orb_ota_can_reboot() && orb_ota_get_owner() == ORB_OTA_OWNER_READY_REBOOT);
    CHECK(sim_ota_get_reboot_count() == rb_before);

    /* Retry with the SAME reboot_token once otadata writes succeed */
    sim_ota_test_set_otadata_write_fail(false);
    st = http_raw_request(port, "POST", "/api/ota/reboot", rb_hdr, NULL, 0, resp, sizeof(resp));
    CHECK(st == 200);
    orb_net_sleep_ms(300);
    CHECK(sim_ota_get_reboot_count() == rb_before + 1u);
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_1") == 0 && strcmp(ost.running_version, "v2.8.0-r8b1") == 0);
    CHECK(ost.pending_verify);
    CHECK(orb_ota_run_boot_self_test(&all_ok));

    sim_web_stop();
    mock_cloud_stop(&mc);
    free(as_v1); free(as_v2); free(app_v2); free(app_v3);

    s_passed++;
    printf("[PASS] test_r8_blocker1_cancel_otadata_two_sector_and_powercut\n");
}

/* ---- R8 Blocker 2: Verified Assets & Frame ORBM Write/Rename Failures Preserve Meeting Notes ---- */

static void create_tagged_note(const char *name, size_t size_bytes, time_t mtime, uint8_t tag)
{
    char vp[128];
    snprintf(vp, sizeof(vp), "/media/notes/%s", name);
    orb_fs_file_t *f = orb_platform_fs_open(vp, "wb");
    CHECK(f != NULL);
    uint8_t *buf = (uint8_t *)malloc(size_bytes);
    CHECK(buf != NULL);
    for (size_t i = 0; i < size_bytes; i++) {
        buf[i] = (uint8_t)(tag ^ (uint8_t)(i & 0x7Fu));
    }
    CHECK(orb_platform_fs_write(f, buf, size_bytes) == size_bytes);
    CHECK(orb_platform_fs_close(f));
    free(buf);

    char host[512];
    CHECK(orb_platform_fs_sim_resolve_path(vp, host, sizeof(host)));
    struct utimbuf tb = { .actime = mtime, .modtime = mtime };
    CHECK(utime(host, &tb) == 0);
}

static void check_tagged_note(const char *name, size_t size_bytes, time_t expect_mtime, uint8_t tag)
{
    char vp[128], host[512];
    snprintf(vp, sizeof(vp), "/media/notes/%s", name);
    size_t sz = 0;
    CHECK(orb_platform_fs_size(vp, &sz) && sz == size_bytes);
    orb_fs_file_t *f = orb_platform_fs_open(vp, "rb");
    CHECK(f != NULL);
    uint8_t *buf = (uint8_t *)malloc(size_bytes);
    CHECK(buf != NULL);
    CHECK(orb_platform_fs_read(f, buf, size_bytes) == size_bytes);
    CHECK(orb_platform_fs_close(f));
    for (size_t i = 0; i < size_bytes; i++) {
        if (buf[i] != (uint8_t)(tag ^ (uint8_t)(i & 0x7Fu))) {
            free(buf);
            CHECK(false);
        }
    }
    free(buf);
    CHECK(orb_platform_fs_sim_resolve_path(vp, host, sizeof(host)));
    struct stat st;
    CHECK(stat(host, &st) == 0 && st.st_mtime == expect_mtime);
}

static void test_r8_blocker2_write_failures_preserve_notes(void)
{
    sim_fs_set_available(true);
    sim_fs_set_write_fail(false);
    sim_fs_set_op_fault(SIM_FS_FAULT_NONE, NULL, 0, 0);
    sim_web_test_set_preverify_cap(0);
    orb_reset_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_media_write_barrier_end();

    static const sim_fs_fault_op_t kFaultOps[4] = {
        SIM_FS_FAULT_OPEN,
        SIM_FS_FAULT_SHORT_WRITE,
        SIM_FS_FAULT_CLOSE_FSYNC,
        SIM_FS_FAULT_RENAME,
    };

    size_t v1_len = 0, as72_len = 0;
    uint32_t v1_crc = 0, as72_crc = 0;
    uint8_t *v1_as = make_fake_orba_assets_ex(1u, 1u, true, 1024u, 0x11u, &v1_len, &v1_crc);
    /* ~74 KiB assets pack (4 x 18 KiB) */
    uint8_t *as72 = make_fake_orba_assets_ex(1u, 2u, true, 18u * 1024u, 0x44u, &as72_len, &as72_crc);
    char as72_sha[65];
    test_sha256_hex(as72, as72_len, as72_sha);

    CHECK(sim_web_start(0, false, NULL, NULL));
    uint16_t port = sim_web_get_port();
    char tok[32] = "", hdrs[256], resp[2048];
    sim_web_get_token(tok, sizeof(tok));

    /* B. Assets OTA when free >= payload + 4 KiB but < need (120 KiB >= 78 KiB, < 138 KiB):
     *    Inject PERSISTENT ALL-PATH OPEN, SHORT_WRITE, CLOSE_FSYNC, RENAME ->
     *    0 notes ever touched! */
    sim_ota_test_reset("v1.0.0-r8b2", v1_as, v1_len);
    CHECK(orb_media_wipe_all());
    CHECK(orb_meeting_notes_wipe_all());
    sim_fs_set_quota(0);
    create_tagged_note("20261206-b2a1.md", 40u * 1024u, 1765010001, 0xA1u);
    create_tagged_note("20261206-b2a2.md", 40u * 1024u, 1765010002, 0xA2u);
    size_t ncnt = 0, nbytes = 0;
    sim_fs_set_quota(200u * 1024u);
    for (int i = 0; i < 4; i++) {
        orb_ota_txn_handle_t h = ORB_OTA_TXN_HANDLE_INVALID;
        char err[96] = "", ver[32] = "", sha[65] = "";
        CHECK(orb_ota_stream_begin_ex(ORB_OTA_TARGET_ASSETS, as72_len, as72_sha, NULL,
                                      &h, err, sizeof(err)) == ORB_OTA_OK);
        CHECK(orb_ota_stream_write_ex(h, as72, as72_len, err, sizeof(err)) == ORB_OTA_OK);

        int skip = (kFaultOps[i] == SIM_FS_FAULT_SHORT_WRITE) ? 2 : 0;
        sim_fs_set_op_fault(kFaultOps[i], NULL, skip, -1); /* Persistent across ALL paths */
        CHECK(orb_ota_stream_end_ex(h, ver, sizeof(ver), sha, sizeof(sha),
                                    err, sizeof(err)) == ORB_OTA_ERR_IO);
        sim_fs_set_op_fault(SIM_FS_FAULT_NONE, NULL, 0, 0);

        CHECK(orb_meeting_notes_total_bytes(&ncnt, &nbytes) && ncnt == 2u && nbytes == 80u * 1024u);
        check_tagged_note("20261206-b2a1.md", 40u * 1024u, 1765010001, 0xA1u);
        check_tagged_note("20261206-b2a2.md", 40u * 1024u, 1765010002, 0xA2u);
    }

    /* Clean Assets OTA succeeds once faults cleared -> reclaims oldest note ONLY AFTER commit */
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: assets\r\nX-Orb-Sha256: %s\r\n",
             tok, as72_sha);
    int st = http_raw_request(port, "POST", "/api/ota", hdrs, as72, as72_len, resp, sizeof(resp));
    CHECK(st == 200 && orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));
    CHECK(orb_meeting_notes_total_bytes(&ncnt, &nbytes) && ncnt == 1u && nbytes == 40u * 1024u);
    check_tagged_note("20261206-b2a2.md", 40u * 1024u, 1765010002, 0xA2u); /* Newest kept! */
    CHECK(orb_ota_cancel_pending());

    /* D. Frame ORBM when free >= 60 KiB + 4 KiB but < need 92 KiB (quota = 200 KiB, free = 80 KiB):
     *    Inject PERSISTENT ALL-PATH OPEN, SHORT_WRITE, CLOSE_FSYNC, RENAME -> ALL 3 notes survive untouched! */
    sim_fs_set_quota(0);
    CHECK(orb_media_wipe_all());
    CHECK(orb_meeting_notes_wipe_all());
    create_tagged_note("20261206-b2m1.md", 40u * 1024u, 1765020001, 0xB1u);
    create_tagged_note("20261206-b2m2.md", 40u * 1024u, 1765020002, 0xB2u);
    create_tagged_note("20261206-b2m3.md", 40u * 1024u, 1765020003, 0xB3u);
    sim_fs_set_quota(200u * 1024u);

    size_t orbm60_len = 0;
    uint8_t *orbm60 = make_fake_orbm_bytes(60u * 1024u, 0x55u, &orbm60_len);
    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\n", tok);

    for (int i = 0; i < 4; i++) {
        int skip = (kFaultOps[i] == SIM_FS_FAULT_SHORT_WRITE) ? 2 : 0;
        sim_fs_set_op_fault(kFaultOps[i], NULL, skip, -1); /* Persistent across ALL paths */
        st = http_raw_request(port, "POST", "/api/media", hdrs, orbm60, orbm60_len, resp, sizeof(resp));
        sim_fs_set_op_fault(SIM_FS_FAULT_NONE, NULL, 0, 0);

        CHECK(st == 500);
        CHECK(!orb_platform_fs_exists(ORB_MEDIA_INCOMING_PATH));
        CHECK(orb_meeting_notes_total_bytes(&ncnt, &nbytes) && ncnt == 3u && nbytes == 120u * 1024u);
        check_tagged_note("20261206-b2m1.md", 40u * 1024u, 1765020001, 0xB1u);
        check_tagged_note("20261206-b2m2.md", 40u * 1024u, 1765020002, 0xB2u);
        check_tagged_note("20261206-b2m3.md", 40u * 1024u, 1765020003, 0xB3u);
    }

    /* Clean Frame ORBM upload under Tier 1 (free 80 KiB >= 64 KiB, < 92 KiB) succeeds ->
     * reclaims ONLY the oldest note AFTER commit to restore 32 KiB reserve margin! */
    st = http_raw_request(port, "POST", "/api/media", hdrs, orbm60, orbm60_len, resp, sizeof(resp));
    CHECK(st == 200 && orb_platform_fs_exists(ORB_MEDIA_CURRENT_PATH));
    CHECK(orb_meeting_notes_total_bytes(&ncnt, &nbytes) && ncnt == 2u && nbytes == 80u * 1024u);
    check_tagged_note("20261206-b2m2.md", 40u * 1024u, 1765020002, 0xB2u);
    check_tagged_note("20261206-b2m3.md", 40u * 1024u, 1765020003, 0xB3u);

    sim_fs_set_quota(0);
    CHECK(orb_media_wipe_all());
    CHECK(orb_meeting_notes_wipe_all());
    sim_web_stop();
    free(v1_as); free(as72); free(orbm60);

    s_passed++;
    printf("[PASS] test_r8_blocker2_write_failures_preserve_notes\n");
}

/* ---- R10 Blocker 1: No Tier 2 Pre-Delete; Persistent Fault Blocking Staging + Restore ---- */

static void test_r10_blocker1_persistent_fault_preserves_notes(void)
{
    sim_fs_set_available(true);
    sim_fs_set_write_fail(false);
    sim_fs_set_op_fault(SIM_FS_FAULT_NONE, NULL, 0, 0);
    sim_web_test_set_preverify_cap(0);
    orb_reset_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_media_write_barrier_end();

    static const sim_fs_fault_op_t kFaultOps[4] = {
        SIM_FS_FAULT_OPEN,
        SIM_FS_FAULT_SHORT_WRITE,
        SIM_FS_FAULT_CLOSE_FSYNC,
        SIM_FS_FAULT_RENAME,
    };

    size_t v1_len = 0, as48_len = 0, as72_len = 0;
    uint32_t v1_crc = 0, as48_crc = 0, as72_crc = 0;
    uint8_t *v1_as = make_fake_orba_assets_ex(1u, 1u, true, 1024u, 0x11u, &v1_len, &v1_crc);
    uint8_t *as48 = make_fake_orba_assets_ex(1u, 2u, true, 12u * 1024u, 0x33u, &as48_len, &as48_crc);
    uint8_t *as72 = make_fake_orba_assets_ex(1u, 2u, true, 18u * 1024u, 0x44u, &as72_len, &as72_crc);
    char as48_sha[65], as72_sha[65];
    test_sha256_hex(as48, as48_len, as48_sha);
    test_sha256_hex(as72, as72_len, as72_sha);

    CHECK(sim_web_start(0, false, NULL, NULL));
    uint16_t port = sim_web_get_port();
    char tok[32] = "", hdrs[256], resp[2048];
    sim_web_get_token(tok, sizeof(tok));

    /* 1. Reviewer probe (Assets OTA): 2 x 40 KiB = 80 KiB notes, quota = 128 KiB ->
     *    free = 48 KiB < ~49.4 KiB + 4 KiB. Block BOTH staging write AND note writeback
     *    (persistent all-path fault + global write_fail). Pre-fix Tier 2 deleted 1 note
     *    and lost the snapshot on writeback failure (2->1, 80->40 KiB).
     *    Post-fix: returns ORB_OTA_ERR_SPACE / HTTP 507 immediately; 2 notes / 80 KiB intact! */
    sim_ota_test_reset("v1.0.0-r10b1", v1_as, v1_len);
    CHECK(orb_media_wipe_all());
    CHECK(orb_meeting_notes_wipe_all());
    sim_fs_set_quota(0);
    create_tagged_note("20261206-r10a1.md", 40u * 1024u, 1765030001, 0xC1u);
    create_tagged_note("20261206-r10a2.md", 40u * 1024u, 1765030002, 0xC2u);
    sim_fs_set_quota(128u * 1024u);

    size_t ncnt = 0, nbytes = 0;
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\nX-Orb-Target: assets\r\nX-Orb-Sha256: %s\r\n",
             tok, as48_sha);
    for (int i = 0; i < 4; i++) {
        orb_ota_txn_handle_t h = ORB_OTA_TXN_HANDLE_INVALID;
        char err[96] = "";
        sim_fs_set_op_fault(kFaultOps[i], NULL, 0, -1); /* Blocks BOTH staging AND note writeback */
        CHECK(orb_ota_stream_begin_ex(ORB_OTA_TARGET_ASSETS, as48_len, as48_sha, NULL,
                                      &h, err, sizeof(err)) == ORB_OTA_ERR_SPACE);
        int st = http_raw_request(port, "POST", "/api/ota", hdrs, as48, as48_len, resp, sizeof(resp));
        sim_fs_set_op_fault(SIM_FS_FAULT_NONE, NULL, 0, 0);

        CHECK(st == 507 && strstr(resp, "insufficient_space") != NULL);
        CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_NONE);
        CHECK(!orb_platform_fs_exists("/media/.ota_assets.tmp"));
        CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));
        CHECK(orb_meeting_notes_total_bytes(&ncnt, &nbytes) && ncnt == 2u && nbytes == 80u * 1024u);
        check_tagged_note("20261206-r10a1.md", 40u * 1024u, 1765030001, 0xC1u);
        check_tagged_note("20261206-r10a2.md", 40u * 1024u, 1765030002, 0xC2u);
    }

    /* 2. Global sim_fs_set_write_fail(true) + mid-stream free-space shrinkage below write_min:
     *    stream_end MUST return ORB_OTA_ERR_SPACE with 2 notes / 80 KiB untouched! */
    sim_fs_set_quota(200u * 1024u);
    {
        orb_ota_txn_handle_t h = ORB_OTA_TXN_HANDLE_INVALID;
        char err[96] = "", ver[32] = "", sha[65] = "";
        CHECK(orb_ota_stream_begin_ex(ORB_OTA_TARGET_ASSETS, as72_len, as72_sha, NULL,
                                      &h, err, sizeof(err)) == ORB_OTA_OK);
        CHECK(orb_ota_stream_write_ex(h, as72, as72_len, err, sizeof(err)) == ORB_OTA_OK);

        sim_fs_set_quota(128u * 1024u);
        sim_fs_set_write_fail(true);
        CHECK(orb_ota_stream_end_ex(h, ver, sizeof(ver), sha, sizeof(sha),
                                    err, sizeof(err)) == ORB_OTA_ERR_SPACE);
        sim_fs_set_write_fail(false);
        CHECK(orb_ota_get_owner() == ORB_OTA_OWNER_NONE);
        CHECK(orb_meeting_notes_total_bytes(&ncnt, &nbytes) && ncnt == 2u && nbytes == 80u * 1024u);
        check_tagged_note("20261206-r10a1.md", 40u * 1024u, 1765030001, 0xC1u);
        check_tagged_note("20261206-r10a2.md", 40u * 1024u, 1765030002, 0xC2u);
    }

    /* 3. Reviewer probe (Frame ORBM): 3 x 40 KiB = 120 KiB notes, quota = 160 KiB ->
     *    free = 40 KiB < 60 KiB + 4 KiB. Block BOTH incoming.orbm AND note writeback.
     *    MUST return HTTP 507 immediately; all 3 notes / 120 KiB intact! */
    sim_fs_set_quota(0);
    CHECK(orb_media_wipe_all());
    CHECK(orb_meeting_notes_wipe_all());
    create_tagged_note("20261206-r10m1.md", 40u * 1024u, 1765040001, 0xD1u);
    create_tagged_note("20261206-r10m2.md", 40u * 1024u, 1765040002, 0xD2u);
    create_tagged_note("20261206-r10m3.md", 40u * 1024u, 1765040003, 0xD3u);
    sim_fs_set_quota(160u * 1024u);

    size_t orbm60_len = 0;
    uint8_t *orbm60 = make_fake_orbm_bytes(60u * 1024u, 0x66u, &orbm60_len);
    sim_web_get_token(tok, sizeof(tok));
    snprintf(hdrs, sizeof(hdrs), "X-Orb-Token: %s\r\n", tok);

    for (int i = 0; i < 4; i++) {
        sim_fs_set_op_fault(kFaultOps[i], NULL, 0, -1);
        int st = http_raw_request(port, "POST", "/api/media", hdrs, orbm60, orbm60_len, resp, sizeof(resp));
        sim_fs_set_op_fault(SIM_FS_FAULT_NONE, NULL, 0, 0);

        CHECK(st == 507 && strstr(resp, "insufficient_space") != NULL);
        CHECK(!orb_platform_fs_exists(ORB_MEDIA_INCOMING_PATH));
        CHECK(orb_meeting_notes_total_bytes(&ncnt, &nbytes) && ncnt == 3u && nbytes == 120u * 1024u);
        check_tagged_note("20261206-r10m1.md", 40u * 1024u, 1765040001, 0xD1u);
        check_tagged_note("20261206-r10m2.md", 40u * 1024u, 1765040002, 0xD2u);
        check_tagged_note("20261206-r10m3.md", 40u * 1024u, 1765040003, 0xD3u);
    }

    sim_fs_set_write_fail(true);
    int st = http_raw_request(port, "POST", "/api/media", hdrs, orbm60, orbm60_len, resp, sizeof(resp));
    sim_fs_set_write_fail(false);
    CHECK(st == 507 && strstr(resp, "insufficient_space") != NULL);
    CHECK(orb_meeting_notes_total_bytes(&ncnt, &nbytes) && ncnt == 3u && nbytes == 120u * 1024u);

    sim_fs_set_quota(0);
    CHECK(orb_media_wipe_all());
    CHECK(orb_meeting_notes_wipe_all());
    sim_web_stop();
    free(v1_as); free(as72); free(orbm60);

    s_passed++;
    printf("[PASS] test_r10_blocker1_persistent_fault_preserves_notes\n");
}

/* ---- R8 Important 1: Idempotent API Key Clear & No-Key Factory Reset ---- */

static void test_r8_important1_factory_reset_without_key_idempotent(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    sim_fs_set_write_fail(false);
    sim_fs_set_op_fault(SIM_FS_FAULT_NONE, NULL, 0, 0);
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    orb_reset_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_media_write_barrier_end();

    /* 1. Set API Key, erase it once, verify idempotent second erase & kv_erase */
    CHECK(orb_net_set_api_key("sk-r8-idempotent-test-1234"));
    CHECK(orb_net_has_api_key());
    CHECK(orb_net_clear_api_key());
    CHECK(!orb_net_has_api_key());

    /* Second clear when key is already NOT_FOUND MUST return true */
    CHECK(orb_net_clear_api_key());
    CHECK(orb_platform_kv_erase("moss_api_key"));
    CHECK(orb_platform_kv_erase_ex("moss_api_key") == ORB_KV_NOT_FOUND);

    /* 2. Factory reset AFTER Key was already erased MUST succeed cleanly! */
    orb_factory_reset_result_t res;
    CHECK(orb_settings_execute_factory_reset(&res));
    CHECK(res.ok && res.api_key_ok && res.wifi_ok && res.media_ok &&
          res.notes_ok && res.ota_ok && res.kv_ok && res.failed_mask == 0);
    orb_media_write_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_reset_barrier_end();

    /* 3. Second back-to-back factory reset with ALL KV keys already absent MUST also succeed! */
    CHECK(orb_settings_execute_factory_reset(&res));
    CHECK(res.ok && res.failed_mask == 0);
    orb_media_write_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_reset_barrier_end();

    /* 4. Real KV WRITE_IO error on "moss_api_key" MUST make orb_net_clear_api_key() & reset fail! */
    CHECK(orb_net_set_api_key("sk-r8-iofail-test-5678"));
    sim_kv_test_set_fault(SIM_KV_FAULT_WRITE_IO, "moss_api_key", 0, -1);
    CHECK(!orb_net_clear_api_key());
    CHECK(orb_net_has_api_key()); /* Status must NOT falsely flip to cleared on I/O error */
    CHECK(!orb_settings_execute_factory_reset(&res));
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    CHECK(!res.ok && !res.api_key_ok && (res.failed_mask & (1u << 0)) != 0);

    /* 5. Real KV READ_IO error on "moss_api_key" during readback MUST also fail clear & reset! */
    sim_kv_test_set_fault(SIM_KV_FAULT_READ_IO, "moss_api_key", 0, -1);
    CHECK(!orb_net_clear_api_key());
    CHECK(!orb_settings_execute_factory_reset(&res));
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    CHECK(!res.ok && !res.api_key_ok && (res.failed_mask & (1u << 0)) != 0);

    /* 6. Typed KV semantics in simulator match ESP-IDF NVS (wrong type -> NOT_FOUND) */
    CHECK(orb_platform_kv_set_i32_ex("r8_typed_k", 42) == ORB_KV_OK);
    char sbuf[16];
    uint8_t bbuf[8];
    size_t bsz = sizeof(bbuf);
    CHECK(orb_platform_kv_get_str_ex("r8_typed_k", sbuf, sizeof(sbuf)) == ORB_KV_NOT_FOUND);
    CHECK(orb_platform_kv_get_blob_ex("r8_typed_k", bbuf, &bsz) == ORB_KV_NOT_FOUND);
    int32_t iv = 0;
    CHECK(orb_platform_kv_get_i32_ex("r8_typed_k", &iv) == ORB_KV_OK && iv == 42);
    CHECK(orb_platform_kv_erase("r8_typed_k"));

    /* Final clean factory reset after clearing faults */
    CHECK(orb_settings_execute_factory_reset(&res));
    CHECK(res.ok && res.failed_mask == 0);
    orb_media_write_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_reset_barrier_end();

    s_passed++;
    printf("[PASS] test_r8_important1_factory_reset_without_key_idempotent\n");
}

/* ---- R8 Important 2: 3-State Old Assets Inspection, Mandatory Combo Backup & NVS-Erase Boot ---- */

static void test_r8_important2_assets_inspect_err_mandatory_backup_and_nvs_erase(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    sim_fs_set_write_fail(false);
    sim_fs_set_op_fault(SIM_FS_FAULT_NONE, NULL, 0, 0);
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    sim_kv_test_set_nvs_erased_on_boot(false);
    sim_ota_test_set_assets_inspect_fault(0);
    sim_ota_test_set_otadata_write_fail(false);
    orb_reset_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_media_write_barrier_end();

    size_t as_v1_len = 0, as_v2_len = 0;
    uint32_t as_v1_crc = 0, as_v2_crc = 0;
    uint8_t *as_v1 = make_fake_orba_assets_ex(1u, 1u, true, 1024u, 0x21u, &as_v1_len, &as_v1_crc);
    uint8_t *as_v2 = make_fake_orba_assets_ex(1u, 2u, true, 1024u, 0x32u, &as_v2_len, &as_v2_crc);
    size_t app_len = 4096u;
    uint8_t *app_v2 = make_fake_esp32s3_app("v2.9.0-r8i2", app_len, 0x7Au);
    char app_sha[65], as_v2_sha[65];
    test_sha256_hex(app_v2, app_len, app_sha);
    test_sha256_hex(as_v2, as_v2_len, as_v2_sha);

    mock_cloud_t mc;
    memset(&mc, 0, sizeof(mc));
    mc.app_bin = app_v2; mc.app_len = app_len;
    mc.assets_bin = as_v1; mc.assets_len = as_v1_len;
    mc.assets_v2_bin = as_v2; mc.assets_v2_len = as_v2_len;
    mock_cloud_start(&mc);
    snprintf(mc.manifest_v2_json, sizeof(mc.manifest_v2_json),
             "{\"schema_version\":1,\"ota_protocol_version\":2,\"version\":\"v2.9.0-r8i2\","
             "\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"format_version\":1,\"resource_version\":2,"
             "\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, as_v2_len, as_v2_sha, (unsigned)as_v2_crc);

    char murl[256], err[96];
    snprintf(murl, sizeof(murl), "http://127.0.0.1:%u/manifest_v2.json", (unsigned)mc.port);

    orb_ota_self_test_t all_ok = {
        .display_ok = true, .ui_ok = true, .fonts_ok = true,
        .net_init_ok = true, .tasks_alive = true, .min_internal_free_bytes = 0
    };
    orb_ota_status_t ost;
    uint32_t fmt = 0, res = 0, crc = 0;

    /* 1. Old assets inspection failure (ASSETS_INSPECT_ERR_CHECK) at combined OTA initiation ->
     *    MUST reject combined OTA cleanly, leaving v1 assets untouched and no stage file! */
    sim_ota_test_reset("v1.0.0-r8i2", as_v1, as_v1_len);
    sim_ota_test_set_assets_inspect_fault(1);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    sim_ota_test_set_assets_inspect_fault(0);
    CHECK(ost.state == ORB_OTA_STATE_ERROR && !orb_ota_can_reboot());
    CHECK(strstr(ost.error, "检查当前字库分区失败") != NULL);
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH));
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);

    /* 2. Confirmed INVALID old assets on normally running slot ->
     *    - Combined OTA MUST be rejected (cannot create mandatory rollback backup).
     *    - Standalone same-slot assets OTA STILL succeeds to repair blank/invalid assets! */
    sim_ota_test_reset("v1.0.0-r8i2", NULL, 0);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_ERROR && !orb_ota_can_reboot());
    CHECK(strstr(ost.error, "回滚备份") != NULL);

    orb_ota_txn_handle_t sh = ORB_OTA_TXN_HANDLE_INVALID;
    char sver[32] = "", ssha[65] = "";
    CHECK(orb_ota_stream_begin_ex(ORB_OTA_TARGET_ASSETS, as_v2_len, as_v2_sha, NULL,
                                  &sh, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_write_ex(sh, as_v2, as_v2_len, err, sizeof(err)) == ORB_OTA_OK);
    CHECK(orb_ota_stream_end_ex(sh, sver, sizeof(sver), ssha, sizeof(ssha),
                                err, sizeof(err)) == ORB_OTA_OK);
    CHECK(sim_ota_test_commit_without_reboot());
    sim_ota_test_simulate_boot();
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 2u && crc == as_v2_crc);

    /* 3. Old assets inspection failure (ERR_CHECK) at boot apply BEFORE Flash erase ->
     *    MUST NOT skip backup or erase Flash; self-test MUST fail & roll back to ota_0 with v1 intact! */
    sim_ota_test_reset("v1.0.0-r8i2", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());

    sim_ota_test_set_assets_inspect_fault(1);
    sim_ota_test_simulate_boot();
    sim_ota_test_set_assets_inspect_fault(0);

    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);
    CHECK(!orb_ota_run_boot_self_test(&all_ok)); /* Triggers rollback to ota_0! */
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0 && strcmp(ost.running_version, "v1.0.0-r8i2") == 0);
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);

    /* 4. Rollback-capable combined OTA (REQUIRE_BAK): old assets become INVALID before boot apply ->
     *    MUST refuse to erase without backup and fail self-test to trigger rollback! */
    sim_ota_test_reset("v1.0.0-r8i2", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());
    sim_ota_test_corrupt_assets_partition();

    sim_ota_test_simulate_boot();
    CHECK(!sim_ota_test_inspect_assets_partition(&fmt, &res, &crc)); /* NOT overwritten with v2! */
    CHECK(!orb_ota_run_boot_self_test(&all_ok));
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0);

    /* 5a. NVS full-erase during PENDING_VERIFY boot (lost ota_txn):
     *     MUST mount with allow_format=false, NOT flash staged v2 assets, and fail self-test -> rollback! */
    sim_ota_test_reset("v1.0.0-r8i2", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());

    sim_kv_test_set_nvs_erased_on_boot(true);
    sim_ota_test_simulate_boot();
    CHECK(!sim_fs_get_last_allow_format());
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);
    /* Self-test fails and triggers rollback reboot to ota_0 */
    sim_kv_test_set_nvs_erased_on_boot(false);
    CHECK(!orb_ota_run_boot_self_test(&all_ok));
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0 && strcmp(ost.running_version, "v1.0.0-r8i2") == 0);
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);

    /* 5b. Double-fault: mid-flash power cut leaves torn Flash + backup file, THEN NVS full-erase
     *     occurs on rolled-back ota_0 boot -> conservative path restores CRC32-validated backup! */
    sim_ota_test_reset("v1.0.0-r8i2", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());
    sim_ota_test_set_fault(SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_FLASH);
    sim_ota_test_simulate_boot(); /* ota_1 creates backup then power-cuts mid-flash */
    CHECK(!sim_ota_test_inspect_assets_partition(&fmt, &res, &crc));
    CHECK(orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));

    /* Wipe NVS before rolled-back ota_0 boots */
    sim_kv_test_set_nvs_erased_on_boot(true);
    sim_ota_test_simulate_boot(); /* Rolls back to ota_0 with nvs_erased == true */
    CHECK(!sim_fs_get_last_allow_format());
    sim_kv_test_set_nvs_erased_on_boot(false);

    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0 && strcmp(ost.running_version, "v1.0.0-r8i2") == 0);
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));

    mock_cloud_stop(&mc);
    free(as_v1); free(as_v2); free(app_v2);

    s_passed++;
    printf("[PASS] test_r8_important2_assets_inspect_err_mandatory_backup_and_nvs_erase\n");
}

/* ---- R10 Blocker 2: NVS Erase + /media Unavailable -> Next Boot Must Not Delete Backup ---- */

static void test_r10_blocker2_nvs_erase_next_boot_recovers_backup(void)
{
    sim_fs_set_available(true);
    sim_fs_set_quota(0);
    sim_fs_set_write_fail(false);
    sim_fs_set_op_fault(SIM_FS_FAULT_NONE, NULL, 0, 0);
    sim_kv_test_set_fault(SIM_KV_FAULT_NONE, NULL, 0, 0);
    sim_kv_test_set_nvs_erased_on_boot(false);
    sim_ota_test_set_assets_inspect_fault(0);
    sim_ota_test_set_otadata_write_fail(false);
    orb_reset_barrier_end();
    orb_meeting_persist_barrier_end();
    orb_media_write_barrier_end();

    size_t as_v1_len = 0, as_v2_len = 0;
    uint32_t as_v1_crc = 0, as_v2_crc = 0;
    uint8_t *as_v1 = make_fake_orba_assets_ex(1u, 1u, true, 1024u, 0x29u, &as_v1_len, &as_v1_crc);
    uint8_t *as_v2 = make_fake_orba_assets_ex(1u, 2u, true, 1024u, 0x3Au, &as_v2_len, &as_v2_crc);
    size_t app_len = 4096u;
    uint8_t *app_v2 = make_fake_esp32s3_app("v2.10.0-r10b2", app_len, 0x8Bu);
    char app_sha[65], as_v2_sha[65];
    test_sha256_hex(app_v2, app_len, app_sha);
    test_sha256_hex(as_v2, as_v2_len, as_v2_sha);

    mock_cloud_t mc;
    memset(&mc, 0, sizeof(mc));
    mc.app_bin = app_v2; mc.app_len = app_len;
    mc.assets_bin = as_v1; mc.assets_len = as_v1_len;
    mc.assets_v2_bin = as_v2; mc.assets_v2_len = as_v2_len;
    mock_cloud_start(&mc);
    snprintf(mc.manifest_v2_json, sizeof(mc.manifest_v2_json),
             "{\"schema_version\":1,\"ota_protocol_version\":2,\"version\":\"v2.10.0-r10b2\","
             "\"min_assets_version\":2,"
             "\"app\":{\"url\":\"http://127.0.0.1:%u/orb_badge.bin\",\"size\":%zu,\"sha256\":\"%s\"},"
             "\"assets\":{\"format_version\":1,\"resource_version\":2,"
             "\"url\":\"http://127.0.0.1:%u/assets_v2.bin\",\"size\":%zu,\"sha256\":\"%s\",\"crc32\":\"0x%08x\"}}",
             (unsigned)mc.port, app_len, app_sha,
             (unsigned)mc.port, as_v2_len, as_v2_sha, (unsigned)as_v2_crc);

    char murl[256], err[96];
    snprintf(murl, sizeof(murl), "http://127.0.0.1:%u/manifest_v2.json", (unsigned)mc.port);

    orb_ota_status_t ost;
    uint32_t fmt = 0, res = 0, crc = 0;

    /* 1. Start on ota_0 (v1), complete combo OTA (v2) to READY_REBOOT, commit reboot */
    sim_ota_test_reset("v1.0.0-r10b2", as_v1, as_v1_len);
    CHECK(orb_ota_start_online_update(murl, err, sizeof(err)) == ORB_OTA_OK);
    wait_ota_terminal_state(&ost);
    CHECK(ost.state == ORB_OTA_STATE_READY_REBOOT);
    CHECK(sim_ota_test_commit_without_reboot());

    /* 2. Boot 1 (ota_1 PENDING_VERIFY): mid-flash power cut leaves torn assets + backup */
    sim_ota_test_set_fault(SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_FLASH);
    sim_ota_test_simulate_boot();
    CHECK(!sim_ota_test_inspect_assets_partition(&fmt, &res, &crc));
    CHECK(orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));

    /* 3. Boot 2 (rolls back to ota_0 VALID): NVS rebuilt (ota_txn wiped!) AND /media unavailable */
    sim_kv_test_set_nvs_erased_on_boot(true);
    sim_fs_set_available(false);
    sim_ota_test_simulate_boot();
    CHECK(!sim_fs_get_last_allow_format());
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0 && strcmp(ost.running_version, "v1.0.0-r10b2") == 0);
    CHECK(!sim_ota_test_inspect_assets_partition(&fmt, &res, &crc));

    /* Clear one-boot NVS-erased flag (subsequent normal boots have nvs_erased=false & no ota_txn) */
    sim_kv_test_set_nvs_erased_on_boot(false);

    /* 4a. Boot 3a (/media STILL unavailable): MUST NOT allow auto-format while assets are invalid! */
    sim_ota_test_simulate_boot();
    CHECK(!sim_fs_get_last_allow_format());

    /* 4b. Boot 3b (/media recovers, assets inspection returns ERR_CHECK):
     *     MUST preserve backup (NEVER delete when validity cannot be confirmed)! */
    sim_fs_set_available(true);
    CHECK(orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));
    sim_ota_test_set_assets_inspect_fault(1);
    sim_ota_test_simulate_boot();
    sim_ota_test_set_assets_inspect_fault(0);
    CHECK(!sim_fs_get_last_allow_format());
    CHECK(orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));

    /* 4c. Boot 3c (/media available, assets INVALID, restore fails mid-flash):
     *     MUST preserve backup for next boot retry! */
    sim_ota_test_set_fault(SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_RESTORE);
    sim_ota_test_simulate_boot();
    CHECK(!sim_fs_get_last_allow_format());
    CHECK(!sim_ota_test_inspect_assets_partition(&fmt, &res, &crc));
    CHECK(orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));

    /* 4d. Boot 3d (Exact reviewer repro: /media recovered, nvs_erased=false, no ota_txn):
     *     MUST restore valid v1 assets from backup, and ONLY THEN remove backup! */
    sim_ota_test_simulate_boot();
    CHECK(!sim_fs_get_last_allow_format());
    orb_ota_get_status(&ost);
    CHECK(strcmp(ost.running_slot, "ota_0") == 0 && strcmp(ost.running_version, "v1.0.0-r10b2") == 0);
    CHECK(sim_ota_test_inspect_assets_partition(&fmt, &res, &crc) && res == 1u && crc == as_v1_crc);
    CHECK(!orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH));

    /* 4e. Boot 4 (Normal healthy boot: valid assets, no txn, !nvs_erased, !pending_verify):
     *     Blank-board auto-format policy remains permitted. */
    sim_ota_test_simulate_boot();
    CHECK(sim_fs_get_last_allow_format());

    mock_cloud_stop(&mc);
    free(as_v1); free(as_v2); free(app_v2);

    s_passed++;
    printf("[PASS] test_r10_blocker2_nvs_erase_next_boot_recovers_backup\n");
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    char tmpdir[] = "/tmp/orb_ota_setup_test_XXXXXX";
    CHECK(mkdtemp(tmpdir) != NULL);

    /* Isolate from host ~/.config/orb-badge/secrets.env and MOSS_API_KEY BEFORE orb_net_init() */
    setenv("ORB_DISABLE_HOST_SECRETS", "1", 1);
    setenv("HOME", tmpdir, 1);
    char no_secrets[256];
    snprintf(no_secrets, sizeof(no_secrets), "%s/nonexistent_secrets.env", tmpdir);
    setenv("ORB_SECRETS_PATH", no_secrets, 1);
    unsetenv("MOSS_API_KEY");

    sim_platform_init(true);
    orb_platform_fs_sim_set_root(tmpdir);
    CHECK(orb_platform_fs_init());
    CHECK(orb_net_init() == ORB_NET_OK);
    orb_ota_init();

    test_key_masking();
    test_notes_retention_and_reclaim();
    test_setup_and_ota_http_e2e();
    test_blocker3_combined_ota_atomicity_and_rollback();
    test_blocker4_no_inplace_assets_overwrite();
    test_blocker5_boot_selftest_rollback();
    test_blocker6_factory_reset_barrier_and_cleanup();
    test_important_web_hardening_media_tokens_and_html();
    test_settings_power_and_erase();

    test_r5_blocker1_ota_unified_ownership();
    test_r5_blocker2_boot_apply_persistence_and_mount();
    test_r5_blocker3_ota_protocol_version_gate();
    test_r5_important1_long_https_redirect();
    test_r5_important2_real_fonts_resource_v2_tooling();
    test_r5_important3_large_upload_and_assets_reclaim_safety();
    test_r5_important4_factory_reset_freezes_web_and_ota();
    test_r5_important5_kv_io_error_vs_not_found();
    test_r8_blocker1_cancel_otadata_two_sector_and_powercut();
    test_r8_blocker2_write_failures_preserve_notes();
    test_r10_blocker1_persistent_fault_preserves_notes();
    test_r8_important1_factory_reset_without_key_idempotent();
    test_r8_important2_assets_inspect_err_mandatory_backup_and_nvs_erase();
    test_r10_blocker2_nvs_erase_next_boot_recovers_backup();

    orb_net_deinit();
    sim_platform_shutdown();
    printf("All %d orb_ota_setup unit & regression tests passed!\n", s_passed);
    return 0;
}
