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
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef ORB_APP_VERSION
#define ORB_APP_VERSION "dev-sim"
#endif

/* NVS/KV keys (matching firmware/components/orb_ota/orb_ota.c verbatim) */
#define SIM_OTA_KV_MANIFEST    "ota_manifest"
#define SIM_OTA_KV_TXN_BLOB    "ota_txn"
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

#define SIM_TXN_REC_MAGIC      0x4F54584Eu /* "OTXN" */
#define SIM_TXN_REC_VER        ORB_OTA_TXN_PROTOCOL_VERSION
#define SIM_TXN_FLAG_HAS_APP     (1u << 0)
#define SIM_TXN_FLAG_HAS_AS      (1u << 1)
#define SIM_TXN_FLAG_HAS_BAK     (1u << 2)
#define SIM_TXN_FLAG_REQUIRE_BAK (1u << 3)

typedef enum {
    ASSETS_INSPECT_VALID = 0,
    ASSETS_INSPECT_INVALID,
    ASSETS_INSPECT_ERR_CHECK,
} assets_inspect_result_t;

/* 168-byte self-checksumming OTA transaction record (matches firmware verbatim). */
typedef struct {
    uint32_t magic;
    uint32_t proto_ver;
    uint32_t state;
    uint32_t flags;
    char     target_slot[16];
    char     prev_slot[16];
    uint8_t  app_sha[32];
    uint32_t app_size;
    uint8_t  assets_sha[32];
    uint32_t assets_res_ver;
    uint32_t assets_crc32;
    uint8_t  bak_sha[32];
    uint32_t bak_size;
    uint32_t bak_ver;
    uint32_t crc32;
} sim_txn_record_t;

typedef struct {
    uint32_t ota_seq;   /* UINT32_MAX = erased/empty; valid >= 1 -> slot = (ota_seq - 1) % 2 */
    uint32_t ota_state; /* sim_ota_img_state_t */
    uint32_t crc;       /* IEEE CRC32 of ota_seq */
} sim_otadata_sector_t;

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
    const char *label;
    bool        has_image;
    char        version[32];
    char        sha256[65];
    size_t      size;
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
    bool                 active;
    orb_ota_txn_handle_t owner_handle;
    bool                 defer_commit;
    orb_ota_target_t     target;
    size_t               expected_size;
    size_t               received;
    char                 expected_sha256[65];
    char                 expected_version[32];
    uint32_t             expected_assets_res_ver;
    uint32_t             min_assets_res_ver;
    uint32_t             expected_assets_crc32;
    uint64_t             required_media_bytes;
    sha256_ctx_t         sha;
    uint8_t              hdr[320];
    size_t               hdr_len;
    bool                 hdr_checked;
    char                 parsed_version[32];
    int                  update_slot_idx;
    bool                 verify_buf_mode;
    orb_fs_file_t       *stage_fp;
    uint8_t             *verify_buf;
    size_t               verify_cap;
    uint8_t              last_pct;
} sim_ota_stream_t;

static pthread_mutex_t       s_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t        s_owner_cv = PTHREAD_COND_INITIALIZER;
static bool                  s_inited = false;
static orb_ota_status_t      s_status;
static orb_ota_manifest_t    s_last_manifest;
static bool                  s_has_last_manifest = false;
static orb_ota_progress_cb_t s_prog_cb = NULL;
static void                 *s_prog_ud = NULL;
static atomic_uint           s_reboot_count = 0;
static void                (*s_reboot_cb)(const char *new_version, void *ud) = NULL;
static void                 *s_reboot_ud = NULL;
static orb_ota_owner_t       s_owner = ORB_OTA_OWNER_NONE;
static orb_ota_txn_handle_t  s_txn_handle = ORB_OTA_TXN_HANDLE_INVALID;
static orb_ota_txn_handle_t  s_manual_handle = ORB_OTA_TXN_HANDLE_INVALID;
static uint32_t              s_next_handle_seq = 1u;
static bool                  s_ready_boot_switched = false;
static bool                  s_ready_has_assets = false;
static int                   s_pending_boot_slot = -1;
static bool                  s_has_pending_txn = false;
static sim_txn_record_t      s_pending_txn;
static bool                  s_online_running = false;
static bool                  s_reboot_scheduled = false;
static atomic_bool           s_cancel_requested = false;
static bool                  s_boot_assets_apply_failed = false;
static bool                  s_boot_media_mount_failed = false;
static uint32_t              s_sim_txn_proto_ver = ORB_OTA_TXN_PROTOCOL_VERSION;
static bool                  s_otadata_write_fail = false;
static int                   s_assets_inspect_fault = 0;

static sim_app_slot_t        s_slots[2] = {
    { .label = "ota_0", .has_image = true,  .version = ORB_APP_VERSION },
    { .label = "ota_1", .has_image = false, .version = "" },
};
static sim_otadata_sector_t  s_otadata[2] = {
    { .ota_seq = UINT32_MAX, .ota_state = SIM_OTA_IMG_UNDEFINED, .crc = UINT32_MAX },
    { .ota_seq = UINT32_MAX, .ota_state = SIM_OTA_IMG_UNDEFINED, .crc = UINT32_MAX },
};
static bool                  s_otadata_inited = false;
static int                   s_running_slot = 0;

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

static orb_ota_txn_handle_t alloc_handle_locked(void)
{
    uint32_t h = s_next_handle_seq++;
    if (h == ORB_OTA_TXN_HANDLE_INVALID) h = s_next_handle_seq++;
    return h;
}

static bool hex64_to_bytes(const char *hex, uint8_t out[32])
{
    if (!hex || strlen(hex) != 64 || !out) return false;
    for (int i = 0; i < 32; i++) {
        int hi = hex[i * 2];
        int lo = hex[i * 2 + 1];
        if (!isxdigit((unsigned char)hi) || !isxdigit((unsigned char)lo)) return false;
        hi = isdigit((unsigned char)hi) ? (hi - '0') : (tolower((unsigned char)hi) - 'a' + 10);
        lo = isdigit((unsigned char)lo) ? (lo - '0') : (tolower((unsigned char)lo) - 'a' + 10);
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

static bool kv_erase_i32_checked(const char *key)
{
    orb_kv_err_t er = orb_platform_kv_erase_ex(key);
    if (er != ORB_KV_OK && er != ORB_KV_NOT_FOUND) return false;
    int32_t v = 0;
    return orb_platform_kv_get_i32_ex(key, &v) == ORB_KV_NOT_FOUND;
}

static bool kv_erase_str_checked(const char *key)
{
    orb_kv_err_t er = orb_platform_kv_erase_ex(key);
    if (er != ORB_KV_OK && er != ORB_KV_NOT_FOUND) return false;
    char tmp[8];
    orb_kv_err_t gr = orb_platform_kv_get_str_ex(key, tmp, sizeof(tmp));
    memset(tmp, 0, sizeof(tmp));
    return gr == ORB_KV_NOT_FOUND;
}

static bool kv_erase_blob_checked(const char *key)
{
    orb_kv_err_t er = orb_platform_kv_erase_ex(key);
    if (er != ORB_KV_OK && er != ORB_KV_NOT_FOUND) return false;
    uint8_t probe[1];
    size_t sz = sizeof(probe);
    return orb_platform_kv_get_blob_ex(key, probe, &sz) == ORB_KV_NOT_FOUND;
}

static bool clear_txn_kv_checked(void)
{
    bool ok = true;
    ok &= kv_erase_blob_checked(SIM_OTA_KV_TXN_BLOB);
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

static bool txn_save_and_verify(const sim_txn_record_t *rec)
{
    if (!rec) return false;
    sim_txn_record_t copy = *rec;
    copy.magic     = SIM_TXN_REC_MAGIC;
    copy.proto_ver = SIM_TXN_REC_VER;
    copy.crc32     = orb_media_crc32(&copy, offsetof(sim_txn_record_t, crc32));

    if (orb_platform_kv_set_blob_ex(SIM_OTA_KV_TXN_BLOB, &copy, sizeof(copy)) != ORB_KV_OK) {
        return false;
    }

    sim_txn_record_t rb;
    size_t rb_sz = sizeof(rb);
    if (orb_platform_kv_get_blob_ex(SIM_OTA_KV_TXN_BLOB, &rb, &rb_sz) != ORB_KV_OK ||
        rb_sz != sizeof(rb) ||
        memcmp(&rb, &copy, sizeof(copy)) != 0) {
        return false;
    }
    return true;
}

static bool txn_load(sim_txn_record_t *out, bool *out_io_err)
{
    if (out_io_err) *out_io_err = false;
    if (!out) return false;
    memset(out, 0, sizeof(*out));

    size_t sz = sizeof(*out);
    orb_kv_err_t rc = orb_platform_kv_get_blob_ex(SIM_OTA_KV_TXN_BLOB, out, &sz);
    if (rc == ORB_KV_NOT_FOUND) {
        return false;
    }
    if (rc != ORB_KV_OK) {
        if (out_io_err) *out_io_err = true;
        return false;
    }
    uint32_t calc_crc = orb_media_crc32(out, offsetof(sim_txn_record_t, crc32));
    if (sz != sizeof(*out) ||
        out->magic != SIM_TXN_REC_MAGIC ||
        out->proto_ver != SIM_TXN_REC_VER ||
        out->crc32 != calc_crc) {
        memset(out, 0, sizeof(*out));
        if (out_io_err) *out_io_err = true;
        return false;
    }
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

static bool consume_fault(sim_ota_fault_t want)
{
    if (s_fault == want) {
        s_fault = SIM_OTA_FAULT_NONE;
        return true;
    }
    return false;
}

/* ============================================================================
 * Authentic ESP-IDF v5.5.5 Two-Sector otadata Model
 * Mirrors components/app_update/esp_ota_ops.c,
 * components/bootloader_support/src/bootloader_utility.c, and
 * components/bootloader_support/src/bootloader_common_loader.c.
 * ============================================================================ */

static uint32_t sim_otadata_crc(const sim_otadata_sector_t *s)
{
    return orb_media_crc32(&s->ota_seq, sizeof(s->ota_seq));
}

static bool sim_otadata_is_invalid(const sim_otadata_sector_t *s)
{
    return s->ota_seq == UINT32_MAX ||
           s->ota_state == SIM_OTA_IMG_INVALID ||
           s->ota_state == SIM_OTA_IMG_ABORTED;
}

static bool sim_otadata_is_valid(const sim_otadata_sector_t *s)
{
    return !sim_otadata_is_invalid(s) && s->crc == sim_otadata_crc(s);
}

static int sim_otadata_get_active(const sim_otadata_sector_t two[2])
{
    bool v0 = sim_otadata_is_valid(&two[0]);
    bool v1 = sim_otadata_is_valid(&two[1]);
    if (v0 && v1) {
        return (two[0].ota_seq >= two[1].ota_seq) ? 0 : 1;
    }
    if (v0) return 0;
    if (v1) return 1;
    return -1;
}

static void sim_otadata_init_default_locked(void)
{
    /* Mirrors bootloader_utility.c set_actual_ota_seq(bs, 0) after first boot on ota_0 */
    s_otadata[0].ota_seq   = 1u;
    s_otadata[0].ota_state = SIM_OTA_IMG_VALID;
    s_otadata[0].crc       = sim_otadata_crc(&s_otadata[0]);
    s_otadata[1].ota_seq   = UINT32_MAX;
    s_otadata[1].ota_state = SIM_OTA_IMG_UNDEFINED;
    s_otadata[1].crc       = UINT32_MAX;
    s_otadata_inited       = true;
}

static void sim_otadata_ensure_inited_locked(void)
{
    if (!s_otadata_inited) {
        sim_otadata_init_default_locked();
    }
}

static int sim_otadata_get_boot_slot_locked(void)
{
    sim_otadata_ensure_inited_locked();
    int active = sim_otadata_get_active(s_otadata);
    if (active == -1) return 0;
    return (int)((s_otadata[active].ota_seq - 1u) % 2u);
}

static bool sim_otadata_get_slot_state_locked(int slot_idx, sim_ota_img_state_t *out_state)
{
    sim_otadata_ensure_inited_locked();
    if (!out_state || slot_idx < 0 || slot_idx > 1) return false;
    bool found = false;
    uint32_t best_seq = 0;
    for (int i = 0; i < 2; i++) {
        if (s_otadata[i].ota_seq != UINT32_MAX &&
            s_otadata[i].crc == sim_otadata_crc(&s_otadata[i]) &&
            (int)((s_otadata[i].ota_seq - 1u) % 2u) == slot_idx) {
            if (!found || s_otadata[i].ota_seq >= best_seq) {
                best_seq = s_otadata[i].ota_seq;
                *out_state = (sim_ota_img_state_t)s_otadata[i].ota_state;
                found = true;
            }
        }
    }
    return found;
}

static bool sim_otadata_set_boot_partition_locked(int target_slot)
{
    sim_otadata_ensure_inited_locked();
    if (target_slot < 0 || target_slot > 1 || !s_slots[target_slot].has_image) {
        return false;
    }
    if (s_otadata_write_fail) {
        return false;
    }
    int active = sim_otadata_get_active(s_otadata);
    if (active != -1) {
        uint32_t seq = s_otadata[active].ota_seq;
        uint32_t i = 0;
        uint32_t rem = (uint32_t)(target_slot + 1) % 2u;
        while (seq > rem + i * 2u) {
            i++;
        }
        int next = (~active) & 1;
        s_otadata[next].ota_seq   = rem + i * 2u;
        s_otadata[next].ota_state = SIM_OTA_IMG_NEW; /* CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE */
        s_otadata[next].crc       = sim_otadata_crc(&s_otadata[next]);
    } else {
        s_otadata[0].ota_seq   = (uint32_t)target_slot + 1u;
        s_otadata[0].ota_state = SIM_OTA_IMG_NEW;
        s_otadata[0].crc       = sim_otadata_crc(&s_otadata[0]);
    }
    return true;
}

static bool sim_otadata_mark_valid_locked(void)
{
    sim_otadata_ensure_inited_locked();
    int active = sim_otadata_get_active(s_otadata);
    if (active == -1) return false;
    if (s_otadata[active].ota_state != SIM_OTA_IMG_VALID) {
        if (s_otadata_write_fail) return false;
        s_otadata[active].ota_state = SIM_OTA_IMG_VALID;
        s_otadata[active].crc       = sim_otadata_crc(&s_otadata[active]);
    }
    return true;
}

static bool sim_otadata_rollback_possible_locked(void)
{
    sim_otadata_ensure_inited_locked();
    int active = sim_otadata_get_active(s_otadata);
    if (active == -1) return false;
    int last = (~active) & 1;
    if (!sim_otadata_is_valid(&s_otadata[last])) return false;
    int slot = (int)((s_otadata[last].ota_seq - 1u) % 2u);
    return s_slots[slot].has_image;
}

static bool sim_otadata_mark_invalid_rollback_locked(void)
{
    if (!sim_otadata_rollback_possible_locked()) return false;
    if (s_otadata_write_fail) return false;
    int active = sim_otadata_get_active(s_otadata);
    s_otadata[active].ota_state = SIM_OTA_IMG_INVALID;
    s_otadata[active].crc       = sim_otadata_crc(&s_otadata[active]);
    return true;
}

static bool sim_otadata_invalidate_inactive_locked(void)
{
    sim_otadata_ensure_inited_locked();
    int active = sim_otadata_get_active(s_otadata);
    if (active == -1) return false;
    int inactive = (~active) & 1;
    if (s_otadata[inactive].ota_seq == UINT32_MAX ||
        s_otadata[inactive].crc != sim_otadata_crc(&s_otadata[inactive])) {
        return false;
    }
    int slot = (int)((s_otadata[inactive].ota_seq - 1u) % 2u);
    if (slot == s_running_slot) return false;
    if (s_otadata_write_fail) return false;
    s_otadata[inactive].ota_seq   = UINT32_MAX;
    s_otadata[inactive].ota_state = SIM_OTA_IMG_UNDEFINED;
    s_otadata[inactive].crc       = UINT32_MAX;
    return true;
}

static bool revert_boot_partition_to_running_locked(void)
{
    sim_otadata_ensure_inited_locked();
    if (sim_otadata_get_boot_slot_locked() != s_running_slot) {
        if (!sim_otadata_set_boot_partition_locked(s_running_slot)) {
            return false;
        }
    }
    sim_ota_img_state_t run_st = SIM_OTA_IMG_UNDEFINED;
    if (!sim_otadata_get_slot_state_locked(s_running_slot, &run_st) ||
        run_st != SIM_OTA_IMG_VALID) {
        if (!sim_otadata_mark_valid_locked()) {
            return false;
        }
    }
    int other = 1 - s_running_slot;
    sim_ota_img_state_t other_st = SIM_OTA_IMG_UNDEFINED;
    if (sim_otadata_get_slot_state_locked(other, &other_st) &&
        other_st != SIM_OTA_IMG_INVALID &&
        other_st != SIM_OTA_IMG_ABORTED) {
        if (!sim_otadata_invalidate_inactive_locked()) {
            return false;
        }
    }
    run_st = SIM_OTA_IMG_UNDEFINED;
    if (sim_otadata_get_boot_slot_locked() != s_running_slot ||
        !sim_otadata_get_slot_state_locked(s_running_slot, &run_st) ||
        run_st != SIM_OTA_IMG_VALID) {
        return false;
    }
    other_st = SIM_OTA_IMG_UNDEFINED;
    if (sim_otadata_get_slot_state_locked(other, &other_st) &&
        other_st != SIM_OTA_IMG_INVALID &&
        other_st != SIM_OTA_IMG_ABORTED) {
        return false;
    }
    return true;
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

static bool is_url_allowed_with_limit(const char *url, size_t max_len)
{
    if (!url || url[0] == '\0') return false;
    size_t len = strlen(url);
    if (len < 10 || len >= max_len) return false;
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

bool orb_ota_is_url_allowed(const char *url)
{
    return is_url_allowed_with_limit(url, ORB_OTA_CONFIG_URL_MAX);
}

bool orb_ota_is_redirect_url_allowed(const char *url)
{
    return is_url_allowed_with_limit(url, ORB_OTA_REDIRECT_URL_MAX);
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
    return orb_ota_is_redirect_url_allowed(out_url);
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

static assets_inspect_result_t inspect_sim_assets_partition_locked(uint32_t *out_fmt, uint32_t *out_res,
                                                                   uint32_t *out_crc, size_t *out_sz)
{
    if (out_fmt) *out_fmt = 0;
    if (out_res) *out_res = 0;
    if (out_crc) *out_crc = 0;
    if (out_sz)  *out_sz  = 0;

    if (s_assets_inspect_fault != 0) {
        if (s_assets_inspect_fault > 0) s_assets_inspect_fault--;
        return ASSETS_INSPECT_ERR_CHECK;
    }

    if (!s_sim_assets_populated || !s_sim_assets_part || s_sim_assets_len < 20u) {
        return ASSETS_INSPECT_INVALID;
    }
    char dummy[64];
    if (!validate_orba_buffer(s_sim_assets_part, s_sim_assets_len, 0, 0, 0,
                              out_fmt, out_res, out_crc, dummy, sizeof(dummy))) {
        return ASSETS_INSPECT_INVALID;
    }
    if (out_sz) *out_sz = s_sim_assets_len;
    return ASSETS_INSPECT_VALID;
}

static bool backup_sim_assets_to_media_locked(char out_sha[65], size_t *out_sz, uint32_t *out_ver)
{
    uint32_t fmt = 0, res = 0, crc = 0;
    size_t sz = 0;
    if (inspect_sim_assets_partition_locked(&fmt, &res, &crc, &sz) != ASSETS_INSPECT_VALID) {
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
    if (inspect_sim_assets_partition_locked(&fmt, &res, &crc, &rsz) != ASSETS_INSPECT_VALID ||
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
    sim_otadata_ensure_inited_locked();
    const sim_app_slot_t *cur = &s_slots[s_running_slot];
    snprintf(s_status.running_version, sizeof(s_status.running_version), "%s",
             cur->version[0] ? cur->version : ORB_APP_VERSION);
    snprintf(s_status.running_slot, sizeof(s_status.running_slot), "%s", cur->label);
    sim_ota_img_state_t run_st = SIM_OTA_IMG_UNDEFINED;
    s_status.pending_verify = sim_otadata_get_slot_state_locked(s_running_slot, &run_st) &&
                              (run_st == SIM_OTA_IMG_PENDING_VERIFY);

    if (s_sim_assets_populated) {
        uint32_t fmt = 0, res = 0, crc = 0;
        size_t sz = 0;
        s_status.assets_valid   = (inspect_sim_assets_partition_locked(&fmt, &res, &crc, &sz) == ASSETS_INSPECT_VALID);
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

/* Forward declaration */
static void stream_cleanup_locked(void);

static bool can_reboot_locked(void)
{
    return (s_owner == ORB_OTA_OWNER_READY_REBOOT) &&
           (s_status.state == ORB_OTA_STATE_READY_REBOOT) &&
           s_status.reboot_required &&
           !s_online_running &&
           !s_st.active &&
           !s_reboot_scheduled;
}

uint32_t orb_ota_get_txn_protocol_version(void)
{
    pthread_mutex_lock(&s_mu);
    uint32_t v = s_sim_txn_proto_ver;
    pthread_mutex_unlock(&s_mu);
    return v;
}

void sim_ota_test_set_txn_protocol_version(uint32_t proto_ver)
{
    pthread_mutex_lock(&s_mu);
    s_sim_txn_proto_ver = (proto_ver == 0u) ? ORB_OTA_TXN_PROTOCOL_VERSION : proto_ver;
    pthread_mutex_unlock(&s_mu);
}

orb_ota_owner_t orb_ota_get_owner(void)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    orb_ota_owner_t o = s_owner;
    pthread_mutex_unlock(&s_mu);
    return o;
}

bool orb_ota_can_reboot(void)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    bool ok = can_reboot_locked();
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
    if (orb_reset_barrier_active()) return false;
    if (!url || url[0] == '\0') {
        return kv_erase_str_checked(SIM_OTA_KV_MANIFEST);
    }
    if (!orb_ota_is_url_allowed(url)) return false;
    return orb_platform_kv_set_str_ex(SIM_OTA_KV_MANIFEST, url) == ORB_KV_OK;
}

bool orb_ota_cancel_pending(void)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    if (s_owner == ORB_OTA_OWNER_NONE) {
        pthread_mutex_unlock(&s_mu);
        return true;
    }
    if (s_owner != ORB_OTA_OWNER_READY_REBOOT || s_reboot_scheduled) {
        pthread_mutex_unlock(&s_mu);
        return false;
    }

    bool need_revert = s_ready_boot_switched ||
                       (sim_otadata_get_boot_slot_locked() != s_running_slot);
    if (need_revert) {
        if (!revert_boot_partition_to_running_locked()) {
            pthread_mutex_unlock(&s_mu);
            return false;
        }
        s_ready_boot_switched = false;
    }

    bool ok = true;
    ok &= clear_txn_kv_checked();
    if (orb_platform_fs_is_ready()) {
        ok &= orb_platform_fs_remove(SIM_OTA_STAGE_TMP);
        ok &= orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        if (orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH)) {
            ok = false;
        }
    } else if (s_ready_has_assets) {
        ok = false;
    }

    if (ok) {
        s_owner               = ORB_OTA_OWNER_NONE;
        s_txn_handle          = ORB_OTA_TXN_HANDLE_INVALID;
        s_manual_handle       = ORB_OTA_TXN_HANDLE_INVALID;
        s_ready_boot_switched = false;
        s_ready_has_assets    = false;
        s_pending_boot_slot   = -1;
        s_has_pending_txn     = false;
        memset(&s_pending_txn, 0, sizeof(s_pending_txn));
        s_status.reboot_required = false;
        set_status_locked(ORB_OTA_STATE_IDLE, 0, "", NULL);
    }
    pthread_mutex_unlock(&s_mu);
    return ok;
}

bool orb_ota_quiesce_for_reset(uint32_t timeout_ms)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    if (s_owner == ORB_OTA_OWNER_REBOOTING || s_reboot_scheduled) {
        pthread_mutex_unlock(&s_mu);
        return false;
    }

    atomic_store(&s_cancel_requested, true);
    if (s_owner == ORB_OTA_OWNER_MANUAL) {
        stream_cleanup_locked();
        s_owner         = ORB_OTA_OWNER_NONE;
        s_txn_handle    = ORB_OTA_TXN_HANDLE_INVALID;
        s_manual_handle = ORB_OTA_TXN_HANDLE_INVALID;
    }

    if (s_online_running && timeout_ms > 0) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec  += (time_t)(timeout_ms / 1000u);
        ts.tv_nsec += (long)((timeout_ms % 1000u) * 1000000L);
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec  += 1;
            ts.tv_nsec -= 1000000000L;
        }
        while (s_online_running) {
            int rc = pthread_cond_timedwait(&s_owner_cv, &s_mu, &ts);
            if (rc == ETIMEDOUT) break;
        }
    }

    bool ok = (!s_online_running && !s_st.active);
    pthread_mutex_unlock(&s_mu);
    return ok;
}

bool orb_ota_factory_reset(void)
{
    if (!s_inited) orb_ota_init();
    if (!orb_ota_quiesce_for_reset(5000)) {
        return false;
    }

    pthread_mutex_lock(&s_mu);
    if (s_owner == ORB_OTA_OWNER_REBOOTING || s_reboot_scheduled ||
        s_online_running || s_st.active) {
        pthread_mutex_unlock(&s_mu);
        return false;
    }

    bool need_revert = s_ready_boot_switched ||
                       (sim_otadata_get_boot_slot_locked() != s_running_slot);
    if (need_revert) {
        if (!revert_boot_partition_to_running_locked()) {
            atomic_store(&s_cancel_requested, false);
            pthread_mutex_unlock(&s_mu);
            return false;
        }
        s_ready_boot_switched = false;
    }

    s_owner               = ORB_OTA_OWNER_RESETTING;
    s_txn_handle          = ORB_OTA_TXN_HANDLE_INVALID;
    s_manual_handle       = ORB_OTA_TXN_HANDLE_INVALID;
    s_ready_boot_switched = false;
    s_ready_has_assets    = false;
    s_pending_boot_slot   = -1;
    s_has_pending_txn     = false;
    memset(&s_pending_txn, 0, sizeof(s_pending_txn));
    s_has_last_manifest   = false;
    memset(&s_last_manifest, 0, sizeof(s_last_manifest));
    memset(&s_combo, 0, sizeof(s_combo));
    s_status.state           = ORB_OTA_STATE_IDLE;
    s_status.progress_pct    = 0;
    s_status.reboot_required = false;
    s_status.stage[0]        = '\0';
    s_status.error[0]        = '\0';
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

    pthread_mutex_lock(&s_mu);
    if (s_owner == ORB_OTA_OWNER_RESETTING) {
        s_owner = ORB_OTA_OWNER_NONE;
    }
    atomic_store(&s_cancel_requested, false);
    pthread_mutex_unlock(&s_mu);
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
    s_st.active       = false;
    s_st.owner_handle = ORB_OTA_TXN_HANDLE_INVALID;
}

static void release_manual_owner_locked(orb_ota_txn_handle_t handle)
{
    if (s_owner == ORB_OTA_OWNER_MANUAL && s_txn_handle == handle) {
        s_owner         = ORB_OTA_OWNER_NONE;
        s_txn_handle    = ORB_OTA_TXN_HANDLE_INVALID;
        s_manual_handle = ORB_OTA_TXN_HANDLE_INVALID;
    }
}

static int stream_begin_locked(orb_ota_txn_handle_t handle,
                               orb_ota_target_t target,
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
    if (handle == ORB_OTA_TXN_HANDLE_INVALID || handle != s_txn_handle ||
        (s_owner != ORB_OTA_OWNER_MANUAL && s_owner != ORB_OTA_OWNER_ONLINE)) {
        set_err(err_buf, err_sz, "OTA 事务句柄无效或已被占用");
        return ORB_OTA_ERR_BUSY;
    }
    if (s_st.active) {
        set_err(err_buf, err_sz, "已有 OTA 任务在进行中");
        return ORB_OTA_ERR_BUSY;
    }

    char norm_sha[65] = "";
    if (!normalize_hex64_required(expected_sha256, norm_sha)) {
        set_err(err_buf, err_sz, "缺少或无效的 SHA256 校验值");
        return ORB_OTA_ERR_INVALID;
    }

    memset(&s_st, 0, sizeof(s_st));
    s_st.owner_handle            = handle;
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
            set_err(err_buf, err_sz, "当前新固件尚未完成自检确认");
            return ORB_OTA_ERR_ROLLBACK_STATE;
        }
        if (total_size > 0 && total_size > SIM_OTA_MAX_APP_SIZE) {
            set_err(err_buf, err_sz, "固件超出 3.5 MB 分区大小");
            return ORB_OTA_ERR_SPACE;
        }
        s_st.update_slot_idx = 1 - s_running_slot;
        /* Mirrors esp_ota_begin(): invalidate inactive otadata slot before erasing candidate */
        (void)sim_otadata_invalidate_inactive_locked();
        s_slots[s_st.update_slot_idx].has_image = false;
        s_slots[s_st.update_slot_idx].version[0] = '\0';
        s_slots[s_st.update_slot_idx].sha256[0] = '\0';
        s_slots[s_st.update_slot_idx].size = 0;
    } else if (target == ORB_OTA_TARGET_ASSETS) {
        if (total_size < 20u || total_size > SIM_OTA_MAX_ASSETS_SZ) {
            set_err(err_buf, err_sz, "assets.bin 大小无效或超出 2 MB");
            return ORB_OTA_ERR_SPACE;
        }

        /* Blocker 4: Require persistent /media space; never overwrite installed assets in-place */
        uint64_t total_b = 0, free_b = 0;
        if (!sim_fs_get_space(&total_b, &free_b) || total_b == 0) {
            set_err(err_buf, err_sz, "/media 持久暂存不可用，已保留原字库");
            return ORB_OTA_ERR_SPACE;
        }
        (void)orb_platform_fs_remove(SIM_OTA_STAGE_TMP);
        (void)sim_fs_get_space(&total_b, &free_b);

        uint64_t need_b = (uint64_t)total_size + SIM_OTA_STAGE_MARGIN;
        if (defer_commit) {
            uint32_t cf = 0, cr = 0, cc = 0;
            size_t cur_sz = 0;
            assets_inspect_result_t ir = inspect_sim_assets_partition_locked(&cf, &cr, &cc, &cur_sz);
            if (ir == ASSETS_INSPECT_ERR_CHECK) {
                set_err(err_buf, err_sz, "检查当前字库分区失败，已拒绝组合升级");
                return ORB_OTA_ERR_IO;
            }
            if (ir == ASSETS_INSPECT_INVALID) {
                set_err(err_buf, err_sz, "当前字库无效无法创建回滚备份，请先单独修复字库");
                return ORB_OTA_ERR_ASSETS_CRC;
            }
            need_b = (uint64_t)total_size + (uint64_t)cur_sz + SIM_OTA_COMBO_MARGIN;
        }
        s_st.required_media_bytes = need_b;

        const uint64_t write_min_b = (uint64_t)total_size + 4096ULL;
        if (free_b >= need_b) {
            s_st.stage_fp = orb_platform_fs_open(SIM_OTA_STAGE_TMP, "wb");
            if (!s_st.stage_fp) {
                set_err(err_buf, err_sz, "无法创建 /media 暂存字库文件，已保留原字库");
                return ORB_OTA_ERR_SPACE;
            }
        } else {
            /* Never delete meeting notes before the new staged file is committed on disk */
            size_t notes_bytes = 0;
            if (free_b < write_min_b ||
                !orb_meeting_notes_total_bytes(NULL, &notes_bytes) ||
                free_b + (uint64_t)notes_bytes < need_b) {
                set_err(err_buf, err_sz, "/media 持久暂存空间不足，已保留原字库与纪要");
                return ORB_OTA_ERR_SPACE;
            }
            s_st.verify_buf = (uint8_t *)malloc(total_size);
            if (!s_st.verify_buf) {
                set_err(err_buf, err_sz, "内存不足");
                return ORB_OTA_ERR_NOMEM;
            }
            s_st.verify_cap = total_size;
            s_st.verify_buf_mode = true;
        }
    } else {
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
    return ORB_OTA_OK;
}

static int stream_write_locked(orb_ota_txn_handle_t handle,
                               const uint8_t *data, size_t len,
                               char *err_buf, size_t err_sz)
{
    if (!s_st.active || handle == ORB_OTA_TXN_HANDLE_INVALID ||
        handle != s_txn_handle || s_st.owner_handle != handle) {
        set_err(err_buf, err_sz, "OTA 会话未初始化或句柄不匹配");
        return ORB_OTA_ERR_INVALID;
    }
    if (atomic_load(&s_cancel_requested) || orb_reset_barrier_active()) {
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "OTA 已被取消或设备正在重置");
        return ORB_OTA_ERR_BUSY;
    }
    if (s_st.expected_size > 0 && s_st.received + len > s_st.expected_size) {
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "接收数据超出声明长度");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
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
            release_manual_owner_locked(handle);
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            return ORB_OTA_ERR_HEADER;
        }
    } else {
        if (!validate_assets_hdr_prefix_locked(err_buf, err_sz)) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库校验失败", err_buf);
            return ORB_OTA_ERR_ASSETS_CRC;
        }
        if (s_st.verify_buf_mode) {
            if (s_st.received + len > s_st.verify_cap) {
                stream_cleanup_locked();
                release_manual_owner_locked(handle);
                set_err(err_buf, err_sz, "assets 缓冲溢出");
                set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
                return ORB_OTA_ERR_SPACE;
            }
            memcpy(s_st.verify_buf + s_st.received, data, len);
        } else {
            if (orb_platform_fs_write(s_st.stage_fp, data, len) != len) {
                stream_cleanup_locked();
                release_manual_owner_locked(handle);
                set_err(err_buf, err_sz, "写入暂存字库失败");
                set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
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
    return ORB_OTA_OK;
}

static int stream_end_locked(orb_ota_txn_handle_t handle,
                             char *out_new_version, size_t ver_sz,
                             char *out_sha256, size_t sha_sz,
                             char *err_buf, size_t err_sz)
{
    if (!s_st.active || handle == ORB_OTA_TXN_HANDLE_INVALID ||
        handle != s_txn_handle || s_st.owner_handle != handle) {
        set_err(err_buf, err_sz, "OTA 会话未初始化或句柄不匹配");
        return ORB_OTA_ERR_INVALID;
    }
    if (atomic_load(&s_cancel_requested) || orb_reset_barrier_active()) {
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "OTA 已被取消或设备正在重置");
        return ORB_OTA_ERR_BUSY;
    }

    uint8_t verify_pct = s_combo.active
                         ? (uint8_t)(s_combo.pct_base + s_combo.pct_span)
                         : 96u;
    if (verify_pct > 98u) verify_pct = 98u;
    set_status_locked(ORB_OTA_STATE_VERIFYING, verify_pct, "正在校验", NULL);

    if (s_st.expected_size > 0 && s_st.received != s_st.expected_size) {
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "传输不完整");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
        return ORB_OTA_ERR_IO;
    }

    uint8_t digest[32];
    sha256_final(&s_st.sha, digest);
    char got_sha[65];
    sha256_hex(digest, got_sha);

    if (s_st.expected_sha256[0] == '\0' || strcmp(got_sha, s_st.expected_sha256) != 0) {
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "SHA256 校验失败");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
        return ORB_OTA_ERR_SHA256;
    }

    if (s_st.target == ORB_OTA_TARGET_APP) {
        if (!s_st.hdr_checked) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "固件镜像过小或头无效");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            return ORB_OTA_ERR_HEADER;
        }

        int target_idx = s_st.update_slot_idx;
        sim_app_slot_t *dst = &s_slots[target_idx];
        const sim_app_slot_t *cur = &s_slots[s_running_slot];

        dst->has_image = true;
        snprintf(dst->version, sizeof(dst->version), "%s", s_st.parsed_version);
        snprintf(dst->sha256, sizeof(dst->sha256), "%s", got_sha);
        dst->size = s_st.received;

        /* Defer NVS txn commit AND otadata boot-slot switch until orb_ota_commit_reboot() */
        bool was_combo_assets = (s_combo.active && s_combo.has_assets);
        sim_txn_record_t pending_rec;
        memset(&pending_rec, 0, sizeof(pending_rec));
        if (was_combo_assets) {
            pending_rec.state = SIM_TXN_COMMITTED;
            pending_rec.flags = SIM_TXN_FLAG_HAS_APP | SIM_TXN_FLAG_HAS_AS | SIM_TXN_FLAG_REQUIRE_BAK;
            snprintf(pending_rec.target_slot, sizeof(pending_rec.target_slot), "%.15s", dst->label);
            snprintf(pending_rec.prev_slot, sizeof(pending_rec.prev_slot), "%.15s", cur->label);
            memcpy(pending_rec.app_sha, digest, 32);
            pending_rec.app_size = (uint32_t)s_st.received;
            if (!hex64_to_bytes(s_combo.assets_sha256, pending_rec.assets_sha)) {
                dst->has_image = false;
                stream_cleanup_locked();
                release_manual_owner_locked(handle);
                set_err(err_buf, err_sz, "组合升级字库摘要状态异常");
                set_status_locked(ORB_OTA_STATE_ERROR, 0, "提交失败", err_buf);
                return ORB_OTA_ERR_IO;
            }
            pending_rec.assets_res_ver = s_combo.assets_res_ver;
            pending_rec.assets_crc32   = s_combo.assets_crc32;
        }

        if (out_new_version && ver_sz > 0) snprintf(out_new_version, ver_sz, "%s", s_st.parsed_version);
        if (out_sha256 && sha_sz > 0) snprintf(out_sha256, sha_sz, "%s", got_sha);

        /* Lock unified ownership in READY_REBOOT until explicit reboot or safe cancel */
        s_pending_boot_slot   = target_idx;
        s_has_pending_txn     = was_combo_assets;
        s_pending_txn         = pending_rec;
        s_st.active           = false;
        s_st.owner_handle     = ORB_OTA_TXN_HANDLE_INVALID;
        s_owner               = ORB_OTA_OWNER_READY_REBOOT;
        s_manual_handle       = ORB_OTA_TXN_HANDLE_INVALID;
        s_ready_boot_switched = false;
        s_ready_has_assets    = was_combo_assets;
        s_status.reboot_required = true;
        if (s_combo.active) {
            memset(&s_combo, 0, sizeof(s_combo));
        }
        set_status_locked(ORB_OTA_STATE_READY_REBOOT, 100, "完成 · 请重启", NULL);
        printf("[sim_ota] App OTA verified & ready -> candidate=%s version=%s size=%zu sha256=%.16s... (otadata deferred)\n",
               dst->label, s_st.parsed_version, s_st.received, got_sha);
        fflush(stdout);
        return ORB_OTA_OK;
    }

    /* ORB_OTA_TARGET_ASSETS */
    if (s_st.stage_fp) {
        bool closed = orb_platform_fs_close(s_st.stage_fp);
        s_st.stage_fp = NULL;
        if (!closed) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "落盘暂存字库失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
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
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "读取暂存字库失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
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
        release_manual_owner_locked(handle);
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库校验失败", err_buf);
        return ver_mismatch ? ORB_OTA_ERR_VERSION_MATCH : ORB_OTA_ERR_ASSETS_CRC;
    }
    if (free_check) free(check_buf);

    /* R10 Blocker 1: NEVER delete meeting notes before the new staged assets file
     * is written, fsync'd, and atomically renamed into place (no RAM-only snapshot reclaim). */
    const bool was_verify_buf_mode = s_st.verify_buf_mode;
    const size_t staged_bytes = s_st.received;
    const uint64_t required_media_b = s_st.required_media_bytes;

    if (was_verify_buf_mode) {
        uint64_t total_b = 0, free_b = 0;
        if (!sim_fs_get_space(&total_b, &free_b) || total_b == 0) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "/media 持久暂存不可用，已保留原字库与纪要");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "空间不足", err_buf);
            return ORB_OTA_ERR_SPACE;
        }
        const uint64_t write_min_b = (uint64_t)staged_bytes + 4096ULL;
        if (free_b < write_min_b) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "/media 剩余空间不足，已保留原字库与纪要");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "空间不足", err_buf);
            return ORB_OTA_ERR_SPACE;
        }
        if (free_b < required_media_b) {
            size_t notes_bytes = 0;
            if (!orb_meeting_notes_total_bytes(NULL, &notes_bytes) ||
                free_b + (uint64_t)notes_bytes < required_media_b) {
                stream_cleanup_locked();
                release_manual_owner_locked(handle);
                set_err(err_buf, err_sz, "/media 可回收空间不足，已保留原字库与纪要");
                set_status_locked(ORB_OTA_STATE_ERROR, 0, "空间不足", err_buf);
                return ORB_OTA_ERR_SPACE;
            }
        }

        orb_fs_file_t *fp = orb_platform_fs_open(SIM_OTA_STAGE_TMP, "wb");
        if (!fp) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "创建暂存字库文件失败，已保留原字库与纪要");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
            return ORB_OTA_ERR_IO;
        }
        size_t pos = 0;
        bool wok = true;
        int werr = 0;
        while (pos < staged_bytes) {
            size_t chunk = staged_bytes - pos;
            if (chunk > 4096u) chunk = 4096u;
            if (orb_platform_fs_write(fp, s_st.verify_buf + pos, chunk) != chunk) {
                werr = errno;
                wok = false;
                break;
            }
            pos += chunk;
        }
        bool closed = orb_platform_fs_close(fp);
        if (!wok || !closed) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "写入 /media 暂存字库失败，已保留原字库与纪要");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
            return (werr == ENOSPC) ? ORB_OTA_ERR_SPACE : ORB_OTA_ERR_IO;
        }
    }

    if (s_st.verify_buf) {
        free(s_st.verify_buf);
        s_st.verify_buf = NULL;
    }

    if (atomic_load(&s_cancel_requested) || orb_reset_barrier_active()) {
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "OTA 已被取消或设备正在重置");
        return ORB_OTA_ERR_BUSY;
    }

    if (!orb_platform_fs_rename(SIM_OTA_STAGE_TMP, ORB_OTA_ASSETS_STAGE_PATH)) {
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "提交暂存字库文件失败，已保留原字库与纪要");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
        return ORB_OTA_ERR_IO;
    }

    /* Commit succeeded: enforce post-commit headroom only AFTER new file is safely committed */
    if (was_verify_buf_mode) {
        uint64_t total_b = 0, free_b = 0;
        uint64_t post_free_need = (required_media_b > (uint64_t)staged_bytes)
                                  ? (required_media_b - (uint64_t)staged_bytes)
                                  : 32768ULL;
        if (sim_fs_get_space(&total_b, &free_b) && free_b < post_free_need) {
            (void)orb_meeting_notes_reclaim_bytes((size_t)(post_free_need - free_b), NULL);
        }
    }

    if (out_new_version && ver_sz > 0) snprintf(out_new_version, ver_sz, "assets-v%u", (unsigned)ares);
    if (out_sha256 && sha_sz > 0) snprintf(out_sha256, sha_sz, "%s", got_sha);

    s_st.active       = false;
    s_st.owner_handle = ORB_OTA_TXN_HANDLE_INVALID;

    if (s_st.defer_commit) {
        /* Blocker 1 & 3: Retain ONLINE exclusive handle across the gap until app finishes! */
        snprintf(s_combo.assets_sha256, sizeof(s_combo.assets_sha256), "%s", got_sha);
        s_combo.assets_res_ver = ares;
        s_combo.assets_crc32   = acrc;
        s_combo.has_assets     = true;
        s_status.reboot_required = false;
        set_status_locked(ORB_OTA_STATE_DOWNLOADING, 45, "字库已暂存 · 正在下载固件", NULL);
        return ORB_OTA_OK;
    }

    /* Standalone assets OTA: hold transaction record until explicit reboot confirm */
    const char *run_slot = s_slots[s_running_slot].label;
    sim_txn_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.state = SIM_TXN_COMMITTED;
    rec.flags = SIM_TXN_FLAG_HAS_AS;
    snprintf(rec.target_slot, sizeof(rec.target_slot), "%.15s", run_slot);
    snprintf(rec.prev_slot, sizeof(rec.prev_slot), "%.15s", run_slot);
    memcpy(rec.assets_sha, digest, 32);
    rec.assets_res_ver = ares;
    rec.assets_crc32   = acrc;

    s_pending_boot_slot   = -1;
    s_has_pending_txn     = true;
    s_pending_txn         = rec;
    s_owner               = ORB_OTA_OWNER_READY_REBOOT;
    s_manual_handle       = ORB_OTA_TXN_HANDLE_INVALID;
    s_ready_boot_switched = false;
    s_ready_has_assets    = true;
    s_status.reboot_required = true;
    set_status_locked(ORB_OTA_STATE_READY_REBOOT, 100, "字库就绪 · 请重启", NULL);
    printf("[sim_ota] Standalone assets OTA staged & ready: fmt=v%u res=v%u crc=0x%08x sha256=%.16s...\n",
           (unsigned)afmt, (unsigned)ares, (unsigned)acrc, got_sha);
    fflush(stdout);
    return ORB_OTA_OK;
}

static void stream_abort_locked(orb_ota_txn_handle_t handle)
{
    if (handle == ORB_OTA_TXN_HANDLE_INVALID || handle != s_txn_handle) {
        return;
    }
    if (s_st.active && s_st.owner_handle == handle) {
        stream_cleanup_locked();
        if (s_owner == ORB_OTA_OWNER_MANUAL) {
            release_manual_owner_locked(handle);
            if (s_status.state != ORB_OTA_STATE_ERROR) {
                set_status_locked(ORB_OTA_STATE_IDLE, 0, "", NULL);
            }
        }
    } else if (s_owner == ORB_OTA_OWNER_MANUAL) {
        release_manual_owner_locked(handle);
    }
}

int orb_ota_stream_begin_ex(orb_ota_target_t target,
                            size_t total_size,
                            const char *expected_sha256,
                            const char *expected_version,
                            orb_ota_txn_handle_t *out_handle,
                            char *err_buf,
                            size_t err_sz)
{
    if (out_handle) *out_handle = ORB_OTA_TXN_HANDLE_INVALID;
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);

    if (orb_reset_barrier_active()) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "设备正在恢复出厂设置");
        return ORB_OTA_ERR_BUSY;
    }
    if (s_owner != ORB_OTA_OWNER_NONE || s_online_running || s_st.active) {
        const char *msg = (s_owner == ORB_OTA_OWNER_READY_REBOOT)
                          ? "已有升级待重启，请先重启或取消"
                          : "已有 OTA 任务在进行中";
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, msg);
        return ORB_OTA_ERR_BUSY;
    }

    orb_ota_txn_handle_t h = alloc_handle_locked();
    s_owner         = ORB_OTA_OWNER_MANUAL;
    s_txn_handle    = h;
    s_manual_handle = h;
    atomic_store(&s_cancel_requested, false);

    int rc = stream_begin_locked(h, target, total_size, expected_sha256, expected_version,
                                 0u, 0u, 0u, false, err_buf, err_sz);
    if (rc != ORB_OTA_OK) {
        release_manual_owner_locked(h);
        pthread_mutex_unlock(&s_mu);
        return rc;
    }
    if (out_handle) *out_handle = h;
    pthread_mutex_unlock(&s_mu);
    return ORB_OTA_OK;
}

int orb_ota_stream_write_ex(orb_ota_txn_handle_t handle,
                            const uint8_t *data, size_t len,
                            char *err_buf, size_t err_sz)
{
    if (!data || len == 0) return ORB_OTA_OK;
    pthread_mutex_lock(&s_mu);
    int rc = stream_write_locked(handle, data, len, err_buf, err_sz);
    pthread_mutex_unlock(&s_mu);
    return rc;
}

int orb_ota_stream_end_ex(orb_ota_txn_handle_t handle,
                          char *out_new_version, size_t ver_sz,
                          char *out_sha256, size_t sha_sz,
                          char *err_buf, size_t err_sz)
{
    pthread_mutex_lock(&s_mu);
    int rc = stream_end_locked(handle, out_new_version, ver_sz, out_sha256, sha_sz, err_buf, err_sz);
    pthread_mutex_unlock(&s_mu);
    return rc;
}

void orb_ota_stream_abort_ex(orb_ota_txn_handle_t handle)
{
    pthread_mutex_lock(&s_mu);
    stream_abort_locked(handle);
    pthread_mutex_unlock(&s_mu);
}

int orb_ota_stream_begin(orb_ota_target_t target,
                         size_t total_size,
                         const char *expected_sha256,
                         const char *expected_version,
                         char *err_buf,
                         size_t err_sz)
{
    orb_ota_txn_handle_t h = ORB_OTA_TXN_HANDLE_INVALID;
    return orb_ota_stream_begin_ex(target, total_size, expected_sha256, expected_version,
                                   &h, err_buf, err_sz);
}

int orb_ota_stream_write(const uint8_t *data, size_t len, char *err_buf, size_t err_sz)
{
    if (!data || len == 0) return ORB_OTA_OK;
    pthread_mutex_lock(&s_mu);
    orb_ota_txn_handle_t h = (s_owner == ORB_OTA_OWNER_MANUAL) ? s_manual_handle : ORB_OTA_TXN_HANDLE_INVALID;
    int rc = stream_write_locked(h, data, len, err_buf, err_sz);
    pthread_mutex_unlock(&s_mu);
    return rc;
}

int orb_ota_stream_end(char *out_new_version, size_t ver_sz,
                       char *out_sha256, size_t sha_sz,
                       char *err_buf, size_t err_sz)
{
    pthread_mutex_lock(&s_mu);
    orb_ota_txn_handle_t h = (s_owner == ORB_OTA_OWNER_MANUAL) ? s_manual_handle : ORB_OTA_TXN_HANDLE_INVALID;
    int rc = stream_end_locked(h, out_new_version, ver_sz, out_sha256, sha_sz, err_buf, err_sz);
    pthread_mutex_unlock(&s_mu);
    return rc;
}

void orb_ota_stream_abort(void)
{
    pthread_mutex_lock(&s_mu);
    if (s_owner == ORB_OTA_OWNER_MANUAL && s_manual_handle != ORB_OTA_TXN_HANDLE_INVALID) {
        stream_abort_locked(s_manual_handle);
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
    bool     cancelled;
    char    *redirect_loc;
    bool     redirect_truncated;
} curl_dl_buf_t;

static size_t curl_dl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    curl_dl_buf_t *m = (curl_dl_buf_t *)userdata;
    if (atomic_load(&s_cancel_requested)) {
        m->cancelled = true;
        return 0;
    }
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

static size_t curl_dl_header_cb(char *buffer, size_t size, size_t nitems, void *userdata)
{
    curl_dl_buf_t *m = (curl_dl_buf_t *)userdata;
    size_t n = size * nitems;
    if (n >= 9 && strncasecmp(buffer, "Location:", 9) == 0) {
        const char *val = buffer + 9;
        size_t rem = n - 9;
        while (rem > 0 && (*val == ' ' || *val == '\t')) { val++; rem--; }
        while (rem > 0 && (val[rem - 1] == '\r' || val[rem - 1] == '\n' ||
                           val[rem - 1] == ' '  || val[rem - 1] == '\t')) {
            rem--;
        }
        if (!m->redirect_loc || rem == 0 || rem >= ORB_OTA_REDIRECT_URL_MAX) {
            m->redirect_truncated = true;
            if (m->redirect_loc) m->redirect_loc[0] = '\0';
        } else {
            memcpy(m->redirect_loc, val, rem);
            m->redirect_loc[rem] = '\0';
            m->redirect_truncated = false;
        }
    }
    return n;
}

static int curl_dl_xferinfo_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
                               curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    curl_dl_buf_t *m = (curl_dl_buf_t *)clientp;
    if (atomic_load(&s_cancel_requested)) {
        if (m) m->cancelled = true;
        return 1; /* non-zero aborts curl_easy_perform immediately */
    }
    return 0;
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

    char *cur_url      = (char *)calloc(1, ORB_OTA_REDIRECT_URL_MAX);
    char *next_url     = (char *)calloc(1, ORB_OTA_REDIRECT_URL_MAX);
    char *redirect_loc = (char *)calloc(1, ORB_OTA_REDIRECT_URL_MAX);
    if (!cur_url || !next_url || !redirect_loc) {
        free(cur_url); free(next_url); free(redirect_loc);
        set_err(err_buf, err_sz, "内存不足");
        return ORB_OTA_ERR_NOMEM;
    }
    snprintf(cur_url, ORB_OTA_REDIRECT_URL_MAX, "%s", url);

    for (uint32_t hop = 0; hop <= ORB_OTA_MAX_REDIRECTS; hop++) {
        if (atomic_load(&s_cancel_requested)) {
            free(cur_url); free(next_url); free(redirect_loc);
            set_err(err_buf, err_sz, "在线升级已取消");
            return ORB_OTA_ERR_BUSY;
        }
        CURL *curl = curl_easy_init();
        if (!curl) {
            free(cur_url); free(next_url); free(redirect_loc);
            set_err(err_buf, err_sz, "创建 HTTP 客户端失败");
            return ORB_OTA_ERR_NOMEM;
        }
        redirect_loc[0] = '\0';
        curl_dl_buf_t dl = {
            .max_bytes    = max_bytes,
            .redirect_loc = redirect_loc,
        };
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
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_dl_header_cb);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &dl);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_dl_xferinfo_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &dl);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L); /* Manual validated redirect loop */
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);

        CURLcode crc = curl_easy_perform(curl);
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

        curl_slist_free_all(hdrs);
        curl_easy_cleanup(curl);

        if (dl.cancelled || atomic_load(&s_cancel_requested)) {
            free(dl.buf);
            free(cur_url); free(next_url); free(redirect_loc);
            set_err(err_buf, err_sz, "在线升级已取消");
            return ORB_OTA_ERR_BUSY;
        }
        if (crc != CURLE_OK || dl.oom) {
            free(dl.buf);
            free(cur_url); free(next_url); free(redirect_loc);
            set_err(err_buf, err_sz, dl.oom ? "响应体超出大小限制" : "网络请求失败");
            return ORB_OTA_ERR_NET;
        }

        if (is_redirect_status(status)) {
            free(dl.buf);
            if (dl.redirect_truncated) {
                free(cur_url); free(next_url); free(redirect_loc);
                set_err(err_buf, err_sz, "重定向地址过长被截断");
                return ORB_OTA_ERR_NET;
            }
            if (hop >= ORB_OTA_MAX_REDIRECTS || redirect_loc[0] == '\0') {
                free(cur_url); free(next_url); free(redirect_loc);
                set_err(err_buf, err_sz, "重定向次数过多或缺少目标地址");
                return ORB_OTA_ERR_NET;
            }
            next_url[0] = '\0';
            if (!resolve_and_validate_redirect(cur_url, redirect_loc, next_url, ORB_OTA_REDIRECT_URL_MAX)) {
                free(cur_url); free(next_url); free(redirect_loc);
                set_err(err_buf, err_sz, "重定向目标协议不受支持或超长");
                return ORB_OTA_ERR_NET;
            }
            memcpy(cur_url, next_url, ORB_OTA_REDIRECT_URL_MAX);
            continue;
        }

        free(cur_url); free(next_url); free(redirect_loc);
        *out_status = status;
        *out_body   = dl.buf;
        *out_len    = dl.len;
        return ORB_OTA_OK;
    }

    free(cur_url); free(next_url); free(redirect_loc);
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
    const cJSON *jmin_p = cJSON_GetObjectItemCaseSensitive(root, "min_ota_protocol_version");
    const cJSON *japp   = cJSON_GetObjectItemCaseSensitive(root, "app");
    const cJSON *jas    = cJSON_GetObjectItemCaseSensitive(root, "assets");

    if (!cJSON_IsString(jver) || !jver->valuestring[0] || !cJSON_IsObject(japp)) {
        cJSON_Delete(root);
        set_err(err_buf, err_sz, "manifest.json 缺少 version 或 app 字段");
        return ORB_OTA_ERR_MANIFEST;
    }

    uint32_t min_proto = (cJSON_IsNumber(jmin_p) && jmin_p->valuedouble >= 1.0)
                         ? (uint32_t)jmin_p->valuedouble : 1u;
    uint32_t run_proto = orb_ota_get_txn_protocol_version();
    if (min_proto > run_proto) {
        cJSON_Delete(root);
        set_err(err_buf, err_sz, "当前固件 OTA 事务协议版本过低，请先升级固件或通过 USB 烧录");
        return ORB_OTA_ERR_VERSION_MATCH;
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

    bool combo_allowed = (run_proto >= ORB_OTA_COMBO_MIN_PROTOCOL_VERSION);

    if (out->min_assets_version > cur->assets_version) {
        if (!combo_allowed) {
            set_err(err_buf, err_sz, "当前固件 OTA 协议版本低于 v2，仅允许 app-only 升级，禁止组合升级");
            return ORB_OTA_ERR_VERSION_MATCH;
        }
        if (!out->has_assets || out->assets_version < out->min_assets_version) {
            set_err(err_buf, err_sz, "新固件需要配套字库资源，但 manifest 未提供匹配版本");
            return ORB_OTA_ERR_VERSION_MATCH;
        }
    }

    out->valid = true;
    out->update_available = (strcmp(out->version, cur->running_version) != 0);
    bool raw_assets_needed = out->has_assets &&
                             (!cur->assets_valid ||
                              out->min_assets_version > cur->assets_version ||
                              out->assets_version != cur->assets_version ||
                              (out->assets_crc32 != 0 && out->assets_crc32 != cur->assets_crc32));
    out->assets_update_needed = combo_allowed ? raw_assets_needed : false;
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

static int sim_download_target(orb_ota_txn_handle_t owner_handle,
                               const char *url, orb_ota_target_t target,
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
    pthread_mutex_lock(&s_mu);
    int rc = stream_begin_locked(owner_handle, target, total, expected_sha, expected_ver,
                                 expected_assets_res_ver, min_assets_res_ver,
                                 expected_assets_crc32, defer_commit,
                                 err_buf, err_sz);
    pthread_mutex_unlock(&s_mu);

    if (rc == ORB_OTA_OK) {
        size_t pos = 0;
        while (pos < body_len && rc == ORB_OTA_OK) {
            size_t chunk = body_len - pos;
            if (chunk > 8192u) chunk = 8192u;
            rc = orb_ota_stream_write_ex(owner_handle, body + pos, chunk, err_buf, err_sz);
            pos += chunk;
        }
        if (rc == ORB_OTA_OK) {
            char v[32] = "", s[65] = "";
            rc = orb_ota_stream_end_ex(owner_handle, v, sizeof(v), s, sizeof(s), err_buf, err_sz);
        } else {
            orb_ota_stream_abort_ex(owner_handle);
        }
    }
    free(body);
    return rc;
}

typedef struct {
    orb_ota_txn_handle_t handle;
    char                 url[ORB_OTA_CONFIG_URL_MAX];
} sim_online_arg_t;

static void sim_online_finish_locked(orb_ota_txn_handle_t handle, bool committed,
                                     bool do_assets, bool cancelled,
                                     const char *stage_on_err, const char *err)
{
    if (!committed) {
        if (do_assets) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            orb_platform_fs_remove(SIM_OTA_STAGE_TMP);
        }
        s_status.reboot_required = false;
        if (s_owner == ORB_OTA_OWNER_ONLINE && s_txn_handle == handle) {
            s_owner      = ORB_OTA_OWNER_NONE;
            s_txn_handle = ORB_OTA_TXN_HANDLE_INVALID;
        }
        if (cancelled) {
            set_status_locked(ORB_OTA_STATE_IDLE, 0, "", NULL);
        } else {
            set_status_locked(ORB_OTA_STATE_ERROR, 0, stage_on_err ? stage_on_err : "升级失败", err);
        }
    }
    memset(&s_combo, 0, sizeof(s_combo));
    s_online_running = false;
    pthread_cond_broadcast(&s_owner_cv);
}

static void *sim_online_thread(void *arg)
{
    sim_online_arg_t *targ = (sim_online_arg_t *)arg;
    orb_ota_txn_handle_t handle = targ->handle;
    char url[ORB_OTA_CONFIG_URL_MAX];
    snprintf(url, sizeof(url), "%s", targ->url);
    free(targ);

    char err[96] = "";

    pthread_mutex_lock(&s_mu);
    memset(&s_combo, 0, sizeof(s_combo));
    s_status.reboot_required = false;
    set_status_locked(ORB_OTA_STATE_CHECKING, 2, "正在检查新版本", NULL);
    pthread_mutex_unlock(&s_mu);

    orb_ota_manifest_t man;
    int rc = orb_ota_check_manifest(url, &man, err, sizeof(err));
    if (rc != ORB_OTA_OK || atomic_load(&s_cancel_requested)) {
        bool cancelled = atomic_load(&s_cancel_requested);
        pthread_mutex_lock(&s_mu);
        sim_online_finish_locked(handle, false, false, cancelled, "检查失败", err);
        pthread_mutex_unlock(&s_mu);
        return NULL;
    }

    bool do_assets = (man.assets_update_needed && man.has_assets &&
                      orb_ota_get_txn_protocol_version() >= ORB_OTA_COMBO_MIN_PROTOCOL_VERSION);

    pthread_mutex_lock(&s_mu);
    memset(&s_combo, 0, sizeof(s_combo));
    s_combo.active     = true;
    s_combo.has_assets = false;
    s_combo.pct_base   = 5;
    s_combo.pct_span   = do_assets ? 38 : 90;
    snprintf(s_status.target_version, sizeof(s_status.target_version), "%s", man.version);
    pthread_mutex_unlock(&s_mu);

    if (do_assets) {
        pthread_mutex_lock(&s_mu);
        uint32_t cf = 0, cr = 0, cc = 0;
        size_t csz = 0;
        assets_inspect_result_t ir = inspect_sim_assets_partition_locked(&cf, &cr, &cc, &csz);
        if (ir != ASSETS_INSPECT_VALID) {
            const char *msg = (ir == ASSETS_INSPECT_ERR_CHECK)
                              ? "检查当前字库分区失败，已拒绝组合升级"
                              : "当前字库无效无法创建回滚备份，请先单独修复字库";
            sim_online_finish_locked(handle, false, false, false, "字库检查失败", msg);
            pthread_mutex_unlock(&s_mu);
            return NULL;
        }
        set_status_locked(ORB_OTA_STATE_DOWNLOADING, 5, "正在下载字库", NULL);
        pthread_mutex_unlock(&s_mu);
        rc = sim_download_target(handle, man.assets_url, ORB_OTA_TARGET_ASSETS,
                                 man.assets_size, man.assets_sha256, NULL,
                                 man.assets_version, man.min_assets_version,
                                 man.assets_crc32, true /* defer_commit */,
                                 err, sizeof(err));
        if (rc != ORB_OTA_OK || atomic_load(&s_cancel_requested)) {
            bool cancelled = atomic_load(&s_cancel_requested);
            pthread_mutex_lock(&s_mu);
            sim_online_finish_locked(handle, false, true, cancelled, "字库失败", err);
            pthread_mutex_unlock(&s_mu);
            return NULL;
        }
        /* Fault injection: simulate power cut right after assets staged, before app downloads */
        pthread_mutex_lock(&s_mu);
        if (consume_fault(SIM_OTA_FAULT_POWER_CUT_AFTER_ASSETS_STAGE)) {
            memset(&s_combo, 0, sizeof(s_combo));
            s_status.reboot_required = false;
            if (s_owner == ORB_OTA_OWNER_ONLINE && s_txn_handle == handle) {
                s_owner      = ORB_OTA_OWNER_NONE;
                s_txn_handle = ORB_OTA_TXN_HANDLE_INVALID;
            }
            s_online_running = false;
            pthread_cond_broadcast(&s_owner_cv);
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "模拟断电", "字库暂存后断电");
            pthread_mutex_unlock(&s_mu);
            return NULL;
        }
        s_combo.pct_base = 46;
        s_combo.pct_span = 49;
        pthread_mutex_unlock(&s_mu);
    }

    pthread_mutex_lock(&s_mu);
    set_status_locked(ORB_OTA_STATE_DOWNLOADING, do_assets ? 46 : 10, "正在下载固件", NULL);
    pthread_mutex_unlock(&s_mu);
    rc = sim_download_target(handle, man.app_url, ORB_OTA_TARGET_APP,
                             man.app_size, man.app_sha256, man.version,
                             0u, 0u, 0u, false, err, sizeof(err));

    pthread_mutex_lock(&s_mu);
    /* Preserve staged file if power-cut-before-slot-switch was just injected (already cleared s_owner) */
    bool power_cut = (rc != ORB_OTA_OK && s_owner == ORB_OTA_OWNER_NONE && !s_online_running);
    if (!power_cut) {
        bool committed = (rc == ORB_OTA_OK && s_owner == ORB_OTA_OWNER_READY_REBOOT);
        bool cancelled = atomic_load(&s_cancel_requested);
        sim_online_finish_locked(handle, committed, do_assets, cancelled && !committed, "固件失败", err);
    }
    pthread_mutex_unlock(&s_mu);
    return NULL;
}

int orb_ota_start_online_update(const char *url_override, char *err_buf, size_t err_sz)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    if (orb_reset_barrier_active()) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "设备正在恢复出厂设置");
        return ORB_OTA_ERR_BUSY;
    }
    if (s_owner != ORB_OTA_OWNER_NONE || s_online_running || s_st.active) {
        const char *msg = (s_owner == ORB_OTA_OWNER_READY_REBOOT)
                          ? "已有升级待重启，请先重启或取消"
                          : "已有 OTA 任务在进行中";
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, msg);
        return ORB_OTA_ERR_BUSY;
    }
    if (s_status.pending_verify) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "当前新固件尚未完成自检确认");
        return ORB_OTA_ERR_ROLLBACK_STATE;
    }
    sim_online_arg_t *targ = (sim_online_arg_t *)calloc(1, sizeof(sim_online_arg_t));
    if (!targ) {
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "内存不足");
        return ORB_OTA_ERR_NOMEM;
    }
    if (url_override && url_override[0]) {
        if (!orb_ota_is_url_allowed(url_override)) {
            free(targ);
            pthread_mutex_unlock(&s_mu);
            set_err(err_buf, err_sz, "更新地址协议不受支持");
            return ORB_OTA_ERR_INVALID;
        }
        snprintf(targ->url, sizeof(targ->url), "%s", url_override);
    } else {
        orb_ota_get_manifest_url(targ->url, sizeof(targ->url));
    }

    orb_ota_txn_handle_t h = alloc_handle_locked();
    targ->handle      = h;
    s_owner           = ORB_OTA_OWNER_ONLINE;
    s_txn_handle      = h;
    s_manual_handle   = ORB_OTA_TXN_HANDLE_INVALID;
    s_online_running  = true;
    atomic_store(&s_cancel_requested, false);

    s_status.state = ORB_OTA_STATE_CHECKING;
    s_status.progress_pct = 0;
    s_status.reboot_required = false;
    s_status.error[0] = '\0';
    snprintf(s_status.stage, sizeof(s_status.stage), "正在准备在线升级...");
    pthread_t th;
    if (pthread_create(&th, NULL, sim_online_thread, targ) != 0) {
        s_owner          = ORB_OTA_OWNER_NONE;
        s_txn_handle     = ORB_OTA_TXN_HANDLE_INVALID;
        s_online_running = false;
        s_status.state   = ORB_OTA_STATE_IDLE;
        free(targ);
        pthread_mutex_unlock(&s_mu);
        set_err(err_buf, err_sz, "创建升级线程失败");
        return ORB_OTA_ERR_NOMEM;
    }
    pthread_detach(th);
    pthread_mutex_unlock(&s_mu);
    return ORB_OTA_OK;
}

/* ---- Boot Recovery, Self-Test & Simulated Reboot ---- */

static bool restore_sim_assets_from_backup_locked(const sim_txn_record_t *txn)
{
    if (!orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH)) {
        return false;
    }
    size_t bsz = 0;
    uint8_t *bbuf = read_media_file_all(ORB_OTA_ASSETS_BACKUP_PATH, &bsz);
    if (!bbuf || bsz < 20u) {
        free(bbuf);
        return false;
    }

    char expect_bsha[65] = "";
    bool has_bsha = (txn != NULL) && ((txn->flags & SIM_TXN_FLAG_HAS_BAK) != 0);
    if (has_bsha) {
        if (txn->bak_size > 0 && bsz != (size_t)txn->bak_size) {
            free(bbuf);
            return false;
        }
        sha256_hex(txn->bak_sha, expect_bsha);
        char got_sha[65] = "";
        compute_buf_sha256(bbuf, bsz, got_sha);
        if (strcmp(got_sha, expect_bsha) != 0) {
            free(bbuf);
            return false;
        }
    }

    uint32_t bfmt = 0, bres = 0, bcrc = 0;
    char berr[64] = "";
    bool bvalid = validate_orba_buffer(bbuf, bsz, 0, 0, 0, &bfmt, &bres, &bcrc, berr, sizeof(berr));
    free(bbuf);
    if (!bvalid) {
        return false;
    }

    return flash_sim_assets_from_file_locked(ORB_OTA_ASSETS_BACKUP_PATH, bcrc,
                                             has_bsha ? expect_bsha : NULL, true);
}

/* R10 Blocker 2: Backup file ORB_OTA_ASSETS_BACKUP_PATH may ONLY be removed when
 * no active OTA transaction or PENDING_VERIFY slot requires it AND installed assets
 * partition is confirmed ASSETS_INSPECT_VALID (CRC/format/metadata verified). */
static bool recover_or_cleanup_sim_backup_locked(bool has_cached_ir,
                                                 assets_inspect_result_t cached_ir,
                                                 bool *out_restored)
{
    if (out_restored) *out_restored = false;
    if (!orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH)) {
        return true;
    }

    assets_inspect_result_t ir = cached_ir;
    if (!has_cached_ir) {
        uint32_t cf = 0, cr = 0, cc = 0;
        size_t cs = 0;
        ir = inspect_sim_assets_partition_locked(&cf, &cr, &cc, &cs);
    }

    if (ir == ASSETS_INSPECT_VALID) {
        orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
        return true;
    }
    if (ir == ASSETS_INSPECT_INVALID) {
        uint32_t vf = 0, vr = 0, vc = 0;
        size_t vs = 0;
        if (restore_sim_assets_from_backup_locked(NULL) &&
            inspect_sim_assets_partition_locked(&vf, &vr, &vc, &vs) == ASSETS_INSPECT_VALID) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
            if (out_restored) *out_restored = true;
            return true;
        }
        return false;
    }
    return false;
}

static bool apply_pending_assets_locked(void)
{
    s_boot_assets_apply_failed = false;
    s_boot_media_mount_failed  = false;

    const sim_app_slot_t *run = &s_slots[s_running_slot];
    sim_ota_img_state_t run_ota_st = SIM_OTA_IMG_UNDEFINED;
    bool is_pending_verify = sim_otadata_get_slot_state_locked(s_running_slot, &run_ota_st) &&
                             (run_ota_st == SIM_OTA_IMG_PENDING_VERIFY);

    /* 1. Read OTA transaction blob and check installed assets FIRST before mounting /media
     *    so we NEVER auto-format away a rollback backup when a transaction, NVS erase,
     *    KV I/O error, PENDING_VERIFY, or invalid/unreadable assets partition exists. */
    const bool nvs_erased = orb_platform_nvs_was_erased_on_boot();
    bool kv_io_err = false;
    sim_txn_record_t txn;
    bool has_txn = txn_load(&txn, &kv_io_err);
    sim_txn_state_t txn_st = has_txn ? (sim_txn_state_t)txn.state : SIM_TXN_NONE;

    bool have_cur_assets_ir = false;
    assets_inspect_result_t cur_assets_ir = ASSETS_INSPECT_ERR_CHECK;
    bool allow_format = false;
    if (!nvs_erased && !kv_io_err && !is_pending_verify &&
        (!has_txn || txn_st == SIM_TXN_NONE)) {
        uint32_t cf = 0, cr = 0, cc = 0;
        size_t cs = 0;
        cur_assets_ir = inspect_sim_assets_partition_locked(&cf, &cr, &cc, &cs);
        have_cur_assets_ir = true;
        allow_format = (cur_assets_ir == ASSETS_INSPECT_VALID);
    }

    if (!orb_platform_fs_init_with_policy(allow_format)) {
        s_boot_media_mount_failed = true;
        if (nvs_erased || kv_io_err || is_pending_verify || txn_st != SIM_TXN_NONE) {
            s_boot_assets_apply_failed = true;
        }
        return false;
    }

    if (kv_io_err) {
        s_boot_assets_apply_failed = true;
        return false;
    }

    (void)orb_platform_fs_remove(SIM_OTA_STAGE_TMP);
    (void)orb_platform_fs_remove(SIM_OTA_BACKUP_TMP);

    /* No active OTA transaction (including after an NVS erase on this OR an earlier boot):
     *   - On PENDING_VERIFY slot: NEVER delete backup until self-test confirms valid;
     *     if NVS was erased on this boot, fail self-test so Bootloader rolls back.
     *   - On confirmed/rolled-back slot: discard uncommitted stage file, then inspect
     *     installed assets BEFORE touching backup (restore if INVALID, keep if ERR_CHECK). */
    if (nvs_erased || txn_st == SIM_TXN_NONE) {
        if (is_pending_verify) {
            if (nvs_erased) {
                s_boot_assets_apply_failed = true;
            } else if (orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH)) {
                orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            }
            return false;
        }
        if (orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH)) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        }
        bool restored = false;
        (void)recover_or_cleanup_sim_backup_locked(have_cur_assets_ir, cur_assets_ir, &restored);
        return restored;
    }

    bool on_target_slot = (strcmp(run->label, txn.target_slot) == 0);
    bool slot_changed   = (txn.prev_slot[0] != '\0' && strcmp(txn.target_slot, txn.prev_slot) != 0);

    if (!on_target_slot) {
        if (txn_st == SIM_TXN_COMMITTED) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            (void)clear_txn_kv_checked();
            bool restored = false;
            if (!is_pending_verify) {
                (void)recover_or_cleanup_sim_backup_locked(false, ASSETS_INSPECT_ERR_CHECK, &restored);
            }
            return restored;
        }
        /* Rolled back to previous slot while assets were being/had been overwritten -> restore backup */
        uint32_t vf = 0, vr = 0, vc = 0;
        size_t vs = 0;
        if (restore_sim_assets_from_backup_locked(&txn) &&
            inspect_sim_assets_partition_locked(&vf, &vr, &vc, &vs) == ASSETS_INSPECT_VALID) {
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
            bool restored = false;
            if (recover_or_cleanup_sim_backup_locked(false, ASSETS_INSPECT_ERR_CHECK, &restored)) {
                (void)clear_txn_kv_checked();
            }
            return restored;
        }
        return false;
    }

    /* Running on target_slot with COMMITTED or APPLYING */
    if ((txn.flags & SIM_TXN_FLAG_HAS_APP) != 0) {
        char txn_asha[65] = "";
        sha256_hex(txn.app_sha, txn_asha);
        if (run->sha256[0] == '\0' || strcmp(run->sha256, txn_asha) != 0 ||
            (size_t)txn.app_size != run->size) {
            s_boot_assets_apply_failed = true;
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            (void)clear_txn_kv_checked();
            return false;
        }
    }

    if ((txn.flags & SIM_TXN_FLAG_HAS_AS) == 0) {
        (void)clear_txn_kv_checked();
        return false;
    }

    if (!orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH)) {
        s_boot_assets_apply_failed = true;
        if (!is_pending_verify) (void)clear_txn_kv_checked();
        return false;
    }

    char expect_fsha[65] = "";
    sha256_hex(txn.assets_sha, expect_fsha);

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
                                      txn.assets_res_ver,
                                      0u, txn.assets_crc32,
                                      &nfmt, &nres, &ncrc, verr, sizeof(verr));
    free(st_buf);
    if (!valid) {
        s_boot_assets_apply_failed = true;
        orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        if (!is_pending_verify) (void)clear_txn_kv_checked();
        return false;
    }

    /* Important 2 & Blocker 2: 3-state old-assets inspection + mandatory rollback backup
     * for rollback-capable combined OTA BEFORE erasing/writing assets! */
    if (txn_st == SIM_TXN_COMMITTED) {
        if (slot_changed) {
            bool backup_mandatory = ((txn.flags & SIM_TXN_FLAG_REQUIRE_BAK) != 0) ||
                                    ((txn.flags & SIM_TXN_FLAG_HAS_APP) != 0);
            uint32_t cur_fmt = 0, cur_res = 0, cur_crc = 0;
            size_t cur_sz = 0;
            assets_inspect_result_t ir = inspect_sim_assets_partition_locked(
                &cur_fmt, &cur_res, &cur_crc, &cur_sz);
            if (ir == ASSETS_INSPECT_ERR_CHECK) {
                s_boot_assets_apply_failed = true;
                return false;
            }
            if (ir == ASSETS_INSPECT_INVALID) {
                if (backup_mandatory) {
                    s_boot_assets_apply_failed = true;
                    return false;
                }
            } else {
                char bsha[65] = "";
                size_t bsz = 0;
                uint32_t bver = 0;
                if (!backup_sim_assets_to_media_locked(bsha, &bsz, &bver) ||
                    !hex64_to_bytes(bsha, txn.bak_sha)) {
                    s_boot_assets_apply_failed = true;
                    return false;
                }
                txn.bak_size = (uint32_t)bsz;
                txn.bak_ver  = bver;
                txn.flags   |= SIM_TXN_FLAG_HAS_BAK;
            }
        }
        txn.state = SIM_TXN_APPLYING;
        if (!txn_save_and_verify(&txn)) {
            /* Abort BEFORE modifying s_sim_assets_part! */
            s_boot_assets_apply_failed = true;
            return false;
        }
    }

    if (!flash_sim_assets_from_file_locked(ORB_OTA_ASSETS_STAGE_PATH, ncrc, expect_fsha, false)) {
        s_boot_assets_apply_failed = true;
        return false;
    }

    if (is_pending_verify && slot_changed) {
        txn.state = SIM_TXN_APPLIED_PEND_OK;
        if (!txn_save_and_verify(&txn)) {
            s_boot_assets_apply_failed = true;
            return false;
        }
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
    sim_otadata_ensure_inited_locked();

    /* Authentic ESP-IDF v5.5.5 bootloader_utility_get_selected_boot_partition()
     * (components/bootloader_support/src/bootloader_utility.c:398-470):
     * 1. Any otadata sector still in PENDING_VERIFY is marked ABORTED. */
    for (int i = 0; i < 2; i++) {
        if (s_otadata[i].ota_seq != UINT32_MAX &&
            s_otadata[i].crc == sim_otadata_crc(&s_otadata[i]) &&
            s_otadata[i].ota_state == SIM_OTA_IMG_PENDING_VERIFY) {
            s_otadata[i].ota_state = SIM_OTA_IMG_ABORTED;
            s_otadata[i].crc       = sim_otadata_crc(&s_otadata[i]);
        }
    }

    /* 2. Select valid otadata sector with highest ota_seq; NEW -> PENDING_VERIFY. */
    int active = sim_otadata_get_active(s_otadata);
    if (active != -1) {
        int boot_idx = (int)((s_otadata[active].ota_seq - 1u) % 2u);
        if (s_otadata[active].ota_state == SIM_OTA_IMG_NEW) {
            s_otadata[active].ota_state = SIM_OTA_IMG_PENDING_VERIFY;
            s_otadata[active].crc       = sim_otadata_crc(&s_otadata[active]);
        }
        s_running_slot = boot_idx;
    } else {
        /* Both invalid/empty: fall back to ota_0; initialize seq=1 VALID if both unformatted */
        s_running_slot = 0;
        if ((s_otadata[0].ota_seq == UINT32_MAX || s_otadata[0].crc != sim_otadata_crc(&s_otadata[0])) &&
            (s_otadata[1].ota_seq == UINT32_MAX || s_otadata[1].crc != sim_otadata_crc(&s_otadata[1]))) {
            sim_otadata_init_default_locked();
        }
    }

    /* Fresh boot clears runtime ownership/reboot state before boot recovery */
    s_owner               = ORB_OTA_OWNER_NONE;
    s_txn_handle          = ORB_OTA_TXN_HANDLE_INVALID;
    s_manual_handle       = ORB_OTA_TXN_HANDLE_INVALID;
    s_ready_boot_switched = false;
    s_ready_has_assets    = false;
    s_pending_boot_slot   = -1;
    s_has_pending_txn     = false;
    memset(&s_pending_txn, 0, sizeof(s_pending_txn));
    s_reboot_scheduled    = false;
    atomic_store(&s_cancel_requested, false);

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
                !s_boot_assets_apply_failed &&
                !s_boot_media_mount_failed;

    if (pass) {
        if (!sim_otadata_mark_valid_locked()) {
            pthread_mutex_unlock(&s_mu);
            return false;
        }
        s_status.pending_verify = false;
        if (orb_platform_fs_is_ready()) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            if (orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH)) {
                uint32_t cf = 0, cr = 0, cc = 0;
                size_t cs = 0;
                if (inspect_sim_assets_partition_locked(&cf, &cr, &cc, &cs) == ASSETS_INSPECT_VALID) {
                    orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
                }
            }
        }
        (void)clear_txn_kv_checked();
        pthread_mutex_unlock(&s_mu);
        return true;
    }

    /* Fail -> mark INVALID in otadata and reboot via real two-sector bootloader logic */
    if (sim_otadata_mark_invalid_rollback_locked()) {
        atomic_fetch_add(&s_reboot_count, 1u);
        simulate_boot_locked();
    }
    pthread_mutex_unlock(&s_mu);
    return false;
}

static bool commit_ready_reboot_locked(void)
{
    if (!can_reboot_locked()) {
        return false;
    }
    if (s_has_pending_txn) {
        if (!txn_save_and_verify(&s_pending_txn)) {
            return false;
        }
    } else {
        if (!clear_txn_kv_checked()) {
            return false;
        }
    }

    if (s_pending_boot_slot >= 0) {
        /* Fault injection: power cut AFTER ota_txn COMMITTED written, BEFORE otadata slot switch */
        if (consume_fault(SIM_OTA_FAULT_POWER_CUT_BEFORE_SLOT_SWITCH)) {
            s_owner               = ORB_OTA_OWNER_NONE;
            s_txn_handle          = ORB_OTA_TXN_HANDLE_INVALID;
            s_manual_handle       = ORB_OTA_TXN_HANDLE_INVALID;
            s_pending_boot_slot   = -1;
            s_has_pending_txn     = false;
            memset(&s_pending_txn, 0, sizeof(s_pending_txn));
            s_ready_boot_switched = false;
            s_ready_has_assets    = false;
            s_status.reboot_required = false;
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "模拟断电", "模拟断电（切换启动分区前）");
            return false;
        }
        if (!sim_otadata_set_boot_partition_locked(s_pending_boot_slot)) {
            if (s_has_pending_txn) {
                (void)clear_txn_kv_checked();
            }
            return false;
        }
        s_ready_boot_switched = true;
    }
    return true;
}

static void *sim_reboot_thread(void *arg)
{
    uint32_t delay_ms = (uint32_t)(uintptr_t)arg;
    if (delay_ms > 0) orb_net_sleep_ms(delay_ms);

    pthread_mutex_lock(&s_mu);
    simulate_boot_locked();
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

static void sim_schedule_reboot_unlocked(uint32_t delay_ms)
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

bool orb_ota_commit_reboot(uint32_t delay_ms)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    if (!commit_ready_reboot_locked()) {
        pthread_mutex_unlock(&s_mu);
        return false;
    }
    s_owner            = ORB_OTA_OWNER_REBOOTING;
    s_reboot_scheduled = true;
    pthread_mutex_unlock(&s_mu);

    sim_schedule_reboot_unlocked(delay_ms);
    return true;
}

void orb_ota_request_reboot(uint32_t delay_ms)
{
    pthread_mutex_lock(&s_mu);
    if (s_reboot_scheduled) {
        pthread_mutex_unlock(&s_mu);
        return;
    }
    if (s_owner == ORB_OTA_OWNER_MANUAL || s_owner == ORB_OTA_OWNER_ONLINE) {
        pthread_mutex_unlock(&s_mu);
        return;
    }
    s_owner            = ORB_OTA_OWNER_REBOOTING;
    s_reboot_scheduled = true;
    pthread_mutex_unlock(&s_mu);

    sim_schedule_reboot_unlocked(delay_ms);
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
    /* Quiesce any active online worker first */
    (void)orb_ota_quiesce_for_reset(3000);

    pthread_mutex_lock(&s_mu);
    stream_cleanup_locked();
    memset(&s_combo, 0, sizeof(s_combo));
    s_owner               = ORB_OTA_OWNER_NONE;
    s_txn_handle          = ORB_OTA_TXN_HANDLE_INVALID;
    s_manual_handle       = ORB_OTA_TXN_HANDLE_INVALID;
    s_ready_boot_switched = false;
    s_ready_has_assets    = false;
    s_pending_boot_slot   = -1;
    s_has_pending_txn     = false;
    memset(&s_pending_txn, 0, sizeof(s_pending_txn));
    s_online_running      = false;
    s_reboot_scheduled    = false;
    atomic_store(&s_cancel_requested, false);
    s_fault = SIM_OTA_FAULT_NONE;
    s_otadata_write_fail  = false;
    s_assets_inspect_fault = 0;
    s_boot_assets_apply_failed = false;
    s_boot_media_mount_failed  = false;
    s_sim_txn_proto_ver        = ORB_OTA_TXN_PROTOCOL_VERSION;
    s_has_last_manifest        = false;
    memset(&s_last_manifest, 0, sizeof(s_last_manifest));

    s_running_slot = 0;
    sim_otadata_init_default_locked();
    s_slots[0].label = "ota_0";
    s_slots[0].has_image = true;
    snprintf(s_slots[0].version, sizeof(s_slots[0].version), "%s",
             (initial_version && initial_version[0]) ? initial_version : ORB_APP_VERSION);
    s_slots[0].sha256[0] = '\0';
    s_slots[0].size = 0;

    s_slots[1].label = "ota_1";
    s_slots[1].has_image = false;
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
    bool ok = (inspect_sim_assets_partition_locked(out_format_ver, out_res_ver, out_crc32, &sz) == ASSETS_INSPECT_VALID);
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

bool sim_ota_test_commit_without_reboot(void)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    bool ok = commit_ready_reboot_locked();
    if (ok) {
        s_owner            = ORB_OTA_OWNER_REBOOTING;
        s_reboot_scheduled = true;
    }
    pthread_mutex_unlock(&s_mu);
    return ok;
}

bool sim_ota_test_force_early_boot_switch(void)
{
    if (!s_inited) orb_ota_init();
    pthread_mutex_lock(&s_mu);
    bool ok = commit_ready_reboot_locked();
    /* Deliberately remain in READY_REBOOT so tests can exercise defensive cancel/reset revert */
    pthread_mutex_unlock(&s_mu);
    return ok;
}

void sim_ota_test_set_otadata_write_fail(bool fail)
{
    pthread_mutex_lock(&s_mu);
    s_otadata_write_fail = fail;
    pthread_mutex_unlock(&s_mu);
}

void sim_ota_test_set_assets_inspect_fault(int fail_count)
{
    pthread_mutex_lock(&s_mu);
    s_assets_inspect_fault = fail_count;
    pthread_mutex_unlock(&s_mu);
}

void sim_ota_test_corrupt_assets_partition(void)
{
    pthread_mutex_lock(&s_mu);
    if (s_sim_assets_part && s_sim_assets_len > 0) {
        memset(s_sim_assets_part, 0xFF, s_sim_assets_len);
    }
    s_status.assets_valid = false;
    pthread_mutex_unlock(&s_mu);
}

void sim_ota_test_get_otadata(sim_ota_otadata_entry_t out_two[2], int *out_boot_slot)
{
    pthread_mutex_lock(&s_mu);
    sim_otadata_ensure_inited_locked();
    if (out_two) {
        for (int i = 0; i < 2; i++) {
            out_two[i].ota_seq   = s_otadata[i].ota_seq;
            out_two[i].ota_state = s_otadata[i].ota_state;
            out_two[i].crc_valid = (s_otadata[i].ota_seq != UINT32_MAX &&
                                    s_otadata[i].crc == sim_otadata_crc(&s_otadata[i]));
        }
    }
    if (out_boot_slot) {
        *out_boot_slot = sim_otadata_get_boot_slot_locked();
    }
    pthread_mutex_unlock(&s_mu);
}
