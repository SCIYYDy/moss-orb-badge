#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_platform_ota.h
 * @brief Platform-independent OTA update, manifest check, assets version match,
 *        rollback self-test, and firmware version abstraction.
 *
 * Implemented separately by:
 *   - `firmware/components/orb_ota/` (ESP-IDF esp_ota_ops, mbedtls SHA256,
 *     power-loss-safe /media/.ota_assets.bin staging + boot recovery, rollback)
 *   - `sim/src/sim_ota.c`            (macOS simulator: real header/CRC/SHA256
 *     verification, real manifest HTTP fetch, simulated reboot)
 */

#define ORB_OTA_OK                  0
#define ORB_OTA_ERR_INVALID        -1
#define ORB_OTA_ERR_BUSY           -2
#define ORB_OTA_ERR_NOMEM          -3
#define ORB_OTA_ERR_IO             -4
#define ORB_OTA_ERR_HEADER         -5
#define ORB_OTA_ERR_SHA256         -6
#define ORB_OTA_ERR_VERSION_MATCH  -7
#define ORB_OTA_ERR_ASSETS_CRC     -8
#define ORB_OTA_ERR_NET            -9
#define ORB_OTA_ERR_MANIFEST       -10
#define ORB_OTA_ERR_ROLLBACK_STATE -11
#define ORB_OTA_ERR_SPACE          -12

/** Expected ORBA font pack schema version compatible with current firmware. */
#define ORB_ASSETS_SCHEMA_VERSION  1u

/** Default GitHub Releases latest manifest URL (configurable in NVS/KV). */
#define ORB_OTA_DEFAULT_MANIFEST_URL \
    "https://github.com/SCIYYDy/moss-orb-badge/releases/latest/download/manifest.json"

/** Staging path for power-loss-safe assets partition upgrade on /media. */
#define ORB_OTA_ASSETS_STAGE_PATH  "/media/.ota_assets.bin"

typedef enum {
    ORB_OTA_STATE_IDLE = 0,
    ORB_OTA_STATE_CHECKING,
    ORB_OTA_STATE_DOWNLOADING,
    ORB_OTA_STATE_VERIFYING,
    ORB_OTA_STATE_FLASHING,
    ORB_OTA_STATE_READY_REBOOT,
    ORB_OTA_STATE_ERROR,
} orb_ota_state_t;

typedef enum {
    ORB_OTA_TARGET_APP = 0,
    ORB_OTA_TARGET_ASSETS = 1,
} orb_ota_target_t;

typedef struct {
    orb_ota_state_t  state;
    orb_ota_target_t target;
    uint8_t          progress_pct;       /**< 0..100 */
    size_t           bytes_done;
    size_t           bytes_total;
    char             stage[64];          /**< Human-readable stage description */
    char             error[96];          /**< Non-empty when state == ERROR */
    char             running_version[32];/**< git describe version of running image */
    char             target_version[32]; /**< Version parsed from uploaded/manifest image */
    char             running_slot[16];   /**< "ota_0", "ota_1", or "sim" */
    bool             pending_verify;     /**< True if awaiting rollback confirmation */
    bool             reboot_required;    /**< True once verified image is ready to boot */
    uint32_t         assets_version;     /**< Installed ORBA schema version (1) */
    uint32_t         assets_crc32;       /**< IEEE CRC32 from installed assets header */
    bool             assets_valid;       /**< True if installed assets pack verified */
} orb_ota_status_t;

typedef struct {
    bool     valid;
    bool     update_available;
    bool     assets_update_needed;
    char     version[32];
    char     published_at[40];
    char     notes[256];
    uint32_t min_assets_version;
    char     app_url[256];
    size_t   app_size;
    char     app_sha256[65];
    bool     has_assets;
    uint32_t assets_version;
    char     assets_url[256];
    size_t   assets_size;
    char     assets_sha256[65];
    uint32_t assets_crc32;
} orb_ota_manifest_t;

typedef struct {
    bool     display_ok;
    bool     ui_ok;
    bool     fonts_ok;
    bool     net_init_ok;
    bool     tasks_alive;
    size_t   min_internal_free_bytes; /**< 0 = default threshold (32 KB) */
} orb_ota_self_test_t;

typedef void (*orb_ota_progress_cb_t)(const orb_ota_status_t *status, void *user_ctx);

/* ---- Lifecycle & Version Info ---- */

/** Initialize OTA subsystem and inspect running slot / installed assets header. */
void orb_ota_init(void);

/** Copy current firmware version string (from `git describe`) into `out`. */
void orb_ota_get_version(char *out, size_t out_sz);

/** Snapshot current OTA state, progress, slot, and assets metadata. */
void orb_ota_get_status(orb_ota_status_t *out);

/** Register a progress/state callback (may fire from HTTP/worker thread). */
void orb_ota_set_progress_cb(orb_ota_progress_cb_t cb, void *user_ctx);

/* ---- Manifest URL Configuration (KV persisted) ---- */

/** Read configured manifest.json URL (falls back to ORB_OTA_DEFAULT_MANIFEST_URL). */
void orb_ota_get_manifest_url(char *out, size_t out_sz);

/** Persist manifest.json URL (empty string resets to default). */
bool orb_ota_set_manifest_url(const char *url);

/* ---- Streaming Upload OTA (used by POST /api/ota) ---- */

/**
 * Begin a streaming OTA write session.
 * - For ORB_OTA_TARGET_APP: writes incrementally to inactive OTA slot (firmware)
 *   or verifies header + SHA256 (simulator).
 * - For ORB_OTA_TARGET_ASSETS: stages to /media/.ota_assets.bin (or PSRAM fallback)
 *   for full CRC32 + SHA256 verification before touching the assets Flash partition.
 */
int orb_ota_stream_begin(orb_ota_target_t target,
                         size_t total_size,
                         const char *expected_sha256,
                         const char *expected_version,
                         char *err_buf,
                         size_t err_sz);

/** Feed next chunk of image bytes into active streaming OTA session. */
int orb_ota_stream_write(const uint8_t *data, size_t len, char *err_buf, size_t err_sz);

/**
 * Finalize streaming OTA: verify SHA256, image header/CRC32, and activate boot slot
 * (or mark pending assets apply). On success, `reboot_required` becomes true.
 */
int orb_ota_stream_end(char *out_new_version, size_t ver_sz,
                       char *out_sha256, size_t sha_sz,
                       char *err_buf, size_t err_sz);

/** Abort an in-progress streaming OTA and clean up staging artifacts. */
void orb_ota_stream_abort(void);

/* ---- Online Manifest Check & Background Apply ---- */

/**
 * Fetch and parse manifest.json from `url_override` (or configured URL if NULL/empty).
 * Compares version and assets compatibility against the running device.
 */
int orb_ota_check_manifest(const char *url_override,
                           orb_ota_manifest_t *out,
                           char *err_buf,
                           size_t err_sz);

/** Retrieve the last cached manifest check result (returns false if none yet). */
bool orb_ota_get_last_manifest(orb_ota_manifest_t *out);

/**
 * Start an asynchronous online OTA update using `url_override` (or configured URL).
 * Downloads & verifies optional assets.bin first, then streams orb_badge.bin,
 * updating orb_ota_get_status() and progress callback throughout.
 */
int orb_ota_start_online_update(const char *url_override, char *err_buf, size_t err_sz);

/* ---- Boot Recovery, Rollback Self-Test & Reboot ---- */

/**
 * Called during early boot BEFORE mount_font_assets():
 * If a verified staged assets image (/media/.ota_assets.bin) is pending (or
 * recovering from a power cut during previous assets flash write), verifies its
 * CRC32/SHA256, flashes the 'assets' partition, verifies readback CRC32, and clears
 * the pending flag. Returns true if assets partition was updated/recovered.
 */
bool orb_ota_apply_pending_assets_on_boot(void);

/** Returns true if running firmware is in ESP_OTA_IMG_PENDING_VERIFY state. */
bool orb_ota_is_pending_verify(void);

/**
 * Evaluate boot self-test results when running in PENDING_VERIFY state.
 * - If all checks pass: calls esp_ota_mark_app_valid_cancel_rollback() and returns true.
 * - If any check fails: marks image invalid and triggers rollback reboot (returns false).
 * - If not in PENDING_VERIFY state: no-op, returns true.
 */
bool orb_ota_run_boot_self_test(const orb_ota_self_test_t *checks);

/** Schedule a device reboot after `delay_ms` (firmware: esp_restart; sim: simulated reboot). */
void orb_ota_request_reboot(uint32_t delay_ms);

#ifndef ESP_PLATFORM
/** Simulator test hook: query how many simulated reboots have been triggered. */
uint32_t sim_ota_get_reboot_count(void);
/** Simulator test hook: register callback fired on simulated reboot. */
void sim_ota_set_reboot_cb(void (*cb)(const char *new_version, void *ud), void *ud);
#endif

#ifdef __cplusplus
}
#endif
