#include "orb_platform_ota.h"
#include "orb_platform.h"
#include "orb_platform_fs.h"
#include "orb_platform_net.h"
#include "fonts/orb_fonts.h"
#include "media/orb_media.h"
#include "sys/orb_notes_policy.h"
#include "sys/orb_ota_ext.h"

#include "cJSON.h"
#include <curl/curl.h>

#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef ORB_APP_VERSION
#define ORB_APP_VERSION "dev-sim"
#endif

/* NVS/KV keys (matching firmware/components/orb_ota/orb_ota.c verbatim) */
#define SIM_OTA_KV_MANIFEST    "ota_manifest"
#define SIM_OTA_KV_TXN_STATE   "ota_txn_st"
#define SIM_OTA_KV_TXN_SLOT    "ota_txn_slot"
#define SIM_OTA_KV_TXN_PREV    "ota_txn_prev"
#define SIM_OTA_KV_TXN_APP_SHA "ota_txn_asha"
#define SIM_OTA_KV_TXN_APP_SZ  "ota_txn_asz"
#define SIM_OTA_KV_TXN_AS_SHA  "ota_txn_fsha"
#define SIM_OTA_KV_TXN_AS_VER  "ota_txn_fver"
#define SIM_OTA_KV_TXN_AS_CRC  "ota_txn_fcrc"
#define SIM_OTA_KV_TXN_HAS_AS  "ota_txn_hasf"
#define SIM_OTA_KV_TXN_BAK_SHA "ota_txn_bsha"
#define SIM_OTA_KV_TXN_BAK_SZ  "ota_txn_bsz"
#define SIM_OTA_KV_TXN_BAK_VER "ota_txn_bver"
#define SIM_OTA_KV_LEGACY_PEND "ota_as_pend"
#define SIM_OTA_KV_LEGACY_SHA  "ota_as_sha"
#define SIM_OTA_KV_LEGACY_VER  "ota_as_ver"

typedef enum {
    SIM_TXN_NONE            = 0,
    SIM_TXN_COMMITTED       = 1,
    SIM_TXN_APPLYING        = 2,
    SIM_TXN_APPLIED_PEND_OK = 3,
} sim_txn_state_t;

typedef enum {
    SIM_SLOT_EMPTY          = 0,
    SIM_SLOT_VALID          = 1,
    SIM_SLOT_NEW            = 2,
    SIM_SLOT_PENDING_VERIFY = 3,
    SIM_SLOT_ABORTED        = 4,
} sim_slot_state_t;

#define SIM_OTA_ESP_MAGIC       0xE9u
#define SIM_OTA_ESP32S3_CHIP    0x0009u
#define SIM_OTA_APP_DESC_MAGIC  0xABCD5432u
#define SIM_OTA_EXPECTED_PROJ   "orb_badge"
#define SIM_OTA_ORBA_MAGIC      0x4142524Fu
#define SIM_OTA_APP_HDR_MIN     288u /* 24 + 8 + 256 */
#define SIM_OTA_MAX_APP_SIZE    (3584u * 1024u) /* 3.5 MiB */
#define SIM_OTA_MAX_ASSETS_SZ   (2048u * 1024u) /* 2.0 MiB */
#define SIM_OTA_STAGE_TMP       "/media/.ota_assets.tmp"
#define SIM_OTA_BACKUP_TMP      "/media/.ota_assets_bak.tmp"
#define SIM_OTA_STAGE_MARGIN    (64u * 1024u)
#define SIM_OTA_COMBO_MARGIN    (96u * 1024u)

/* ============================================================================
 * Portable FIPS 180-4 SHA-256 (zero OS crypto dependencies)
 * ============================================================================ */

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} sha256_ctx_t;

static const uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); }

static void sha256_transform(sha256_ctx_t *ctx, const uint8_t data[64])
{
    uint32_t m[64];
    for (int i = 0; i < 16; i++) {
        m[i] = ((uint32_t)data[i * 4] << 24) | ((uint32_t)data[i * 4 + 1] << 16) |
               ((uint32_t)data[i * 4 + 2] << 8) | (uint32_t)data[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(m[i - 15], 7) ^ rotr32(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = rotr32(m[i - 2], 17) ^ rotr32(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + kSha256K[i] + m[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }

    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(sha256_ctx_t *ctx)
{
    ctx->datalen = 0;
    ctx->bitlen  = 0;
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
}

static void sha256_update(sha256_ctx_t *ctx, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64) {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512;
            ctx->datalen = 0;
        }
    }
}

static void sha256_final(sha256_ctx_t *ctx, uint8_t hash[32])
{
    size_t i = ctx->datalen;
    ctx->data[i++] = 0x80u;
    if (i > 56) {
        while (i < 64) ctx->data[i++] = 0x00u;
        sha256_transform(ctx, ctx->data);
        i = 0;
    }
    while (i < 56) ctx->data[i++] = 0x00u;

    ctx->bitlen += (uint64_t)ctx->datalen * 8ULL;
    for (int j = 0; j < 8; j++) {
        ctx->data[63 - j] = (uint8_t)((ctx->bitlen >> (j * 8)) & 0xFFu);
    }
    sha256_transform(ctx, ctx->data);

    for (int j = 0; j < 8; j++) {
        hash[j * 4 + 0] = (uint8_t)((ctx->state[j] >> 24) & 0xFFu);
        hash[j * 4 + 1] = (uint8_t)((ctx->state[j] >> 16) & 0xFFu);
        hash[j * 4 + 2] = (uint8_t)((ctx->state[j] >> 8) & 0xFFu);
        hash[j * 4 + 3] = (uint8_t)(ctx->state[j] & 0xFFu);
    }
}

/* ============================================================================
 * Simulated Dual App Slots + Simulated Assets Flash Partition
 * ============================================================================ */

typedef struct {
    const char      *label;
    sim_slot_state_t state;
    char             version[32];
    char             sha256[65];
    size_t           size;
} sim_app_slot_t;

typedef struct {
    bool     active;
    bool     has_assets;
    char     assets_sha256[65];
    uint32_t assets_res_ver;
    uint32_t assets_crc32;
    uint8_t  pct_base;
    uint8_t  pct_span;
} sim_combo_ctx_t;

typedef struct {
    bool             active;
    bool             defer_commit;
    orb_ota_target_t target;
    size_t           expected_size;
    size_t           received;
    char             expected_sha256[65];
    char             expected_version[32];
    uint32_t         expected_assets_res_ver;
    uint32_t         min_assets_res_ver;
    uint32_t         expected_assets_crc32;
    uint64_t         required_media_bytes;
    sha256_ctx_t     sha;
    uint8_t          hdr[320];
    size_t           hdr_len;
    bool             hdr_checked;
    char             parsed_version[32];
    int              update_slot_idx;
    bool             verify_buf_mode;
    orb_fs_file_t   *stage_fp;
    uint8_t         *verify_buf;
    size_t           verify_cap;
    uint8_t          last_pct;
} sim_ota_stream_t;

static pthread_mutex_t       s_mu = PTHREAD_MUTEX_INITIALIZER;
static bool                  s_inited = false;
static orb_ota_status_t      s_status;
static orb_ota_manifest_t    s_last_manifest;
static bool                  s_has_last_manifest = false;
static orb_ota_progress_cb_t s_prog_cb = NULL;
static void                 *s_prog_ud = NULL;
static atomic_uint           s_reboot_count = 0;
static void                (*s_reboot_cb)(const char *new_version, void *ud) = NULL;
static void                 *s_reboot_ud = NULL;
static bool                  s_online_running = false;
static bool                  s_boot_assets_apply_failed = false;

static sim_app_slot_t        s_slots[2] = {
    { .label = "ota_0", .state = SIM_SLOT_VALID, .version = ORB_APP_VERSION },
    { .label = "ota_1", .state = SIM_SLOT_EMPTY, .version = "" },
};
static int                   s_running_slot = 0;
static int                   s_boot_slot    = 0;

/* Simulated 2 MiB assets flash partition (allocated on demand when populated) */
static uint8_t              *s_sim_assets_part = NULL;
static size_t                s_sim_assets_len  = 0;
static bool                  s_sim_assets_populated = false;

static sim_ota_fault_t       s_fault = SIM_OTA_FAULT_NONE;
static sim_combo_ctx_t       s_combo;
static sim_ota_stream_t      s_st;

/* ---- Low-Level Helpers ---- */

static inline uint16_t rd_u16_le(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd_u32_le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void set_err(char *buf, size_t sz, const char *msg)
{
    if (buf && sz > 0) snprintf(buf, sz, "%s", msg ? msg : "OTA error");
}

static void sha256_hex(const uint8_t d[32], char out[65])
{
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2]     = kHex[(d[i] >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[d[i] & 0x0F];
    }
    out[64] = '\0';
}

static bool normalize_hex64_required(const char *in, char out[65])
{
    if (!in || strlen(in) != 64) {
        if (out) out[0] = '\0';
        return false;
    }
    for (size_t i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char)in[i])) {
            out[0] = '\0';
            return false;
        }
        out[i] = (char)tolower((unsigned char)in[i]);
    }
    out[64] = '\0';
    return true;
}

static bool parse_hex_u32(const char *s, uint32_t *out)
{
    if (!s || !s[0] || !out) return false;
    const char *p = s;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    if (!p[0]) return false;
    char *end = NULL;
    unsigned long v = strtoul(p, &end, 16);
    if (!end || *end != '\0') return false;
    *out = (uint32_t)v;
    return true;
}

static bool kv_erase_i32_checked(const char *key)
{
    int32_t v = 0;
    if (!orb_platform_kv_get_i32(key, &v)) {
        (void)orb_platform_kv_erase(key);
        return !orb_platform_kv_get_i32(key, &v);
    }
    bool ok = orb_platform_kv_erase(key);
    return ok && !orb_platform_kv_get_i32(key, &v);
}

static bool kv_erase_str_checked(const char *key)
{
    char tmp[256];
    if (!orb_platform_kv_get_str(key, tmp, sizeof(tmp))) {
        (void)orb_platform_kv_erase(key);
        return !orb_platform_kv_get_str(key, tmp, sizeof(tmp));
    }
    bool ok = orb_platform_kv_erase(key);
    memset(tmp, 0, sizeof(tmp));
    return ok && !orb_platform_kv_get_str(key, tmp, sizeof(tmp));
}

static bool clear_txn_kv_checked(void)
{
    bool ok = true;
    ok &= kv_erase_i32_checked(SIM_OTA_KV_TXN_STATE);
    ok &= kv_erase_str_checked(SIM_OTA_KV_TXN_SLOT);
    ok &= kv_erase_str_checked(SIM_OTA_KV_TXN_PREV);
    ok &= kv_erase_str_checked(SIM_OTA_KV_TXN_APP_SHA);
    ok &= kv_erase_i32_checked(SIM_OTA_KV_TXN_APP_SZ);
    ok &= kv_erase_str_checked(SIM_OTA_KV_TXN_AS_SHA);
    ok &= kv_erase_i32_checked(SIM_OTA_KV_TXN_AS_VER);
    ok &= kv_erase_i32_checked(SIM_OTA_KV_TXN_AS_CRC);
    ok &= kv_erase_i32_checked(SIM_OTA_KV_TXN_HAS_AS);
    ok &= kv_erase_str_checked(SIM_OTA_KV_TXN_BAK_SHA);
    ok &= kv_erase_i32_checked(SIM_OTA_KV_TXN_BAK_SZ);
    ok &= kv_erase_i32_checked(SIM_OTA_KV_TXN_BAK_VER);
    ok &= kv_erase_i32_checked(SIM_OTA_KV_LEGACY_PEND);
    ok &= kv_erase_str_checked(SIM_OTA_KV_LEGACY_SHA);
    ok &= kv_erase_i32_checked(SIM_OTA_KV_LEGACY_VER);
    return ok;
}

static void emit_status_locked(void)
{
    orb_ota_status_t snap = s_status;
    orb_ota_progress_cb_t cb = s_prog_cb;
    void *ud = s_prog_ud;
    if (cb) {
        pthread_mutex_unlock(&s_mu);
        cb(&snap, ud);
        pthread_mutex_lock(&s_mu);
    }
}

static void set_status_locked(orb_ota_state_t st, uint8_t pct, const char *stage, const char *err)
{
    s_status.state = st;
    s_status.progress_pct = pct > 100 ? 100 : pct;
    if (stage) snprintf(s_status.stage, sizeof(s_status.stage), "%s", stage);
    if (err) snprintf(s_status.error, sizeof(s_status.error), "%s", err);
    else if (st != ORB_OTA_STATE_ERROR) s_status.error[0] = '\0';
    emit_status_locked();
}

static bool consume_fault(sim_ota_fault_t want)
{
    if (s_fault == want) {
        s_fault = SIM_OTA_FAULT_NONE;
        return true;
    }
    return false;
}

/* ---- URL & Redirect Validation Policy ---- */

static bool is_loopback_http_url(const char *url)
{
    if (strncmp(url, "http://", 7) != 0) return false;
    const char *h = url + 7;
    if (strncmp(h, "127.0.0.1", 9) == 0 && (h[9] == ':' || h[9] == '/' || h[9] == '\0')) {
        return true;
    }
    if (strncmp(h, "localhost", 9) == 0 && (h[9] == ':' || h[9] == '/' || h[9] == '\0')) {
        return true;
    }
    if (strncmp(h, "[::1]", 5) == 0 && (h[5] == ':' || h[5] == '/' || h[5] == '\0')) {
        return true;
    }
    return false;
}

bool orb_ota_is_url_allowed(const char *url)
{
    if (!url || url[0] == '\0') return false;
    size_t len = strlen(url);
    if (len < 10 || len >= 240) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)url[i];
        if (c <= 0x20u || c >= 0x7Fu) return false;
    }
    if (strncmp(url, "https://", 8) == 0) {
        const char *host = url + 8;
        return host[0] != '\0' && host[0] != '/' && host[0] != ':' && host[0] != '.';
    }
    /* Simulator allows loopback http:// ONLY for offline unit tests */
    return is_loopback_http_url(url);
}

static bool resolve_and_validate_redirect(const char *cur_url, const char *location,
                                          char *out_url, size_t out_sz)
{
    if (!cur_url || !location || !location[0] || !out_url || out_sz < 16) return false;
    while (*location == ' ' || *location == '\t') location++;
    size_t llen = strlen(location);
    while (llen > 0 && (location[llen - 1] == ' ' || location[llen - 1] == '\t' ||
                        location[llen - 1] == '\r' || location[llen - 1] == '\n')) {
        llen--;
    }
    if (llen == 0 || llen >= out_sz) return false;

    bool cur_is_https = (strncmp(cur_url, "https://", 8) == 0);

    if (location[0] == '/') {
        if (llen >= 2 && location[1] == '/') {
            int n = snprintf(out_url, out_sz, "%s:%.*s", cur_is_https ? "https" : "http", (int)llen, location);
            if (n <= 0 || (size_t)n >= out_sz) return false;
        } else {
            const char *scheme_end = strstr(cur_url, "://");
            if (!scheme_end) return false;
            const char *path_start = strchr(scheme_end + 3, '/');
            size_t auth_len = path_start ? (size_t)(path_start - cur_url) : strlen(cur_url);
            if (auth_len + llen >= out_sz) return false;
            memcpy(out_url, cur_url, auth_len);
            memcpy(out_url + auth_len, location, llen);
            out_url[auth_len + llen] = '\0';
        }
    } else {
        memcpy(out_url, location, llen);
        out_url[llen] = '\0';
    }

    /* Block HTTPS -> HTTP protocol downgrade even in simulator */
    if (cur_is_https && strncmp(out_url, "https://", 8) != 0) {
        return false;
    }
    return orb_ota_is_url_allowed(out_url);
}

/* ---- ORBA Pack Inspection & Format/Resource Version Cross-Check ---- */

static bool parse_orba_meta_json(const uint8_t *buf, size_t len,
                                 uint32_t hdr_format_ver,
                                 uint32_t *out_res_ver)
{
    if (!buf || len < 2 || len > 1024 || !out_res_ver) return false;
    char *tmp = (char *)malloc(len + 1);
    if (!tmp) return false;
    memcpy(tmp, buf, len);
    tmp[len] = '\0';

    cJSON *root = cJSON_Parse(tmp);
    free(tmp);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return false;
    }

    const cJSON *jf = cJSON_GetObjectItemCaseSensitive(root, "format_version");
    if (jf != NULL) {
        if (!cJSON_IsNumber(jf) || (uint32_t)jf->valuedouble != hdr_format_ver) {
            cJSON_Delete(root);
            return false;
        }
    }

    const cJSON *jr = cJSON_GetObjectItemCaseSensitive(root, "resource_version");
    if (!cJSON_IsNumber(jr) || jr->valuedouble < 1.0) {
        cJSON_Delete(root);
        return false;
    }
    *out_res_ver = (uint32_t)jr->valuedouble;
    cJSON_Delete(root);
    return true;
}

static bool validate_orba_buffer(const uint8_t *buf, size_t size,
                                 uint32_t expected_res_ver,
                                 uint32_t min_res_ver,
                                 uint32_t expected_crc32,
                                 uint32_t *out_format_ver,
                                 uint32_t *out_res_ver,
                                 uint32_t *out_crc32,
                                 char *err_buf, size_t err_sz)
{
    if (!buf || size < 20u || size > SIM_OTA_MAX_ASSETS_SZ) {
        set_err(err_buf, err_sz, "assets.bin 大小无效");
        return false;
    }
    uint32_t magic      = rd_u32_le(buf + 0);
    uint32_t fmt_ver    = rd_u32_le(buf + 4);
    uint32_t file_count = rd_u32_le(buf + 8);
    uint32_t total_size = rd_u32_le(buf + 12);
    uint32_t expect_crc = rd_u32_le(buf + 16);

    if (magic != SIM_OTA_ORBA_MAGIC) {
        set_err(err_buf, err_sz, "无效的 assets.bin（非 ORBA 格式）");
        return false;
    }
    if (fmt_ver != ORB_ORBA_FORMAT_VERSION) {
        set_err(err_buf, err_sz, "不支持的 ORBA 容器格式版本");
        return false;
    }
    if (file_count < 4u || file_count > 32u || total_size != size ||
        20u + (size_t)file_count * 40u > total_size) {
        set_err(err_buf, err_sz, "ORBA 条目表异常");
        return false;
    }

    bool found[ORB_FONT_ID_COUNT] = {false};
    bool found_meta = false;
    uint32_t meta_ofs = 0, meta_sz = 0;

    for (uint32_t i = 0; i < file_count; i++) {
        const uint8_t *e = buf + 20u + (size_t)i * 40u;
        char name[33];
        memcpy(name, e, 32u);
        name[32] = '\0';
        uint32_t ofs = rd_u32_le(e + 32u);
        uint32_t sz  = rd_u32_le(e + 36u);
        if (ofs < 20u + (size_t)file_count * 40u || ofs > total_size || sz > total_size - ofs) {
            set_err(err_buf, err_sz, "ORBA 字体条目越界");
            return false;
        }
        if (strcmp(name, ORB_ORBA_META_ENTRY_NAME) == 0) {
            if (sz < 2u || sz > 1024u) {
                set_err(err_buf, err_sz, "ORBA 元数据条目大小异常");
                return false;
            }
            found_meta = true;
            meta_ofs = ofs;
            meta_sz = sz;
        } else {
            if (sz < 48u) {
                set_err(err_buf, err_sz, "ORBA 字体条目大小异常");
                return false;
            }
            for (int id = 0; id < ORB_FONT_ID_COUNT; id++) {
                const char *fn = orb_fonts_filename((orb_font_id_t)id);
                if (fn && strcmp(name, fn) == 0) found[id] = true;
            }
        }
    }
    for (int id = 0; id < ORB_FONT_ID_COUNT; id++) {
        if (!found[id]) {
            set_err(err_buf, err_sz, "assets.bin 缺少必需字库文件");
            return false;
        }
    }

    uint32_t actual_crc = orb_media_crc32(buf + 20u, total_size - 20u);
    if (actual_crc != expect_crc) {
        set_err(err_buf, err_sz, "assets.bin CRC32 校验失败");
        return false;
    }
    if (expected_crc32 != 0 && expect_crc != expected_crc32) {
        set_err(err_buf, err_sz, "assets.bin CRC32 与清单声明不符");
        return false;
    }

    uint32_t res_ver = 1u;
    if (found_meta) {
        if (!parse_orba_meta_json(buf + meta_ofs, meta_sz, fmt_ver, &res_ver)) {
            set_err(err_buf, err_sz, "ORBA 资源版本元数据无效");
            return false;
        }
    }
    if (expected_res_ver > 0 && res_ver != expected_res_ver) {
        set_err(err_buf, err_sz, "实际字库资源版本与清单声明不符");
        return false;
    }
    if (min_res_ver > 0 && res_ver < min_res_ver) {
        set_err(err_buf, err_sz, "实际字库资源版本低于固件要求");
        return false;
    }

    if (out_format_ver) *out_format_ver = fmt_ver;
    if (out_res_ver)    *out_res_ver    = res_ver;
    if (out_crc32)      *out_crc32      = expect_crc;
    return true;
}

static uint8_t *read_media_file_all(const char *vpath, size_t *out_len)
{
    if (out_len) *out_len = 0;
    size_t sz = 0;
    if (!orb_platform_fs_size(vpath, &sz) || sz == 0 || sz > SIM_OTA_MAX_ASSETS_SZ) {
        return NULL;
    }
    orb_fs_file_t *fp = orb_platform_fs_open(vpath, "rb");
    if (!fp) return NULL;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) {
        orb_platform_fs_close(fp);
        return NULL;
    }
    size_t got = orb_platform_fs_read(fp, buf, sz);
    orb_platform_fs_close(fp);
    if (got != sz) {
        free(buf);
        return NULL;
    }
    if (out_len) *out_len = sz;
    return buf;
}

static void compute_buf_sha256(const uint8_t *buf, size_t len, char out_hex[65])
{
    sha256_ctx_t sha;
    sha256_init(&sha);
    sha256_update(&sha, buf, len);
    uint8_t dig[32];
    sha256_final(&sha, dig);
    sha256_hex(dig, out_hex);
}

static bool inspect_sim_assets_partition_locked(uint32_t *out_fmt, uint32_t *out_res,
                                                uint32_t *out_crc, size_t *out_sz)
{
    if (out_fmt) *out_fmt = 0;
    if (out_res) *out_res = 0;
    if (out_crc) *out_crc = 0;
    if (out_sz)  *out_sz  = 0;

    if (!s_sim_assets_populated || !s_sim_assets_part || s_sim_assets_len < 20u) {
        return false;
    }
    char dummy[64];
    if (!validate_orba_buffer(s_sim_assets_part, s_sim_assets_len, 0, 0, 0,
                              out_fmt, out_res, out_crc, dummy, sizeof(dummy))) {
        return false;
    }
    if (out_sz) *out_sz = s_sim_assets_len;
    return true;
}

static bool backup_sim_assets_to_media_locked(char out_sha[65], size_t *out_sz, uint32_t *out_ver)
{
    uint32_t fmt = 0, res = 0, crc = 0;
    size_t sz = 0;
    if (!inspect_sim_assets_partition_locked(&fmt, &res, &crc, &sz)) {
        return false;
    }
    uint64_t total_b = 0, free_b = 0;
    if (!sim_fs_get_space(&total_b, &free_b) || free_b < (uint64_t)sz + 32768ULL) {
        return false;
    }
    orb_fs_file_t *fp = orb_platform_fs_open(SIM_OTA_BACKUP_TMP, "wb");
    if (!fp) return false;
    size_t w = orb_platform_fs_write(fp, s_sim_assets_part, sz);
    bool closed = orb_platform_fs_close(fp);
    if (w != sz || !closed) {
        orb_platform_fs_remove(SIM_OTA_BACKUP_TMP);
        return false;
    }
    if (!orb_platform_fs_rename(SIM_OTA_BACKUP_TMP, ORB_OTA_ASSETS_BACKUP_PATH)) {
        orb_platform_fs_remove(SIM_OTA_BACKUP_TMP);
        return false;
    }
    compute_buf_sha256(s_sim_assets_part, sz, out_sha);
    if (out_sz) *out_sz = sz;
    if (out_ver) *out_ver = res;
    return true;
}

static bool flash_sim_assets_from_file_locked(const char *vpath, uint32_t expect_crc,
                                              const char *expect_sha, bool is_restore)
{
    size_t sz = 0;
    uint8_t *buf = read_media_file_all(vpath, &sz);
    if (!buf) return false;

    if (expect_sha && expect_sha[0] != '\0') {
        char got[65];
        compute_buf_sha256(buf, sz, got);
        if (strcmp(got, expect_sha) != 0) {
            free(buf);
            return false;
        }
    }

    /* Fault injection: simulate power cut mid-erase/write leaving partition torn */
    if (!is_restore && consume_fault(SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_FLASH)) {
        uint8_t *torn = (uint8_t *)realloc(s_sim_assets_part, sz);
        if (torn) {
            s_sim_assets_part = torn;
            memset(s_sim_assets_part, 0xFF, sz);
            memcpy(s_sim_assets_part, buf, sz / 2); /* half written */
            s_sim_assets_len = sz;
            s_sim_assets_populated = true;
        }
        free(buf);
        return false;
    }
    if (is_restore && consume_fault(SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_RESTORE)) {
        free(buf);
        return false;
    }

    uint8_t *dst = (uint8_t *)realloc(s_sim_assets_part, sz);
    if (!dst) {
        free(buf);
        return false;
    }
    memcpy(dst, buf, sz);
    free(buf);
    s_sim_assets_part = dst;
    s_sim_assets_len = sz;
    s_sim_assets_populated = true;

    uint32_t fmt = 0, res = 0, crc = 0;
    size_t rsz = 0;
    if (!inspect_sim_assets_partition_locked(&fmt, &res, &crc, &rsz) ||
        rsz != sz || (expect_crc != 0 && crc != expect_crc)) {
        return false;
    }
    s_status.assets_valid   = true;
    s_status.assets_version = res;
    s_status.assets_crc32   = crc;
    return true;
}

static bool validate_app_hdr_locked(char *err_buf, size_t err_sz)
{
    if (s_st.hdr_len < SIM_OTA_APP_HDR_MIN) return true;
    if (s_st.hdr_checked) return true;

    const uint8_t *b = s_st.hdr;
    if (b[0] != SIM_OTA_ESP_MAGIC) {
        set_err(err_buf, err_sz, "固件镜像头魔数无效（需要 0xE9）");
        return false;
    }
    uint16_t chip_id = rd_u16_le(b + 12);
    if (chip_id != SIM_OTA_ESP32S3_CHIP) {
        set_err(err_buf, err_sz, "固件目标芯片不是 ESP32-S3");
        return false;
    }
    uint32_t desc_magic = rd_u32_le(b + 32);
    if (desc_magic != SIM_OTA_APP_DESC_MAGIC) {
        set_err(err_buf, err_sz, "缺少有效 esp_app_desc_t 描述头");
        return false;
    }
    char proj[33] = {0};
    memcpy(proj, b + 32 + 48, 32);
    if (strcmp(proj, SIM_OTA_EXPECTED_PROJ) != 0) {
        set_err(err_buf, err_sz, "固件项目名不匹配（需要 orb_badge）");
        return false;
    }
    char ver[33] = {0};
    memcpy(ver, b + 32 + 16, 32);
    snprintf(s_st.parsed_version, sizeof(s_st.parsed_version), "%s", ver[0] ? ver : "unknown");
    snprintf(s_status.target_version, sizeof(s_status.target_version), "%s", s_st.parsed_version);

    if (s_st.expected_version[0] != '\0' &&
        strcmp(s_st.parsed_version, s_st.expected_version) != 0) {
        set_err(err_buf, err_sz, "固件内嵌版本号与预期版本不匹配");
        return false;
    }
    s_st.hdr_checked = true;
    return true;
}

static bool validate_assets_hdr_prefix_locked(char *err_buf, size_t err_sz)
{
    if (s_st.hdr_len < 20u || s_st.hdr_checked) return true;
    const uint8_t *h = s_st.hdr;
    uint32_t magic      = rd_u32_le(h + 0);
    uint32_t fmt_ver    = rd_u32_le(h + 4);
    uint32_t file_count = rd_u32_le(h + 8);
    uint32_t total_size = rd_u32_le(h + 12);

    if (magic != SIM_OTA_ORBA_MAGIC) {
        set_err(err_buf, err_sz, "无效的 assets.bin（非 ORBA 格式）");
        return false;
    }
    if (fmt_ver != ORB_ORBA_FORMAT_VERSION) {
        set_err(err_buf, err_sz, "不支持的 ORBA 容器格式版本");
        return false;
    }
    if (file_count < 4u || file_count > 32u ||
        (s_st.expected_size > 0 && total_size != s_st.expected_size) ||
        20u + (size_t)file_count * 40u > total_size) {
        set_err(err_buf, err_sz, "ORBA 条目表异常");
        return false;
    }
    s_st.hdr_checked = true;
    return true;
}

static void refresh_status_from_slots_locked(void)
{
    const sim_app_slot_t *cur = &s_slots[s_running_slot];
    snprintf(s_status.running_version, sizeof(s_status.running_version), "%s",
             cur->version[0] ? cur->version : ORB_APP_VERSION);
    snprintf(s_status.running_slot, sizeof(s_status.running_slot), "%s", cur->label);
    s_status.pending_verify = (cur->state == SIM_SLOT_PENDING_VERIFY);

    if (s_sim_assets_populated) {
        uint32_t fmt = 0, res = 0, crc = 0;
        size_t sz = 0;
        s_status.assets_valid   = inspect_sim_assets_partition_locked(&fmt, &res, &crc, &sz);
        s_status.assets_version = s_status.assets_valid ? res : 0u;
        s_status.assets_crc32   = s_status.assets_valid ? crc : 0u;
    } else {
        s_status.assets_valid   = orb_fonts_is_ready();
        s_status.assets_version = ORB_ASSETS_SCHEMA_VERSION;
        s_status.assets_crc32   = 0;
    }
}

/* ---- Public API ---- */

void orb_ota_init(void)
{
    pthread_mutex_lock(&s_mu);
    if (s_inited) {
        refresh_status_from_slots_locked();
        pthread_mutex_unlock(&s_mu);
        return;
    }
    memset(&s_status, 0, sizeof(s_status));
    memset(&s_st, 0, sizeof(s_st));
    memset(&s_combo, 0, sizeof(s_combo));
    refresh_status_from_slots_locked();
    s_status.state = ORB_OTA_STATE_IDLE;
    s_inited = true;
    pthread_mutex_unlock(&s_mu);
}

void orb_ota_get_version(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    snprintf(out, out_sz, "%s", s_status.running_version);
    pthread_mutex_unlock(&s_mu);
}

void orb_ota_get_status(orb_ota_status_t *out)
{
    if (!out) return;
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    *out = s_status;
    pthread_mutex_unlock(&s_mu);
}

bool orb_ota_can_reboot(void)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    bool ok = (s_status.state == ORB_OTA_STATE_READY_REBOOT) &&
              s_status.reboot_required &&
              !s_online_running &&
              !s_st.active;
    pthread_mutex_unlock(&s_mu);
    return ok;
}

void orb_ota_set_progress_cb(orb_ota_progress_cb_t cb, void *user_ctx)
{
    pthread_mutex_lock(&s_mu);
    s_prog_cb = cb;
    s_prog_ud = user_ctx;
    pthread_mutex_unlock(&s_mu);
}

void orb_ota_get_manifest_url(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    if (orb_platform_kv_get_str(SIM_OTA_KV_MANIFEST, out, out_sz) && out[0] != '\0') {
        return;
    }
    snprintf(out, out_sz, "%s", ORB_OTA_DEFAULT_MANIFEST_URL);
}

bool orb_ota_set_manifest_url(const char *url)
{
    if (!url || url[0] == '\0') {
        return kv_erase_str_checked(SIM_OTA_KV_MANIFEST);
    }
    if (!orb_ota_is_url_allowed(url)) return false;
    return orb_platform_kv_set_str(SIM_OTA_KV_MANIFEST, url);
}

bool orb_ota_factory_reset(void)
{
    orb_ota_stream_abort();

    pthread_mutex_lock(&s_mu);
    s_has_last_manifest = false;
    memset(&s_last_manifest, 0, sizeof(s_last_manifest));
    memset(&s_combo, 0, sizeof(s_combo));
    s_status.state = ORB_OTA_STATE_IDLE;
    s_status.progress_pct = 0;
    s_status.reboot_required = false;
    s_status.stage[0] = '\0';
    s_status.error[0] = '\0';
    pthread_mutex_unlock(&s_mu);

    bool ok = true;
    ok &= kv_erase_str_checked(SIM_OTA_KV_MANIFEST);
    ok &= clear_txn_kv_checked();

    if (orb_platform_fs_init()) {
        ok &= orb_platform_fs_remove(SIM_OTA_STAGE_TMP);
        ok &= orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        ok &= orb_platform_fs_remove(SIM_OTA_BACKUP_TMP);
        ok &= orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
        if (orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH) ||
            orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH)) {
            ok = false;
        }
    } else {
        ok = false;
    }
    return ok;
}

/* ---- Streaming Upload OTA ---- */

static void stream_cleanup_locked(void)
{
    if (s_st.stage_fp) {
        orb_platform_fs_close(s_st.stage_fp);
        s_st.stage_fp = NULL;
    }
    if (s_st.verify_buf) {
        free(s_st.verify_buf);
        s_st.verify_buf = NULL;
    }
    if (orb_platform_fs_exists(SIM_OTA_STAGE_TMP)) {
        orb_platform_fs_remove(SIM_OTA_STAGE_TMP);
    }
    s_st.active = false;
}

static int stream_begin_internal(orb_ota_target_t target,
                                 size_t total_size,
                                 const char *expected_sha256,
                                 const char *expected_version,
                                 uint32_t expected_assets_res_ver,
                                 uint32_t min_assets_res_ver,
                                 uint32_t expected_assets_crc32,
                                 bool defer_commit,
                                 char *err_buf,
                                 size_t err_sz)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    if (s_st.active) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "已有 OTA 任务在进行中");
        return ORB_OTA_ERR_BUSY;
    }

    char norm_sha[65] = "";
    if (!normalize_hex64_required(expected_sha256, norm_sha)) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "缺少或无效的 SHA256 校验值");
        return ORB_OTA_ERR_INVALID;
    }

    memset(&s_st, 0, sizeof(s_st));
    s_st.target                  = target;
    s_st.defer_commit            = defer_commit;
    s_st.expected_size           = total_size;
    s_st.expected_assets_res_ver = expected_assets_res_ver;
    s_st.min_assets_res_ver      = min_assets_res_ver;
    s_st.expected_assets_crc32   = expected_assets_crc32;
    snprintf(s_st.expected_sha256, sizeof(s_st.expected_sha256), "%s", norm_sha);
    if (expected_version && expected_version[0]) {
        snprintf(s_st.expected_version, sizeof(s_st.expected_version), "%s", expected_version);
    }

    if (target == ORB_OTA_TARGET_APP) {
        if (s_status.pending_verify) {
            pthread_mutex_unlock(&s_mu);
            set_err(err_buf, err_sz, "当前新固件尚未完成自检确认");
            return ORB_OTA_ERR_ROLLBACK_STATE;
        }
        if (total_size > 0 && total_size > SIM_OTA_MAX_APP_SIZE) {
            pthread_mutex_unlock(&s_mu);
            set_err(err_buf, err_sz, "固件超出 3.5 MB 分区大小");
            return ORB_OTA_ERR_SPACE;
        }
        s_st.update_slot_idx = 1 - s_running_slot;
    } else if (target == ORB_OTA_TARGET_ASSETS) {
        if (total_size < 20u || total_size > SIM_OTA_MAX_ASSETS_SZ) {
            pthread_mutex_unlock(&s_mu);
            set_err(err_buf, err_sz, "assets.bin 大小无效或超出 2 MB");
            return ORB_OTA_ERR_SPACE;
        }

        /* Blocker 4: Require persistent /media space; never overwrite installed assets in-place */
        uint64_t total_b = 0, free_b = 0;
        if (!sim_fs_get_space(&total_b, &free_b) || total_b == 0) {
            pthread_mutex_unlock(&s_mu);
            set_err(err_buf, err_sz, "/media 持久暂存不可用，已保留原字库");
            return ORB_OTA_ERR_SPACE;
        }
        (void)orb_platform_fs_remove(SIM_OTA_STAGE_TMP);
        (void)sim_fs_get_space(&total_b, &free_b);

        uint64_t need_b = (uint64_t)total_size + SIM_OTA_STAGE_MARGIN;
        if (defer_commit && s_sim_assets_populated) {
            uint32_t cf = 0, cr = 0, cc = 0;
            size_t cur_sz = 0;
            if (inspect_sim_assets_partition_locked(&cf, &cr, &cc, &cur_sz)) {
                need_b = (uint64_t)total_size + (uint64_t)cur_sz + SIM_OTA_COMBO_MARGIN;
            }
        }
        s_st.required_media_bytes = need_b;

        if (free_b >= need_b) {
            s_st.stage_fp = orb_platform_fs_open(SIM_OTA_STAGE_TMP, "wb");
            if (!s_st.stage_fp) {
                pthread_mutex_unlock(&s_mu);
                set_err(err_buf, err_sz, "无法创建 /media 暂存字库文件，已保留原字库");
                return ORB_OTA_ERR_SPACE;
            }
        } else {
            size_t notes_bytes = 0;
            (void)orb_meeting_notes_total_bytes(NULL, &notes_bytes);
            if (free_b + (uint64_t)notes_bytes < need_b) {
                pthread_mutex_unlock(&s_mu);
                set_err(err_buf, err_sz, "/media 持久暂存空间不足，已保留原字库");
                return ORB_OTA_ERR_SPACE;
            }
            s_st.verify_buf = (uint8_t *)malloc(total_size);
            if (!s_st.verify_buf) {
                pthread_mutex_unlock(&s_mu);
                set_err(err_buf, err_sz, "内存不足");
                return ORB_OTA_ERR_NOMEM;
            }
            s_st.verify_cap = total_size;
            s_st.verify_buf_mode = true;
        }
    } else {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "未知 OTA 目标");
        return ORB_OTA_ERR_INVALID;
    }

    sha256_init(&s_st.sha);
    s_st.active = true;
    s_status.target = target;
    s_status.bytes_done = 0;
    s_status.bytes_total = total_size;
    s_status.reboot_required = false;
    if (!s_combo.active) {
        s_status.target_version[0] = '\0';
    }
    uint8_t init_pct = s_combo.active ? s_combo.pct_base : 0u;
    set_status_locked(ORB_OTA_STATE_FLASHING, init_pct,
                      target == ORB_OTA_TARGET_APP ? "正在写入固件" : "正在暂存字库",
                      NULL);
    pthread_mutex_unlock(&s_mu);
    return ORB_OTA_OK;
}

int orb_ota_stream_begin(orb_ota_target_t target,
                         size_t total_size,
                         const char *expected_sha256,
                         const char *expected_version,
                         char *err_buf,
                         size_t err_sz)
{
    return stream_begin_internal(target, total_size, expected_sha256, expected_version,
                                 0u, 0u, 0u, false, err_buf, err_sz);
}

int orb_ota_stream_write(const uint8_t *data, size_t len, char *err_buf, size_t err_sz)
{
    if (!data || len == 0) return ORB_OTA_OK;

    pthread_mutex_lock(&s_mu);
    if (!s_st.active) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "OTA 会话未初始化");
        return ORB_OTA_ERR_INVALID;
    }
    if (s_st.expected_size > 0 && s_st.received + len > s_st.expected_size) {
        stream_cleanup_locked();
        set_err(err_buf, err_sz, "接收数据超出声明长度");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
        pthread_mutex_unlock(&s_mu);
        return ORB_OTA_ERR_INVALID;
    }

    if (s_st.hdr_len < sizeof(s_st.hdr)) {
        size_t cp = sizeof(s_st.hdr) - s_st.hdr_len;
        if (cp > len) cp = len;
        memcpy(s_st.hdr + s_st.hdr_len, data, cp);
        s_st.hdr_len += cp;
    }

    if (s_st.target == ORB_OTA_TARGET_APP) {
        if (!validate_app_hdr_locked(err_buf, err_sz)) {
            stream_cleanup_locked();
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_HEADER;
        }
    } else {
        if (!validate_assets_hdr_prefix_locked(err_buf, err_sz)) {
            stream_cleanup_locked();
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库校验失败", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_ASSETS_CRC;
        }
        if (s_st.verify_buf_mode) {
            if (s_st.received + len > s_st.verify_cap) {
                stream_cleanup_locked();
                set_err(err_buf, err_sz, "assets 缓冲溢出");
                set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
                pthread_mutex_unlock(&s_mu);
                return ORB_OTA_ERR_SPACE;
            }
            memcpy(s_st.verify_buf + s_st.received, data, len);
        } else {
            if (orb_platform_fs_write(s_st.stage_fp, data, len) != len) {
                stream_cleanup_locked();
                set_err(err_buf, err_sz, "写入暂存字库失败");
                set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
                pthread_mutex_unlock(&s_mu);
                return ORB_OTA_ERR_IO;
            }
        }
    }

    sha256_update(&s_st.sha, data, len);
    s_st.received += len;
    s_status.bytes_done = s_st.received;

    if (s_st.expected_size > 0) {
        uint8_t pct;
        if (s_combo.active) {
            pct = (uint8_t)(s_combo.pct_base + (uint32_t)((s_st.received * s_combo.pct_span) / s_st.expected_size));
            if (pct > 95u) pct = 95u;
        } else {
            pct = (uint8_t)((s_st.received * 95u) / s_st.expected_size);
            if (pct > 95u) pct = 95u;
        }
        if (pct >= s_st.last_pct + 2u || s_st.received == s_st.expected_size) {
            s_st.last_pct = pct;
            set_status_locked(ORB_OTA_STATE_FLASHING, pct,
                              s_st.target == ORB_OTA_TARGET_APP ? "正在写入固件" : "正在暂存字库",
                              NULL);
        }
    }

    pthread_mutex_unlock(&s_mu);
    return ORB_OTA_OK;
}

int orb_ota_stream_end(char *out_new_version, size_t ver_sz,
                       char *out_sha256, size_t sha_sz,
                       char *err_buf, size_t err_sz)
{
    pthread_mutex_lock(&s_mu);
    if (!s_st.active) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "OTA 会话未初始化");
        return ORB_OTA_ERR_INVALID;
    }

    uint8_t verify_pct = s_combo.active
                         ? (uint8_t)(s_combo.pct_base + s_combo.pct_span)
                         : 96u;
    if (verify_pct > 98u) verify_pct = 98u;
    set_status_locked(ORB_OTA_STATE_VERIFYING, verify_pct, "正在校验", NULL);

    if (s_st.expected_size > 0 && s_st.received != s_st.expected_size) {
        stream_cleanup_locked();
        set_err(err_buf, err_sz, "传输不完整");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
        pthread_mutex_unlock(&s_mu);
        return ORB_OTA_ERR_IO;
    }

    uint8_t digest[32];
    sha256_final(&s_st.sha, digest);
    char got_sha[65];
    sha256_hex(digest, got_sha);

    if (s_st.expected_sha256[0] == '\0' || strcmp(got_sha, s_st.expected_sha256) != 0) {
        stream_cleanup_locked();
        set_err(err_buf, err_sz, "SHA256 校验失败");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
        pthread_mutex_unlock(&s_mu);
        return ORB_OTA_ERR_SHA256;
    }

    if (s_st.target == ORB_OTA_TARGET_APP) {
        if (!s_st.hdr_checked) {
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "固件镜像过小或头无效");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_HEADER;
        }

        int target_idx = s_st.update_slot_idx;
        sim_app_slot_t *dst = &s_slots[target_idx];
        const sim_app_slot_t *cur = &s_slots[s_running_slot];

        /* Write simulated target slot image */
        dst->state = SIM_SLOT_NEW;
        snprintf(dst->version, sizeof(dst->version), "%s", s_st.parsed_version);
        snprintf(dst->sha256, sizeof(dst->sha256), "%s", got_sha);
        dst->size = s_st.received;

        /* Write transaction metadata binding target slot + both digests BEFORE boot switch */
        if (s_combo.active && s_combo.has_assets) {
            orb_platform_kv_set_str(SIM_OTA_KV_TXN_SLOT, dst->label);
            orb_platform_kv_set_str(SIM_OTA_KV_TXN_PREV, cur->label);
            orb_platform_kv_set_str(SIM_OTA_KV_TXN_APP_SHA, got_sha);
            orb_platform_kv_set_i32(SIM_OTA_KV_TXN_APP_SZ, (int32_t)s_st.received);
            orb_platform_kv_set_str(SIM_OTA_KV_TXN_AS_SHA, s_combo.assets_sha256);
            orb_platform_kv_set_i32(SIM_OTA_KV_TXN_AS_VER, (int32_t)s_combo.assets_res_ver);
            orb_platform_kv_set_i32(SIM_OTA_KV_TXN_AS_CRC, (int32_t)s_combo.assets_crc32);
            orb_platform_kv_set_i32(SIM_OTA_KV_TXN_HAS_AS, 1);
            orb_platform_kv_set_i32(SIM_OTA_KV_TXN_STATE, SIM_TXN_COMMITTED);
        } else {
            (void)clear_txn_kv_checked();
        }

        /* Fault injection: power cut after TXN_COMMITTED written, BEFORE boot slot switch */
        if (consume_fault(SIM_OTA_FAULT_POWER_CUT_BEFORE_SLOT_SWITCH)) {
            s_st.active = false;
            memset(&s_combo, 0, sizeof(s_combo));
            s_online_running = false;
            set_err(err_buf, err_sz, "模拟断电（切换启动分区前）");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "模拟断电", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_IO;
        }

        s_boot_slot = target_idx;

        if (out_new_version && ver_sz > 0) snprintf(out_new_version, ver_sz, "%s", s_st.parsed_version);
        if (out_sha256 && sha_sz > 0) snprintf(out_sha256, sha_sz, "%s", got_sha);

        s_st.active = false;
        s_status.reboot_required = true;
        if (s_combo.active) {
            memset(&s_combo, 0, sizeof(s_combo));
            s_online_running = false;
        }
        set_status_locked(ORB_OTA_STATE_READY_REBOOT, 100, "完成 · 请重启", NULL);
        printf("[sim_ota] App OTA committed -> slot=%s version=%s size=%zu sha256=%.16s...\n",
               dst->label, s_st.parsed_version, s_st.received, got_sha);
        fflush(stdout);
        pthread_mutex_unlock(&s_mu);
        return ORB_OTA_OK;
    }

    /* ORB_OTA_TARGET_ASSETS */
    if (s_st.stage_fp) {
        bool closed = orb_platform_fs_close(s_st.stage_fp);
        s_st.stage_fp = NULL;
        if (!closed) {
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "落盘暂存字库失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_IO;
        }
    }

    uint8_t *check_buf = s_st.verify_buf;
    size_t check_len = s_st.received;
    bool free_check = false;
    if (!s_st.verify_buf_mode) {
        check_buf = read_media_file_all(SIM_OTA_STAGE_TMP, &check_len);
        free_check = true;
        if (!check_buf || check_len != s_st.received) {
            free(check_buf);
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "读取暂存字库失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_IO;
        }
    }

    uint32_t afmt = 0, ares = 0, acrc = 0;
    if (!validate_orba_buffer(check_buf, check_len,
                              s_st.expected_assets_res_ver,
                              s_st.min_assets_res_ver,
                              s_st.expected_assets_crc32,
                              &afmt, &ares, &acrc, err_buf, err_sz)) {
        bool ver_mismatch = (strstr(err_buf ? err_buf : "", "版本") != NULL);
        if (free_check) free(check_buf);
        stream_cleanup_locked();
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库校验失败", err_buf);
        pthread_mutex_unlock(&s_mu);
        return ver_mismatch ? ORB_OTA_ERR_VERSION_MATCH : ORB_OTA_ERR_ASSETS_CRC;
    }
    if (free_check) free(check_buf);

    /* If tight space: reclaim notes ONLY AFTER full SHA-256 + ORBA validation passed */
    if (s_st.verify_buf_mode) {
        uint64_t total_b = 0, free_b = 0;
        if (sim_fs_get_space(&total_b, &free_b) && free_b < s_st.required_media_bytes) {
            (void)orb_meeting_notes_reclaim_bytes((size_t)(s_st.required_media_bytes - free_b), NULL);
            (void)sim_fs_get_space(&total_b, &free_b);
        }
        uint64_t min_post = s_st.required_media_bytes > 32768ULL
                            ? (s_st.required_media_bytes - 32768ULL)
                            : ((uint64_t)s_st.received + 32768ULL);
        if (free_b < min_post) {
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "/media 持久暂存空间不足，已保留原字库");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "空间不足", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_SPACE;
        }
        orb_fs_file_t *fp = orb_platform_fs_open(SIM_OTA_STAGE_TMP, "wb");
        if (!fp) {
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "写入 /media 暂存字库失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_SPACE;
        }
        size_t w = orb_platform_fs_write(fp, s_st.verify_buf, s_st.received);
        bool closed = orb_platform_fs_close(fp);
        if (w != s_st.received || !closed) {
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "写入 /media 暂存字库失败，已保留原字库");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_SPACE;
        }
    }

    if (s_st.verify_buf) {
        free(s_st.verify_buf);
        s_st.verify_buf = NULL;
    }

    if (!orb_platform_fs_rename(SIM_OTA_STAGE_TMP, ORB_OTA_ASSETS_STAGE_PATH)) {
        stream_cleanup_locked();
        set_err(err_buf, err_sz, "提交暂存字库文件失败");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
        pthread_mutex_unlock(&s_mu);
        return ORB_OTA_ERR_IO;
    }

    if (out_new_version && ver_sz > 0) snprintf(out_new_version, ver_sz, "assets-v%u", (unsigned)ares);
    if (out_sha256 && sha_sz > 0) snprintf(out_sha256, sha_sz, "%s", got_sha);

    s_st.active = false;

    if (s_st.defer_commit) {
        /* Blocker 3: NEVER commit NVS or publish READY_REBOOT before app completes */
        snprintf(s_combo.assets_sha256, sizeof(s_combo.assets_sha256), "%s", got_sha);
        s_combo.assets_res_ver = ares;
        s_combo.assets_crc32   = acrc;
        s_combo.has_assets     = true;
        s_status.reboot_required = false;
        set_status_locked(ORB_OTA_STATE_DOWNLOADING, 45, "字库已暂存 · 正在下载固件", NULL);
        pthread_mutex_unlock(&s_mu);
        return ORB_OTA_OK;
    }

    /* Standalone assets OTA: commit transaction bound to current running slot */
    const char *run_slot = s_slots[s_running_slot].label;
    orb_platform_kv_set_str(SIM_OTA_KV_TXN_SLOT, run_slot);
    orb_platform_kv_set_str(SIM_OTA_KV_TXN_PREV, run_slot);
    (void)kv_erase_str_checked(SIM_OTA_KV_TXN_APP_SHA);
    (void)kv_erase_i32_checked(SIM_OTA_KV_TXN_APP_SZ);
    orb_platform_kv_set_str(SIM_OTA_KV_TXN_AS_SHA, got_sha);
    orb_platform_kv_set_i32(SIM_OTA_KV_TXN_AS_VER, (int32_t)ares);
    orb_platform_kv_set_i32(SIM_OTA_KV_TXN_AS_CRC, (int32_t)acrc);
    orb_platform_kv_set_i32(SIM_OTA_KV_TXN_HAS_AS, 1);
    orb_platform_kv_set_i32(SIM_OTA_KV_TXN_STATE, SIM_TXN_COMMITTED);

    s_status.reboot_required = true;
    set_status_locked(ORB_OTA_STATE_READY_REBOOT, 100, "字库就绪 · 请重启", NULL);
    printf("[sim_ota] Standalone assets OTA committed: fmt=v%u res=v%u crc=0x%08x sha256=%.16s...\n",
           (unsigned)afmt, (unsigned)ares, (unsigned)acrc, got_sha);
    fflush(stdout);
    pthread_mutex_unlock(&s_mu);
    return ORB_OTA_OK;
}

void orb_ota_stream_abort(void)
{
    pthread_mutex_lock(&s_mu);
    if (s_st.active) {
        stream_cleanup_locked();
        if (s_status.state != ORB_OTA_STATE_ERROR) {
            set_status_locked(ORB_OTA_STATE_IDLE, 0, "", NULL);
        }
    }
    pthread_mutex_unlock(&s_mu);
}

/* ---- Validated Bounded-Redirect HTTP GET via libcurl ---- */

typedef struct {
    uint8_t *buf;
    size_t   len;
    size_t   cap;
    size_t   max_bytes;
    bool     oom;
} curl_dl_buf_t;

static size_t curl_dl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    curl_dl_buf_t *m = (curl_dl_buf_t *)userdata;
    size_t n = size * nmemb;
    if (n == 0) return 0;
    if (m->len + n > m->max_bytes) {
        m->oom = true;
        return 0;
    }
    if (m->len + n + 1 > m->cap) {
        size_t ncap = m->cap ? m->cap * 2 : 4096u;
        while (ncap < m->len + n + 1) ncap *= 2;
        if (ncap > m->max_bytes + 1) ncap = m->max_bytes + 1;
        uint8_t *nb = (uint8_t *)realloc(m->buf, ncap);
        if (!nb) { m->oom = true; return 0; }
        m->buf = nb;
        m->cap = ncap;
    }
    memcpy(m->buf + m->len, ptr, n);
    m->len += n;
    m->buf[m->len] = '\0';
    return n;
}

static bool is_redirect_status(long status)
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

static int sim_http_get_validated(const char *url, const char *accept_hdr,
                                  long timeout_ms, size_t max_bytes,
                                  long *out_status, uint8_t **out_body, size_t *out_len,
                                  char *err_buf, size_t err_sz)
{
    *out_status = 0;
    *out_body = NULL;
    *out_len = 0;

    if (!orb_ota_is_url_allowed(url)) {
        set_err(err_buf, err_sz, "更新地址协议不受支持");
        return ORB_OTA_ERR_INVALID;
    }

    char cur_url[256];
    snprintf(cur_url, sizeof(cur_url), "%s", url);

    for (uint32_t hop = 0; hop <= ORB_OTA_MAX_REDIRECTS; hop++) {
        CURL *curl = curl_easy_init();
        if (!curl) {
            set_err(err_buf, err_sz, "创建 HTTP 客户端失败");
            return ORB_OTA_ERR_NOMEM;
        }
        curl_dl_buf_t dl = { .max_bytes = max_bytes };
        struct curl_slist *hdrs = NULL;
        hdrs = curl_slist_append(hdrs, "User-Agent: moss-orb-badge-ota/1.0");
        if (accept_hdr && accept_hdr[0]) {
            char line[96];
            snprintf(line, sizeof(line), "Accept: %s", accept_hdr);
            hdrs = curl_slist_append(hdrs, line);
        }

        curl_easy_setopt(curl, CURLOPT_URL, cur_url);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_dl_write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &dl);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L); /* Manual validated redirect loop */
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);

        CURLcode crc = curl_easy_perform(curl);
        long status = 0;
        char *redir = NULL;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        curl_easy_getinfo(curl, CURLINFO_REDIRECT_URL, &redir);

        char redir_copy[256] = "";
        if (redir && redir[0]) {
            snprintf(redir_copy, sizeof(redir_copy), "%s", redir);
        }

        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);

        if (crc != CURLE_OK || dl.oom) {
            free(dl.buf);
            set_err(err_buf, err_sz, dl.oom ? "响应体超出大小限制" : "网络请求失败");
            return ORB_OTA_ERR_NET;
        }

        if (is_redirect_status(status)) {
            free(dl.buf);
            if (hop >= ORB_OTA_MAX_REDIRECTS || redir_copy[0] == '\0') {
                set_err(err_buf, err_sz, "重定向次数过多或缺少目标地址");
                return ORB_OTA_ERR_NET;
            }
            char next_url[256] = "";
            if (!resolve_and_validate_redirect(cur_url, redir_copy, next_url, sizeof(next_url))) {
                set_err(err_buf, err_sz, "重定向目标协议不受支持");
                return ORB_OTA_ERR_NET;
            }
            snprintf(cur_url, sizeof(cur_url), "%s", next_url);
            continue;
        }

        *out_status = status;
        *out_body   = dl.buf;
        *out_len    = dl.len;
        return ORB_OTA_OK;
    }

    set_err(err_buf, err_sz, "重定向次数过多");
    return ORB_OTA_ERR_NET;
}

/* ---- Online Manifest Check & Apply ---- */

static int parse_manifest_json(const char *json_str, const orb_ota_status_t *cur,
                               orb_ota_manifest_t *out, char *err_buf, size_t err_sz)
{
    memset(out, 0, sizeof(*out));
    cJSON *root = cJSON_Parse(json_str);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        set_err(err_buf, err_sz, "manifest.json 格式错误");
        return ORB_OTA_ERR_MANIFEST;
    }

    const cJSON *jver   = cJSON_GetObjectItemCaseSensitive(root, "version");
    const cJSON *jpub   = cJSON_GetObjectItemCaseSensitive(root, "published_at");
    const cJSON *jnotes = cJSON_GetObjectItemCaseSensitive(root, "notes");
    const cJSON *jmin_a = cJSON_GetObjectItemCaseSensitive(root, "min_assets_version");
    const cJSON *japp   = cJSON_GetObjectItemCaseSensitive(root, "app");
    const cJSON *jas    = cJSON_GetObjectItemCaseSensitive(root, "assets");

    if (!cJSON_IsString(jver) || !jver->valuestring[0] || !cJSON_IsObject(japp)) {
        cJSON_Delete(root);
        set_err(err_buf, err_sz, "manifest.json 缺少 version 或 app 字段");
        return ORB_OTA_ERR_MANIFEST;
    }
    const cJSON *japp_url = cJSON_GetObjectItemCaseSensitive(japp, "url");
    const cJSON *japp_sz  = cJSON_GetObjectItemCaseSensitive(japp, "size");
    const cJSON *japp_sha = cJSON_GetObjectItemCaseSensitive(japp, "sha256");

    if (!cJSON_IsString(japp_url) || !orb_ota_is_url_allowed(japp_url->valuestring) ||
        !cJSON_IsString(japp_sha) || !normalize_hex64_required(japp_sha->valuestring, out->app_sha256)) {
        cJSON_Delete(root);
        set_err(err_buf, err_sz, "manifest.json 中 app.url 或 app.sha256 无效");
        return ORB_OTA_ERR_MANIFEST;
    }

    snprintf(out->version, sizeof(out->version), "%s", jver->valuestring);
    if (cJSON_IsString(jpub) && jpub->valuestring) {
        snprintf(out->published_at, sizeof(out->published_at), "%s", jpub->valuestring);
    }
    if (cJSON_IsString(jnotes) && jnotes->valuestring) {
        snprintf(out->notes, sizeof(out->notes), "%s", jnotes->valuestring);
    }
    out->min_assets_version = (cJSON_IsNumber(jmin_a) && jmin_a->valuedouble >= 1.0)
                              ? (uint32_t)jmin_a->valuedouble : 1u;
    snprintf(out->app_url, sizeof(out->app_url), "%s", japp_url->valuestring);
    out->app_size = (cJSON_IsNumber(japp_sz) && japp_sz->valuedouble > 0)
                    ? (size_t)japp_sz->valuedouble : 0;

    if (cJSON_IsObject(jas)) {
        const cJSON *ja_url = cJSON_GetObjectItemCaseSensitive(jas, "url");
        const cJSON *ja_sz  = cJSON_GetObjectItemCaseSensitive(jas, "size");
        const cJSON *ja_sha = cJSON_GetObjectItemCaseSensitive(jas, "sha256");
        const cJSON *ja_fmt = cJSON_GetObjectItemCaseSensitive(jas, "format_version");
        const cJSON *ja_rv  = cJSON_GetObjectItemCaseSensitive(jas, "resource_version");
        const cJSON *ja_ver = cJSON_GetObjectItemCaseSensitive(jas, "version");
        const cJSON *ja_crc = cJSON_GetObjectItemCaseSensitive(jas, "crc32");

        if (ja_fmt != NULL && (!cJSON_IsNumber(ja_fmt) || (uint32_t)ja_fmt->valuedouble != ORB_ORBA_FORMAT_VERSION)) {
            cJSON_Delete(root);
            set_err(err_buf, err_sz, "manifest 声明了不支持的 ORBA 格式版本");
            return ORB_OTA_ERR_VERSION_MATCH;
        }

        if (cJSON_IsString(ja_url) && orb_ota_is_url_allowed(ja_url->valuestring) &&
            cJSON_IsString(ja_sha) && normalize_hex64_required(ja_sha->valuestring, out->assets_sha256)) {
            out->has_assets = true;
            snprintf(out->assets_url, sizeof(out->assets_url), "%s", ja_url->valuestring);
            out->assets_size = (cJSON_IsNumber(ja_sz) && ja_sz->valuedouble > 0)
                               ? (size_t)ja_sz->valuedouble : 0;
            if (cJSON_IsNumber(ja_rv) && ja_rv->valuedouble >= 1.0) {
                out->assets_version = (uint32_t)ja_rv->valuedouble;
            } else if (cJSON_IsNumber(ja_ver) && ja_ver->valuedouble >= 1.0) {
                out->assets_version = (uint32_t)ja_ver->valuedouble;
            } else {
                out->assets_version = 1u;
            }
            if (cJSON_IsString(ja_crc)) {
                (void)parse_hex_u32(ja_crc->valuestring, &out->assets_crc32);
            } else if (cJSON_IsNumber(ja_crc)) {
                out->assets_crc32 = (uint32_t)ja_crc->valuedouble;
            }
        }
    }
    cJSON_Delete(root);

    if (out->min_assets_version > cur->assets_version) {
        if (!out->has_assets || out->assets_version < out->min_assets_version) {
            set_err(err_buf, err_sz, "新固件需要配套字库资源，但 manifest 未提供匹配版本");
            return ORB_OTA_ERR_VERSION_MATCH;
        }
    }

    out->valid = true;
    out->update_available = (strcmp(out->version, cur->running_version) != 0);
    out->assets_update_needed = out->has_assets &&
                                (!cur->assets_valid ||
                                 out->min_assets_version > cur->assets_version ||
                                 out->assets_version != cur->assets_version ||
                                 (out->assets_crc32 != 0 && out->assets_crc32 != cur->assets_crc32));
    return ORB_OTA_OK;
}

int orb_ota_check_manifest(const char *url_override,
                           orb_ota_manifest_t *out,
                           char *err_buf,
                           size_t err_sz)
{
    if (!out) return ORB_OTA_ERR_INVALID;
    if (!s_inited) orb_ota_init();

    char url[256];
    if (url_override && url_override[0]) snprintf(url, sizeof(url), "%s", url_override);
    else orb_ota_get_manifest_url(url, sizeof(url));

    long status = 0;
    uint8_t *body = NULL;
    size_t body_len = 0;
    int rc = sim_http_get_validated(url, "application/json", 20000L, 32768u,
                                    &status, &body, &body_len, err_buf, err_sz);
    if (rc != ORB_OTA_OK || !body) {
        free(body);
        return rc != ORB_OTA_OK ? rc : ORB_OTA_ERR_NET;
    }
    if (status != 200) {
        char msg[80];
        snprintf(msg, sizeof(msg), "manifest 请求返回 HTTP %ld", status);
        free(body);
        set_err(err_buf, err_sz, msg);
        return ORB_OTA_ERR_NET;
    }

    orb_ota_status_t cur;
    orb_ota_get_status(&cur);
    int prc = parse_manifest_json((const char *)body, &cur, out, err_buf, err_sz);
    free(body);

    if (prc == ORB_OTA_OK) {
        pthread_mutex_lock(&s_mu);
        s_last_manifest = *out;
        s_has_last_manifest = true;
        pthread_mutex_unlock(&s_mu);
    }
    return prc;
}

bool orb_ota_get_last_manifest(orb_ota_manifest_t *out)
{
    if (!out) return false;
    pthread_mutex_lock(&s_mu);
    bool has = s_has_last_manifest;
    if (has) *out = s_last_manifest;
    pthread_mutex_unlock(&s_mu);
    return has;
}

static int sim_download_target(const char *url, orb_ota_target_t target,
                               size_t expected_size, const char *expected_sha,
                               const char *expected_ver,
                               uint32_t expected_assets_res_ver,
                               uint32_t min_assets_res_ver,
                               uint32_t expected_assets_crc32,
                               bool defer_commit,
                               char *err_buf, size_t err_sz)
{
    size_t cap = target == ORB_OTA_TARGET_APP ? SIM_OTA_MAX_APP_SIZE : SIM_OTA_MAX_ASSETS_SZ;
    long status = 0;
    uint8_t *body = NULL;
    size_t body_len = 0;
    int hrc = sim_http_get_validated(url, NULL, 60000L, cap,
                                     &status, &body, &body_len, err_buf, err_sz);
    if (hrc != ORB_OTA_OK || status != 200 || !body || body_len == 0) {
        free(body);
        if (!err_buf || !err_buf[0]) set_err(err_buf, err_sz, "下载升级包失败");
        return hrc != ORB_OTA_OK ? hrc : ORB_OTA_ERR_NET;
    }

    size_t total = expected_size > 0 ? expected_size : body_len;
    int rc = stream_begin_internal(target, total, expected_sha, expected_ver,
                                   expected_assets_res_ver, min_assets_res_ver,
                                   expected_assets_crc32, defer_commit,
                                   err_buf, err_sz);
    if (rc == ORB_OTA_OK) {
        size_t pos = 0;
        while (pos < body_len && rc == ORB_OTA_OK) {
            size_t chunk = body_len - pos;
            if (chunk > 8192u) chunk = 8192u;
            rc = orb_ota_stream_write(body + pos, chunk, err_buf, err_sz);
            pos += chunk;
        }
        if (rc == ORB_OTA_OK) {
            char v[32] = "", s[65] = "";
            rc = orb_ota_stream_end(v, sizeof(v), s, sizeof(s), err_buf, err_sz);
        } else {
            orb_ota_stream_abort();
        }
    }
    free(body);
    return rc;
}

static void *sim_online_thread(void *arg)
{
    char *url = (char *)arg;
    char err[96] = "";

    pthread_mutex_lock(&s_mu);
    memset(&s_combo, 0, sizeof(s_combo));
    s_status.reboot_required = false;
    set_status_locked(ORB_OTA_STATE_CHECKING, 2, "正在检查新版本", NULL);
    pthread_mutex_unlock(&s_mu);

    orb_ota_manifest_t man;
    int rc = orb_ota_check_manifest(url, &man, err, sizeof(err));
    free(url);
    if (rc != ORB_OTA_OK) {
        pthread_mutex_lock(&s_mu);
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "检查失败", err);
        s_online_running = false;
        pthread_mutex_unlock(&s_mu);
        return NULL;
    }

    bool do_assets = (man.assets_update_needed && man.has_assets);

    pthread_mutex_lock(&s_mu);
    memset(&s_combo, 0, sizeof(s_combo));
    s_combo.active     = true;
    s_combo.has_assets = false;
    s_combo.pct_base   = 5;
    s_combo.pct_span   = do_assets ? 38 : 90;
    snprintf(s_status.target_version, sizeof(s_status.target_version), "%s", man.version);
    pthread_mutex_unlock(&s_mu);

    if (do_assets) {
        rc = sim_download_target(man.assets_url, ORB_OTA_TARGET_ASSETS,
                                 man.assets_size, man.assets_sha256, NULL,
                                 man.assets_version, man.min_assets_version,
                                 man.assets_crc32, true /* defer_commit */,
                                 err, sizeof(err));
        if (rc != ORB_OTA_OK) {
            pthread_mutex_lock(&s_mu);
            memset(&s_combo, 0, sizeof(s_combo));
            s_status.reboot_required = false;
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库失败", err);
            s_online_running = false;
            pthread_mutex_unlock(&s_mu);
            return NULL;
        }
        /* Fault injection: simulate power cut right after assets staged, before app downloads */
        pthread_mutex_lock(&s_mu);
        if (consume_fault(SIM_OTA_FAULT_POWER_CUT_AFTER_ASSETS_STAGE)) {
            memset(&s_combo, 0, sizeof(s_combo));
            s_status.reboot_required = false;
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "模拟断电", "字库暂存后断电");
            s_online_running = false;
            pthread_mutex_unlock(&s_mu);
            return NULL;
        }
        s_combo.pct_base = 46;
        s_combo.pct_span = 49;
        pthread_mutex_unlock(&s_mu);
    }

    rc = sim_download_target(man.app_url, ORB_OTA_TARGET_APP,
                             man.app_size, man.app_sha256, man.version,
                             0u, 0u, 0u, false, err, sizeof(err));

    pthread_mutex_lock(&s_mu);
    if (rc != ORB_OTA_OK) {
        if (do_assets) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            orb_platform_fs_remove(SIM_OTA_STAGE_TMP);
        }
        s_status.reboot_required = false;
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "固件失败", err);
    }
    memset(&s_combo, 0, sizeof(s_combo));
    s_online_running = false;
    pthread_mutex_unlock(&s_mu);
    return NULL;
}

int orb_ota_start_online_update(const char *url_override, char *err_buf, size_t err_sz)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    if (s_online_running || s_st.active) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "已有 OTA 任务在进行中");
        return ORB_OTA_ERR_BUSY;
    }
    if (s_status.pending_verify) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "当前新固件尚未完成自检确认");
        return ORB_OTA_ERR_ROLLBACK_STATE;
    }
    char *url = (char *)calloc(1, 256);
    if (!url) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "内存不足");
        return ORB_OTA_ERR_NOMEM;
    }
    if (url_override && url_override[0]) {
        if (!orb_ota_is_url_allowed(url_override)) {
            free(url);
            pthread_mutex_unlock(&s_mu);
            set_err(err_buf, err_sz, "更新地址协议不受支持");
            return ORB_OTA_ERR_INVALID;
        }
        snprintf(url, 256, "%s", url_override);
    } else {
        orb_ota_get_manifest_url(url, 256);
    }

    s_online_running = true;
    s_status.state = ORB_OTA_STATE_CHECKING;
    s_status.progress_pct = 0;
    s_status.reboot_required = false;
    s_status.error[0] = '\0';
    snprintf(s_status.stage, sizeof(s_status.stage), "正在准备在线升级...");
    pthread_t th;
    if (pthread_create(&th, NULL, sim_online_thread, url) != 0) {
        s_online_running = false;
        s_status.state = ORB_OTA_STATE_IDLE;
        free(url);
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "创建升级线程失败");
        return ORB_OTA_ERR_NOMEM;
    }
    pthread_detach(th);
    pthread_mutex_unlock(&s_mu);
    return ORB_OTA_OK;
}

/* ---- Boot Recovery, Self-Test & Simulated Reboot ---- */

static bool apply_pending_assets_locked(void)
{
    s_boot_assets_apply_failed = false;
    if (!orb_platform_fs_init()) return false;

    (void)orb_platform_fs_remove(SIM_OTA_STAGE_TMP);
    (void)orb_platform_fs_remove(SIM_OTA_BACKUP_TMP);

    const sim_app_slot_t *run = &s_slots[s_running_slot];
    bool is_pending_verify = (run->state == SIM_SLOT_PENDING_VERIFY);

    int32_t txn_st_i = SIM_TXN_NONE;
    (void)orb_platform_kv_get_i32(SIM_OTA_KV_TXN_STATE, &txn_st_i);
    sim_txn_state_t txn_st = (sim_txn_state_t)txn_st_i;

    if (txn_st == SIM_TXN_NONE) {
        if (orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH)) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        }
        if (orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH)) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
        }
        return false;
    }

    char txn_slot[16] = "";
    char txn_prev[16] = "";
    (void)orb_platform_kv_get_str(SIM_OTA_KV_TXN_SLOT, txn_slot, sizeof(txn_slot));
    (void)orb_platform_kv_get_str(SIM_OTA_KV_TXN_PREV, txn_prev, sizeof(txn_prev));

    bool on_target_slot = (strcmp(run->label, txn_slot) == 0);
    bool slot_changed   = (txn_prev[0] != '\0' && strcmp(txn_slot, txn_prev) != 0);

    if (!on_target_slot) {
        if (txn_st == SIM_TXN_COMMITTED) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
            (void)clear_txn_kv_checked();
            return false;
        }
        /* Rolled back to previous slot while assets were being/had been overwritten -> restore backup */
        char expect_bsha[65] = "";
        bool has_bsha = orb_platform_kv_get_str(SIM_OTA_KV_TXN_BAK_SHA, expect_bsha, sizeof(expect_bsha)) &&
                        strlen(expect_bsha) == 64;
        if (orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH) &&
            flash_sim_assets_from_file_locked(ORB_OTA_ASSETS_BACKUP_PATH, 0u,
                                              has_bsha ? expect_bsha : NULL, true)) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
            (void)clear_txn_kv_checked();
            return true;
        }
        return false;
    }

    if (txn_st == SIM_TXN_APPLIED_PEND_OK) {
        if (!is_pending_verify) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
            (void)clear_txn_kv_checked();
        }
        return false;
    }

    /* Running on target_slot with COMMITTED or APPLYING */
    char txn_asha[65] = "";
    int32_t txn_asz = 0;
    bool has_asha = orb_platform_kv_get_str(SIM_OTA_KV_TXN_APP_SHA, txn_asha, sizeof(txn_asha)) &&
                    strlen(txn_asha) == 64;
    (void)orb_platform_kv_get_i32(SIM_OTA_KV_TXN_APP_SZ, &txn_asz);
    if (has_asha) {
        if (run->sha256[0] == '\0' || strcmp(run->sha256, txn_asha) != 0 ||
            (size_t)txn_asz != run->size) {
            s_boot_assets_apply_failed = true;
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            (void)clear_txn_kv_checked();
            return false;
        }
    }

    int32_t has_as = 0;
    (void)orb_platform_kv_get_i32(SIM_OTA_KV_TXN_HAS_AS, &has_as);
    if (!has_as) {
        (void)clear_txn_kv_checked();
        return false;
    }

    char expect_fsha[65] = "";
    if (!orb_platform_kv_get_str(SIM_OTA_KV_TXN_AS_SHA, expect_fsha, sizeof(expect_fsha)) ||
        strlen(expect_fsha) != 64 ||
        !orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH)) {
        s_boot_assets_apply_failed = true;
        if (!is_pending_verify) (void)clear_txn_kv_checked();
        return false;
    }

    int32_t expect_fver = 0, expect_fcrc = 0;
    (void)orb_platform_kv_get_i32(SIM_OTA_KV_TXN_AS_VER, &expect_fver);
    (void)orb_platform_kv_get_i32(SIM_OTA_KV_TXN_AS_CRC, &expect_fcrc);

    /* Validate staged file before touching assets partition */
    size_t st_sz = 0;
    uint8_t *st_buf = read_media_file_all(ORB_OTA_ASSETS_STAGE_PATH, &st_sz);
    if (!st_buf) {
        s_boot_assets_apply_failed = true;
        return false;
    }
    char got_sha[65];
    compute_buf_sha256(st_buf, st_sz, got_sha);
    uint32_t nfmt = 0, nres = 0, ncrc = 0;
    char verr[96] = "";
    bool valid = (strcmp(got_sha, expect_fsha) == 0) &&
                 validate_orba_buffer(st_buf, st_sz,
                                      expect_fver > 0 ? (uint32_t)expect_fver : 0u,
                                      0u, (uint32_t)expect_fcrc,
                                      &nfmt, &nres, &ncrc, verr, sizeof(verr));
    free(st_buf);
    if (!valid) {
        s_boot_assets_apply_failed = true;
        orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        if (!is_pending_verify) (void)clear_txn_kv_checked();
        return false;
    }

    /* Save rollback backup of previous valid assets before erasing */
    if (txn_st == SIM_TXN_COMMITTED && slot_changed && s_sim_assets_populated) {
        char bsha[65] = "";
        size_t bsz = 0;
        uint32_t bver = 0;
        if (!backup_sim_assets_to_media_locked(bsha, &bsz, &bver)) {
            s_boot_assets_apply_failed = true;
            return false;
        }
        orb_platform_kv_set_str(SIM_OTA_KV_TXN_BAK_SHA, bsha);
        orb_platform_kv_set_i32(SIM_OTA_KV_TXN_BAK_SZ, (int32_t)bsz);
        orb_platform_kv_set_i32(SIM_OTA_KV_TXN_BAK_VER, (int32_t)bver);
    }

    if (txn_st != SIM_TXN_APPLYING) {
        orb_platform_kv_set_i32(SIM_OTA_KV_TXN_STATE, SIM_TXN_APPLYING);
    }

    if (!flash_sim_assets_from_file_locked(ORB_OTA_ASSETS_STAGE_PATH, ncrc, expect_fsha, false)) {
        s_boot_assets_apply_failed = true;
        return false;
    }

    if (is_pending_verify && slot_changed) {
        orb_platform_kv_set_i32(SIM_OTA_KV_TXN_STATE, SIM_TXN_APPLIED_PEND_OK);
        orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
    } else {
        orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
        (void)clear_txn_kv_checked();
    }
    return true;
}

bool orb_ota_apply_pending_assets_on_boot(void)
{
    pthread_mutex_lock(&s_mu);
    bool applied = apply_pending_assets_locked();
    refresh_status_from_slots_locked();
    pthread_mutex_unlock(&s_mu);
    return applied;
}

bool orb_ota_is_pending_verify(void)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    bool p = s_status.pending_verify;
    pthread_mutex_unlock(&s_mu);
    return p;
}

static void simulate_boot_locked(void)
{
    /* Mirror ESP-IDF rollback bootloader:
     * If running slot was still PENDING_VERIFY at reset, mark ABORTED and revert to other valid slot. */
    if (s_slots[s_running_slot].state == SIM_SLOT_PENDING_VERIFY) {
        s_slots[s_running_slot].state = SIM_SLOT_ABORTED;
        int prev = 1 - s_running_slot;
        if (s_slots[prev].state == SIM_SLOT_VALID) {
            s_running_slot = prev;
            s_boot_slot    = prev;
        }
    } else if (s_boot_slot != s_running_slot &&
               (s_slots[s_boot_slot].state == SIM_SLOT_NEW || s_slots[s_boot_slot].state == SIM_SLOT_VALID)) {
        s_running_slot = s_boot_slot;
        if (s_slots[s_running_slot].state == SIM_SLOT_NEW) {
            s_slots[s_running_slot].state = SIM_SLOT_PENDING_VERIFY;
        }
    }

    (void)apply_pending_assets_locked();
    refresh_status_from_slots_locked();
    s_status.reboot_required = false;
    s_status.state = ORB_OTA_STATE_IDLE;
    s_status.progress_pct = 0;
    s_status.stage[0] = '\0';
    s_status.error[0] = '\0';
}

bool orb_ota_run_boot_self_test(const orb_ota_self_test_t *checks)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    if (!s_status.pending_verify) {
        pthread_mutex_unlock(&s_mu);
        return true;
    }

    bool pass = checks &&
                checks->display_ok &&
                checks->ui_ok &&
                checks->fonts_ok &&
                checks->net_init_ok &&
                checks->tasks_alive &&
                !s_boot_assets_apply_failed;

    if (pass) {
        s_slots[s_running_slot].state = SIM_SLOT_VALID;
        s_status.pending_verify = false;
        if (orb_platform_fs_is_ready()) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
        }
        (void)clear_txn_kv_checked();
        pthread_mutex_unlock(&s_mu);
        return true;
    }

    /* Fail -> mark invalid, roll back to previous slot & simulate reboot */
    s_slots[s_running_slot].state = SIM_SLOT_ABORTED;
    int prev = 1 - s_running_slot;
    if (s_slots[prev].state == SIM_SLOT_VALID) {
        s_boot_slot = prev;
        s_running_slot = prev;
    }
    atomic_fetch_add(&s_reboot_count, 1u);
    (void)apply_pending_assets_locked();
    refresh_status_from_slots_locked();
    s_status.reboot_required = false;
    s_status.state = ORB_OTA_STATE_IDLE;
    pthread_mutex_unlock(&s_mu);
    return false;
}

static void *sim_reboot_thread(void *arg)
{
    uint32_t delay_ms = (uint32_t)(uintptr_t)arg;
    if (delay_ms > 0) orb_net_sleep_ms(delay_ms);

    pthread_mutex_lock(&s_mu);
    simulate_boot_locked();
    /* In normal interactive/E2E tests that don't explicitly run boot self-test after reboot,
     * keep pending_verify accurate for tests that inspect it. */
    char ver[32];
    snprintf(ver, sizeof(ver), "%s", s_status.running_version);
    void (*cb)(const char *, void *) = s_reboot_cb;
    void *ud = s_reboot_ud;
    pthread_mutex_unlock(&s_mu);

    uint32_t cnt = atomic_fetch_add(&s_reboot_count, 1u) + 1u;
    printf("[sim_ota] SIMULATED REBOOT #%u -> slot=%s version=%s pending_verify=%d\n",
           (unsigned)cnt, s_status.running_slot, ver, (int)s_status.pending_verify);
    fflush(stdout);
    if (cb) cb(ver, ud);
    return NULL;
}

void orb_ota_request_reboot(uint32_t delay_ms)
{
    if (delay_ms == 0) {
        (void)sim_reboot_thread((void *)(uintptr_t)0);
        return;
    }
    pthread_t th;
    if (pthread_create(&th, NULL, sim_reboot_thread, (void *)(uintptr_t)delay_ms) == 0) {
        pthread_detach(th);
    }
}

uint32_t sim_ota_get_reboot_count(void)
{
    return atomic_load(&s_reboot_count);
}

void sim_ota_set_reboot_cb(void (*cb)(const char *new_version, void *ud), void *ud)
{
    pthread_mutex_lock(&s_mu);
    s_reboot_cb = cb;
    s_reboot_ud = ud;
    pthread_mutex_unlock(&s_mu);
}

/* ---- Simulator Fault-Injection & Test Hooks ---- */

void sim_ota_test_reset(const char *initial_version,
                        const uint8_t *initial_assets_orba,
                        size_t initial_assets_len)
{
    pthread_mutex_lock(&s_mu);
    stream_cleanup_locked();
    memset(&s_combo, 0, sizeof(s_combo));
    s_online_running = false;
    s_fault = SIM_OTA_FAULT_NONE;
    s_boot_assets_apply_failed = false;
    s_has_last_manifest = false;
    memset(&s_last_manifest, 0, sizeof(s_last_manifest));

    s_running_slot = 0;
    s_boot_slot    = 0;
    s_slots[0].label = "ota_0";
    s_slots[0].state = SIM_SLOT_VALID;
    snprintf(s_slots[0].version, sizeof(s_slots[0].version), "%s",
             (initial_version && initial_version[0]) ? initial_version : ORB_APP_VERSION);
    s_slots[0].sha256[0] = '\0';
    s_slots[0].size = 0;

    s_slots[1].label = "ota_1";
    s_slots[1].state = SIM_SLOT_EMPTY;
    s_slots[1].version[0] = '\0';
    s_slots[1].sha256[0] = '\0';
    s_slots[1].size = 0;

    free(s_sim_assets_part);
    s_sim_assets_part = NULL;
    s_sim_assets_len = 0;
    s_sim_assets_populated = false;
    if (initial_assets_orba && initial_assets_len > 0) {
        s_sim_assets_part = (uint8_t *)malloc(initial_assets_len);
        if (s_sim_assets_part) {
            memcpy(s_sim_assets_part, initial_assets_orba, initial_assets_len);
            s_sim_assets_len = initial_assets_len;
            s_sim_assets_populated = true;
        }
    }

    (void)clear_txn_kv_checked();
    if (orb_platform_fs_is_ready()) {
        orb_platform_fs_remove(SIM_OTA_STAGE_TMP);
        orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        orb_platform_fs_remove(SIM_OTA_BACKUP_TMP);
        orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
    }

    memset(&s_status, 0, sizeof(s_status));
    refresh_status_from_slots_locked();
    s_status.state = ORB_OTA_STATE_IDLE;
    s_inited = true;
    pthread_mutex_unlock(&s_mu);
}

void sim_ota_test_set_fault(sim_ota_fault_t fault)
{
    pthread_mutex_lock(&s_mu);
    s_fault = fault;
    pthread_mutex_unlock(&s_mu);
}

size_t sim_ota_test_read_assets_partition(uint8_t *out_buf, size_t cap)
{
    pthread_mutex_lock(&s_mu);
    size_t n = 0;
    if (s_sim_assets_populated && s_sim_assets_part && s_sim_assets_len > 0) {
        n = s_sim_assets_len;
        if (out_buf && cap > 0) {
            size_t cp = n < cap ? n : cap;
            memcpy(out_buf, s_sim_assets_part, cp);
        }
    }
    pthread_mutex_unlock(&s_mu);
    return n;
}

bool sim_ota_test_inspect_assets_partition(uint32_t *out_format_ver,
                                           uint32_t *out_res_ver,
                                           uint32_t *out_crc32)
{
    pthread_mutex_lock(&s_mu);
    size_t sz = 0;
    bool ok = inspect_sim_assets_partition_locked(out_format_ver, out_res_ver, out_crc32, &sz);
    pthread_mutex_unlock(&s_mu);
    return ok;
}

void sim_ota_test_simulate_boot(void)
{
    pthread_mutex_lock(&s_mu);
    simulate_boot_locked();
    pthread_mutex_unlock(&s_mu);
    atomic_fetch_add(&s_reboot_count, 1u);
}
