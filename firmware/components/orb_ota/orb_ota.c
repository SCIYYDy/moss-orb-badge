#include "orb_platform_ota.h"
#include "orb_platform.h"
#include "orb_platform_fs.h"
#include "orb_platform_net.h"
#include "fonts/orb_fonts.h"
#include "media/orb_media.h"
#include "sys/orb_notes_policy.h"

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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "orb_ota";

#define OTA_KV_MANIFEST_URL   "ota_manifest"
#define OTA_KV_ASSETS_PEND    "ota_as_pend"
#define OTA_KV_ASSETS_SHA     "ota_as_sha"
#define OTA_KV_ASSETS_VER     "ota_as_ver"

#define OTA_EXPECTED_PROJECT  "orb_badge"
#define OTA_ESP32S3_CHIP_ID   0x0009u
#define OTA_APP_HDR_BUF_SIZE  320u
#define OTA_IO_CHUNK_SIZE     4096u
#define OTA_MANIFEST_MAX_SIZE (32u * 1024u)
#define OTA_ASSETS_STAGE_TMP  "/media/.ota_assets.tmp"
#define OTA_ORBA_MAGIC        0x4142524Fu /* "ORBA" */
#define OTA_FLASH_SECTOR_SIZE 4096u
#define OTA_WORKER_STACK_SIZE 8192u       /* Internal SRAM stack (touches Flash/NVS/FATFS) */
#define OTA_DEFAULT_MIN_FREE  (32u * 1024u)

static SemaphoreHandle_t   s_mu = NULL;
static bool                s_inited = false;
static orb_ota_status_t    s_status;
static orb_ota_manifest_t  s_last_manifest;
static bool                s_has_last_manifest = false;
static orb_ota_progress_cb_t s_prog_cb = NULL;
static void               *s_prog_ud = NULL;
static bool                s_online_running = false;
static bool                s_reboot_scheduled = false;

/* Active streaming OTA session state (single writer guarded by s_mu) */
typedef struct {
    bool                 active;
    orb_ota_target_t     target;
    size_t               expected_size;
    size_t               received;
    char                 expected_sha256[65];
    char                 expected_version[32];
    mbedtls_sha256_context sha_ctx;
    bool                 sha_inited;
    uint8_t              hdr_buf[OTA_APP_HDR_BUF_SIZE];
    size_t               hdr_len;
    bool                 hdr_checked;
    char                 parsed_version[32];
    /* App OTA */
    const esp_partition_t *update_part;
    esp_ota_handle_t       ota_handle;
    bool                   ota_handle_open;
    /* Assets staging (primary: /media/.ota_assets.tmp; fallback: PSRAM) */
    bool                 stage_in_psram;
    orb_fs_file_t       *stage_fp;
    uint8_t             *stage_buf;
    size_t               stage_cap;
    uint8_t              last_reported_pct;
} ota_stream_t;

static ota_stream_t s_stream;

/* ---- Helpers ---- */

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

static bool normalize_hex64(const char *in, char out[65])
{
    if (!in || !in[0]) {
        out[0] = '\0';
        return true;
    }
    size_t len = strlen(in);
    if (len != 64) return false;
    for (size_t i = 0; i < 64; i++) {
        unsigned char c = (unsigned char)in[i];
        if (!isxdigit(c)) return false;
        out[i] = (char)tolower(c);
    }
    out[64] = '\0';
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

static bool inspect_installed_assets_partition(uint32_t *out_ver, uint32_t *out_crc32)
{
    if (out_ver) *out_ver = 0;
    if (out_crc32) *out_crc32 = 0;

    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "assets");
    if (!part) return false;

    uint8_t hdr[20];
    if (esp_partition_read(part, 0, hdr, sizeof(hdr)) != ESP_OK) {
        return false;
    }
    uint32_t magic      = rd_u32_le(hdr + 0);
    uint32_t ver        = rd_u32_le(hdr + 4);
    uint32_t file_count = rd_u32_le(hdr + 8);
    uint32_t total_size = rd_u32_le(hdr + 12);
    uint32_t expect_crc = rd_u32_le(hdr + 16);

    if (magic != OTA_ORBA_MAGIC || ver == 0 || file_count < 4 ||
        total_size < 20u + file_count * 40u || total_size > part->size) {
        return false;
    }

    uint8_t *buf = (uint8_t *)orb_net_malloc(OTA_IO_CHUNK_SIZE);
    if (!buf) return false;

    uint32_t crc = orb_media_crc32_init();
    size_t pos = 20u;
    bool ok = true;
    while (pos < total_size) {
        size_t want = total_size - pos;
        if (want > OTA_IO_CHUNK_SIZE) want = OTA_IO_CHUNK_SIZE;
        if (esp_partition_read(part, pos, buf, want) != ESP_OK) {
            ok = false;
            break;
        }
        crc = orb_media_crc32_update(crc, buf, want);
        pos += want;
    }
    orb_net_free(buf);

    if (!ok || orb_media_crc32_final(crc) != expect_crc) {
        return false;
    }
    if (out_ver) *out_ver = ver;
    if (out_crc32) *out_crc32 = expect_crc;
    return true;
}

static bool validate_orba_stream_source(bool from_psram, const uint8_t *mem_buf,
                                        const char *file_path, size_t file_size,
                                        uint32_t *out_ver, uint32_t *out_crc32,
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
    if (from_psram) {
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
    uint32_t ver        = rd_u32_le(hdr + 4);
    uint32_t file_count = rd_u32_le(hdr + 8);
    uint32_t total_size = rd_u32_le(hdr + 12);
    uint32_t expect_crc = rd_u32_le(hdr + 16);

    if (magic != OTA_ORBA_MAGIC) {
        if (fp) orb_platform_fs_close(fp);
        set_err(err_buf, err_sz, "无效的 assets.bin（非 ORBA 格式）");
        return false;
    }
    if (ver != ORB_ASSETS_SCHEMA_VERSION) {
        if (fp) orb_platform_fs_close(fp);
        set_err(err_buf, err_sz, "assets 版本与当前固件不匹配");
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

    if (from_psram) {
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
    for (uint32_t i = 0; i < file_count; i++) {
        const uint8_t *e = table + i * 40u;
        char name[33];
        memcpy(name, e, 32u);
        name[32] = '\0';
        uint32_t ofs = rd_u32_le(e + 32u);
        uint32_t sz  = rd_u32_le(e + 36u);
        if (ofs < 20u + table_bytes || ofs > total_size || sz < 48u || sz > total_size - ofs) {
            orb_net_free(table);
            if (fp) orb_platform_fs_close(fp);
            set_err(err_buf, err_sz, "ORBA 字体条目越界");
            return false;
        }
        for (int id = 0; id < ORB_FONT_ID_COUNT; id++) {
            const char *fn = orb_fonts_filename((orb_font_id_t)id);
            if (fn && strcmp(name, fn) == 0) {
                found_fonts[id] = true;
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

    size_t remain = total_size - (20u + table_bytes);
    if (from_psram) {
        crc = orb_media_crc32_update(crc, mem_buf + 20u + table_bytes, remain);
    } else {
        uint8_t *io = (uint8_t *)orb_net_malloc(OTA_IO_CHUNK_SIZE);
        if (!io) {
            orb_platform_fs_close(fp);
            set_err(err_buf, err_sz, "内存不足");
            return false;
        }
        while (remain > 0) {
            size_t want = remain > OTA_IO_CHUNK_SIZE ? OTA_IO_CHUNK_SIZE : remain;
            size_t got = orb_platform_fs_read(fp, io, want);
            if (got != want) {
                orb_net_free(io);
                orb_platform_fs_close(fp);
                set_err(err_buf, err_sz, "校验读取 assets.bin 失败");
                return false;
            }
            crc = orb_media_crc32_update(crc, io, got);
            remain -= got;
        }
        orb_net_free(io);
        orb_platform_fs_close(fp);
    }

    if (orb_media_crc32_final(crc) != expect_crc) {
        set_err(err_buf, err_sz, "assets.bin CRC32 校验失败");
        return false;
    }

    if (out_ver) *out_ver = ver;
    if (out_crc32) *out_crc32 = expect_crc;
    return true;
}

static bool flash_assets_partition_from_file(const char *file_path, size_t file_size,
                                             uint32_t expected_crc32,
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

    uint32_t rb_ver = 0, rb_crc = 0;
    if (!inspect_installed_assets_partition(&rb_ver, &rb_crc) ||
        (expected_crc32 != 0 && rb_crc != expected_crc32)) {
        set_err(err_buf, err_sz, "assets 写入回读 CRC 校验失败");
        return false;
    }
    ESP_LOGI(TAG, "Flashed assets partition OK (ver=%u, crc32=0x%08x)",
             (unsigned)rb_ver, (unsigned)rb_crc);
    return true;
}

static bool flash_assets_partition_from_mem(const uint8_t *buf, size_t len,
                                            uint32_t expected_crc32,
                                            char *err_buf, size_t err_sz)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "assets");
    if (!part || !buf || len == 0 || len > part->size) {
        set_err(err_buf, err_sz, "assets 参数或分区无效");
        return false;
    }

    size_t erase_len = (len + OTA_FLASH_SECTOR_SIZE - 1u) & ~(OTA_FLASH_SECTOR_SIZE - 1u);
    if (erase_len > part->size) erase_len = part->size;

    if (esp_partition_erase_range(part, 0, erase_len) != ESP_OK) {
        set_err(err_buf, err_sz, "擦除 assets 分区失败");
        return false;
    }

    size_t ofs = 0;
    while (ofs < len) {
        size_t chunk = len - ofs;
        if (chunk > OTA_IO_CHUNK_SIZE) chunk = OTA_IO_CHUNK_SIZE;
        if (esp_partition_write(part, ofs, buf + ofs, chunk) != ESP_OK) {
            set_err(err_buf, err_sz, "写入 assets 分区失败");
            return false;
        }
        ofs += chunk;
    }

    uint32_t rb_ver = 0, rb_crc = 0;
    if (!inspect_installed_assets_partition(&rb_ver, &rb_crc) ||
        (expected_crc32 != 0 && rb_crc != expected_crc32)) {
        set_err(err_buf, err_sz, "assets 写入回读 CRC 校验失败");
        return false;
    }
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

    uint32_t aver = 0, acrc = 0;
    s_status.assets_valid   = inspect_installed_assets_partition(&aver, &acrc);
    s_status.assets_version = aver;
    s_status.assets_crc32   = acrc;
    s_status.state          = ORB_OTA_STATE_IDLE;
    s_inited = true;

    ESP_LOGI(TAG, "OTA init: version=%s slot=%s pending_verify=%d assets_valid=%d (v%u crc=0x%08x)",
             s_status.running_version, s_status.running_slot, (int)s_status.pending_verify,
             (int)s_status.assets_valid, (unsigned)s_status.assets_version, (unsigned)s_status.assets_crc32);
    unlock_ota();
}

void orb_ota_get_version(char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return;
    if (!s_inited) orb_ota_init();
    lock_ota();
    snprintf(out, out_sz, "%s", s_status.running_version);
    unlock_ota();
}

void orb_ota_get_status(orb_ota_status_t *out)
{
    if (!out) return;
    if (!s_inited) orb_ota_init();
    lock_ota();
    *out = s_status;
    unlock_ota();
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
    if (!url || url[0] == '\0') {
        orb_platform_kv_erase(OTA_KV_MANIFEST_URL);
        return true;
    }
    if (strncmp(url, "https://", 8) != 0 && strncmp(url, "http://", 7) != 0) {
        return false;
    }
    if (strlen(url) >= 240) return false;
    return orb_platform_kv_set_str(OTA_KV_MANIFEST_URL, url);
}

/* ---- Boot-Time Power-Loss-Safe Assets Apply ---- */

bool orb_ota_apply_pending_assets_on_boot(void)
{
    if (!orb_platform_fs_init()) return false;

    /* Clean any half-received temp file */
    if (orb_platform_fs_exists(OTA_ASSETS_STAGE_TMP)) {
        orb_platform_fs_remove(OTA_ASSETS_STAGE_TMP);
    }

    int32_t pend = 0;
    bool has_pend_flag = (orb_platform_kv_get_i32(OTA_KV_ASSETS_PEND, &pend) && pend == 1);
    bool has_stage_file = orb_platform_fs_exists(ORB_OTA_ASSETS_STAGE_PATH);

    if (!has_stage_file) {
        if (has_pend_flag) {
            ESP_LOGW(TAG, "Pending assets flag set but %s missing; clearing flag", ORB_OTA_ASSETS_STAGE_PATH);
            orb_platform_kv_set_i32(OTA_KV_ASSETS_PEND, 0);
        }
        return false;
    }

    uint32_t cur_ver = 0, cur_crc = 0;
    bool cur_valid = inspect_installed_assets_partition(&cur_ver, &cur_crc);
    if (!has_pend_flag && cur_valid) {
        /* Stale stage file from a completed/aborted operation */
        orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        return false;
    }

    size_t stage_sz = 0;
    if (!orb_platform_fs_size(ORB_OTA_ASSETS_STAGE_PATH, &stage_sz)) {
        return false;
    }

    /* Verify expected SHA256 saved in NVS (if any) before touching assets partition */
    char expect_sha[65] = "";
    bool has_expect_sha = orb_platform_kv_get_str(OTA_KV_ASSETS_SHA, expect_sha, sizeof(expect_sha)) &&
                          strlen(expect_sha) == 64;
    if (has_expect_sha) {
        orb_fs_file_t *fp = orb_platform_fs_open(ORB_OTA_ASSETS_STAGE_PATH, "rb");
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
        bool read_ok = true;
        while (done < stage_sz) {
            size_t want = stage_sz - done;
            if (want > OTA_IO_CHUNK_SIZE) want = OTA_IO_CHUNK_SIZE;
            size_t got = orb_platform_fs_read(fp, io, want);
            if (got != want) { read_ok = false; break; }
            mbedtls_sha256_update(&sha, io, got);
            done += got;
        }
        uint8_t digest[32];
        mbedtls_sha256_finish(&sha, digest);
        mbedtls_sha256_free(&sha);
        orb_net_free(io);
        orb_platform_fs_close(fp);

        char got_sha[65];
        sha256_to_hex(digest, got_sha);
        if (!read_ok || strcmp(got_sha, expect_sha) != 0) {
            ESP_LOGE(TAG, "Staged assets SHA256 mismatch; discarding");
            orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
            orb_platform_kv_set_i32(OTA_KV_ASSETS_PEND, 0);
            return false;
        }
    }

    uint32_t new_ver = 0, new_crc = 0;
    char err[96] = "";
    if (!validate_orba_stream_source(false, NULL, ORB_OTA_ASSETS_STAGE_PATH, stage_sz,
                                     &new_ver, &new_crc, err, sizeof(err))) {
        ESP_LOGE(TAG, "Staged assets invalid: %s", err);
        orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
        orb_platform_kv_set_i32(OTA_KV_ASSETS_PEND, 0);
        return false;
    }

    ESP_LOGI(TAG, "Applying pending power-loss-safe assets update (%u B, crc=0x%08x)...",
             (unsigned)stage_sz, (unsigned)new_crc);
    if (!flash_assets_partition_from_file(ORB_OTA_ASSETS_STAGE_PATH, stage_sz, new_crc,
                                          err, sizeof(err))) {
        ESP_LOGE(TAG, "Failed applying pending assets: %s (keeping stage file for next boot retry)", err);
        return false;
    }

    orb_platform_kv_set_i32(OTA_KV_ASSETS_VER, (int32_t)new_ver);
    orb_platform_kv_set_i32(OTA_KV_ASSETS_PEND, 0);
    orb_platform_kv_erase(OTA_KV_ASSETS_SHA);
    orb_platform_fs_remove(ORB_OTA_ASSETS_STAGE_PATH);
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
    if (s_stream.stage_buf) {
        orb_net_free(s_stream.stage_buf);
        s_stream.stage_buf = NULL;
    }
    if (orb_platform_fs_exists(OTA_ASSETS_STAGE_TMP)) {
        orb_platform_fs_remove(OTA_ASSETS_STAGE_TMP);
    }
    s_stream.active = false;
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

int orb_ota_stream_begin(orb_ota_target_t target,
                         size_t total_size,
                         const char *expected_sha256,
                         const char *expected_version,
                         char *err_buf,
                         size_t err_sz)
{
    if (!s_inited) orb_ota_init();
    lock_ota();

    if (s_stream.active) {
        unlock_ota();
        set_err(err_buf, err_sz, "已有 OTA 任务在进行中");
        return ORB_OTA_ERR_BUSY;
    }

    char norm_sha[65] = "";
    if (!normalize_hex64(expected_sha256, norm_sha)) {
        unlock_ota();
        set_err(err_buf, err_sz, "SHA256 校验值格式无效");
        return ORB_OTA_ERR_INVALID;
    }

    memset(&s_stream, 0, sizeof(s_stream));
    s_stream.target = target;
    s_stream.expected_size = total_size;
    snprintf(s_stream.expected_sha256, sizeof(s_stream.expected_sha256), "%s", norm_sha);
    if (expected_version && expected_version[0]) {
        snprintf(s_stream.expected_version, sizeof(s_stream.expected_version), "%s", expected_version);
    }

    if (target == ORB_OTA_TARGET_APP) {
        if (s_status.pending_verify) {
            unlock_ota();
            set_err(err_buf, err_sz, "当前新固件尚未完成自检确认");
            return ORB_OTA_ERR_ROLLBACK_STATE;
        }
        const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
        if (!part) {
            unlock_ota();
            set_err(err_buf, err_sz, "未找到可用的 OTA 分区");
            return ORB_OTA_ERR_IO;
        }
        if (total_size > 0 && total_size > part->size) {
            unlock_ota();
            set_err(err_buf, err_sz, "固件超出 OTA 分区大小 (3.5 MB)");
            return ORB_OTA_ERR_SPACE;
        }

        size_t erase_arg = (total_size > 0) ? total_size : OTA_WITH_SEQUENTIAL_WRITES;
        esp_err_t err = esp_ota_begin(part, erase_arg, &s_stream.ota_handle);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_begin(%s) failed: %s", part->label, esp_err_to_name(err));
            unlock_ota();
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
            unlock_ota();
            set_err(err_buf, err_sz, "assets.bin 大小无效或超出 2 MB 分区");
            return ORB_OTA_ERR_SPACE;
        }

        /* Prefer power-loss-safe staging on /media FATFS; reclaim old notes if space tight */
        uint64_t total_b = 0, free_b = 0;
        bool use_media = false;
        if (orb_platform_fs_init() && esp_vfs_fat_info(ORB_MEDIA_MOUNT_POINT, &total_b, &free_b) == ESP_OK) {
            if (free_b < (uint64_t)total_size + 65536ULL) {
                (void)orb_meeting_notes_reclaim_bytes((size_t)((uint64_t)total_size + 65536ULL - free_b), NULL);
                (void)esp_vfs_fat_info(ORB_MEDIA_MOUNT_POINT, &total_b, &free_b);
            }
            if (free_b >= (uint64_t)total_size + 32768ULL) {
                use_media = true;
            }
        }

        if (use_media) {
            s_stream.stage_fp = orb_platform_fs_open(OTA_ASSETS_STAGE_TMP, "wb");
            if (!s_stream.stage_fp) {
                use_media = false;
            }
        }

        if (!use_media) {
            /* Fallback: stage in 8 MB Octal PSRAM (still full CRC32+SHA256 verified before Flash write) */
            s_stream.stage_buf = (uint8_t *)orb_net_malloc(total_size);
            if (!s_stream.stage_buf) {
                unlock_ota();
                set_err(err_buf, err_sz, "/media 与 PSRAM 空间均不足以暂存 assets.bin");
                return ORB_OTA_ERR_NOMEM;
            }
            s_stream.stage_cap = total_size;
            s_stream.stage_in_psram = true;
            ESP_LOGW(TAG, "Staging assets.bin in PSRAM fallback (%u B)", (unsigned)total_size);
        }
    } else {
        unlock_ota();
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
    s_status.target_version[0] = '\0';
    set_status_locked(ORB_OTA_STATE_FLASHING, 0,
                      target == ORB_OTA_TARGET_APP ? "正在写入固件" : "正在接收字库",
                      NULL);
    unlock_ota();
    return ORB_OTA_OK;
}

int orb_ota_stream_write(const uint8_t *data, size_t len, char *err_buf, size_t err_sz)
{
    if (!data || len == 0) return ORB_OTA_OK;

    lock_ota();
    if (!s_stream.active) {
        unlock_ota();
        set_err(err_buf, err_sz, "OTA 会话未初始化");
        return ORB_OTA_ERR_INVALID;
    }

    if (s_stream.expected_size > 0 && s_stream.received + len > s_stream.expected_size) {
        stream_cleanup_locked();
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", "接收数据超出声明长度");
        unlock_ota();
        set_err(err_buf, err_sz, "接收数据超出声明长度");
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
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            unlock_ota();
            return ORB_OTA_ERR_HEADER;
        }
        esp_err_t err = esp_ota_write(s_stream.ota_handle, data, len);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "写入 OTA 分区失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
            unlock_ota();
            return ORB_OTA_ERR_IO;
        }
    } else {
        if (s_stream.stage_in_psram) {
            if (s_stream.received + len > s_stream.stage_cap) {
                stream_cleanup_locked();
                set_err(err_buf, err_sz, "assets 缓冲溢出");
                set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
                unlock_ota();
                return ORB_OTA_ERR_SPACE;
            }
            memcpy(s_stream.stage_buf + s_stream.received, data, len);
        } else {
            if (orb_platform_fs_write(s_stream.stage_fp, data, len) != len) {
                stream_cleanup_locked();
                set_err(err_buf, err_sz, "写入暂存字库失败");
                set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
                unlock_ota();
                return ORB_OTA_ERR_IO;
            }
        }
    }

    mbedtls_sha256_update(&s_stream.sha_ctx, data, len);
    s_stream.received += len;
    s_status.bytes_done = s_stream.received;

    if (s_stream.expected_size > 0) {
        uint8_t pct = (uint8_t)((s_stream.received * 95u) / s_stream.expected_size);
        if (pct > 95u) pct = 95u;
        if (pct >= s_stream.last_reported_pct + 2u || s_stream.received == s_stream.expected_size) {
            s_stream.last_reported_pct = pct;
            set_status_locked(ORB_OTA_STATE_FLASHING, pct,
                              s_stream.target == ORB_OTA_TARGET_APP ? "正在写入固件" : "正在写入字库",
                              NULL);
        }
    }

    unlock_ota();
    return ORB_OTA_OK;
}

int orb_ota_stream_end(char *out_new_version, size_t ver_sz,
                       char *out_sha256, size_t sha_sz,
                       char *err_buf, size_t err_sz)
{
    lock_ota();
    if (!s_stream.active) {
        unlock_ota();
        set_err(err_buf, err_sz, "OTA 会话未初始化");
        return ORB_OTA_ERR_INVALID;
    }

    set_status_locked(ORB_OTA_STATE_VERIFYING, 96, "正在校验", NULL);

    if (s_stream.expected_size > 0 && s_stream.received != s_stream.expected_size) {
        stream_cleanup_locked();
        set_err(err_buf, err_sz, "传输不完整");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
        unlock_ota();
        return ORB_OTA_ERR_IO;
    }

    uint8_t digest[32];
    mbedtls_sha256_finish(&s_stream.sha_ctx, digest);
    mbedtls_sha256_free(&s_stream.sha_ctx);
    s_stream.sha_inited = false;

    char got_sha[65];
    sha256_to_hex(digest, got_sha);
    if (s_stream.expected_sha256[0] != '\0' && strcmp(got_sha, s_stream.expected_sha256) != 0) {
        ESP_LOGE(TAG, "SHA256 mismatch: expected=%s got=%s", s_stream.expected_sha256, got_sha);
        stream_cleanup_locked();
        set_err(err_buf, err_sz, "SHA256 校验失败");
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
        unlock_ota();
        return ORB_OTA_ERR_SHA256;
    }

    if (s_stream.target == ORB_OTA_TARGET_APP) {
        if (!s_stream.hdr_checked) {
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "固件镜像过小或头无效");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            unlock_ota();
            return ORB_OTA_ERR_HEADER;
        }

        esp_err_t err = esp_ota_end(s_stream.ota_handle);
        s_stream.ota_handle_open = false;
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "固件镜像完整性校验失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "校验失败", err_buf);
            unlock_ota();
            return ORB_OTA_ERR_HEADER;
        }

        err = esp_ota_set_boot_partition(s_stream.update_part);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "切换启动分区失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "切换失败", err_buf);
            unlock_ota();
            return ORB_OTA_ERR_IO;
        }

        if (out_new_version && ver_sz > 0) {
            snprintf(out_new_version, ver_sz, "%s", s_stream.parsed_version);
        }
        if (out_sha256 && sha_sz > 0) {
            snprintf(out_sha256, sha_sz, "%s", got_sha);
        }

        s_stream.active = false;
        s_status.reboot_required = true;
        set_status_locked(ORB_OTA_STATE_READY_REBOOT, 100, "完成 · 请重启", NULL);
        ESP_LOGI(TAG, "App OTA staged OK -> slot=%s version=%s sha256=%.16s...",
                 s_stream.update_part->label, s_stream.parsed_version, got_sha);
        unlock_ota();
        return ORB_OTA_OK;
    }

    /* ORB_OTA_TARGET_ASSETS */
    if (s_stream.stage_fp) {
        bool closed = orb_platform_fs_close(s_stream.stage_fp);
        s_stream.stage_fp = NULL;
        if (!closed) {
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "落盘暂存字库失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
            unlock_ota();
            return ORB_OTA_ERR_IO;
        }
    }

    uint32_t new_ver = 0, new_crc = 0;
    if (!validate_orba_stream_source(s_stream.stage_in_psram, s_stream.stage_buf,
                                     OTA_ASSETS_STAGE_TMP, s_stream.received,
                                     &new_ver, &new_crc, err_buf, err_sz)) {
        stream_cleanup_locked();
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库校验失败", err_buf);
        unlock_ota();
        return ORB_OTA_ERR_ASSETS_CRC;
    }

    if (s_stream.stage_in_psram) {
        /* Fallback when /media lacked room: write directly (verified in PSRAM first) */
        if (!flash_assets_partition_from_mem(s_stream.stage_buf, s_stream.received,
                                             new_crc, err_buf, err_sz)) {
            stream_cleanup_locked();
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库写入失败", err_buf);
            unlock_ota();
            return ORB_OTA_ERR_IO;
        }
        orb_platform_kv_set_i32(OTA_KV_ASSETS_VER, (int32_t)new_ver);
        s_status.assets_version = new_ver;
        s_status.assets_crc32   = new_crc;
        s_status.assets_valid   = true;
    } else {
        /* Primary power-loss-safe path: promote temp -> stage file + NVS pending flag;
         * early boot applies before mount_font_assets() with automatic power-loss resume. */
        if (!orb_platform_fs_rename(OTA_ASSETS_STAGE_TMP, ORB_OTA_ASSETS_STAGE_PATH)) {
            stream_cleanup_locked();
            set_err(err_buf, err_sz, "提交暂存字库文件失败");
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "写入失败", err_buf);
            unlock_ota();
            return ORB_OTA_ERR_IO;
        }
        orb_platform_kv_set_str(OTA_KV_ASSETS_SHA, got_sha);
        orb_platform_kv_set_i32(OTA_KV_ASSETS_VER, (int32_t)new_ver);
        orb_platform_kv_set_i32(OTA_KV_ASSETS_PEND, 1);
    }

    if (s_stream.stage_buf) {
        orb_net_free(s_stream.stage_buf);
        s_stream.stage_buf = NULL;
    }
    if (out_new_version && ver_sz > 0) {
        snprintf(out_new_version, ver_sz, "assets-v%u", (unsigned)new_ver);
    }
    if (out_sha256 && sha_sz > 0) {
        snprintf(out_sha256, sha_sz, "%s", got_sha);
    }

    s_stream.active = false;
    s_status.reboot_required = true;
    set_status_locked(ORB_OTA_STATE_READY_REBOOT, 100, "字库就绪 · 请重启", NULL);
    ESP_LOGI(TAG, "Assets OTA verified OK (v%u, crc=0x%08x, sha256=%.16s..., psram_fallback=%d)",
             (unsigned)new_ver, (unsigned)new_crc, got_sha, (int)s_stream.stage_in_psram);
    unlock_ota();
    return ORB_OTA_OK;
}

void orb_ota_stream_abort(void)
{
    lock_ota();
    if (s_stream.active) {
        stream_cleanup_locked();
        if (s_status.state != ORB_OTA_STATE_ERROR) {
            set_status_locked(ORB_OTA_STATE_IDLE, 0, "", NULL);
        }
    }
    unlock_ota();
}

/* ---- Online Manifest Fetch (with Redirect Support for GitHub Releases) ---- */

typedef struct {
    uint8_t *buf;
    size_t   len;
    size_t   cap;
    size_t   max_bytes;
    bool     oom;
} mem_dl_ctx_t;

static esp_err_t mem_dl_event_cb(esp_http_client_event_t *evt)
{
    mem_dl_ctx_t *ctx = (mem_dl_ctx_t *)evt->user_data;
    if (!ctx) return ESP_OK;

    if (evt->event_id == HTTP_EVENT_REDIRECT) {
        ctx->len = 0; /* Discard any redirect body */
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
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

    /* Validate firmware <-> assets version compatibility */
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
    if (url_override && url_override[0]) {
        snprintf(url, sizeof(url), "%s", url_override);
    } else {
        orb_ota_get_manifest_url(url, sizeof(url));
    }

    if (strncmp(url, "https://", 8) == 0) {
        (void)orb_net_sntp_sync(10000);
    }

    mem_dl_ctx_t dl = { .max_bytes = OTA_MANIFEST_MAX_SIZE };
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 20000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .max_redirection_count = 6,
        .event_handler = mem_dl_event_cb,
        .user_data = &dl,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        set_err(err_buf, err_sz, "创建 HTTP 客户端失败");
        return ORB_OTA_ERR_NOMEM;
    }
    esp_http_client_set_header(client, "User-Agent", "moss-orb-badge-ota/1.0");
    esp_http_client_set_header(client, "Accept", "application/json");

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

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
    orb_ota_target_t target;
    size_t           expected_size;
    char             expected_sha256[65];
    char             expected_version[32];
    bool             started;
    int              rc;
    char             err[96];
} stream_dl_ctx_t;

static esp_err_t stream_dl_event_cb(esp_http_client_event_t *evt)
{
    stream_dl_ctx_t *ctx = (stream_dl_ctx_t *)evt->user_data;
    if (!ctx) return ESP_OK;

    if (evt->event_id == HTTP_EVENT_ON_HEADER) {
        return ESP_OK;
    }
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data && evt->data_len > 0) {
        int http_status = esp_http_client_get_status_code(evt->client);
        if (http_status != 200) {
            return ESP_OK; /* Ignore 302 redirect HTML bodies */
        }
        if (!ctx->started) {
            int64_t cl = esp_http_client_get_content_length(evt->client);
            size_t total = ctx->expected_size > 0 ? ctx->expected_size : (cl > 0 ? (size_t)cl : 0);
            ctx->rc = orb_ota_stream_begin(ctx->target, total,
                                           ctx->expected_sha256, ctx->expected_version,
                                           ctx->err, sizeof(ctx->err));
            if (ctx->rc != ORB_OTA_OK) {
                return ESP_FAIL;
            }
            ctx->started = true;
        }
        ctx->rc = orb_ota_stream_write((const uint8_t *)evt->data, (size_t)evt->data_len,
                                       ctx->err, sizeof(ctx->err));
        if (ctx->rc != ORB_OTA_OK) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

static int download_and_stream_target(const char *url, orb_ota_target_t target,
                                      size_t expected_size, const char *expected_sha256,
                                      const char *expected_version,
                                      char *err_buf, size_t err_sz)
{
    stream_dl_ctx_t *ctx = (stream_dl_ctx_t *)orb_net_calloc(1, sizeof(stream_dl_ctx_t));
    if (!ctx) {
        set_err(err_buf, err_sz, "内存不足");
        return ORB_OTA_ERR_NOMEM;
    }
    ctx->target = target;
    ctx->expected_size = expected_size;
    if (expected_sha256) snprintf(ctx->expected_sha256, sizeof(ctx->expected_sha256), "%s", expected_sha256);
    if (expected_version) snprintf(ctx->expected_version, sizeof(ctx->expected_version), "%s", expected_version);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 60000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .max_redirection_count = 6,
        .event_handler = stream_dl_event_cb,
        .user_data = ctx,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        orb_net_free(ctx);
        set_err(err_buf, err_sz, "创建下载客户端失败");
        return ORB_OTA_ERR_NOMEM;
    }
    esp_http_client_set_header(client, "User-Agent", "moss-orb-badge-ota/1.0");

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    int rc = ORB_OTA_OK;
    if (err != ESP_OK || status != 200 || !ctx->started) {
        if (ctx->started) orb_ota_stream_abort();
        rc = (ctx->rc != 0) ? ctx->rc : ORB_OTA_ERR_NET;
        set_err(err_buf, err_sz, ctx->err[0] ? ctx->err : "下载固件失败");
    } else {
        char ver[32] = "", sha[65] = "";
        rc = orb_ota_stream_end(ver, sizeof(ver), sha, sizeof(sha), err_buf, err_sz);
    }

    orb_net_free(ctx);
    return rc;
}

static void online_ota_task(void *arg)
{
    char *url_copy = (char *)arg;
    char err[96] = "";

    lock_ota();
    set_status_locked(ORB_OTA_STATE_CHECKING, 2, "正在检查新版本", NULL);
    unlock_ota();

    orb_ota_manifest_t man;
    int rc = orb_ota_check_manifest(url_copy, &man, err, sizeof(err));
    free(url_copy);

    if (rc != ORB_OTA_OK) {
        lock_ota();
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "检查失败", err);
        s_online_running = false;
        unlock_ota();
        vTaskDelete(NULL);
        return;
    }

    /* 1. Stage assets.bin first (power-loss safe) if manifest includes updated assets */
    if (man.assets_update_needed && man.has_assets) {
        lock_ota();
        set_status_locked(ORB_OTA_STATE_DOWNLOADING, 5, "正在下载字库", NULL);
        unlock_ota();
        rc = download_and_stream_target(man.assets_url, ORB_OTA_TARGET_ASSETS,
                                        man.assets_size, man.assets_sha256, NULL,
                                        err, sizeof(err));
        if (rc != ORB_OTA_OK) {
            lock_ota();
            set_status_locked(ORB_OTA_STATE_ERROR, 0, "字库失败", err);
            s_online_running = false;
            unlock_ota();
            vTaskDelete(NULL);
            return;
        }
    }

    /* 2. Download & flash orb_badge.bin to inactive OTA slot */
    lock_ota();
    set_status_locked(ORB_OTA_STATE_DOWNLOADING, 10, "正在下载固件", NULL);
    unlock_ota();
    rc = download_and_stream_target(man.app_url, ORB_OTA_TARGET_APP,
                                    man.app_size, man.app_sha256, man.version,
                                    err, sizeof(err));
    if (rc != ORB_OTA_OK) {
        lock_ota();
        set_status_locked(ORB_OTA_STATE_ERROR, 0, "固件失败", err);
        s_online_running = false;
        unlock_ota();
        vTaskDelete(NULL);
        return;
    }

    lock_ota();
    s_online_running = false;
    unlock_ota();
    vTaskDelete(NULL);
}

int orb_ota_start_online_update(const char *url_override, char *err_buf, size_t err_sz)
{
    if (!s_inited) orb_ota_init();
    lock_ota();
    if (s_online_running || s_stream.active) {
        unlock_ota();
        set_err(err_buf, err_sz, "已有 OTA 任务在进行中");
        return ORB_OTA_ERR_BUSY;
    }
    if (s_status.pending_verify) {
        unlock_ota();
        set_err(err_buf, err_sz, "当前新固件尚未完成自检确认");
        return ORB_OTA_ERR_ROLLBACK_STATE;
    }

    char *url_copy = (char *)calloc(1, 256);
    if (!url_copy) {
        unlock_ota();
        set_err(err_buf, err_sz, "内存不足");
        return ORB_OTA_ERR_NOMEM;
    }
    if (url_override && url_override[0]) {
        snprintf(url_copy, 256, "%s", url_override);
    } else {
        orb_ota_get_manifest_url(url_copy, 256);
    }

    s_online_running = true;
    /* Internal SRAM stack required because this worker writes SPI Flash / FATFS / NVS */
    BaseType_t ok = xTaskCreatePinnedToCore(
        online_ota_task, "orb_ota_worker",
        OTA_WORKER_STACK_SIZE, url_copy, 4, NULL, 0);
    if (ok != pdPASS) {
        s_online_running = false;
        free(url_copy);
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
                (int_free >= min_req);

    if (pass) {
        esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
        if (err == ESP_OK) {
            lock_ota();
            s_status.pending_verify = false;
            unlock_ota();
            ESP_LOGI(TAG, "OTA boot self-test PASSED (INT free=%u KB) -> rollback cancelled",
                     (unsigned)(int_free / 1024));
            return true;
        }
        ESP_LOGE(TAG, "esp_ota_mark_app_valid_cancel_rollback failed: %s", esp_err_to_name(err));
        return false;
    }

    ESP_LOGE(TAG, "OTA boot self-test FAILED (disp=%d ui=%d fonts=%d net=%d tasks=%d int_free=%u) -> ROLLING BACK",
             checks ? (int)checks->display_ok : 0,
             checks ? (int)checks->ui_ok : 0,
             checks ? (int)checks->fonts_ok : 0,
             checks ? (int)checks->net_init_ok : 0,
             checks ? (int)checks->tasks_alive : 0,
             (unsigned)int_free);
    vTaskDelay(pdMS_TO_TICKS(400));
    esp_err_t rb_err = esp_ota_mark_app_invalid_rollback_and_reboot();
    ESP_LOGE(TAG, "Rollback reboot returned error: %s", esp_err_to_name(rb_err));
    return false;
}

static void reboot_delay_task(void *arg)
{
    uint32_t delay_ms = (uint32_t)(uintptr_t)arg;
    if (delay_ms < 100) delay_ms = 100;
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    ESP_LOGI(TAG, "Rebooting now for OTA activation...");
    esp_restart();
}

void orb_ota_request_reboot(uint32_t delay_ms)
{
    lock_ota();
    if (s_reboot_scheduled) {
        unlock_ota();
        return;
    }
    s_reboot_scheduled = true;
    unlock_ota();

    if (xTaskCreatePinnedToCore(reboot_delay_task, "orb_reboot", 2048,
                                (void *)(uintptr_t)delay_ms, 5, NULL, 0) != pdPASS) {
        vTaskDelay(pdMS_TO_TICKS(delay_ms ? delay_ms : 200));
        esp_restart();
    }
}
