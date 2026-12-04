#include "orb_platform_ota.h"
#include "orb_platform.h"
#include "orb_platform_fs.h"
#include "orb_platform_net.h"
#include "fonts/orb_fonts.h"
#include "media/orb_media.h"

#include "cJSON.h"

#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef ORB_APP_VERSION
#define ORB_APP_VERSION "dev-sim"
#endif

#define SIM_OTA_KV_MANIFEST    "ota_manifest"
#define SIM_OTA_ESP_MAGIC      0xE9u
#define SIM_OTA_ESP32S3_CHIP   0x0009u
#define SIM_OTA_APP_DESC_MAGIC 0xABCD5432u
#define SIM_OTA_EXPECTED_PROJ  "orb_badge"
#define SIM_OTA_ORBA_MAGIC     0x4142524Fu
#define SIM_OTA_APP_HDR_MIN    288u /* 24 + 8 + 256 */
#define SIM_OTA_MAX_APP_SIZE   (3584u * 1024u) /* 3.5 MiB */
#define SIM_OTA_MAX_ASSETS_SZ  (2048u * 1024u) /* 2.0 MiB */

/* ============================================================================
 * Portable FIPS 180-4 SHA-256 (zero OS crypto dependencies; works on macOS/Linux)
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
 * Simulator OTA State
 * ============================================================================ */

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

typedef struct {
    bool             active;
    orb_ota_target_t target;
    size_t           expected_size;
    size_t           received;
    char             expected_sha256[65];
    char             expected_version[32];
    sha256_ctx_t     sha;
    uint8_t          hdr[320];
    size_t           hdr_len;
    bool             hdr_checked;
    char             parsed_version[32];
    uint8_t         *assets_buf;
    size_t           assets_cap;
    uint8_t          last_pct;
} sim_ota_stream_t;

static sim_ota_stream_t s_st;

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

static bool normalize_hex64(const char *in, char out[65])
{
    if (!in || !in[0]) { out[0] = '\0'; return true; }
    if (strlen(in) != 64) return false;
    for (size_t i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char)in[i])) return false;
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

static bool validate_orba_buffer(const uint8_t *buf, size_t size,
                                 uint32_t *out_ver, uint32_t *out_crc32,
                                 char *err_buf, size_t err_sz)
{
    if (!buf || size < 20u || size > SIM_OTA_MAX_ASSETS_SZ) {
        set_err(err_buf, err_sz, "assets.bin 大小无效");
        return false;
    }
    uint32_t magic      = rd_u32_le(buf + 0);
    uint32_t ver        = rd_u32_le(buf + 4);
    uint32_t file_count = rd_u32_le(buf + 8);
    uint32_t total_size = rd_u32_le(buf + 12);
    uint32_t expect_crc = rd_u32_le(buf + 16);

    if (magic != SIM_OTA_ORBA_MAGIC) {
        set_err(err_buf, err_sz, "无效的 assets.bin（非 ORBA 格式）");
        return false;
    }
    if (ver != ORB_ASSETS_SCHEMA_VERSION) {
        set_err(err_buf, err_sz, "assets 版本与当前固件不匹配");
        return false;
    }
    if (file_count < 4u || file_count > 32u || total_size != size ||
        20u + (size_t)file_count * 40u > total_size) {
        set_err(err_buf, err_sz, "ORBA 条目表异常");
        return false;
    }

    bool found[ORB_FONT_ID_COUNT] = {false};
    for (uint32_t i = 0; i < file_count; i++) {
        const uint8_t *e = buf + 20u + (size_t)i * 40u;
        char name[33];
        memcpy(name, e, 32u);
        name[32] = '\0';
        uint32_t ofs = rd_u32_le(e + 32u);
        uint32_t sz  = rd_u32_le(e + 36u);
        if (ofs < 20u + (size_t)file_count * 40u || ofs > total_size || sz < 48u || sz > total_size - ofs) {
            set_err(err_buf, err_sz, "ORBA 字体条目越界");
            return false;
        }
        for (int id = 0; id < ORB_FONT_ID_COUNT; id++) {
            const char *fn = orb_fonts_filename((orb_font_id_t)id);
            if (fn && strcmp(name, fn) == 0) found[id] = true;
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
    if (out_ver) *out_ver = ver;
    if (out_crc32) *out_crc32 = expect_crc;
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

/* ---- Public API ---- */

void orb_ota_init(void)
{
    pthread_mutex_lock(&s_mu);
    if (s_inited) {
        pthread_mutex_unlock(&s_mu);
        return;
    }
    memset(&s_status, 0, sizeof(s_status));
    memset(&s_st, 0, sizeof(s_st));
    snprintf(s_status.running_version, sizeof(s_status.running_version), "%s", ORB_APP_VERSION);
    snprintf(s_status.running_slot, sizeof(s_status.running_slot), "sim");
    s_status.assets_version = ORB_ASSETS_SCHEMA_VERSION;
    s_status.assets_crc32   = 0;
    s_status.assets_valid   = orb_fonts_is_ready();
    s_status.pending_verify = false;
    s_status.state          = ORB_OTA_STATE_IDLE;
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
        orb_platform_kv_erase(SIM_OTA_KV_MANIFEST);
        return true;
    }
    if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) return false;
    if (strlen(url) >= 240) return false;
    return orb_platform_kv_set_str(SIM_OTA_KV_MANIFEST, url);
}

int orb_ota_stream_begin(orb_ota_target_t target,
                         size_t total_size,
                         const char *expected_sha256,
                         const char *expected_version,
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
    if (!normalize_hex64(expected_sha256, norm_sha)) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "SHA256 校验值格式无效");
        return ORB_OTA_ERR_INVALID;
    }

    memset(&s_st, 0, sizeof(s_st));
    s_st.target = target;
    s_st.expected_size = total_size;
    snprintf(s_st.expected_sha256, sizeof(s_st.expected_sha256), "%s", norm_sha);
    if (expected_version && expected_version[0]) {
        snprintf(s_st.expected_version, sizeof(s_st.expected_version), "%s", expected_version);
    }

    if (target == ORB_OTA_TARGET_APP) {
        if (total_size > 0 && total_size > SIM_OTA_MAX_APP_SIZE) {
            pthread_mutex_unlock(&s_mu);
            set_err(err_buf, err_sz, "固件超出 3.5 MB 分区大小");
            return ORB_OTA_ERR_SPACE;
        }
    } else if (target == ORB_OTA_TARGET_ASSETS) {
        if (total_size < 20u || total_size > SIM_OTA_MAX_ASSETS_SZ) {
            pthread_mutex_unlock(&s_mu);
            set_err(err_buf, err_sz, "assets.bin 大小无效或超出 2 MB");
            return ORB_OTA_ERR_SPACE;
        }
        s_st.assets_buf = (uint8_t *)malloc(total_size);
        if (!s_st.assets_buf) {
            pthread_mutex_unlock(&s_mu);
            set_err(err_buf, err_sz, "内存不足");
            return ORB_OTA_ERR_NOMEM;
        }
        s_st.assets_cap = total_size;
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
    s_status.target_version[0] = '\0';
    set_status_locked(ORB_OTA_STATE_FLASHING, 0,
                      target == ORB_OTA_TARGET_APP ? "正在写入固件" : "正在写入字库",
                      NULL);
    pthread_mutex_unlock(&s_mu);
    return ORB_OTA_OK;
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
        free(s_st.assets_buf); s_st.assets_buf = NULL; s_st.active = false;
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
            s_st.active = false;
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_HEADER;
        }
    } else {
        if (s_st.received + len > s_st.assets_cap) {
            free(s_st.assets_buf); s_st.assets_buf = NULL; s_st.active = false;
            set_err(err_buf, err_sz, "assets 缓冲溢出");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_SPACE;
        }
        memcpy(s_st.assets_buf + s_st.received, data, len);
    }

    sha256_update(&s_st.sha, data, len);
    s_st.received += len;
    s_status.bytes_done = s_st.received;

    if (s_st.expected_size > 0) {
        uint8_t pct = (uint8_t)((s_st.received * 95u) / s_st.expected_size);
        if (pct > 95u) pct = 95u;
        if (pct >= s_st.last_pct + 2u || s_st.received == s_st.expected_size) {
            s_st.last_pct = pct;
            set_status_locked(ORB_OTA_STATE_FLASHING, pct,
                              s_st.target == ORB_OTA_TARGET_APP ? "正在写入固件" : "正在写入字库",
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

    set_status_locked(ORB_OTA_STATE_VERIFYING, 96, "正在校验", NULL);

    if (s_st.expected_size > 0 && s_st.received != s_st.expected_size) {
        free(s_st.assets_buf); s_st.assets_buf = NULL; s_st.active = false;
        set_err(err_buf, err_sz, "传输不完整");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
        pthread_mutex_unlock(&s_mu);
        return ORB_OTA_ERR_IO;
    }

    uint8_t digest[32];
    sha256_final(&s_st.sha, digest);
    char got_sha[65];
    sha256_hex(digest, got_sha);

    if (s_st.expected_sha256[0] != '\0' && strcmp(got_sha, s_st.expected_sha256) != 0) {
        free(s_st.assets_buf); s_st.assets_buf = NULL; s_st.active = false;
        set_err(err_buf, err_sz, "SHA256 校验失败");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
        pthread_mutex_unlock(&s_mu);
        return ORB_OTA_ERR_SHA256;
    }

    if (s_st.target == ORB_OTA_TARGET_APP) {
        if (!s_st.hdr_checked) {
            s_st.active = false;
            set_err(err_buf, err_sz, "固件镜像过小或头无效");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            pthread_mutex_unlock(&s_mu);
            return ORB_OTA_ERR_HEADER;
        }
        if (out_new_version && ver_sz > 0) snprintf(out_new_version, ver_sz, "%s", s_st.parsed_version);
        if (out_sha256 && sha_sz > 0) snprintf(out_sha256, sha_sz, "%s", got_sha);

        s_st.active = false;
        s_status.reboot_required = true;
        set_status_locked(ORB_OTA_STATE_READY_REBOOT, 100, "完成 · 请重启", NULL);
        printf("[sim_ota] App OTA verified OK: version=%s size=%zu sha256=%.16s...\n",
               s_st.parsed_version, s_st.received, got_sha);
        fflush(stdout);
        pthread_mutex_unlock(&s_mu);
        return ORB_OTA_OK;
    }

    /* ORB_OTA_TARGET_ASSETS */
    uint32_t aver = 0, acrc = 0;
    if (!validate_orba_buffer(s_st.assets_buf, s_st.received, &aver, &acrc, err_buf, err_sz)) {
        free(s_st.assets_buf); s_st.assets_buf = NULL; s_st.active = false;
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库校验失败", err_buf);
        pthread_mutex_unlock(&s_mu);
        return ORB_OTA_ERR_ASSETS_CRC;
    }

    free(s_st.assets_buf);
    s_st.assets_buf = NULL;
    s_st.active = false;
    s_status.assets_version = aver;
    s_status.assets_crc32   = acrc;
    s_status.assets_valid   = true;
    s_status.reboot_required = true;
    if (out_new_version && ver_sz > 0) snprintf(out_new_version, ver_sz, "assets-v%u", (unsigned)aver);
    if (out_sha256 && sha_sz > 0) snprintf(out_sha256, sha_sz, "%s", got_sha);
    set_status_locked(ORB_OTA_STATE_READY_REBOOT, 100, "字库就绪 · 请重启", NULL);
    printf("[sim_ota] Assets OTA verified OK: ver=%u crc=0x%08x sha256=%.16s...\n",
           (unsigned)aver, (unsigned)acrc, got_sha);
    fflush(stdout);
    pthread_mutex_unlock(&s_mu);
    return ORB_OTA_OK;
}

void orb_ota_stream_abort(void)
{
    pthread_mutex_lock(&s_mu);
    free(s_st.assets_buf);
    s_st.assets_buf = NULL;
    if (s_st.active) {
        s_st.active = false;
        if (s_status.state != ORB_OTA_STATE_ERROR) {
            set_status_locked(ORB_OTA_STATE_IDLE, 0, "", NULL);
        }
    }
    pthread_mutex_unlock(&s_mu);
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

    if (!cJSON_IsString(japp_url) || !japp_url->valuestring[0] ||
        !cJSON_IsString(japp_sha) || !normalize_hex64(japp_sha->valuestring, out->app_sha256) ||
        out->app_sha256[0] == '\0') {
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
                              ? (uint32_t)jmin_a->valuedouble : ORB_ASSETS_SCHEMA_VERSION;
    snprintf(out->app_url, sizeof(out->app_url), "%s", japp_url->valuestring);
    out->app_size = (cJSON_IsNumber(japp_sz) && japp_sz->valuedouble > 0)
                    ? (size_t)japp_sz->valuedouble : 0;

    if (cJSON_IsObject(jas)) {
        const cJSON *ja_url = cJSON_GetObjectItemCaseSensitive(jas, "url");
        const cJSON *ja_sz  = cJSON_GetObjectItemCaseSensitive(jas, "size");
        const cJSON *ja_sha = cJSON_GetObjectItemCaseSensitive(jas, "sha256");
        const cJSON *ja_ver = cJSON_GetObjectItemCaseSensitive(jas, "version");
        const cJSON *ja_crc = cJSON_GetObjectItemCaseSensitive(jas, "crc32");

        if (cJSON_IsString(ja_url) && ja_url->valuestring[0] &&
            cJSON_IsString(ja_sha) && normalize_hex64(ja_sha->valuestring, out->assets_sha256) &&
            out->assets_sha256[0] != '\0') {
            out->has_assets = true;
            snprintf(out->assets_url, sizeof(out->assets_url), "%s", ja_url->valuestring);
            out->assets_size = (cJSON_IsNumber(ja_sz) && ja_sz->valuedouble > 0)
                               ? (size_t)ja_sz->valuedouble : 0;
            out->assets_version = (cJSON_IsNumber(ja_ver) && ja_ver->valuedouble >= 1.0)
                                  ? (uint32_t)ja_ver->valuedouble : ORB_ASSETS_SCHEMA_VERSION;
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

    orb_http_header_t hdrs[2] = {
        { "User-Agent", "moss-orb-badge-ota/1.0" },
        { "Accept", "application/json" },
    };
    orb_http_response_t resp = {0};
    int rc = orb_http_get_to_mem(url, hdrs, 2, 10000, 20000, 32768, &resp);
    if (rc != ORB_NET_OK || !resp.body) {
        orb_http_response_free(&resp);
        set_err(err_buf, err_sz, "拉取 manifest.json 失败");
        return ORB_OTA_ERR_NET;
    }
    if (resp.status_code != 200) {
        char msg[80];
        snprintf(msg, sizeof(msg), "manifest 请求返回 HTTP %d", resp.status_code);
        orb_http_response_free(&resp);
        set_err(err_buf, err_sz, msg);
        return ORB_OTA_ERR_NET;
    }

    orb_ota_status_t cur;
    orb_ota_get_status(&cur);
    int prc = parse_manifest_json((const char *)resp.body, &cur, out, err_buf, err_sz);
    orb_http_response_free(&resp);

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
                               const char *expected_ver, char *err_buf, size_t err_sz)
{
    orb_http_header_t hdr = { "User-Agent", "moss-orb-badge-ota/1.0" };
    orb_http_response_t resp = {0};
    size_t cap = target == ORB_OTA_TARGET_APP ? SIM_OTA_MAX_APP_SIZE : SIM_OTA_MAX_ASSETS_SZ;
    int hrc = orb_http_get_to_mem(url, &hdr, 1, 10000, 60000, cap, &resp);
    if (hrc != ORB_NET_OK || resp.status_code != 200 || !resp.body || resp.body_len == 0) {
        orb_http_response_free(&resp);
        set_err(err_buf, err_sz, "下载升级包失败");
        return ORB_OTA_ERR_NET;
    }

    size_t total = expected_size > 0 ? expected_size : resp.body_len;
    int rc = orb_ota_stream_begin(target, total, expected_sha, expected_ver, err_buf, err_sz);
    if (rc == ORB_OTA_OK) {
        size_t pos = 0;
        while (pos < resp.body_len && rc == ORB_OTA_OK) {
            size_t chunk = resp.body_len - pos;
            if (chunk > 8192u) chunk = 8192u;
            rc = orb_ota_stream_write(resp.body + pos, chunk, err_buf, err_sz);
            pos += chunk;
        }
        if (rc == ORB_OTA_OK) {
            char v[32] = "", s[65] = "";
            rc = orb_ota_stream_end(v, sizeof(v), s, sizeof(s), err_buf, err_sz);
        } else {
            orb_ota_stream_abort();
        }
    }
    orb_http_response_free(&resp);
    return rc;
}

static void *sim_online_thread(void *arg)
{
    char *url = (char *)arg;
    char err[96] = "";

    pthread_mutex_lock(&s_mu);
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

    if (man.assets_update_needed && man.has_assets) {
        rc = sim_download_target(man.assets_url, ORB_OTA_TARGET_ASSETS,
                                 man.assets_size, man.assets_sha256, NULL, err, sizeof(err));
        if (rc != ORB_OTA_OK) {
            pthread_mutex_lock(&s_mu);
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库失败", err);
            s_online_running = false;
            pthread_mutex_unlock(&s_mu);
            return NULL;
        }
    }

    rc = sim_download_target(man.app_url, ORB_OTA_TARGET_APP,
                             man.app_size, man.app_sha256, man.version, err, sizeof(err));
    if (rc != ORB_OTA_OK) {
        pthread_mutex_lock(&s_mu);
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "固件失败", err);
    }

    pthread_mutex_lock(&s_mu);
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
    char *url = (char *)calloc(1, 256);
    if (!url) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "内存不足");
        return ORB_OTA_ERR_NOMEM;
    }
    if (url_override && url_override[0]) snprintf(url, 256, "%s", url_override);
    else orb_ota_get_manifest_url(url, 256);

    s_online_running = true;
    pthread_t th;
    if (pthread_create(&th, NULL, sim_online_thread, url) != 0) {
        s_online_running = false;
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

bool orb_ota_apply_pending_assets_on_boot(void)
{
    return false; /* Simulator reads assets/fonts .bin files directly */
}

bool orb_ota_is_pending_verify(void)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    bool p = s_status.pending_verify;
    pthread_mutex_unlock(&s_mu);
    return p;
}

bool orb_ota_run_boot_self_test(const orb_ota_self_test_t *checks)
{
    (void)checks;
    pthread_mutex_lock(&s_mu);
    s_status.pending_verify = false;
    pthread_mutex_unlock(&s_mu);
    return true;
}

static void *sim_reboot_thread(void *arg)
{
    uint32_t delay_ms = (uint32_t)(uintptr_t)arg;
    if (delay_ms > 0) orb_net_sleep_ms(delay_ms);

    pthread_mutex_lock(&s_mu);
    if (s_status.target_version[0] != '\0') {
        snprintf(s_status.running_version, sizeof(s_status.running_version),
                 "%s", s_status.target_version);
    }
    s_status.reboot_required = false;
    s_status.state = ORB_OTA_STATE_IDLE;
    s_status.progress_pct = 0;
    s_status.stage[0] = '\0';
    char ver[32];
    snprintf(ver, sizeof(ver), "%s", s_status.running_version);
    void (*cb)(const char *, void *) = s_reboot_cb;
    void *ud = s_reboot_ud;
    pthread_mutex_unlock(&s_mu);

    uint32_t cnt = atomic_fetch_add(&s_reboot_count, 1u) + 1u;
    printf("[sim_ota] SIMULATED REBOOT #%u -> now running version=%s\n", (unsigned)cnt, ver);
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
