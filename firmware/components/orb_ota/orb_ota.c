#include "orb_platform_ota.h"
#include "orb_platform.h"
#include "orb_platform_fs.h"
#include "orb_platform_net.h"
#include "fonts/orb_fonts.h"
#include "media/orb_media.h"
#include "sys/orb_notes_policy.h"
#include "sys/orb_ota_ext.h"

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"

#include <ctype.h>
#include <errno.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *TAG = "orb_ota";

/* NVS keys (all <= 15 chars per ESP-IDF NVS key length limit) */
#define OTA_KV_MANIFEST_URL   "ota_manifest"
/* Unified atomic transaction record blob (single nvs_set_blob + nvs_commit) */
#define OTA_KV_TXN_BLOB       "ota_txn"
/* Legacy individual transaction keys cleaned up on commit / factory reset */
#define OTA_KV_TXN_STATE      "ota_txn_st"
#define OTA_KV_TXN_SLOT       "ota_txn_slot"
#define OTA_KV_TXN_PREV       "ota_txn_prev"
#define OTA_KV_TXN_APP_SHA    "ota_txn_asha"
#define OTA_KV_TXN_APP_SIZE   "ota_txn_asz"
#define OTA_KV_TXN_AS_SHA     "ota_txn_fsha"
#define OTA_KV_TXN_AS_VER     "ota_txn_fver"
#define OTA_KV_TXN_AS_CRC     "ota_txn_fcrc"
#define OTA_KV_TXN_HAS_AS     "ota_txn_hasf"
#define OTA_KV_TXN_BAK_SHA    "ota_txn_bsha"
#define OTA_KV_TXN_BAK_SIZE   "ota_txn_bsz"
#define OTA_KV_TXN_BAK_VER    "ota_txn_bver"
#define OTA_KV_LEGACY_PEND    "ota_as_pend"
#define OTA_KV_LEGACY_SHA     "ota_as_sha"
#define OTA_KV_LEGACY_VER     "ota_as_ver"

typedef enum {
    OTA_TXN_NONE            = 0,
    OTA_TXN_COMMITTED       = 1,
    OTA_TXN_APPLYING        = 2,
    OTA_TXN_APPLIED_PEND_OK = 3,
} ota_txn_state_t;

#define OTA_TXN_REC_MAGIC     0x4F54584Eu /* "OTXN" */
#define OTA_TXN_REC_VER       ORB_OTA_TXN_PROTOCOL_VERSION
#define OTA_TXN_FLAG_HAS_APP     (1u << 0)
#define OTA_TXN_FLAG_HAS_AS      (1u << 1)
#define OTA_TXN_FLAG_HAS_BAK     (1u << 2)
#define OTA_TXN_FLAG_REQUIRE_BAK (1u << 3)

typedef enum {
    ASSETS_INSPECT_VALID = 0,     /* Installed assets verified intact (ORBA magic/table/CRC32/meta) */
    ASSETS_INSPECT_INVALID,       /* Partition read OK; confirmed absent/blank/corrupt ORBA */
    ASSETS_INSPECT_ERR_CHECK,     /* Could not inspect (partition missing, Flash I/O error, or OOM) */
} assets_inspect_result_t;

/* 168-byte self-checksumming OTA transaction record stored in one atomic NVS blob. */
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
} ota_txn_record_t;

#define OTA_EXPECTED_PROJECT   "orb_badge"
#define OTA_ESP32S3_CHIP_ID    0x0009u
#define OTA_APP_HDR_BUF_SIZE   320u
#define OTA_IO_CHUNK_SIZE      4096u
#define OTA_MANIFEST_MAX_SIZE  (32u * 1024u)
#define OTA_ASSETS_STAGE_TMP   "/media/.ota_assets.tmp"
#define OTA_ASSETS_BACKUP_TMP  "/media/.ota_assets_bak.tmp"
#define OTA_ORBA_MAGIC         0x4142524Fu /* "ORBA" */
#define OTA_FLASH_SECTOR_SIZE  4096u
#define OTA_WORKER_STACK_SIZE  8192u       /* Internal SRAM stack (touches Flash/NVS/FATFS) */
#define OTA_DEFAULT_MIN_FREE   (32u * 1024u)
#define OTA_STAGE_MARGIN_BYTES (64u * 1024u)
#define OTA_COMBO_MARGIN_BYTES (96u * 1024u)

static SemaphoreHandle_t     s_mu = NULL;
static StaticSemaphore_t     s_online_done_sem_buf;
static SemaphoreHandle_t     s_online_done_sem = NULL;
static bool                  s_inited = false;
static orb_ota_status_t      s_status;
static orb_ota_manifest_t    s_last_manifest;
static bool                  s_has_last_manifest = false;
static orb_ota_progress_cb_t s_prog_cb = NULL;
static void                 *s_prog_ud = NULL;
static orb_ota_owner_t       s_owner = ORB_OTA_OWNER_NONE;
static orb_ota_txn_handle_t  s_txn_handle = ORB_OTA_TXN_HANDLE_INVALID;
static orb_ota_txn_handle_t  s_manual_handle = ORB_OTA_TXN_HANDLE_INVALID;
static uint32_t              s_next_handle_seq = 1u;
static bool                  s_ready_boot_switched = false;
static bool                  s_ready_has_assets = false;
static const esp_partition_t *s_pending_boot_part = NULL;
static bool                  s_has_pending_txn = false;
static ota_txn_record_t      s_pending_txn;
static bool                  s_online_running = false;
static bool                  s_reboot_scheduled = false;
static atomic_bool           s_cancel_requested = false;
static bool                  s_boot_assets_apply_failed = false;
static bool                  s_boot_media_mount_failed = false;

/* Combined online OTA transaction staging context */
typedef struct {
    bool     active;
    bool     has_assets;
    char     target_slot[16];
    char     prev_slot[16];
    char     assets_sha256[65];
    uint32_t assets_res_ver;
    uint32_t assets_crc32;
    uint32_t min_assets_res_ver;
    uint8_t  pct_base;
    uint8_t  pct_span;
} ota_combo_ctx_t;

static ota_combo_ctx_t s_combo;

/* Active streaming OTA session state (single writer guarded by s_mu + owner_handle) */
typedef struct {
    bool                   active;
    orb_ota_txn_handle_t   owner_handle;
    bool                   defer_commit; /* True during combined OTA assets phase */
    orb_ota_target_t       target;
    size_t                 expected_size;
    size_t                 received;
    char                   expected_sha256[65];
    char                   expected_version[32];
    uint32_t               expected_assets_res_ver;
    uint32_t               min_assets_res_ver;
    uint32_t               expected_assets_crc32;
    uint64_t               required_media_bytes;
    mbedtls_sha256_context sha_ctx;
    bool                   sha_inited;
    uint8_t                hdr_buf[OTA_APP_HDR_BUF_SIZE];
    size_t                 hdr_len;
    bool                   hdr_checked;
    char                   parsed_version[32];
    /* App OTA */
    const esp_partition_t *update_part;
    esp_ota_handle_t       ota_handle;
    bool                   ota_handle_open;
    /* Assets persistent staging:
     * - Direct to /media/.ota_assets.tmp when free space already suffices.
     * - Buffered in PSRAM purely for pre-reclaim full verification when /media
     *   needs meeting-note reclaim, then written to /media/.ota_assets.tmp
     *   (NEVER directly flashed to active mmap'd assets partition from PSRAM). */
    bool                   verify_buf_mode;
    orb_fs_file_t         *stage_fp;
    uint8_t               *verify_buf;
    size_t                 verify_cap;
    uint8_t                last_reported_pct;
} ota_stream_t;

static ota_stream_t s_stream;

/* ---- Low-Level Helpers ---- */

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

static void lock_ota(void)
{
    if (!s_mu) s_mu = xSemaphoreCreateRecursiveMutex();
    if (s_mu) xSemaphoreTakeRecursive(s_mu, portMAX_DELAY);
}

static void unlock_ota(void)
{
    if (s_mu) xSemaphoreGiveRecursive(s_mu);
}

static void set_err(char *buf, size_t sz, const char *msg)
{
    if (buf && sz > 0) {
        snprintf(buf, sz, "%s", msg ? msg : "OTA error");
    }
}

static void sha256_to_hex(const uint8_t digest[32], char out[65])
{
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[i * 2]     = kHex[(digest[i] >> 4) & 0x0F];
        out[i * 2 + 1] = kHex[digest[i] & 0x0F];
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
        unsigned char c = (unsigned char)in[i];
        if (!isxdigit(c)) {
            out[0] = '\0';
            return false;
        }
        out[i] = (char)tolower(c);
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

static void emit_progress_locked(void)
{
    orb_ota_status_t snap = s_status;
    orb_ota_progress_cb_t cb = s_prog_cb;
    void *ud = s_prog_ud;
    if (cb) {
        unlock_ota();
        cb(&snap, ud);
        lock_ota();
    }
}

static void set_status_locked(orb_ota_state_t st, uint8_t pct,
                              const char *stage, const char *err)
{
    s_status.state = st;
    s_status.progress_pct = pct > 100 ? 100 : pct;
    if (stage) {
        snprintf(s_status.stage, sizeof(s_status.stage), "%s", stage);
    }
    if (err) {
        snprintf(s_status.error, sizeof(s_status.error), "%s", err);
    } else if (st != ORB_OTA_STATE_ERROR) {
        s_status.error[0] = '\0';
    }
    emit_progress_locked();
}

static orb_ota_txn_handle_t alloc_handle_locked(void)
{
    uint32_t h = s_next_handle_seq++;
    if (h == ORB_OTA_TXN_HANDLE_INVALID) {
        h = s_next_handle_seq++;
    }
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
    ok &= kv_erase_blob_checked(OTA_KV_TXN_BLOB);
    ok &= kv_erase_i32_checked(OTA_KV_TXN_STATE);
    ok &= kv_erase_str_checked(OTA_KV_TXN_SLOT);
    ok &= kv_erase_str_checked(OTA_KV_TXN_PREV);
    ok &= kv_erase_str_checked(OTA_KV_TXN_APP_SHA);
    ok &= kv_erase_i32_checked(OTA_KV_TXN_APP_SIZE);
    ok &= kv_erase_str_checked(OTA_KV_TXN_AS_SHA);
    ok &= kv_erase_i32_checked(OTA_KV_TXN_AS_VER);
    ok &= kv_erase_i32_checked(OTA_KV_TXN_AS_CRC);
    ok &= kv_erase_i32_checked(OTA_KV_TXN_HAS_AS);
    ok &= kv_erase_str_checked(OTA_KV_TXN_BAK_SHA);
    ok &= kv_erase_i32_checked(OTA_KV_TXN_BAK_SIZE);
    ok &= kv_erase_i32_checked(OTA_KV_TXN_BAK_VER);
    ok &= kv_erase_i32_checked(OTA_KV_LEGACY_PEND);
    ok &= kv_erase_str_checked(OTA_KV_LEGACY_SHA);
    ok &= kv_erase_i32_checked(OTA_KV_LEGACY_VER);
    return ok;
}

static bool txn_save_and_verify(const ota_txn_record_t *rec)
{
    if (!rec) return false;
    ota_txn_record_t copy = *rec;
    copy.magic     = OTA_TXN_REC_MAGIC;
    copy.proto_ver = OTA_TXN_REC_VER;
    copy.crc32     = orb_media_crc32(&copy, offsetof(ota_txn_record_t, crc32));

    if (orb_platform_kv_set_blob_ex(OTA_KV_TXN_BLOB, &copy, sizeof(copy)) != ORB_KV_OK) {
        return false;
    }

    /* Mandatory readback check to prove persistence before destructive Flash erase */
    ota_txn_record_t rb;
    size_t rb_sz = sizeof(rb);
    if (orb_platform_kv_get_blob_ex(OTA_KV_TXN_BLOB, &rb, &rb_sz) != ORB_KV_OK ||
        rb_sz != sizeof(rb) ||
        memcmp(&rb, &copy, sizeof(copy)) != 0) {
        return false;
    }
    return true;
}

static bool txn_load(ota_txn_record_t *out, bool *out_io_err)
{
    if (out_io_err) *out_io_err = false;
    if (!out) return false;
    memset(out, 0, sizeof(*out));

    size_t sz = sizeof(*out);
    orb_kv_err_t rc = orb_platform_kv_get_blob_ex(OTA_KV_TXN_BLOB, out, &sz);
    if (rc == ORB_KV_NOT_FOUND) {
        return false;
    }
    if (rc != ORB_KV_OK) {
        if (out_io_err) *out_io_err = true;
        return false;
    }
    uint32_t calc_crc = orb_media_crc32(out, offsetof(ota_txn_record_t, crc32));
    if (sz != sizeof(*out) ||
        out->magic != OTA_TXN_REC_MAGIC ||
        out->proto_ver != OTA_TXN_REC_VER ||
        out->crc32 != calc_crc) {
        ESP_LOGE(TAG, "Corrupted OTA transaction blob in NVS");
        memset(out, 0, sizeof(*out));
        if (out_io_err) *out_io_err = true;
        return false;
    }
    return true;
}

/* ---- URL & Redirect Validation Policy ---- */

static bool is_url_allowed_with_limit(const char *url, size_t max_len)
{
    if (!url || url[0] == '\0') return false;
    size_t len = strlen(url);
    if (len < 10 || len >= max_len) return false;
    /* Firmware strictly requires HTTPS for OTA manifests, packages, and redirects */
    if (strncmp(url, "https://", 8) != 0) return false;
    const char *host = url + 8;
    if (host[0] == '\0' || host[0] == '/' || host[0] == ':' || host[0] == '.') {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)url[i];
        if (c <= 0x20u || c >= 0x7Fu) return false;
    }
    return true;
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

    /* Trim whitespace */
    while (*location == ' ' || *location == '\t') location++;
    size_t llen = strlen(location);
    while (llen > 0 && (location[llen - 1] == ' ' || location[llen - 1] == '\t' ||
                        location[llen - 1] == '\r' || location[llen - 1] == '\n')) {
        llen--;
    }
    if (llen == 0 || llen >= out_sz) return false;

    if (location[0] == '/') {
        if (llen >= 2 && location[1] == '/') {
            /* Scheme-relative URL: preserve https: */
            int n = snprintf(out_url, out_sz, "https:%.*s", (int)llen, location);
            if (n <= 0 || (size_t)n >= out_sz) return false;
        } else {
            /* Path-relative URL: preserve current scheme + authority */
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

    /* Per-hop HTTPS validation with signed-URL-safe length cap (2 KiB) */
    return orb_ota_is_redirect_url_allowed(out_url);
}

/* ---- ORBA Pack Inspection & Format/Resource Version Separation ---- */

static bool parse_orba_meta_json(const uint8_t *buf, size_t len,
                                 uint32_t hdr_format_ver,
                                 uint32_t *out_res_ver,
                                 bool *out_oom)
{
    if (out_oom) *out_oom = false;
    if (!buf || len < 2 || len > 1024 || !out_res_ver) return false;
    char *tmp = (char *)orb_net_malloc(len + 1);
    if (!tmp) {
        if (out_oom) *out_oom = true;
        return false;
    }
    memcpy(tmp, buf, len);
    tmp[len] = '\0';

    cJSON *root = cJSON_Parse(tmp);
    orb_net_free(tmp);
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

static assets_inspect_result_t inspect_installed_assets_partition(uint32_t *out_format_ver,
                                                                  uint32_t *out_res_ver,
                                                                  uint32_t *out_crc32,
                                                                  size_t   *out_total_size)
{
    if (out_format_ver) *out_format_ver = 0;
    if (out_res_ver)    *out_res_ver    = 0;
    if (out_crc32)      *out_crc32      = 0;
    if (out_total_size) *out_total_size = 0;

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "assets");
    if (!part) return ASSETS_INSPECT_ERR_CHECK;

    uint8_t hdr[20];
    if (esp_partition_read(part, 0, hdr, sizeof(hdr)) != ESP_OK) {
        return ASSETS_INSPECT_ERR_CHECK;
    }
    uint32_t magic      = rd_u32_le(hdr + 0);
    uint32_t fmt_ver    = rd_u32_le(hdr + 4);
    uint32_t file_count = rd_u32_le(hdr + 8);
    uint32_t total_size = rd_u32_le(hdr + 12);
    uint32_t expect_crc = rd_u32_le(hdr + 16);

    if (magic != OTA_ORBA_MAGIC || fmt_ver != ORB_ORBA_FORMAT_VERSION ||
        file_count < 4u || file_count > 32u ||
        total_size < 20u + file_count * 40u || total_size > part->size) {
        return ASSETS_INSPECT_INVALID;
    }

    size_t table_bytes = (size_t)file_count * 40u;
    uint8_t *table = (uint8_t *)orb_net_malloc(table_bytes);
    if (!table) return ASSETS_INSPECT_ERR_CHECK;
    if (esp_partition_read(part, 20u, table, table_bytes) != ESP_OK) {
        orb_net_free(table);
        return ASSETS_INSPECT_ERR_CHECK;
    }

    bool found_meta = false;
    uint32_t meta_ofs = 0, meta_sz = 0;
    bool found_fonts[ORB_FONT_ID_COUNT] = {false};
    for (uint32_t i = 0; i < file_count; i++) {
        const uint8_t *e = table + i * 40u;
        char name[33];
        memcpy(name, e, 32u);
        name[32] = '\0';
        uint32_t ofs = rd_u32_le(e + 32u);
        uint32_t sz  = rd_u32_le(e + 36u);
        if (ofs < 20u + table_bytes || ofs > total_size || sz > total_size - ofs) {
            orb_net_free(table);
            return ASSETS_INSPECT_INVALID;
        }
        if (strcmp(name, ORB_ORBA_META_ENTRY_NAME) == 0) {
            found_meta = true;
            meta_ofs = ofs;
            meta_sz = sz;
        } else {
            for (int id = 0; id < ORB_FONT_ID_COUNT; id++) {
                const char *fn = orb_fonts_filename((orb_font_id_t)id);
                if (fn && strcmp(name, fn) == 0 && sz >= 48u) {
                    found_fonts[id] = true;
                }
            }
        }
    }

    uint32_t crc = orb_media_crc32_init();
    crc = orb_media_crc32_update(crc, table, table_bytes);
    orb_net_free(table);

    for (int id = 0; id < ORB_FONT_ID_COUNT; id++) {
        if (!found_fonts[id]) return ASSETS_INSPECT_INVALID;
    }

    uint8_t *buf = (uint8_t *)orb_net_malloc(OTA_IO_CHUNK_SIZE);
    if (!buf) return ASSETS_INSPECT_ERR_CHECK;

    size_t pos = 20u + table_bytes;
    bool read_ok = true;
    while (pos < total_size) {
        size_t want = total_size - pos;
        if (want > OTA_IO_CHUNK_SIZE) want = OTA_IO_CHUNK_SIZE;
        if (esp_partition_read(part, pos, buf, want) != ESP_OK) {
            read_ok = false;
            break;
        }
        crc = orb_media_crc32_update(crc, buf, want);
        pos += want;
    }
    orb_net_free(buf);

    if (!read_ok) {
        return ASSETS_INSPECT_ERR_CHECK;
    }
    if (orb_media_crc32_final(crc) != expect_crc) {
        return ASSETS_INSPECT_INVALID;
    }

    uint32_t res_ver = 1u; /* Legacy 4-entry ORBA v1 defaults to resource_version 1 */
    if (found_meta) {
        if (meta_sz < 2u || meta_sz > 1024u) return ASSETS_INSPECT_INVALID;
        uint8_t *mbuf = (uint8_t *)orb_net_malloc(meta_sz);
        if (!mbuf) return ASSETS_INSPECT_ERR_CHECK;
        if (esp_partition_read(part, meta_ofs, mbuf, meta_sz) != ESP_OK) {
            orb_net_free(mbuf);
            return ASSETS_INSPECT_ERR_CHECK;
        }
        bool oom = false;
        bool mok = parse_orba_meta_json(mbuf, meta_sz, fmt_ver, &res_ver, &oom);
        orb_net_free(mbuf);
        if (!mok) {
            return oom ? ASSETS_INSPECT_ERR_CHECK : ASSETS_INSPECT_INVALID;
        }
    }

    if (out_format_ver) *out_format_ver = fmt_ver;
    if (out_res_ver)    *out_res_ver    = res_ver;
    if (out_crc32)      *out_crc32      = expect_crc;
    if (out_total_size) *out_total_size = total_size;
    return ASSETS_INSPECT_VALID;
}

static bool validate_orba_source(bool from_mem, const uint8_t *mem_buf,
                                 const char *file_path, size_t file_size,
                                 uint32_t expected_res_ver,
                                 uint32_t min_res_ver,
                                 uint32_t expected_crc32,
                                 uint32_t *out_format_ver,
                                 uint32_t *out_res_ver,
                                 uint32_t *out_crc32,
                                 char *err_buf, size_t err_sz)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "assets");
    size_t max_part_size = part ? part->size : (2u * 1024u * 1024u);

    if (file_size < 20u || file_size > max_part_size) {
        set_err(err_buf, err_sz, "assets.bin 大小超出分区限制");
        return false;
    }

    orb_fs_file_t *fp = NULL;
    uint8_t hdr[20];
    if (from_mem) {
        if (!mem_buf) {
            set_err(err_buf, err_sz, "assets 缓冲无效");
            return false;
        }
        memcpy(hdr, mem_buf, sizeof(hdr));
    } else {
        fp = orb_platform_fs_open(file_path, "rb");
        if (!fp) {
            set_err(err_buf, err_sz, "无法打开暂存 assets.bin");
            return false;
        }
        if (orb_platform_fs_read(fp, hdr, sizeof(hdr)) != sizeof(hdr)) {
            orb_platform_fs_close(fp);
            set_err(err_buf, err_sz, "读取 ORBA 头失败");
            return false;
        }
    }

    uint32_t magic      = rd_u32_le(hdr + 0);
    uint32_t fmt_ver    = rd_u32_le(hdr + 4);
    uint32_t file_count = rd_u32_le(hdr + 8);
    uint32_t total_size = rd_u32_le(hdr + 12);
    uint32_t expect_crc = rd_u32_le(hdr + 16);

    if (magic != OTA_ORBA_MAGIC) {
        if (fp) orb_platform_fs_close(fp);
        set_err(err_buf, err_sz, "无效的 assets.bin（非 ORBA 格式）");
        return false;
    }
    if (fmt_ver != ORB_ORBA_FORMAT_VERSION) {
        if (fp) orb_platform_fs_close(fp);
        set_err(err_buf, err_sz, "不支持的 ORBA 容器格式版本");
        return false;
    }
    if (file_count < 4u || file_count > 32u || total_size != file_size ||
        20u + (size_t)file_count * 40u > total_size) {
        if (fp) orb_platform_fs_close(fp);
        set_err(err_buf, err_sz, "ORBA 条目表长度异常");
        return false;
    }

    size_t table_bytes = (size_t)file_count * 40u;
    uint8_t *table = (uint8_t *)orb_net_malloc(table_bytes);
    if (!table) {
        if (fp) orb_platform_fs_close(fp);
        set_err(err_buf, err_sz, "内存不足");
        return false;
    }

    if (from_mem) {
        memcpy(table, mem_buf + 20u, table_bytes);
    } else {
        if (orb_platform_fs_read(fp, table, table_bytes) != table_bytes) {
            orb_net_free(table);
            orb_platform_fs_close(fp);
            set_err(err_buf, err_sz, "读取 ORBA 条目表失败");
            return false;
        }
    }

    bool found_fonts[ORB_FONT_ID_COUNT] = {false};
    bool found_meta = false;
    uint32_t meta_ofs = 0, meta_sz = 0;

    for (uint32_t i = 0; i < file_count; i++) {
        const uint8_t *e = table + i * 40u;
        char name[33];
        memcpy(name, e, 32u);
        name[32] = '\0';
        uint32_t ofs = rd_u32_le(e + 32u);
        uint32_t sz  = rd_u32_le(e + 36u);
        if (ofs < 20u + table_bytes || ofs > total_size || sz > total_size - ofs) {
            orb_net_free(table);
            if (fp) orb_platform_fs_close(fp);
            set_err(err_buf, err_sz, "ORBA 字体条目越界");
            return false;
        }
        if (strcmp(name, ORB_ORBA_META_ENTRY_NAME) == 0) {
            if (sz < 2u || sz > 1024u) {
                orb_net_free(table);
                if (fp) orb_platform_fs_close(fp);
                set_err(err_buf, err_sz, "ORBA 元数据条目大小异常");
                return false;
            }
            found_meta = true;
            meta_ofs = ofs;
            meta_sz = sz;
        } else {
            if (sz < 48u) {
                orb_net_free(table);
                if (fp) orb_platform_fs_close(fp);
                set_err(err_buf, err_sz, "ORBA 字体条目大小异常");
                return false;
            }
            for (int id = 0; id < ORB_FONT_ID_COUNT; id++) {
                const char *fn = orb_fonts_filename((orb_font_id_t)id);
                if (fn && strcmp(name, fn) == 0) {
                    found_fonts[id] = true;
                }
            }
        }
    }

    uint32_t crc = orb_media_crc32_init();
    crc = orb_media_crc32_update(crc, table, table_bytes);
    orb_net_free(table);

    for (int id = 0; id < ORB_FONT_ID_COUNT; id++) {
        if (!found_fonts[id]) {
            if (fp) orb_platform_fs_close(fp);
            set_err(err_buf, err_sz, "assets.bin 缺少必需字库文件");
            return false;
        }
    }

    uint8_t *meta_copy = NULL;
    if (found_meta) {
        meta_copy = (uint8_t *)malloc(meta_sz);
        if (!meta_copy) {
            if (fp) orb_platform_fs_close(fp);
            set_err(err_buf, err_sz, "内存不足");
            return false;
        }
    }

    size_t cur_pos = 20u + table_bytes;
    size_t remain = total_size - cur_pos;
    if (from_mem) {
        crc = orb_media_crc32_update(crc, mem_buf + cur_pos, remain);
        if (found_meta) {
            memcpy(meta_copy, mem_buf + meta_ofs, meta_sz);
        }
    } else {
        uint8_t *io = (uint8_t *)orb_net_malloc(OTA_IO_CHUNK_SIZE);
        if (!io) {
            free(meta_copy);
            orb_platform_fs_close(fp);
            set_err(err_buf, err_sz, "内存不足");
            return false;
        }
        while (remain > 0) {
            size_t want = remain > OTA_IO_CHUNK_SIZE ? OTA_IO_CHUNK_SIZE : remain;
            size_t got = orb_platform_fs_read(fp, io, want);
            if (got != want) {
                orb_net_free(io);
                free(meta_copy);
                orb_platform_fs_close(fp);
                set_err(err_buf, err_sz, "校验读取 assets.bin 失败");
                return false;
            }
            if (found_meta && cur_pos + got > meta_ofs && cur_pos < meta_ofs + meta_sz) {
                size_t ov_start = cur_pos > meta_ofs ? cur_pos : meta_ofs;
                size_t ov_end = (cur_pos + got) < (meta_ofs + meta_sz) ? (cur_pos + got) : (meta_ofs + meta_sz);
                memcpy(meta_copy + (ov_start - meta_ofs), io + (ov_start - cur_pos), ov_end - ov_start);
            }
            crc = orb_media_crc32_update(crc, io, got);
            cur_pos += got;
            remain -= got;
        }
        orb_net_free(io);
        orb_platform_fs_close(fp);
    }

    if (orb_media_crc32_final(crc) != expect_crc) {
        free(meta_copy);
        set_err(err_buf, err_sz, "assets.bin CRC32 校验失败");
        return false;
    }

    if (expected_crc32 != 0 && expect_crc != expected_crc32) {
        free(meta_copy);
        set_err(err_buf, err_sz, "assets.bin CRC32 与清单声明不符");
        return false;
    }

    uint32_t res_ver = 1u;
    if (found_meta) {
        bool mok = parse_orba_meta_json(meta_copy, meta_sz, fmt_ver, &res_ver, NULL);
        free(meta_copy);
        if (!mok) {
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

static bool compute_file_sha256(const char *file_path, size_t file_size, char out_hex[65])
{
    orb_fs_file_t *fp = orb_platform_fs_open(file_path, "rb");
    uint8_t *io = fp ? (uint8_t *)orb_net_malloc(OTA_IO_CHUNK_SIZE) : NULL;
    if (!fp || !io) {
        if (fp) orb_platform_fs_close(fp);
        orb_net_free(io);
        return false;
    }
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    size_t done = 0;
    bool ok = true;
    while (done < file_size) {
        size_t want = file_size - done;
        if (want > OTA_IO_CHUNK_SIZE) want = OTA_IO_CHUNK_SIZE;
        size_t got = orb_platform_fs_read(fp, io, want);
        if (got != want) { ok = false; break; }
        mbedtls_sha256_update(&sha, io, got);
        done += got;
    }
    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    orb_net_free(io);
    orb_platform_fs_close(fp);
    if (!ok) return false;
    sha256_to_hex(digest, out_hex);
    return true;
}

static bool compute_partition_sha256(const esp_partition_t *part, size_t len, char out_hex[65])
{
    if (!part || len == 0 || len > part->size) return false;
    uint8_t *io = (uint8_t *)orb_net_malloc(OTA_IO_CHUNK_SIZE);
    if (!io) return false;

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    size_t ofs = 0;
    bool ok = true;
    while (ofs < len) {
        size_t want = len - ofs;
        if (want > OTA_IO_CHUNK_SIZE) want = OTA_IO_CHUNK_SIZE;
        if (esp_partition_read(part, ofs, io, want) != ESP_OK) {
            ok = false;
            break;
        }
        mbedtls_sha256_update(&sha, io, want);
        ofs += want;
    }
    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    orb_net_free(io);
    if (!ok) return false;
    sha256_to_hex(digest, out_hex);
    return true;
}

static bool backup_installed_assets_to_media(size_t assets_size, char out_sha[65])
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "assets");
    if (!part || assets_size < 20u || assets_size > part->size) return false;

    uint64_t total_b = 0, free_b = 0;
    if (esp_vfs_fat_info(ORB_MEDIA_MOUNT_POINT, &total_b, &free_b) != ESP_OK ||
        free_b < (uint64_t)assets_size + 32768ULL) {
        ESP_LOGE(TAG, "Insufficient /media space (%llu B) to back up old assets (%u B)",
                 (unsigned long long)free_b, (unsigned)assets_size);
        return false;
    }

    orb_fs_file_t *fp = orb_platform_fs_open(OTA_ASSETS_BACKUP_TMP, "wb");
    uint8_t *io = fp ? (uint8_t *)orb_net_malloc(OTA_IO_CHUNK_SIZE) : NULL;
    if (!fp || !io) {
        if (fp) orb_platform_fs_close(fp);
        orb_net_free(io);
        orb_platform_fs_remove(OTA_ASSETS_BACKUP_TMP);
        return false;
    }

    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);

    size_t ofs = 0;
    bool ok = true;
    while (ofs < assets_size) {
        size_t want = assets_size - ofs;
        if (want > OTA_IO_CHUNK_SIZE) want = OTA_IO_CHUNK_SIZE;
        if (esp_partition_read(part, ofs, io, want) != ESP_OK ||
            orb_platform_fs_write(fp, io, want) != want) {
            ok = false;
            break;
        }
        mbedtls_sha256_update(&sha, io, want);
        ofs += want;
    }
    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    orb_net_free(io);

    bool closed = orb_platform_fs_close(fp);
    if (!ok || !closed) {
        orb_platform_fs_remove(OTA_ASSETS_BACKUP_TMP);
        return false;
    }
    if (!orb_platform_fs_rename(OTA_ASSETS_BACKUP_TMP, ORB_OTA_ASSETS_BACKUP_PATH)) {
        orb_platform_fs_remove(OTA_ASSETS_BACKUP_TMP);
        return false;
    }
    sha256_to_hex(digest, out_sha);
    ESP_LOGI(TAG, "Backed up previous assets partition (%u B, sha256=%.16s...) for rollback recovery",
             (unsigned)assets_size, out_sha);
    return true;
}

static bool flash_assets_partition_from_file(const char *file_path, size_t file_size,
                                             uint32_t expected_crc32,
                                             const char *expected_sha256,
                                             char *err_buf, size_t err_sz)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "assets");
    if (!part) {
        set_err(err_buf, err_sz, "未找到 assets 分区");
        return false;
    }
    if (file_size == 0 || file_size > part->size) {
        set_err(err_buf, err_sz, "assets.bin 超出分区容量");
        return false;
    }

    size_t erase_len = (file_size + OTA_FLASH_SECTOR_SIZE - 1u) & ~(OTA_FLASH_SECTOR_SIZE - 1u);
    if (erase_len > part->size) erase_len = part->size;

    ESP_LOGI(TAG, "Erasing assets partition (%u B) for %u B image...",
             (unsigned)erase_len, (unsigned)file_size);
    esp_err_t err = esp_partition_erase_range(part, 0, erase_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_partition_erase_range(assets) failed: %s", esp_err_to_name(err));
        set_err(err_buf, err_sz, "擦除 assets 分区失败");
        return false;
    }

    orb_fs_file_t *fp = orb_platform_fs_open(file_path, "rb");
    if (!fp) {
        set_err(err_buf, err_sz, "打开暂存 assets.bin 失败");
        return false;
    }
    uint8_t *io = (uint8_t *)orb_net_malloc(OTA_IO_CHUNK_SIZE);
    if (!io) {
        orb_platform_fs_close(fp);
        set_err(err_buf, err_sz, "内存不足");
        return false;
    }

    size_t ofs = 0;
    bool ok = true;
    while (ofs < file_size) {
        size_t want = file_size - ofs;
        if (want > OTA_IO_CHUNK_SIZE) want = OTA_IO_CHUNK_SIZE;
        if (orb_platform_fs_read(fp, io, want) != want) {
            ok = false;
            set_err(err_buf, err_sz, "读取暂存 assets.bin 失败");
            break;
        }
        err = esp_partition_write(part, ofs, io, want);
        if (err != ESP_OK) {
            ok = false;
            set_err(err_buf, err_sz, "写入 assets 分区失败");
            break;
        }
        ofs += want;
    }
    orb_net_free(io);
    orb_platform_fs_close(fp);

    if (!ok) return false;

    uint32_t rb_fmt = 0, rb_res = 0, rb_crc = 0;
    size_t rb_sz = 0;
    if (inspect_installed_assets_partition(&rb_fmt, &rb_res, &rb_crc, &rb_sz) != ASSETS_INSPECT_VALID ||
        rb_sz != file_size ||
        (expected_crc32 != 0 && rb_crc != expected_crc32)) {
        set_err(err_buf, err_sz, "assets 写入回读 CRC 校验失败");
        return false;
    }
    if (expected_sha256 && expected_sha256[0] != '\0') {
        char rb_sha[65] = "";
        if (!compute_partition_sha256(part, file_size, rb_sha) ||
            strcmp(rb_sha, expected_sha256) != 0) {
            set_err(err_buf, err_sz, "assets 写入回读 SHA256 校验失败");
            return false;
        }
    }
    ESP_LOGI(TAG, "Flashed assets partition OK (fmt=v%u res=v%u crc32=0x%08x)",
             (unsigned)rb_fmt, (unsigned)rb_res, (unsigned)rb_crc);
    return true;
}

/* ---- Public Lifecycle & Info ---- */

void orb_ota_init(void)
{
    lock_ota();
    if (s_inited) {
        unlock_ota();
        return;
    }
    memset(&s_status, 0, sizeof(s_status));
    memset(&s_stream, 0, sizeof(s_stream));
    memset(&s_combo, 0, sizeof(s_combo));

    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc && desc->version[0] != '\0') {
        snprintf(s_status.running_version, sizeof(s_status.running_version), "%.31s", desc->version);
    } else {
        snprintf(s_status.running_version, sizeof(s_status.running_version), "dev");
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running) {
        snprintf(s_status.running_slot, sizeof(s_status.running_slot), "%.15s", running->label);
        esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
        if (esp_ota_get_state_partition(running, &st) == ESP_OK &&
            st == ESP_OTA_IMG_PENDING_VERIFY) {
            s_status.pending_verify = true;
        }
    } else {
        snprintf(s_status.running_slot, sizeof(s_status.running_slot), "unknown");
    }

    uint32_t afmt = 0, ares = 0, acrc = 0;
    size_t asz = 0;
    s_status.assets_valid   = (inspect_installed_assets_partition(&afmt, &ares, &acrc, &asz) == ASSETS_INSPECT_VALID);
    s_status.assets_version = ares;
    s_status.assets_crc32   = acrc;
    s_status.state          = ORB_OTA_STATE_IDLE;
    s_inited = true;

    ESP_LOGI(TAG, "OTA init: version=%s slot=%s pending_verify=%d assets_valid=%d (fmt=v%u res=v%u crc=0x%08x)",
             s_status.running_version, s_status.running_slot, (int)s_status.pending_verify,
             (int)s_status.assets_valid, (unsigned)afmt, (unsigned)s_status.assets_version,
             (unsigned)s_status.assets_crc32);
    unlock_ota();
}

void orb_ota_get_version(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    lock_ota();
    if (s_inited && s_status.running_version[0] != '\0') {
        snprintf(out, out_sz, "%s", s_status.running_version);
        unlock_ota();
        return;
    }
    unlock_ota();
    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc && desc->version[0] != '\0') {
        snprintf(out, out_sz, "%.31s", desc->version);
    } else {
        snprintf(out, out_sz, "dev");
    }
}

void orb_ota_get_status(orb_ota_status_t *out)
{
    if (!out) return;
    if (!s_inited) orb_ota_init();
    lock_ota();
    *out = s_status;
    unlock_ota();
}

/*
 * Defensive otadata recovery when boot partition was already switched away from
 * the running partition (per ESP-IDF v5.5.5 esp_ota_ops.c:581-596, 912-942,
 * 1041-1097 and bootloader_utility.c:398-451):
 *   1. Point boot partition back to `running` if needed.
 *   2. Immediately mark `running` as ESP_OTA_IMG_VALID (esp_ota_set_boot_partition
 *      writes ESP_OTA_IMG_NEW under CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE, which
 *      would turn into PENDING_VERIFY -> ABORTED if a subsequent boot lost power).
 *   3. Invalidate the inactive (cancelled) otadata sector so Bootloader cannot
 *      fall back to the cancelled image even on interrupted boot.
 */
static bool revert_boot_partition_to_running(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (!running) return false;

    const esp_partition_t *boot = esp_ota_get_boot_partition();
    if (boot != running) {
        esp_err_t err = esp_ota_set_boot_partition(running);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed reverting boot partition to %s: %s",
                     running->label, esp_err_to_name(err));
            return false;
        }
    }

    esp_ota_img_states_t run_st = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &run_st) != ESP_OK ||
        run_st != ESP_OTA_IMG_VALID) {
        esp_err_t verr = esp_ota_mark_app_valid_cancel_rollback();
        if (verr != ESP_OK) {
            ESP_LOGE(TAG, "Failed marking running slot %s VALID after revert: %s",
                     running->label, esp_err_to_name(verr));
            return false;
        }
    }

    const esp_partition_t *other = esp_ota_get_next_update_partition(running);
    if (other && other != running) {
        esp_ota_img_states_t other_st = ESP_OTA_IMG_UNDEFINED;
        if (esp_ota_get_state_partition(other, &other_st) == ESP_OK &&
            other_st != ESP_OTA_IMG_INVALID &&
            other_st != ESP_OTA_IMG_ABORTED) {
            esp_err_t ierr = esp_ota_invalidate_inactive_ota_data_slot();
            if (ierr != ESP_OK) {
                ESP_LOGE(TAG, "Failed invalidating cancelled slot %s in otadata: %s",
                         other->label, esp_err_to_name(ierr));
                return false;
            }
        }
    }

    /* Post-condition verification: running is boot partition, VALID, and candidate absent/invalid */
    if (esp_ota_get_boot_partition() != running) {
        ESP_LOGE(TAG, "Post-revert boot partition mismatch");
        return false;
    }
    run_st = ESP_OTA_IMG_UNDEFINED;
    if (esp_ota_get_state_partition(running, &run_st) != ESP_OK ||
        run_st != ESP_OTA_IMG_VALID) {
        ESP_LOGE(TAG, "Post-revert running slot state is not VALID (%d)", (int)run_st);
        return false;
    }
    if (other && other != running) {
        esp_ota_img_states_t other_st = ESP_OTA_IMG_UNDEFINED;
        if (esp_ota_get_state_partition(other, &other_st) == ESP_OK &&
            other_st != ESP_OTA_IMG_INVALID &&
            other_st != ESP_OTA_IMG_ABORTED) {
            ESP_LOGE(TAG, "Post-revert cancelled slot %s still selectable (%d)",
                     other->label, (int)other_st);
            return false;
        }
    }
    return true;
}

static bool can_reboot_locked(void)
{
    return (s_owner == ORB_OTA_OWNER_READY_REBOOT) &&
           (s_status.state == ORB_OTA_STATE_READY_REBOOT) &&
           s_status.reboot_required &&
           !s_online_running &&
           !s_stream.active &&
           !s_reboot_scheduled;
}

/* Forward declaration */
static void stream_cleanup_locked(void);

uint32_t orb_ota_get_txn_protocol_version(void)
{
    return ORB_OTA_TXN_PROTOCOL_VERSION;
}

orb_ota_owner_t orb_ota_get_owner(void)
{
    if (!s_inited) orb_ota_init();
    lock_ota();
    orb_ota_owner_t o = s_owner;
    unlock_ota();
    return o;
}

bool orb_ota_can_reboot(void)
{
    if (!s_inited) orb_ota_init();
    lock_ota();
    bool ok = can_reboot_locked();
    unlock_ota();
    return ok;
}

void orb_ota_set_progress_cb(orb_ota_progress_cb_t cb, void *user_ctx)
{
    lock_ota();
    s_prog_cb = cb;
    s_prog_ud = user_ctx;
    unlock_ota();
}

void orb_ota_get_manifest_url(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    if (orb_platform_kv_get_str(OTA_KV_MANIFEST_URL, out, out_sz) && out[0] != '\0') {
        return;
    }
    snprintf(out, out_sz, "%s", ORB_OTA_DEFAULT_MANIFEST_URL);
}

bool orb_ota_set_manifest_url(const char *url)
{
    if (orb_reset_barrier_active()) {
        return false;
    }
    if (!url || url[0] == '\0') {
        return kv_erase_str_checked(OTA_KV_MANIFEST_URL);
    }
    if (!orb_ota_is_url_allowed(url)) {
        return false;
    }
    return orb_platform_kv_set_str_ex(OTA_KV_MANIFEST_URL, url) == ORB_KV_OK;
}

bool orb_ota_cancel_pending(void)
{
    if (!s_inited) orb_ota_init();
    lock_ota();
    if (s_owner == ORB_OTA_OWNER_NONE) {
        unlock_ota();
        return true;
    }
    if (s_owner != ORB_OTA_OWNER_READY_REBOOT || s_reboot_scheduled) {
        unlock_ota();
        return false;
    }

    /* Normal deferred-switch path never touched otadata before orb_ota_commit_reboot().
     * Defensively verify boot partition == running; if revert fails, MUST NOT clear
     * txn metadata or staged assets files! */
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    bool need_revert = s_ready_boot_switched || (running && boot && boot != running);
    if (need_revert) {
        if (!revert_boot_partition_to_running()) {
            ESP_LOGE(TAG, "Cancel aborted: boot partition revert failed; preserving OTA txn and stage");
            unlock_ota();
            return false;
        }
        s_ready_boot_switched = false;
    }

    bool ok = true;
    ok &= clear_txn_kv_checked();
    if (orb_platform_fs_is_ready()) {
        ok &= orb_platform_fs_remove(OTA_ASSETS_STAGE_TMP);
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
        s_pending_boot_part   = NULL;
        s_has_pending_txn     = false;
        memset(&s_pending_txn, 0, sizeof(s_pending_txn));
        s_status.reboot_required = false;
        set_status_locked(ORB_OTA_STATE_IDLE, 0, "", NULL);
    }
    unlock_ota();
    return ok;
}

bool orb_ota_quiesce_for_reset(uint32_t timeout_ms)
{
    if (!s_inited) orb_ota_init();
    lock_ota();
    if (s_owner == ORB_OTA_OWNER_REBOOTING || s_reboot_scheduled) {
        unlock_ota();
        return false;
    }

    atomic_store(&s_cancel_requested, true);
    if (s_owner == ORB_OTA_OWNER_MANUAL) {
        stream_cleanup_locked();
        s_owner         = ORB_OTA_OWNER_NONE;
        s_txn_handle    = ORB_OTA_TXN_HANDLE_INVALID;
        s_manual_handle = ORB_OTA_TXN_HANDLE_INVALID;
    }

    uint32_t waited = 0;
    while (s_online_running && waited < timeout_ms) {
        SemaphoreHandle_t sem = s_online_done_sem;
        unlock_ota();
        uint32_t step = (timeout_ms - waited > 100u) ? 100u : (timeout_ms - waited);
        if (sem) {
            (void)xSemaphoreTake(sem, pdMS_TO_TICKS(step));
        } else {
            vTaskDelay(pdMS_TO_TICKS(step));
        }
        waited += step;
        lock_ota();
    }

    bool ok = (!s_online_running && !s_stream.active);
    unlock_ota();
    return ok;
}

bool orb_ota_factory_reset(void)
{
    if (!s_inited) orb_ota_init();
    if (!orb_ota_quiesce_for_reset(5000)) {
        ESP_LOGE(TAG, "OTA worker failed to quiesce before factory reset");
        return false;
    }

    lock_ota();
    if (s_owner == ORB_OTA_OWNER_REBOOTING || s_reboot_scheduled ||
        s_online_running || s_stream.active) {
        unlock_ota();
        return false;
    }

    /* Fail-closed: if otadata was switched away from running slot and revert fails,
     * refuse to clear OTA txn or staged files (leaving consistent state instead of
     * a bootable candidate slot paired with deleted assets/txn). */
    const esp_partition_t *running = esp_ota_get_running_partition();
    const esp_partition_t *boot = esp_ota_get_boot_partition();
    bool need_revert = s_ready_boot_switched || (running && boot && boot != running);
    if (need_revert) {
        if (!revert_boot_partition_to_running()) {
            ESP_LOGE(TAG, "Factory reset OTA cleanup aborted: boot partition revert failed");
            atomic_store(&s_cancel_requested, false);
            unlock_ota();
            return false;
        }
        s_ready_boot_switched = false;
    }

    s_owner               = ORB_OTA_OWNER_RESETTING;
    s_txn_handle          = ORB_OTA_TXN_HANDLE_INVALID;
    s_manual_handle       = ORB_OTA_TXN_HANDLE_INVALID;
    s_ready_boot_switched = false;
    s_ready_has_assets    = false;
    s_pending_boot_part   = NULL;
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
    unlock_ota();

    bool ok = true;
    ok &= kv_erase_str_checked(OTA_KV_MANIFEST_URL);
    ok &= clear_txn_kv_checked();

    if (orb_platform_fs_init()) {
        ok &= orb_platform_fs_remove(OTA_ASSETS_STAGE_TMP);
        ok &= orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        ok &= orb_platform_fs_remove(OTA_ASSETS_BACKUP_TMP);
        ok &= orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
        if (orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH) ||
            orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH)) {
            ok = false;
        }
    } else {
        ok = false;
    }

    lock_ota();
    if (s_owner == ORB_OTA_OWNER_RESETTING) {
        s_owner = ORB_OTA_OWNER_NONE;
    }
    atomic_store(&s_cancel_requested, false);
    unlock_ota();
    return ok;
}

/* ---- Boot-Time Slot-Bound Transaction Apply & Old-Version Recovery ---- */

static bool restore_assets_from_backup_on_boot(const ota_txn_record_t *txn)
{
    if (!orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH)) {
        ESP_LOGW(TAG, "Rollback assets backup %s missing", ORB_OTA_ASSETS_BACKUP_PATH);
        return false;
    }
    size_t bak_sz = 0;
    if (!orb_platform_fs_size(ORB_OTA_ASSETS_BACKUP_PATH, &bak_sz) || bak_sz < 20u) {
        return false;
    }

    bool has_bsha = txn && ((txn->flags & OTA_TXN_FLAG_HAS_BAK) != 0);
    char expect_bsha[65] = "";
    if (has_bsha) {
        if (txn->bak_size > 0 && bak_sz != (size_t)txn->bak_size) {
            ESP_LOGE(TAG, "Backup assets size mismatch (%u != %u); cannot restore",
                     (unsigned)bak_sz, (unsigned)txn->bak_size);
            return false;
        }
        sha256_to_hex(txn->bak_sha, expect_bsha);
        char got_sha[65] = "";
        if (!compute_file_sha256(ORB_OTA_ASSETS_BACKUP_PATH, bak_sz, got_sha) ||
            strcmp(got_sha, expect_bsha) != 0) {
            ESP_LOGE(TAG, "Backup assets SHA256 mismatch; cannot restore");
            return false;
        }
    }

    uint32_t bfmt = 0, bres = 0, bcrc = 0;
    char err[96] = "";
    if (!validate_orba_source(false, NULL, ORB_OTA_ASSETS_BACKUP_PATH, bak_sz,
                              0, 0, 0, &bfmt, &bres, &bcrc, err, sizeof(err))) {
        ESP_LOGE(TAG, "Backup assets invalid: %s", err);
        return false;
    }

    ESP_LOGW(TAG, "Restoring previous assets partition from %s (%u B, res=v%u, crc=0x%08x)...",
             ORB_OTA_ASSETS_BACKUP_PATH, (unsigned)bak_sz, (unsigned)bres, (unsigned)bcrc);
    if (!flash_assets_partition_from_file(ORB_OTA_ASSETS_BACKUP_PATH, bak_sz, bcrc,
                                          has_bsha ? expect_bsha : NULL, err, sizeof(err))) {
        ESP_LOGE(TAG, "Failed restoring backup assets: %s (keeping backup for next boot retry)", err);
        return false;
    }
    return true;
}

/* R10 Blocker 2: Backup file ORB_OTA_ASSETS_BACKUP_PATH may ONLY be removed when
 * no active OTA transaction or PENDING_VERIFY slot requires it AND installed assets
 * partition is confirmed ASSETS_INSPECT_VALID (CRC/format/metadata verified).
 * If installed assets are INVALID, recover from backup first and remove only after
 * readback confirms VALID; if inspection fails (ERR_CHECK) or restore fails, KEEP backup. */
static bool recover_or_cleanup_backup_on_boot(bool has_cached_ir,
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
        ir = inspect_installed_assets_partition(&cf, &cr, &cc, &cs);
    }

    if (ir == ASSETS_INSPECT_VALID) {
        orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
        return true;
    }
    if (ir == ASSETS_INSPECT_INVALID) {
        ESP_LOGW(TAG, "Installed assets invalid on boot with backup present; attempting recovery from %s",
                 ORB_OTA_ASSETS_BACKUP_PATH);
        uint32_t vf = 0, vr = 0, vc = 0;
        size_t vs = 0;
        if (restore_assets_from_backup_on_boot(NULL) &&
            inspect_installed_assets_partition(&vf, &vr, &vc, &vs) == ASSETS_INSPECT_VALID) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
            if (out_restored) *out_restored = true;
            return true;
        }
        ESP_LOGE(TAG, "Assets recovery from backup failed; preserving %s for future boot",
                 ORB_OTA_ASSETS_BACKUP_PATH);
        return false;
    }

    ESP_LOGW(TAG, "Installed assets check failed on boot (ERR_CHECK); preserving %s",
             ORB_OTA_ASSETS_BACKUP_PATH);
    return false;
}

bool orb_ota_apply_pending_assets_on_boot(void)
{
    s_boot_assets_apply_failed = false;
    s_boot_media_mount_failed  = false;

    const esp_partition_t *running = esp_ota_get_running_partition();
    const char *run_slot = running ? running->label : "";
    bool is_pending_verify = false;
    if (running) {
        esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
        if (esp_ota_get_state_partition(running, &st) == ESP_OK &&
            st == ESP_OTA_IMG_PENDING_VERIFY) {
            is_pending_verify = true;
        }
    }

    /* 1. Read OTA transaction from NVS and check installed assets BEFORE mounting /media so
     *    we NEVER auto-format away a rollback backup when recovery, NVS erase, KV I/O error,
     *    PENDING_VERIFY, or an invalid/unreadable assets partition exists (independent of
     *    the one-boot s_nvs_erased_on_boot latch). */
    const bool nvs_erased = orb_platform_nvs_was_erased_on_boot();
    bool kv_io_err = false;
    ota_txn_record_t txn;
    bool has_txn = txn_load(&txn, &kv_io_err);
    ota_txn_state_t txn_st = has_txn ? (ota_txn_state_t)txn.state : OTA_TXN_NONE;

    bool have_cur_assets_ir = false;
    assets_inspect_result_t cur_assets_ir = ASSETS_INSPECT_ERR_CHECK;
    bool allow_format = false;
    if (!nvs_erased && !kv_io_err && !is_pending_verify &&
        (!has_txn || txn_st == OTA_TXN_NONE)) {
        uint32_t cf = 0, cr = 0, cc = 0;
        size_t cs = 0;
        cur_assets_ir = inspect_installed_assets_partition(&cf, &cr, &cc, &cs);
        have_cur_assets_ir = true;
        allow_format = (cur_assets_ir == ASSETS_INSPECT_VALID);
    }

    if (!orb_platform_fs_init_with_policy(allow_format)) {
        ESP_LOGE(TAG, "/media mount failed on boot (allow_format=%d, nvs_erased=%d, txn_st=%d, kv_io_err=%d)",
                 (int)allow_format, (int)nvs_erased, (int)txn_st, (int)kv_io_err);
        s_boot_media_mount_failed = true;
        if (nvs_erased || kv_io_err || is_pending_verify || txn_st != OTA_TXN_NONE) {
            s_boot_assets_apply_failed = true;
        }
        return false;
    }

    if (kv_io_err) {
        ESP_LOGE(TAG, "NVS OTA transaction read/CRC error on boot; failing self-test and preserving /media");
        s_boot_assets_apply_failed = true;
        return false;
    }

    /* Clean any half-written temporary files */
    (void)orb_platform_fs_remove(OTA_ASSETS_STAGE_TMP);
    (void)orb_platform_fs_remove(OTA_ASSETS_BACKUP_TMP);

    /* No active OTA transaction (including after an NVS erase on this OR an earlier boot):
     *   - On PENDING_VERIFY slot: NEVER delete any backup until self-test confirms valid;
     *     if NVS was erased on this boot, fail self-test so Bootloader rolls back cleanly.
     *   - On confirmed/rolled-back slot: discard uncommitted stage file, then inspect
     *     installed assets BEFORE touching backup — only delete backup once installed
     *     assets are confirmed VALID (restoring from backup if INVALID, keeping if ERR_CHECK). */
    if (nvs_erased || txn_st == OTA_TXN_NONE) {
        if (is_pending_verify) {
            if (nvs_erased) {
                ESP_LOGW(TAG, "NVS was erased on PENDING_VERIFY boot (slot=%s); preserving backup and failing self-test",
                         run_slot);
                s_boot_assets_apply_failed = true;
            } else if (orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH)) {
                ESP_LOGW(TAG, "Removing uncommitted %s", ORB_OTA_ASSETS_STAGE_PATH);
                orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            }
            return false;
        }
        if (orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH)) {
            ESP_LOGW(TAG, "Removing uncommitted %s", ORB_OTA_ASSETS_STAGE_PATH);
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        }
        bool restored = false;
        (void)recover_or_cleanup_backup_on_boot(have_cur_assets_ir, cur_assets_ir, &restored);
        return restored;
    }

    bool on_target_slot = (run_slot[0] != '\0' && strcmp(run_slot, txn.target_slot) == 0);
    bool slot_changed   = (txn.prev_slot[0] != '\0' && strcmp(txn.target_slot, txn.prev_slot) != 0);

    /* Case 1: Booted into a DIFFERENT slot than txn.target_slot (never switched OR rolled back!) */
    if (!on_target_slot) {
        if (txn_st == OTA_TXN_COMMITTED) {
            /* New slot never persisted APPLYING -> discard unapplied stage, verify assets before removing any backup */
            ESP_LOGW(TAG, "Booted in %s (txn target=%s, state=COMMITTED); discarding unapplied staged assets",
                     run_slot, txn.target_slot);
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            (void)clear_txn_kv_checked();
            bool restored = false;
            if (!is_pending_verify) {
                (void)recover_or_cleanup_backup_on_boot(false, ASSETS_INSPECT_ERR_CHECK, &restored);
            }
            return restored;
        }

        /* txn_st == APPLYING or APPLIED_PEND_OK while running old slot -> RESTORE backup! */
        ESP_LOGW(TAG, "Detected rollback to %s (txn target=%s, state=%d); restoring previous assets",
                 run_slot, txn.target_slot, (int)txn_st);
        uint32_t vf = 0, vr = 0, vc = 0;
        size_t vs = 0;
        if (restore_assets_from_backup_on_boot(&txn) &&
            inspect_installed_assets_partition(&vf, &vr, &vc, &vs) == ASSETS_INSPECT_VALID) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
            (void)clear_txn_kv_checked();
            return true;
        }

        /* If backup missing/corrupt but current assets partition is confirmed VALID, clean txn */
        uint32_t cf = 0, cr = 0, cc = 0;
        size_t cs = 0;
        if (!orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH) &&
            inspect_installed_assets_partition(&cf, &cr, &cc, &cs) == ASSETS_INSPECT_VALID) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            (void)clear_txn_kv_checked();
        }
        return false;
    }

    /* Case 2: Running on target_slot and assets were already applied */
    if (txn_st == OTA_TXN_APPLIED_PEND_OK) {
        if (!is_pending_verify) {
            /* App was already confirmed valid before cleanup completed; verify assets before deleting backup */
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            bool restored = false;
            if (recover_or_cleanup_backup_on_boot(false, ASSETS_INSPECT_ERR_CHECK, &restored)) {
                (void)clear_txn_kv_checked();
            }
            return restored;
        }
        return false;
    }

    /* Case 3: Running on target_slot with txn_st == COMMITTED or APPLYING */
    if ((txn.flags & OTA_TXN_FLAG_HAS_APP) != 0) {
        char expect_asha[65] = "";
        sha256_to_hex(txn.app_sha, expect_asha);
        char run_sha[65] = "";
        if (!running || txn.app_size == 0 ||
            !compute_partition_sha256(running, (size_t)txn.app_size, run_sha) ||
            strcmp(run_sha, expect_asha) != 0) {
            ESP_LOGE(TAG, "Running app digest mismatch vs OTA transaction; aborting assets apply");
            s_boot_assets_apply_failed = true;
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            if (!is_pending_verify) (void)clear_txn_kv_checked();
            return false;
        }
    }

    if ((txn.flags & OTA_TXN_FLAG_HAS_AS) == 0) {
        (void)clear_txn_kv_checked();
        return false;
    }

    size_t stage_sz = 0;
    if (!orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH) ||
        !orb_platform_fs_size(ORB_OTA_ASSETS_STAGE_PATH, &stage_sz)) {
        ESP_LOGE(TAG, "Committed assets stage file %s missing", ORB_OTA_ASSETS_STAGE_PATH);
        s_boot_assets_apply_failed = true;
        if (!is_pending_verify) (void)clear_txn_kv_checked();
        return false;
    }

    char expect_fsha[65] = "";
    sha256_to_hex(txn.assets_sha, expect_fsha);
    char got_fsha[65] = "";
    if (!compute_file_sha256(ORB_OTA_ASSETS_STAGE_PATH, stage_sz, got_fsha) ||
        strcmp(got_fsha, expect_fsha) != 0) {
        ESP_LOGE(TAG, "Staged assets SHA256 mismatch; refusing to flash");
        s_boot_assets_apply_failed = true;
        orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        if (!is_pending_verify) (void)clear_txn_kv_checked();
        return false;
    }

    uint32_t new_fmt = 0, new_res = 0, new_crc = 0;
    char err[96] = "";
    if (!validate_orba_source(false, NULL, ORB_OTA_ASSETS_STAGE_PATH, stage_sz,
                              txn.assets_res_ver, 0u, txn.assets_crc32,
                              &new_fmt, &new_res, &new_crc, err, sizeof(err))) {
        ESP_LOGE(TAG, "Staged assets ORBA invalid: %s", err);
        s_boot_assets_apply_failed = true;
        orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        if (!is_pending_verify) (void)clear_txn_kv_checked();
        return false;
    }

    /* Important 2 & Blocker 2: Distinguish VALID vs confirmed INVALID vs ERR_CHECK!
     *   - ERR_CHECK (Flash read I/O error, missing partition, OOM): NEVER skip backup;
     *     abort BEFORE erasing Flash and fail self-test so Bootloader rolls back.
     *   - Rollback-capable combined OTA initiated from a normally running slot
     *     (slot_changed && (HAS_APP || REQUIRE_BAK)): MUST complete backup of old assets
     *     before Flash erase is permitted.
     *   - Persist backup metadata + APPLYING in ONE atomic NVS blob commit with readback
     *     BEFORE touching Flash. */
    if (txn_st == OTA_TXN_COMMITTED) {
        if (slot_changed) {
            bool backup_mandatory = ((txn.flags & OTA_TXN_FLAG_REQUIRE_BAK) != 0) ||
                                    ((txn.flags & OTA_TXN_FLAG_HAS_APP) != 0);
            uint32_t cur_fmt = 0, cur_res = 0, cur_crc = 0;
            size_t cur_sz = 0;
            assets_inspect_result_t ir = inspect_installed_assets_partition(
                &cur_fmt, &cur_res, &cur_crc, &cur_sz);
            if (ir == ASSETS_INSPECT_ERR_CHECK) {
                ESP_LOGE(TAG, "Failed inspecting old assets partition (I/O or OOM); refusing to erase without backup");
                s_boot_assets_apply_failed = true;
                return false;
            }
            if (ir == ASSETS_INSPECT_INVALID) {
                if (backup_mandatory) {
                    ESP_LOGE(TAG, "Old assets confirmed invalid on rollback-capable combined OTA; backup mandatory, aborting before erase");
                    s_boot_assets_apply_failed = true;
                    return false;
                }
            } else {
                char bak_sha_hex[65] = "";
                if (!backup_installed_assets_to_media(cur_sz, bak_sha_hex) ||
                    !hex64_to_bytes(bak_sha_hex, txn.bak_sha)) {
                    ESP_LOGE(TAG, "Could not create rollback backup of old assets; aborting before erase");
                    s_boot_assets_apply_failed = true;
                    return false;
                }
                txn.bak_size = (uint32_t)cur_sz;
                txn.bak_ver  = cur_res;
                txn.flags   |= OTA_TXN_FLAG_HAS_BAK;
            }
        }
        txn.state = OTA_TXN_APPLYING;
        if (!txn_save_and_verify(&txn)) {
            ESP_LOGE(TAG, "Failed persisting APPLYING + backup metadata to NVS; aborting BEFORE erasing Flash");
            s_boot_assets_apply_failed = true;
            return false;
        }
    }

    ESP_LOGI(TAG, "Applying slot-bound assets for %s (%u B, res=v%u, crc=0x%08x)...",
             run_slot, (unsigned)stage_sz, (unsigned)new_res, (unsigned)new_crc);
    if (!flash_assets_partition_from_file(ORB_OTA_ASSETS_STAGE_PATH, stage_sz, new_crc,
                                          expect_fsha, err, sizeof(err))) {
        ESP_LOGE(TAG, "Failed applying assets: %s (keeping stage & backup for recovery)", err);
        s_boot_assets_apply_failed = true;
        return false;
    }

    if (is_pending_verify && slot_changed) {
        /* Keep backup until boot self-test confirms new app valid */
        txn.state = OTA_TXN_APPLIED_PEND_OK;
        if (!txn_save_and_verify(&txn)) {
            ESP_LOGE(TAG, "Failed persisting APPLIED_PEND_OK to NVS; failing self-test to keep rollback safe");
            s_boot_assets_apply_failed = true;
            return false;
        }
        orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
    } else {
        /* Standalone assets update (same slot) or already confirmed app */
        orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
        (void)clear_txn_kv_checked();
    }
    return true;
}

/* ---- Streaming Upload OTA ---- */

static void stream_cleanup_locked(void)
{
    if (s_stream.sha_inited) {
        mbedtls_sha256_free(&s_stream.sha_ctx);
        s_stream.sha_inited = false;
    }
    if (s_stream.ota_handle_open) {
        esp_ota_abort(s_stream.ota_handle);
        s_stream.ota_handle_open = false;
    }
    if (s_stream.stage_fp) {
        orb_platform_fs_close(s_stream.stage_fp);
        s_stream.stage_fp = NULL;
    }
    if (s_stream.verify_buf) {
        orb_net_free(s_stream.verify_buf);
        s_stream.verify_buf = NULL;
    }
    if (orb_platform_fs_exists(OTA_ASSETS_STAGE_TMP)) {
        orb_platform_fs_remove(OTA_ASSETS_STAGE_TMP);
    }
    s_stream.active       = false;
    s_stream.owner_handle = ORB_OTA_TXN_HANDLE_INVALID;
}

static void release_manual_owner_locked(orb_ota_txn_handle_t handle)
{
    if (s_owner == ORB_OTA_OWNER_MANUAL && s_txn_handle == handle) {
        s_owner         = ORB_OTA_OWNER_NONE;
        s_txn_handle    = ORB_OTA_TXN_HANDLE_INVALID;
        s_manual_handle = ORB_OTA_TXN_HANDLE_INVALID;
    }
}

static bool validate_app_header_locked(char *err_buf, size_t err_sz)
{
    const size_t min_hdr = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t);
    if (s_stream.hdr_len < min_hdr) return true; /* need more bytes */
    if (s_stream.hdr_checked) return true;

    const uint8_t *b = s_stream.hdr_buf;
    if (b[0] != ESP_IMAGE_HEADER_MAGIC) {
        set_err(err_buf, err_sz, "固件镜像头魔数无效");
        return false;
    }
    uint16_t chip_id = rd_u16_le(b + 12);
    if (chip_id != OTA_ESP32S3_CHIP_ID) {
        set_err(err_buf, err_sz, "固件目标芯片不是 ESP32-S3");
        return false;
    }

    const esp_app_desc_t *desc = (const esp_app_desc_t *)(b + sizeof(esp_image_header_t) +
                                                          sizeof(esp_image_segment_header_t));
    if (desc->magic_word != ESP_APP_DESC_MAGIC_WORD) {
        set_err(err_buf, err_sz, "缺少有效 esp_app_desc_t 描述头");
        return false;
    }
    if (strncmp(desc->project_name, OTA_EXPECTED_PROJECT, sizeof(desc->project_name)) != 0) {
        set_err(err_buf, err_sz, "固件项目名不匹配（需要 orb_badge）");
        return false;
    }

    snprintf(s_stream.parsed_version, sizeof(s_stream.parsed_version), "%.31s", desc->version);
    snprintf(s_status.target_version, sizeof(s_status.target_version), "%s", s_stream.parsed_version);

    if (s_stream.expected_version[0] != '\0' &&
        strcmp(s_stream.parsed_version, s_stream.expected_version) != 0) {
        set_err(err_buf, err_sz, "固件内嵌版本号与预期版本不匹配");
        return false;
    }

    s_stream.hdr_checked = true;
    ESP_LOGI(TAG, "Verified incoming app header: project=%.32s version=%s idf=%.32s",
             desc->project_name, s_stream.parsed_version, desc->idf_ver);
    return true;
}

static bool validate_assets_header_prefix_locked(char *err_buf, size_t err_sz)
{
    if (s_stream.hdr_len < 20u || s_stream.hdr_checked) return true;
    const uint8_t *h = s_stream.hdr_buf;
    uint32_t magic      = rd_u32_le(h + 0);
    uint32_t fmt_ver    = rd_u32_le(h + 4);
    uint32_t file_count = rd_u32_le(h + 8);
    uint32_t total_size = rd_u32_le(h + 12);

    if (magic != OTA_ORBA_MAGIC) {
        set_err(err_buf, err_sz, "无效的 assets.bin（非 ORBA 格式）");
        return false;
    }
    if (fmt_ver != ORB_ORBA_FORMAT_VERSION) {
        set_err(err_buf, err_sz, "不支持的 ORBA 容器格式版本");
        return false;
    }
    if (file_count < 4u || file_count > 32u ||
        (s_stream.expected_size > 0 && total_size != s_stream.expected_size) ||
        20u + (size_t)file_count * 40u > total_size) {
        set_err(err_buf, err_sz, "ORBA 头部长度或条目数异常");
        return false;
    }
    s_stream.hdr_checked = true;
    return true;
}

static int stream_begin_locked(orb_ota_txn_handle_t owner_handle,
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
    if (owner_handle == ORB_OTA_TXN_HANDLE_INVALID ||
        s_txn_handle != owner_handle ||
        s_stream.active) {
        set_err(err_buf, err_sz, "已有 OTA 任务在进行中");
        return ORB_OTA_ERR_BUSY;
    }
    if (atomic_load(&s_cancel_requested) || orb_reset_barrier_active()) {
        set_err(err_buf, err_sz, "设备正在恢复出厂设置或已取消");
        return ORB_OTA_ERR_BUSY;
    }

    char norm_sha[65] = "";
    if (!normalize_hex64_required(expected_sha256, norm_sha)) {
        set_err(err_buf, err_sz, "缺少或无效的 SHA256 校验值");
        return ORB_OTA_ERR_INVALID;
    }

    memset(&s_stream, 0, sizeof(s_stream));
    s_stream.owner_handle            = owner_handle;
    s_stream.target                  = target;
    s_stream.defer_commit            = defer_commit;
    s_stream.expected_size           = total_size;
    s_stream.expected_assets_res_ver = expected_assets_res_ver;
    s_stream.min_assets_res_ver      = min_assets_res_ver;
    s_stream.expected_assets_crc32   = expected_assets_crc32;
    snprintf(s_stream.expected_sha256, sizeof(s_stream.expected_sha256), "%s", norm_sha);
    if (expected_version && expected_version[0]) {
        snprintf(s_stream.expected_version, sizeof(s_stream.expected_version), "%s", expected_version);
    }

    if (target == ORB_OTA_TARGET_APP) {
        if (s_status.pending_verify) {
            set_err(err_buf, err_sz, "当前新固件尚未完成自检确认");
            return ORB_OTA_ERR_ROLLBACK_STATE;
        }
        const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
        if (!part) {
            set_err(err_buf, err_sz, "未找到可用的 OTA 分区");
            return ORB_OTA_ERR_IO;
        }
        if (total_size > 0 && total_size > part->size) {
            set_err(err_buf, err_sz, "固件超出 OTA 分区大小 (3.5 MB)");
            return ORB_OTA_ERR_SPACE;
        }

        size_t erase_arg = (total_size > 0) ? total_size : OTA_WITH_SEQUENTIAL_WRITES;
        esp_err_t err = esp_ota_begin(part, erase_arg, &s_stream.ota_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_begin(%s) failed: %s", part->label, esp_err_to_name(err));
            set_err(err_buf, err_sz, "初始化 OTA 分区失败");
            return ORB_OTA_ERR_IO;
        }
        s_stream.update_part = part;
        s_stream.ota_handle_open = true;
    } else if (target == ORB_OTA_TARGET_ASSETS) {
        const esp_partition_t *apart = esp_partition_find_first(
            ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "assets");
        size_t max_sz = apart ? apart->size : (2u * 1024u * 1024u);
        if (total_size < 20u || total_size > max_sz) {
            set_err(err_buf, err_sz, "assets.bin 大小无效或超出 2 MB 分区");
            return ORB_OTA_ERR_SPACE;
        }

        /* Blocker 4: NEVER fall back to in-place overwrite of active mmap'd assets partition.
         * Require persistent /media staging space; preserve original assets & notes on failure. */
        uint64_t total_b = 0, free_b = 0;
        if (!orb_platform_fs_init() ||
            esp_vfs_fat_info(ORB_MEDIA_MOUNT_POINT, &total_b, &free_b) != ESP_OK ||
            total_b == 0) {
            set_err(err_buf, err_sz, "/media 持久暂存不可用，已保留原字库");
            return ORB_OTA_ERR_SPACE;
        }

        /* Clean any stale half-written temp file before checking free space */
        (void)orb_platform_fs_remove(OTA_ASSETS_STAGE_TMP);
        (void)esp_vfs_fat_info(ORB_MEDIA_MOUNT_POINT, &total_b, &free_b);

        uint64_t need_b = (uint64_t)total_size + OTA_STAGE_MARGIN_BYTES;
        if (defer_commit) {
            /* Combined app+assets update from a confirmed running slot MUST inspect old
             * assets cleanly and reserve space for mandatory rollback backup. */
            uint32_t cf = 0, cr = 0, cc = 0;
            size_t cur_assets_sz = 0;
            assets_inspect_result_t ir = inspect_installed_assets_partition(&cf, &cr, &cc, &cur_assets_sz);
            if (ir == ASSETS_INSPECT_ERR_CHECK) {
                set_err(err_buf, err_sz, "检查当前字库分区失败，已拒绝组合升级");
                return ORB_OTA_ERR_IO;
            }
            if (ir == ASSETS_INSPECT_INVALID) {
                set_err(err_buf, err_sz, "当前字库无效无法创建回滚备份，请先单独修复字库");
                return ORB_OTA_ERR_ASSETS_CRC;
            }
            need_b = (uint64_t)total_size + (uint64_t)cur_assets_sz + OTA_COMBO_MARGIN_BYTES;
        }
        s_stream.required_media_bytes = need_b;

        const uint64_t write_min_b = (uint64_t)total_size + 4096ULL;
        if (free_b >= need_b) {
            /* Plenty of persistent space -> stream directly to /media/.ota_assets.tmp */
            s_stream.stage_fp = orb_platform_fs_open(OTA_ASSETS_STAGE_TMP, "wb");
            if (!s_stream.stage_fp) {
                set_err(err_buf, err_sz, "无法创建 /media 暂存字库文件，已保留原字库");
                return ORB_OTA_ERR_SPACE;
            }
        } else {
            /* Never delete meeting notes before the new staged file is committed on disk.
             * Require free_b >= write_min_b so staging fits without pre-deleting notes,
             * AND free_b + notes_bytes >= need_b so post-commit margin can be restored. */
            size_t notes_bytes = 0;
            if (free_b < write_min_b ||
                !orb_meeting_notes_total_bytes(NULL, &notes_bytes) ||
                free_b + (uint64_t)notes_bytes < need_b) {
                set_err(err_buf, err_sz, "/media 持久暂存空间不足，已保留原字库与纪要");
                return ORB_OTA_ERR_SPACE;
            }
            /* Buffer in PSRAM purely for full SHA-256 + ORBA verification BEFORE touching /media;
             * once verified, write & commit without deleting notes, then trim oldest notes ONLY
             * after rename succeeds to restore post-commit reserve margin. */
            s_stream.verify_buf = (uint8_t *)orb_net_malloc(total_size);
            if (!s_stream.verify_buf) {
                set_err(err_buf, err_sz, "/media 空间不足且校验缓冲不足，已保留原字库");
                return ORB_OTA_ERR_SPACE;
            }
            s_stream.verify_cap = total_size;
            s_stream.verify_buf_mode = true;
            ESP_LOGI(TAG, "Tight /media space (%llu/%llu B): pre-verifying assets in PSRAM before post-commit note reclaim",
                     (unsigned long long)free_b, (unsigned long long)need_b);
        }
    } else {
        set_err(err_buf, err_sz, "未知的 OTA 目标");
        return ORB_OTA_ERR_INVALID;
    }

    mbedtls_sha256_init(&s_stream.sha_ctx);
    mbedtls_sha256_starts(&s_stream.sha_ctx, 0);
    s_stream.sha_inited = true;
    s_stream.active = true;

    s_status.target = target;
    s_status.bytes_done = 0;
    s_status.bytes_total = total_size;
    s_status.reboot_required = false;
    if (!s_combo.active) {
        s_status.target_version[0] = '\0';
    }
    uint8_t init_pct = s_combo.active ? s_combo.pct_base : 0u;
    set_status_locked(ORB_OTA_STATE_FLASHING, init_pct,
                      target == ORB_OTA_TARGET_APP ? "正在写入固件" : "正在接收字库",
                      NULL);
    return ORB_OTA_OK;
}

static int stream_write_locked(orb_ota_txn_handle_t handle,
                               const uint8_t *data, size_t len,
                               char *err_buf, size_t err_sz)
{
    if (!data || len == 0) return ORB_OTA_OK;

    if (handle == ORB_OTA_TXN_HANDLE_INVALID ||
        handle != s_txn_handle ||
        !s_stream.active ||
        s_stream.owner_handle != handle) {
        set_err(err_buf, err_sz, (s_owner != ORB_OTA_OWNER_NONE) ? "OTA 句柄冲突或被占用" : "OTA 会话未初始化");
        return (s_owner != ORB_OTA_OWNER_NONE) ? ORB_OTA_ERR_BUSY : ORB_OTA_ERR_INVALID;
    }
    if (atomic_load(&s_cancel_requested) || orb_reset_barrier_active()) {
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "OTA 已被取消或设备正在重置");
        return ORB_OTA_ERR_BUSY;
    }

    if (s_stream.expected_size > 0 && s_stream.received + len > s_stream.expected_size) {
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "接收数据超出声明长度");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
        return ORB_OTA_ERR_INVALID;
    }

    if (s_stream.hdr_len < OTA_APP_HDR_BUF_SIZE) {
        size_t copy = OTA_APP_HDR_BUF_SIZE - s_stream.hdr_len;
        if (copy > len) copy = len;
        memcpy(s_stream.hdr_buf + s_stream.hdr_len, data, copy);
        s_stream.hdr_len += copy;
    }

    if (s_stream.target == ORB_OTA_TARGET_APP) {
        if (!validate_app_header_locked(err_buf, err_sz)) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            return ORB_OTA_ERR_HEADER;
        }
        esp_err_t err = esp_ota_write(s_stream.ota_handle, data, len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "写入 OTA 分区失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
            return ORB_OTA_ERR_IO;
        }
    } else {
        if (!validate_assets_header_prefix_locked(err_buf, err_sz)) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库校验失败", err_buf);
            return ORB_OTA_ERR_ASSETS_CRC;
        }
        if (s_stream.verify_buf_mode) {
            if (s_stream.received + len > s_stream.verify_cap) {
                stream_cleanup_locked();
                release_manual_owner_locked(handle);
                set_err(err_buf, err_sz, "assets 缓冲溢出");
                set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
                return ORB_OTA_ERR_SPACE;
            }
            memcpy(s_stream.verify_buf + s_stream.received, data, len);
        } else {
            if (orb_platform_fs_write(s_stream.stage_fp, data, len) != len) {
                int werr = errno;
                stream_cleanup_locked();
                release_manual_owner_locked(handle);
                set_err(err_buf, err_sz, "写入暂存字库失败");
                set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
                return (werr == ENOSPC) ? ORB_OTA_ERR_SPACE : ORB_OTA_ERR_IO;
            }
        }
    }

    mbedtls_sha256_update(&s_stream.sha_ctx, data, len);
    s_stream.received += len;
    s_status.bytes_done = s_stream.received;

    if (s_stream.expected_size > 0) {
        uint8_t pct;
        if (s_combo.active) {
            pct = (uint8_t)(s_combo.pct_base + (uint32_t)((s_stream.received * s_combo.pct_span) / s_stream.expected_size));
            if (pct > 95u) pct = 95u;
        } else {
            pct = (uint8_t)((s_stream.received * 95u) / s_stream.expected_size);
            if (pct > 95u) pct = 95u;
        }
        if (pct >= s_stream.last_reported_pct + 2u || s_stream.received == s_stream.expected_size) {
            s_stream.last_reported_pct = pct;
            set_status_locked(ORB_OTA_STATE_FLASHING, pct,
                              s_stream.target == ORB_OTA_TARGET_APP ? "正在写入固件" : "正在暂存字库",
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
    if (handle == ORB_OTA_TXN_HANDLE_INVALID ||
        handle != s_txn_handle ||
        !s_stream.active ||
        s_stream.owner_handle != handle) {
        set_err(err_buf, err_sz, (s_owner != ORB_OTA_OWNER_NONE) ? "OTA 句柄冲突或被占用" : "OTA 会话未初始化");
        return (s_owner != ORB_OTA_OWNER_NONE) ? ORB_OTA_ERR_BUSY : ORB_OTA_ERR_INVALID;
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

    if (s_stream.expected_size > 0 && s_stream.received != s_stream.expected_size) {
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "传输不完整");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
        return ORB_OTA_ERR_IO;
    }

    uint8_t digest[32];
    mbedtls_sha256_finish(&s_stream.sha_ctx, digest);
    mbedtls_sha256_free(&s_stream.sha_ctx);
    s_stream.sha_inited = false;

    char got_sha[65];
    sha256_to_hex(digest, got_sha);
    /* Mandatory SHA-256 verification (never skipped) */
    if (s_stream.expected_sha256[0] == '\0' || strcmp(got_sha, s_stream.expected_sha256) != 0) {
        ESP_LOGE(TAG, "SHA256 mismatch: expected=%s got=%s", s_stream.expected_sha256, got_sha);
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "SHA256 校验失败");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
        return ORB_OTA_ERR_SHA256;
    }

    if (s_stream.target == ORB_OTA_TARGET_APP) {
        if (!s_stream.hdr_checked) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "固件镜像过小或头无效");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            return ORB_OTA_ERR_HEADER;
        }

        esp_err_t err = esp_ota_end(s_stream.ota_handle);
        s_stream.ota_handle_open = false;
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "固件镜像完整性校验失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            return ORB_OTA_ERR_HEADER;
        }

        if (atomic_load(&s_cancel_requested) || orb_reset_barrier_active()) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "OTA 已被取消或设备正在重置");
            return ORB_OTA_ERR_BUSY;
        }

        /* Defer both NVS transaction commit AND esp_ota_set_boot_partition() until
         * explicit reboot confirmation in orb_ota_commit_reboot() so cancelling or
         * losing power in READY_REBOOT leaves the running VALID otadata sector
         * untouched and never exposes a cancelled image to Bootloader rollback. */
        bool was_combo_assets = (s_owner == ORB_OTA_OWNER_ONLINE && s_combo.active && s_combo.has_assets);
        ota_txn_record_t pending_rec;
        memset(&pending_rec, 0, sizeof(pending_rec));
        if (was_combo_assets) {
            const esp_partition_t *running = esp_ota_get_running_partition();
            const char *prev_slot = running ? running->label : s_status.running_slot;
            pending_rec.state = OTA_TXN_COMMITTED;
            pending_rec.flags = OTA_TXN_FLAG_HAS_APP | OTA_TXN_FLAG_HAS_AS | OTA_TXN_FLAG_REQUIRE_BAK;
            snprintf(pending_rec.target_slot, sizeof(pending_rec.target_slot), "%.15s", s_stream.update_part->label);
            snprintf(pending_rec.prev_slot, sizeof(pending_rec.prev_slot), "%.15s", prev_slot);
            memcpy(pending_rec.app_sha, digest, 32);
            pending_rec.app_size = (uint32_t)s_stream.received;
            if (!hex64_to_bytes(s_combo.assets_sha256, pending_rec.assets_sha)) {
                orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
                stream_cleanup_locked();
                release_manual_owner_locked(handle);
                set_err(err_buf, err_sz, "组合升级字库摘要状态异常");
                set_status_locked(ORB_OTA_STATE_ERROR, 0, "提交失败", err_buf);
                return ORB_OTA_ERR_IO;
            }
            pending_rec.assets_res_ver = s_combo.assets_res_ver;
            pending_rec.assets_crc32   = s_combo.assets_crc32;
        }

        if (out_new_version && ver_sz > 0) {
            snprintf(out_new_version, ver_sz, "%s", s_stream.parsed_version);
        }
        if (out_sha256 && sha_sz > 0) {
            snprintf(out_sha256, sha_sz, "%s", got_sha);
        }

        /* Lock unified ownership in READY_REBOOT until explicit reboot or safe cancel */
        s_pending_boot_part   = s_stream.update_part;
        s_has_pending_txn     = was_combo_assets;
        s_pending_txn         = pending_rec;
        s_stream.active       = false;
        s_stream.owner_handle = ORB_OTA_TXN_HANDLE_INVALID;
        s_owner               = ORB_OTA_OWNER_READY_REBOOT;
        s_manual_handle       = ORB_OTA_TXN_HANDLE_INVALID;
        s_ready_boot_switched = false;
        s_ready_has_assets    = was_combo_assets;
        s_status.reboot_required = true;
        if (s_combo.active) {
            memset(&s_combo, 0, sizeof(s_combo));
        }
        set_status_locked(ORB_OTA_STATE_READY_REBOOT, 100, "完成 · 请重启", NULL);
        ESP_LOGI(TAG, "App OTA verified & ready for reboot -> candidate=%s version=%s sha256=%.16s... (combo_assets=%d, otadata deferred)",
                 s_pending_boot_part->label, s_stream.parsed_version, got_sha,
                 (int)was_combo_assets);
        return ORB_OTA_OK;
    }

    /* ORB_OTA_TARGET_ASSETS */
    if (s_stream.stage_fp) {
        bool closed = orb_platform_fs_close(s_stream.stage_fp);
        s_stream.stage_fp = NULL;
        if (!closed) {
            stream_cleanup_locked();
            release_manual_owner_locked(handle);
            set_err(err_buf, err_sz, "落盘暂存字库失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
            return ORB_OTA_ERR_IO;
        }
    }

    uint32_t new_fmt = 0, new_res = 0, new_crc = 0;
    if (!validate_orba_source(s_stream.verify_buf_mode, s_stream.verify_buf,
                              OTA_ASSETS_STAGE_TMP, s_stream.received,
                              s_stream.expected_assets_res_ver,
                              s_stream.min_assets_res_ver,
                              s_stream.expected_assets_crc32,
                              &new_fmt, &new_res, &new_crc, err_buf, err_sz)) {
        bool ver_mismatch = (strstr(err_buf ? err_buf : "", "版本") != NULL);
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库校验失败", err_buf);
        return ver_mismatch ? ORB_OTA_ERR_VERSION_MATCH : ORB_OTA_ERR_ASSETS_CRC;
    }

    /* R10 Blocker 1: NEVER delete meeting notes before the new staged assets file
     * is written, fsync'd, and atomically renamed into place (no RAM-only snapshot reclaim).
     * If free_b < staged_bytes + 4 KiB, return ORB_OTA_ERR_SPACE immediately with 0 notes
     * touched; reclaim post-commit reserve margin ONLY after rename succeeds. */
    const bool was_verify_buf_mode = s_stream.verify_buf_mode;
    const size_t staged_bytes = s_stream.received;
    const uint64_t required_media_b = s_stream.required_media_bytes;

    if (was_verify_buf_mode) {
        uint64_t total_b = 0, free_b = 0;
        if (esp_vfs_fat_info(ORB_MEDIA_MOUNT_POINT, &total_b, &free_b) != ESP_OK || total_b == 0) {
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

        orb_fs_file_t *fp = orb_platform_fs_open(OTA_ASSETS_STAGE_TMP, "wb");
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
            if (chunk > OTA_IO_CHUNK_SIZE) chunk = OTA_IO_CHUNK_SIZE;
            if (orb_platform_fs_write(fp, s_stream.verify_buf + pos, chunk) != chunk) {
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

    if (s_stream.verify_buf) {
        orb_net_free(s_stream.verify_buf);
        s_stream.verify_buf = NULL;
    }

    if (atomic_load(&s_cancel_requested) || orb_reset_barrier_active()) {
        stream_cleanup_locked();
        release_manual_owner_locked(handle);
        set_err(err_buf, err_sz, "OTA 已被取消或设备正在重置");
        return ORB_OTA_ERR_BUSY;
    }

    /* Promote temp -> persistent stage file (fsync'd before rename) */
    if (!orb_platform_fs_rename(OTA_ASSETS_STAGE_TMP, ORB_OTA_ASSETS_STAGE_PATH)) {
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
        if (esp_vfs_fat_info(ORB_MEDIA_MOUNT_POINT, &total_b, &free_b) == ESP_OK &&
            free_b < post_free_need) {
            size_t reclaimed = orb_meeting_notes_reclaim_bytes((size_t)(post_free_need - free_b), NULL);
            if (reclaimed > 0) {
                ESP_LOGI(TAG, "Post-commit reserve reclaim freed %zu B old notes", reclaimed);
            }
        }
    }

    if (out_new_version && ver_sz > 0) {
        snprintf(out_new_version, ver_sz, "assets-v%u", (unsigned)new_res);
    }
    if (out_sha256 && sha_sz > 0) {
        snprintf(out_sha256, sha_sz, "%s", got_sha);
    }

    s_stream.active       = false;
    s_stream.owner_handle = ORB_OTA_TXN_HANDLE_INVALID;

    if (s_stream.defer_commit) {
        /* Blocker 1 & 3: Keep ONLINE exclusive ownership across the gap until app completes!
         * DO NOT commit NVS or publish READY_REBOOT here. */
        snprintf(s_combo.assets_sha256, sizeof(s_combo.assets_sha256), "%s", got_sha);
        s_combo.assets_res_ver = new_res;
        s_combo.assets_crc32   = new_crc;
        s_combo.has_assets     = true;
        s_status.reboot_required = false;
        set_status_locked(ORB_OTA_STATE_DOWNLOADING, 45, "字库已暂存 · 正在下载固件", NULL);
        ESP_LOGI(TAG, "Combined OTA phase 1 staged assets OK (fmt=v%u res=v%u crc=0x%08x); retaining exclusive handle %u",
                 (unsigned)new_fmt, (unsigned)new_res, (unsigned)new_crc, (unsigned)handle);
        return ORB_OTA_OK;
    }

    /* Standalone assets OTA: hold transaction record in memory until explicit reboot confirm */
    const esp_partition_t *running = esp_ota_get_running_partition();
    const char *run_slot = running ? running->label : s_status.running_slot;
    ota_txn_record_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.state = OTA_TXN_COMMITTED;
    rec.flags = OTA_TXN_FLAG_HAS_AS;
    snprintf(rec.target_slot, sizeof(rec.target_slot), "%.15s", run_slot);
    snprintf(rec.prev_slot, sizeof(rec.prev_slot), "%.15s", run_slot);
    memcpy(rec.assets_sha, digest, 32);
    rec.assets_res_ver = new_res;
    rec.assets_crc32   = new_crc;

    /* Lock unified ownership in READY_REBOOT until explicit reboot or safe cancel */
    s_pending_boot_part   = NULL;
    s_has_pending_txn     = true;
    s_pending_txn         = rec;
    s_owner               = ORB_OTA_OWNER_READY_REBOOT;
    s_manual_handle       = ORB_OTA_TXN_HANDLE_INVALID;
    s_ready_boot_switched = false;
    s_ready_has_assets    = true;
    s_status.reboot_required = true;
    set_status_locked(ORB_OTA_STATE_READY_REBOOT, 100, "字库就绪 · 请重启", NULL);
    ESP_LOGI(TAG, "Standalone assets OTA staged & ready for reboot (fmt=v%u res=v%u crc=0x%08x sha256=%.16s...)",
             (unsigned)new_fmt, (unsigned)new_res, (unsigned)new_crc, got_sha);
    return ORB_OTA_OK;
}

static void stream_abort_locked(orb_ota_txn_handle_t handle)
{
    if (handle == ORB_OTA_TXN_HANDLE_INVALID || handle != s_txn_handle) {
        return;
    }
    if (s_stream.active && s_stream.owner_handle == handle) {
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
    lock_ota();

    if (orb_reset_barrier_active()) {
        unlock_ota();
        set_err(err_buf, err_sz, "设备正在恢复出厂设置");
        return ORB_OTA_ERR_BUSY;
    }
    if (s_owner != ORB_OTA_OWNER_NONE || s_online_running || s_stream.active) {
        const char *msg = (s_owner == ORB_OTA_OWNER_READY_REBOOT)
                          ? "已有升级待重启，请先重启或取消"
                          : "已有 OTA 任务在进行中";
        unlock_ota();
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
        unlock_ota();
        return rc;
    }
    if (out_handle) *out_handle = h;
    unlock_ota();
    return ORB_OTA_OK;
}

int orb_ota_stream_write_ex(orb_ota_txn_handle_t handle,
                            const uint8_t *data, size_t len,
                            char *err_buf, size_t err_sz)
{
    if (!data || len == 0) return ORB_OTA_OK;
    lock_ota();
    int rc = stream_write_locked(handle, data, len, err_buf, err_sz);
    unlock_ota();
    return rc;
}

int orb_ota_stream_end_ex(orb_ota_txn_handle_t handle,
                          char *out_new_version, size_t ver_sz,
                          char *out_sha256, size_t sha_sz,
                          char *err_buf, size_t err_sz)
{
    lock_ota();
    int rc = stream_end_locked(handle, out_new_version, ver_sz, out_sha256, sha_sz, err_buf, err_sz);
    unlock_ota();
    return rc;
}

void orb_ota_stream_abort_ex(orb_ota_txn_handle_t handle)
{
    lock_ota();
    stream_abort_locked(handle);
    unlock_ota();
}

int orb_ota_stream_begin(orb_ota_target_t target,
                         size_t total_size,
                         const char *expected_sha256,
                         const char *expected_version,
                         char *err_buf,
                         size_t err_sz)
{
    return orb_ota_stream_begin_ex(target, total_size, expected_sha256, expected_version,
                                   NULL, err_buf, err_sz);
}

int orb_ota_stream_write(const uint8_t *data, size_t len, char *err_buf, size_t err_sz)
{
    if (!data || len == 0) return ORB_OTA_OK;
    lock_ota();
    if (s_owner != ORB_OTA_OWNER_MANUAL || s_manual_handle == ORB_OTA_TXN_HANDLE_INVALID) {
        bool busy = (s_owner != ORB_OTA_OWNER_NONE);
        unlock_ota();
        set_err(err_buf, err_sz, busy ? "已有 OTA 任务在进行中" : "OTA 会话未初始化");
        return busy ? ORB_OTA_ERR_BUSY : ORB_OTA_ERR_INVALID;
    }
    int rc = stream_write_locked(s_manual_handle, data, len, err_buf, err_sz);
    unlock_ota();
    return rc;
}

int orb_ota_stream_end(char *out_new_version, size_t ver_sz,
                       char *out_sha256, size_t sha_sz,
                       char *err_buf, size_t err_sz)
{
    lock_ota();
    if (s_owner != ORB_OTA_OWNER_MANUAL || s_manual_handle == ORB_OTA_TXN_HANDLE_INVALID) {
        bool busy = (s_owner != ORB_OTA_OWNER_NONE);
        unlock_ota();
        set_err(err_buf, err_sz, busy ? "已有 OTA 任务在进行中" : "OTA 会话未初始化");
        return busy ? ORB_OTA_ERR_BUSY : ORB_OTA_ERR_INVALID;
    }
    int rc = stream_end_locked(s_manual_handle, out_new_version, ver_sz, out_sha256, sha_sz, err_buf, err_sz);
    unlock_ota();
    return rc;
}

void orb_ota_stream_abort(void)
{
    lock_ota();
    if (s_owner == ORB_OTA_OWNER_MANUAL && s_manual_handle != ORB_OTA_TXN_HANDLE_INVALID) {
        stream_abort_locked(s_manual_handle);
    }
    unlock_ota();
}

/* ---- Online Manifest Fetch (Manual Bounded HTTPS Redirect Validation) ---- */

typedef struct {
    uint8_t *buf;
    size_t   len;
    size_t   cap;
    size_t   max_bytes;
    bool     oom;
    bool     cancelled;
    bool     redirect_truncated;
    char    *redirect_loc; /* PSRAM buffer of ORB_OTA_REDIRECT_URL_MAX bytes */
} mem_dl_ctx_t;

static esp_err_t mem_dl_event_cb(esp_http_client_event_t *evt)
{
    mem_dl_ctx_t *ctx = (mem_dl_ctx_t *)evt->user_data;
    if (!ctx) return ESP_OK;

    if (atomic_load(&s_cancel_requested)) {
        ctx->cancelled = true;
        return ESP_FAIL;
    }

    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key && evt->header_value) {
        if (strcasecmp(evt->header_key, "Location") == 0) {
            size_t vlen = strlen(evt->header_value);
            if (!ctx->redirect_loc || vlen == 0 || vlen >= ORB_OTA_REDIRECT_URL_MAX) {
                ctx->redirect_truncated = true;
                if (ctx->redirect_loc) ctx->redirect_loc[0] = '\0';
            } else {
                memcpy(ctx->redirect_loc, evt->header_value, vlen + 1);
                ctx->redirect_truncated = false;
            }
        }
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        int st = esp_http_client_get_status_code(evt->client);
        if (st != 200) return ESP_OK;
        size_t n = (size_t)evt->data_len;
        if (ctx->len + n > ctx->max_bytes) {
            ctx->oom = true;
            return ESP_FAIL;
        }
        if (ctx->len + n + 1 > ctx->cap) {
            size_t ncap = ctx->cap ? ctx->cap * 2 : 4096u;
            while (ncap < ctx->len + n + 1) ncap *= 2;
            if (ncap > ctx->max_bytes + 1) ncap = ctx->max_bytes + 1;
            uint8_t *nb = (uint8_t *)orb_net_realloc(ctx->buf, ncap);
            if (!nb) {
                ctx->oom = true;
                return ESP_FAIL;
            }
            ctx->buf = nb;
            ctx->cap = ncap;
        }
        memcpy(ctx->buf + ctx->len, evt->data, n);
        ctx->len += n;
        ctx->buf[ctx->len] = '\0';
    }
    return ESP_OK;
}

static bool is_redirect_status(int status)
{
    return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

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

    const cJSON *jver      = cJSON_GetObjectItemCaseSensitive(root, "version");
    const cJSON *jpub      = cJSON_GetObjectItemCaseSensitive(root, "published_at");
    const cJSON *jnotes    = cJSON_GetObjectItemCaseSensitive(root, "notes");
    const cJSON *jmin_a    = cJSON_GetObjectItemCaseSensitive(root, "min_assets_version");
    const cJSON *jmin_p    = cJSON_GetObjectItemCaseSensitive(root, "min_ota_protocol_version");
    const cJSON *japp      = cJSON_GetObjectItemCaseSensitive(root, "app");
    const cJSON *jas       = cJSON_GetObjectItemCaseSensitive(root, "assets");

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
            /* Prefer explicit resource_version; fall back to assets.version for manifest v1 compat */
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

    /* Blocker 3 protocol gate: combined OTA requires running firmware protocol >= v2 */
    bool combo_allowed = (run_proto >= ORB_OTA_COMBO_MIN_PROTOCOL_VERSION);

    /* Validate firmware <-> assets resource version compatibility */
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

    char *cur_url      = (char *)orb_net_calloc(1, ORB_OTA_REDIRECT_URL_MAX);
    char *next_url     = (char *)orb_net_calloc(1, ORB_OTA_REDIRECT_URL_MAX);
    char *redirect_loc = (char *)orb_net_calloc(1, ORB_OTA_REDIRECT_URL_MAX);
    if (!cur_url || !next_url || !redirect_loc) {
        orb_net_free(cur_url);
        orb_net_free(next_url);
        orb_net_free(redirect_loc);
        set_err(err_buf, err_sz, "内存不足");
        return ORB_OTA_ERR_NOMEM;
    }

    if (url_override && url_override[0]) {
        snprintf(cur_url, ORB_OTA_REDIRECT_URL_MAX, "%s", url_override);
    } else {
        orb_ota_get_manifest_url(cur_url, ORB_OTA_CONFIG_URL_MAX);
    }

    if (!orb_ota_is_url_allowed(cur_url)) {
        orb_net_free(cur_url);
        orb_net_free(next_url);
        orb_net_free(redirect_loc);
        set_err(err_buf, err_sz, "更新地址协议无效（仅支持 HTTPS）");
        return ORB_OTA_ERR_INVALID;
    }

    (void)orb_net_sntp_sync(10000);

    mem_dl_ctx_t dl = {
        .max_bytes    = OTA_MANIFEST_MAX_SIZE,
        .redirect_loc = redirect_loc,
    };
    int status = 0;
    esp_err_t err = ESP_FAIL;

    for (uint32_t hop = 0; hop <= ORB_OTA_MAX_REDIRECTS; hop++) {
        if (atomic_load(&s_cancel_requested)) {
            dl.cancelled = true;
            break;
        }
        dl.len = 0;
        dl.oom = false;
        dl.redirect_truncated = false;
        redirect_loc[0] = '\0';

        esp_http_client_config_t cfg = {
            .url                   = cur_url,
            .method                = HTTP_METHOD_GET,
            .timeout_ms            = 20000,
            .crt_bundle_attach     = esp_crt_bundle_attach,
            .buffer_size           = 4096,
            .buffer_size_tx        = 3072,
            .disable_auto_redirect = true,
            .event_handler         = mem_dl_event_cb,
            .user_data             = &dl,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) {
            orb_net_free(dl.buf);
            orb_net_free(cur_url);
            orb_net_free(next_url);
            orb_net_free(redirect_loc);
            set_err(err_buf, err_sz, "创建 HTTP 客户端失败");
            return ORB_OTA_ERR_NOMEM;
        }
        esp_http_client_set_header(client, "User-Agent", "moss-orb-badge-ota/1.0");
        esp_http_client_set_header(client, "Accept", "application/json");

        err = esp_http_client_perform(client);
        status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);

        if (err != ESP_OK || dl.oom || dl.cancelled) {
            break;
        }
        if (is_redirect_status(status)) {
            if (dl.redirect_truncated) {
                orb_net_free(dl.buf);
                orb_net_free(cur_url);
                orb_net_free(next_url);
                orb_net_free(redirect_loc);
                set_err(err_buf, err_sz, "manifest 重定向地址过长被截断");
                return ORB_OTA_ERR_NET;
            }
            if (hop >= ORB_OTA_MAX_REDIRECTS || redirect_loc[0] == '\0') {
                orb_net_free(dl.buf);
                orb_net_free(cur_url);
                orb_net_free(next_url);
                orb_net_free(redirect_loc);
                set_err(err_buf, err_sz, "manifest 重定向次数过多或缺少目标地址");
                return ORB_OTA_ERR_NET;
            }
            next_url[0] = '\0';
            if (!resolve_and_validate_redirect(cur_url, redirect_loc, next_url, ORB_OTA_REDIRECT_URL_MAX)) {
                orb_net_free(dl.buf);
                orb_net_free(cur_url);
                orb_net_free(next_url);
                orb_net_free(redirect_loc);
                set_err(err_buf, err_sz, "manifest 重定向目标协议不受支持或超长");
                return ORB_OTA_ERR_NET;
            }
            memcpy(cur_url, next_url, ORB_OTA_REDIRECT_URL_MAX);
            continue;
        }
        break;
    }

    orb_net_free(cur_url);
    orb_net_free(next_url);
    orb_net_free(redirect_loc);

    if (dl.cancelled) {
        orb_net_free(dl.buf);
        set_err(err_buf, err_sz, "检查更新已取消");
        return ORB_OTA_ERR_BUSY;
    }
    if (err != ESP_OK || dl.oom || !dl.buf) {
        orb_net_free(dl.buf);
        set_err(err_buf, err_sz, "拉取 manifest.json 失败，请检查网络");
        return ORB_OTA_ERR_NET;
    }
    if (status != 200) {
        orb_net_free(dl.buf);
        char msg[80];
        snprintf(msg, sizeof(msg), "manifest 请求返回 HTTP %d", status);
        set_err(err_buf, err_sz, msg);
        return ORB_OTA_ERR_NET;
    }

    orb_ota_status_t cur;
    orb_ota_get_status(&cur);
    int rc = parse_manifest_json((const char *)dl.buf, &cur, out, err_buf, err_sz);
    orb_net_free(dl.buf);

    if (rc == ORB_OTA_OK) {
        lock_ota();
        s_last_manifest = *out;
        s_has_last_manifest = true;
        unlock_ota();
    }
    return rc;
}

bool orb_ota_get_last_manifest(orb_ota_manifest_t *out)
{
    if (!out) return false;
    lock_ota();
    bool has = s_has_last_manifest;
    if (has) *out = s_last_manifest;
    unlock_ota();
    return has;
}

/* ---- Background Online OTA Worker (Internal SRAM Stack!) ---- */

typedef struct {
    orb_ota_txn_handle_t owner_handle;
    orb_ota_target_t     target;
    size_t               expected_size;
    char                 expected_sha256[65];
    char                 expected_version[32];
    uint32_t             expected_assets_res_ver;
    uint32_t             min_assets_res_ver;
    uint32_t             expected_assets_crc32;
    bool                 defer_commit;
    bool                 started;
    bool                 cancelled;
    bool                 redirect_truncated;
    int                  rc;
    char                 err[96];
    char                *redirect_loc; /* PSRAM buffer of ORB_OTA_REDIRECT_URL_MAX bytes */
} stream_dl_ctx_t;

static esp_err_t stream_dl_event_cb(esp_http_client_event_t *evt)
{
    stream_dl_ctx_t *ctx = (stream_dl_ctx_t *)evt->user_data;
    if (!ctx) return ESP_OK;

    if (atomic_load(&s_cancel_requested)) {
        ctx->cancelled = true;
        ctx->rc = ORB_OTA_ERR_BUSY;
        set_err(ctx->err, sizeof(ctx->err), "在线升级已取消");
        return ESP_FAIL;
    }

    if (evt->event_id == HTTP_EVENT_ON_HEADER && evt->header_key && evt->header_value) {
        if (strcasecmp(evt->header_key, "Location") == 0) {
            size_t vlen = strlen(evt->header_value);
            if (!ctx->redirect_loc || vlen == 0 || vlen >= ORB_OTA_REDIRECT_URL_MAX) {
                ctx->redirect_truncated = true;
                if (ctx->redirect_loc) ctx->redirect_loc[0] = '\0';
            } else {
                memcpy(ctx->redirect_loc, evt->header_value, vlen + 1);
                ctx->redirect_truncated = false;
            }
        }
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        int http_status = esp_http_client_get_status_code(evt->client);
        if (http_status != 200) {
            return ESP_OK; /* Ignore redirect HTML bodies */
        }
        if (!ctx->started) {
            int64_t cl = esp_http_client_get_content_length(evt->client);
            size_t total = ctx->expected_size > 0 ? ctx->expected_size : (cl > 0 ? (size_t)cl : 0);
            lock_ota();
            ctx->rc = stream_begin_locked(ctx->owner_handle, ctx->target, total,
                                          ctx->expected_sha256, ctx->expected_version,
                                          ctx->expected_assets_res_ver,
                                          ctx->min_assets_res_ver,
                                          ctx->expected_assets_crc32,
                                          ctx->defer_commit,
                                          ctx->err, sizeof(ctx->err));
            unlock_ota();
            if (ctx->rc != ORB_OTA_OK) {
                return ESP_FAIL;
            }
            ctx->started = true;
        }
        ctx->rc = orb_ota_stream_write_ex(ctx->owner_handle,
                                          (const uint8_t *)evt->data, (size_t)evt->data_len,
                                          ctx->err, sizeof(ctx->err));
        if (ctx->rc != ORB_OTA_OK) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

static int download_and_stream_target(orb_ota_txn_handle_t owner_handle,
                                      const char *url, orb_ota_target_t target,
                                      size_t expected_size, const char *expected_sha256,
                                      const char *expected_version,
                                      uint32_t expected_assets_res_ver,
                                      uint32_t min_assets_res_ver,
                                      uint32_t expected_assets_crc32,
                                      bool defer_commit,
                                      char *err_buf, size_t err_sz)
{
    if (!orb_ota_is_url_allowed(url)) {
        set_err(err_buf, err_sz, "下载地址协议不受支持");
        return ORB_OTA_ERR_INVALID;
    }

    stream_dl_ctx_t *ctx = (stream_dl_ctx_t *)orb_net_calloc(1, sizeof(stream_dl_ctx_t));
    char *cur_url        = (char *)orb_net_calloc(1, ORB_OTA_REDIRECT_URL_MAX);
    char *next_url       = (char *)orb_net_calloc(1, ORB_OTA_REDIRECT_URL_MAX);
    char *redirect_loc   = (char *)orb_net_calloc(1, ORB_OTA_REDIRECT_URL_MAX);
    if (!ctx || !cur_url || !next_url || !redirect_loc) {
        orb_net_free(ctx);
        orb_net_free(cur_url);
        orb_net_free(next_url);
        orb_net_free(redirect_loc);
        set_err(err_buf, err_sz, "内存不足");
        return ORB_OTA_ERR_NOMEM;
    }

    ctx->owner_handle            = owner_handle;
    ctx->target                  = target;
    ctx->expected_size           = expected_size;
    ctx->expected_assets_res_ver = expected_assets_res_ver;
    ctx->min_assets_res_ver      = min_assets_res_ver;
    ctx->expected_assets_crc32   = expected_assets_crc32;
    ctx->defer_commit            = defer_commit;
    ctx->redirect_loc            = redirect_loc;
    if (expected_sha256) snprintf(ctx->expected_sha256, sizeof(ctx->expected_sha256), "%s", expected_sha256);
    if (expected_version) snprintf(ctx->expected_version, sizeof(ctx->expected_version), "%s", expected_version);

    snprintf(cur_url, ORB_OTA_REDIRECT_URL_MAX, "%s", url);

    esp_err_t err = ESP_FAIL;
    int status = 0;

    for (uint32_t hop = 0; hop <= ORB_OTA_MAX_REDIRECTS; hop++) {
        if (atomic_load(&s_cancel_requested)) {
            ctx->cancelled = true;
            break;
        }
        redirect_loc[0] = '\0';
        ctx->redirect_truncated = false;
        esp_http_client_config_t cfg = {
            .url                   = cur_url,
            .method                = HTTP_METHOD_GET,
            .timeout_ms            = 60000,
            .crt_bundle_attach     = esp_crt_bundle_attach,
            .buffer_size           = 4096,
            .buffer_size_tx        = 3072,
            .disable_auto_redirect = true,
            .event_handler         = stream_dl_event_cb,
            .user_data             = ctx,
        };
        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client) {
            orb_net_free(ctx);
            orb_net_free(cur_url);
            orb_net_free(next_url);
            orb_net_free(redirect_loc);
            set_err(err_buf, err_sz, "创建下载客户端失败");
            return ORB_OTA_ERR_NOMEM;
        }
        esp_http_client_set_header(client, "User-Agent", "moss-orb-badge-ota/1.0");

        err = esp_http_client_perform(client);
        status = esp_http_client_get_status_code(client);
        esp_http_client_cleanup(client);

        if (err != ESP_OK || ctx->started || ctx->cancelled) {
            break;
        }
        if (is_redirect_status(status)) {
            if (ctx->redirect_truncated) {
                orb_net_free(ctx);
                orb_net_free(cur_url);
                orb_net_free(next_url);
                orb_net_free(redirect_loc);
                set_err(err_buf, err_sz, "下载重定向地址过长被截断");
                return ORB_OTA_ERR_NET;
            }
            if (hop >= ORB_OTA_MAX_REDIRECTS || redirect_loc[0] == '\0') {
                orb_net_free(ctx);
                orb_net_free(cur_url);
                orb_net_free(next_url);
                orb_net_free(redirect_loc);
                set_err(err_buf, err_sz, "下载重定向次数过多");
                return ORB_OTA_ERR_NET;
            }
            next_url[0] = '\0';
            if (!resolve_and_validate_redirect(cur_url, redirect_loc, next_url, ORB_OTA_REDIRECT_URL_MAX)) {
                orb_net_free(ctx);
                orb_net_free(cur_url);
                orb_net_free(next_url);
                orb_net_free(redirect_loc);
                set_err(err_buf, err_sz, "下载重定向目标协议不受支持或超长");
                return ORB_OTA_ERR_NET;
            }
            memcpy(cur_url, next_url, ORB_OTA_REDIRECT_URL_MAX);
            continue;
        }
        break;
    }

    int rc = ORB_OTA_OK;
    if (ctx->cancelled) {
        if (ctx->started) orb_ota_stream_abort_ex(owner_handle);
        rc = ORB_OTA_ERR_BUSY;
        set_err(err_buf, err_sz, "在线升级已取消");
    } else if (err != ESP_OK || status != 200 || !ctx->started) {
        if (ctx->started) orb_ota_stream_abort_ex(owner_handle);
        rc = (ctx->rc != 0) ? ctx->rc : ORB_OTA_ERR_NET;
        set_err(err_buf, err_sz, ctx->err[0] ? ctx->err : "下载升级包失败");
    } else {
        char ver[32] = "", sha[65] = "";
        rc = orb_ota_stream_end_ex(owner_handle, ver, sizeof(ver), sha, sizeof(sha), err_buf, err_sz);
    }

    orb_net_free(ctx);
    orb_net_free(cur_url);
    orb_net_free(next_url);
    orb_net_free(redirect_loc);
    return rc;
}

typedef struct {
    orb_ota_txn_handle_t handle;
    char                 url[ORB_OTA_CONFIG_URL_MAX];
} online_task_arg_t;

static void online_worker_finish_locked(orb_ota_txn_handle_t handle, bool committed,
                                        bool do_assets, bool cancelled,
                                        const char *stage_on_err, const char *err)
{
    if (!committed) {
        if (do_assets) {
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            orb_platform_fs_remove(OTA_ASSETS_STAGE_TMP);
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
    if (s_online_done_sem) {
        xSemaphoreGive(s_online_done_sem);
    }
}

static void online_ota_task(void *arg)
{
    online_task_arg_t *targ = (online_task_arg_t *)arg;
    orb_ota_txn_handle_t handle = targ->handle;
    char url_copy[ORB_OTA_CONFIG_URL_MAX];
    snprintf(url_copy, sizeof(url_copy), "%s", targ->url);
    free(targ);

    char err[96] = "";

    lock_ota();
    memset(&s_combo, 0, sizeof(s_combo));
    s_status.reboot_required = false;
    set_status_locked(ORB_OTA_STATE_CHECKING, 2, "正在检查新版本", NULL);
    unlock_ota();

    orb_ota_manifest_t *man = (orb_ota_manifest_t *)orb_net_calloc(1, sizeof(orb_ota_manifest_t));
    if (!man) {
        lock_ota();
        online_worker_finish_locked(handle, false, false, false, "检查失败", "内存不足");
        unlock_ota();
        vTaskDelete(NULL);
        return;
    }

    int rc = orb_ota_check_manifest(url_copy, man, err, sizeof(err));
    if (rc != ORB_OTA_OK || atomic_load(&s_cancel_requested)) {
        bool cancelled = atomic_load(&s_cancel_requested);
        orb_net_free(man);
        lock_ota();
        online_worker_finish_locked(handle, false, false, cancelled, "检查失败", err);
        unlock_ota();
        vTaskDelete(NULL);
        return;
    }

    bool do_assets = (man->assets_update_needed && man->has_assets &&
                      orb_ota_get_txn_protocol_version() >= ORB_OTA_COMBO_MIN_PROTOCOL_VERSION);

    lock_ota();
    memset(&s_combo, 0, sizeof(s_combo));
    s_combo.active             = true;
    s_combo.has_assets         = false;
    s_combo.min_assets_res_ver = man->min_assets_version;
    s_combo.pct_base           = 5;
    s_combo.pct_span           = do_assets ? 38 : 90;
    snprintf(s_status.target_version, sizeof(s_status.target_version), "%s", man->version);
    unlock_ota();

    /* 1. Stage assets.bin WITHOUT committing NVS or releasing exclusive handle */
    if (do_assets) {
        /* Important 2: Pre-check old assets BEFORE network download; reject combined OTA
         * if old assets check fails (I/O/OOM) or cannot provide a mandatory rollback backup. */
        uint32_t cf = 0, cr = 0, cc = 0;
        size_t csz = 0;
        assets_inspect_result_t ir = inspect_installed_assets_partition(&cf, &cr, &cc, &csz);
        if (ir != ASSETS_INSPECT_VALID) {
            const char *msg = (ir == ASSETS_INSPECT_ERR_CHECK)
                              ? "检查当前字库分区失败，已拒绝组合升级"
                              : "当前字库无效无法创建回滚备份，请先单独修复字库";
            orb_net_free(man);
            lock_ota();
            online_worker_finish_locked(handle, false, false, false, "字库检查失败", msg);
            unlock_ota();
            vTaskDelete(NULL);
            return;
        }
        lock_ota();
        set_status_locked(ORB_OTA_STATE_DOWNLOADING, 5, "正在下载字库", NULL);
        unlock_ota();
        rc = download_and_stream_target(handle, man->assets_url, ORB_OTA_TARGET_ASSETS,
                                        man->assets_size, man->assets_sha256, NULL,
                                        man->assets_version, man->min_assets_version,
                                        man->assets_crc32, true /* defer_commit */,
                                        err, sizeof(err));
        if (rc != ORB_OTA_OK || atomic_load(&s_cancel_requested)) {
            bool cancelled = atomic_load(&s_cancel_requested);
            orb_net_free(man);
            lock_ota();
            online_worker_finish_locked(handle, false, true, cancelled, "字库失败", err);
            unlock_ota();
            vTaskDelete(NULL);
            return;
        }
        lock_ota();
        s_combo.pct_base = 46;
        s_combo.pct_span = 49;
        unlock_ota();
    }

    /* 2. Download, flash, and verify orb_badge.bin under the SAME exclusive handle */
    lock_ota();
    set_status_locked(ORB_OTA_STATE_DOWNLOADING, do_assets ? 46 : 10, "正在下载固件", NULL);
    unlock_ota();
    rc = download_and_stream_target(handle, man->app_url, ORB_OTA_TARGET_APP,
                                    man->app_size, man->app_sha256, man->version,
                                    0u, 0u, 0u, false,
                                    err, sizeof(err));
    orb_net_free(man);

    lock_ota();
    bool committed = (rc == ORB_OTA_OK && s_owner == ORB_OTA_OWNER_READY_REBOOT);
    bool cancelled = atomic_load(&s_cancel_requested);
    online_worker_finish_locked(handle, committed, do_assets, cancelled && !committed, "固件失败", err);
    unlock_ota();
    vTaskDelete(NULL);
}

int orb_ota_start_online_update(const char *url_override, char *err_buf, size_t err_sz)
{
    if (!s_inited) orb_ota_init();
    lock_ota();
    if (orb_reset_barrier_active()) {
        unlock_ota();
        set_err(err_buf, err_sz, "设备正在恢复出厂设置");
        return ORB_OTA_ERR_BUSY;
    }
    if (s_owner != ORB_OTA_OWNER_NONE || s_online_running || s_stream.active) {
        const char *msg = (s_owner == ORB_OTA_OWNER_READY_REBOOT)
                          ? "已有升级待重启，请先重启或取消"
                          : "已有 OTA 任务在进行中";
        unlock_ota();
        set_err(err_buf, err_sz, msg);
        return ORB_OTA_ERR_BUSY;
    }
    if (s_status.pending_verify) {
        unlock_ota();
        set_err(err_buf, err_sz, "当前新固件尚未完成自检确认");
        return ORB_OTA_ERR_ROLLBACK_STATE;
    }

    online_task_arg_t *targ = (online_task_arg_t *)calloc(1, sizeof(online_task_arg_t));
    if (!targ) {
        unlock_ota();
        set_err(err_buf, err_sz, "内存不足");
        return ORB_OTA_ERR_NOMEM;
    }
    if (url_override && url_override[0]) {
        if (!orb_ota_is_url_allowed(url_override)) {
            free(targ);
            unlock_ota();
            set_err(err_buf, err_sz, "更新地址协议无效（仅支持 HTTPS）");
            return ORB_OTA_ERR_INVALID;
        }
        snprintf(targ->url, sizeof(targ->url), "%s", url_override);
    } else {
        orb_ota_get_manifest_url(targ->url, sizeof(targ->url));
    }

    if (!s_online_done_sem) {
        s_online_done_sem = xSemaphoreCreateBinaryStatic(&s_online_done_sem_buf);
    }
    if (s_online_done_sem) {
        (void)xSemaphoreTake(s_online_done_sem, 0);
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
    /* Internal SRAM stack required because this worker writes SPI Flash / FATFS / NVS */
    BaseType_t ok = xTaskCreatePinnedToCore(
        online_ota_task, "orb_ota_worker",
        OTA_WORKER_STACK_SIZE, targ, 4, NULL, 0);
    if (ok != pdPASS) {
        s_owner          = ORB_OTA_OWNER_NONE;
        s_txn_handle     = ORB_OTA_TXN_HANDLE_INVALID;
        s_online_running = false;
        s_status.state   = ORB_OTA_STATE_IDLE;
        free(targ);
        unlock_ota();
        set_err(err_buf, err_sz, "启动升级任务失败");
        return ORB_OTA_ERR_NOMEM;
    }

    unlock_ota();
    return ORB_OTA_OK;
}

/* ---- Rollback Self-Test & Reboot ---- */

bool orb_ota_is_pending_verify(void)
{
    if (!s_inited) orb_ota_init();
    lock_ota();
    bool p = s_status.pending_verify;
    unlock_ota();
    return p;
}

bool orb_ota_run_boot_self_test(const orb_ota_self_test_t *checks)
{
    if (!s_inited) orb_ota_init();
    if (!orb_ota_is_pending_verify()) {
        return true;
    }

    size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t min_req  = (checks && checks->min_internal_free_bytes > 0)
                      ? checks->min_internal_free_bytes
                      : OTA_DEFAULT_MIN_FREE;

    bool pass = checks &&
                checks->display_ok &&
                checks->ui_ok &&
                checks->fonts_ok &&
                checks->net_init_ok &&
                checks->tasks_alive &&
                !s_boot_assets_apply_failed &&
                !s_boot_media_mount_failed &&
                (int_free >= min_req);

    if (pass) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            lock_ota();
            s_status.pending_verify = false;
            unlock_ota();

            /* Finalize slot-bound OTA transaction & delete rollback backup ONLY if current assets are confirmed valid */
            if (orb_platform_fs_is_ready()) {
                (void)orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
                if (orb_platform_fs_exists(ORB_OTA_ASSETS_BACKUP_PATH)) {
                    uint32_t cf = 0, cr = 0, cc = 0;
                    size_t cs = 0;
                    if (inspect_installed_assets_partition(&cf, &cr, &cc, &cs) == ASSETS_INSPECT_VALID) {
                        (void)orb_platform_fs_remove(ORB_OTA_ASSETS_BACKUP_PATH);
                    }
                }
            }
            (void)clear_txn_kv_checked();

            ESP_LOGI(TAG, "OTA boot self-test PASSED (INT free=%u KB) -> rollback cancelled & txn finalized",
                     (unsigned)(int_free / 1024));
            return true;
        }
        ESP_LOGE(TAG, "esp_ota_mark_app_valid_cancel_rollback failed: %s", esp_err_to_name(err));
        return false;
    }

    ESP_LOGE(TAG, "OTA boot self-test FAILED (disp=%d ui=%d fonts=%d net=%d tasks=%d as_err=%d fs_err=%d int_free=%u) -> ROLLING BACK",
             checks ? (int)checks->display_ok : 0,
             checks ? (int)checks->ui_ok : 0,
             checks ? (int)checks->fonts_ok : 0,
             checks ? (int)checks->net_init_ok : 0,
             checks ? (int)checks->tasks_alive : 0,
             (int)s_boot_assets_apply_failed,
             (int)s_boot_media_mount_failed,
             (unsigned)int_free);
    vTaskDelay(pdMS_TO_TICKS(400));
    esp_err_t rb_err = esp_ota_mark_app_invalid_rollback_and_reboot();
    ESP_LOGE(TAG, "Rollback reboot returned error: %s", esp_err_to_name(rb_err));
    if (rb_err != ESP_ERR_OTA_ROLLBACK_FAILED && esp_ota_check_rollback_is_possible()) {
        esp_restart();
    }
    return false;
}

static void reboot_delay_task(void *arg)
{
    uint32_t delay_ms = (uint32_t)(uintptr_t)arg;
    if (delay_ms < 100) delay_ms = 100;
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    ESP_LOGI(TAG, "Rebooting now...");
    esp_restart();
}

static void schedule_reboot_unlocked(uint32_t delay_ms)
{
    if (xTaskCreatePinnedToCore(reboot_delay_task, "orb_reboot", 2048,
                                (void *)(uintptr_t)delay_ms, 5, NULL, 0) != pdPASS) {
        vTaskDelay(pdMS_TO_TICKS(delay_ms ? delay_ms : 200));
        esp_restart();
    }
}

bool orb_ota_commit_reboot(uint32_t delay_ms)
{
    if (!s_inited) orb_ota_init();
    lock_ota();
    if (!can_reboot_locked()) {
        unlock_ota();
        return false;
    }

    /* Commit NVS transaction BEFORE activating candidate boot partition */
    if (s_has_pending_txn) {
        if (!txn_save_and_verify(&s_pending_txn)) {
            ESP_LOGE(TAG, "orb_ota_commit_reboot: failed persisting ota_txn; aborting reboot");
            unlock_ota();
            return false;
        }
    } else {
        if (!clear_txn_kv_checked()) {
            ESP_LOGE(TAG, "orb_ota_commit_reboot: failed clearing stale ota_txn; aborting reboot");
            unlock_ota();
            return false;
        }
    }

    /* Only switch otadata boot partition HERE on explicit user reboot confirmation */
    if (s_pending_boot_part != NULL) {
        esp_err_t err = esp_ota_set_boot_partition(s_pending_boot_part);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "orb_ota_commit_reboot: esp_ota_set_boot_partition(%s) failed: %s",
                     s_pending_boot_part->label, esp_err_to_name(err));
            if (s_has_pending_txn) {
                (void)clear_txn_kv_checked();
            }
            unlock_ota();
            return false;
        }
        s_ready_boot_switched = true;
        ESP_LOGI(TAG, "Activated OTA boot partition -> %s (committed for reboot)",
                 s_pending_boot_part->label);
    }

    s_owner            = ORB_OTA_OWNER_REBOOTING;
    s_reboot_scheduled = true;
    unlock_ota();

    schedule_reboot_unlocked(delay_ms);
    return true;
}

void orb_ota_request_reboot(uint32_t delay_ms)
{
    lock_ota();
    if (s_reboot_scheduled) {
        unlock_ota();
        return;
    }
    if (s_owner == ORB_OTA_OWNER_MANUAL || s_owner == ORB_OTA_OWNER_ONLINE) {
        ESP_LOGW(TAG, "Refusing reboot while OTA transaction is actively writing (owner=%d)", (int)s_owner);
        unlock_ota();
        return;
    }
    s_owner            = ORB_OTA_OWNER_REBOOTING;
    s_reboot_scheduled = true;
    unlock_ota();

    schedule_reboot_unlocked(delay_ms);
}
