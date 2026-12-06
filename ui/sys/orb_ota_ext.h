#pragma once

#include "orb_platform_ota.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_ota_ext.h
 * @brief Extended OTA transaction, ORBA format/resource version separation,
 *        URL policy, factory reset, and simulator fault-injection APIs.
 */

/** Container format version stored in ORBA header offset 4 (must match orb_fonts.c). */
#define ORB_ORBA_FORMAT_VERSION        1u

/** Optional CRC32-protected metadata entry inside ORBA v1 pack carrying resource_version. */
#define ORB_ORBA_META_ENTRY_NAME       "orb_assets_meta.json"

/** Persistent backup of previous assets partition for rollback recovery. */
#define ORB_OTA_ASSETS_BACKUP_PATH     "/media/.ota_assets_bak.bin"

/** Maximum HTTP redirects followed by OTA manifest/package downloads. */
#define ORB_OTA_MAX_REDIRECTS          5u

/** Max length for user-configured manifest URLs stored in NVS/UI. */
#define ORB_OTA_CONFIG_URL_MAX         240u

/** Max length for server-issued HTTP 3xx redirect Location URLs (e.g. GitHub/S3 signed URLs). */
#define ORB_OTA_REDIRECT_URL_MAX       2048u

/**
 * OTA transaction protocol version supported by this running firmware:
 *   - v1 (legacy / pre-rollback-backup): app-only OTA allowed; combined app+assets forbidden.
 *   - v2 (current): atomic slot-bound combined OTA with backup & readback-verified APPLYING.
 */
#define ORB_OTA_TXN_PROTOCOL_VERSION       2u
#define ORB_OTA_COMBO_MIN_PROTOCOL_VERSION 2u

/** Opaque exclusive OTA transaction handle (0 = invalid). */
typedef uint32_t orb_ota_txn_handle_t;
#define ORB_OTA_TXN_HANDLE_INVALID     0u

/** Unified OTA exclusive ownership state. */
typedef enum {
    ORB_OTA_OWNER_NONE         = 0,
    ORB_OTA_OWNER_MANUAL       = 1,
    ORB_OTA_OWNER_ONLINE       = 2,
    ORB_OTA_OWNER_READY_REBOOT = 3,
    ORB_OTA_OWNER_REBOOTING    = 4,
    ORB_OTA_OWNER_RESETTING    = 5,
} orb_ota_owner_t;

/** Return the OTA transaction protocol version supported by the running firmware (2). */
uint32_t orb_ota_get_txn_protocol_version(void);

/** Return current OTA transaction owner kind. */
orb_ota_owner_t orb_ota_get_owner(void);

/**
 * Handle-scoped manual streaming OTA APIs (acquire unified exclusive ownership
 * on begin, validate handle on write/end/abort, transition to READY_REBOOT on commit).
 */
int orb_ota_stream_begin_ex(orb_ota_target_t target,
                            size_t total_size,
                            const char *expected_sha256,
                            const char *expected_version,
                            orb_ota_txn_handle_t *out_handle,
                            char *err_buf,
                            size_t err_sz);

int orb_ota_stream_write_ex(orb_ota_txn_handle_t handle,
                            const uint8_t *data,
                            size_t len,
                            char *err_buf,
                            size_t err_sz);

int orb_ota_stream_end_ex(orb_ota_txn_handle_t handle,
                          char *out_new_version,
                          size_t ver_sz,
                          char *out_sha256,
                          size_t sha_sz,
                          char *err_buf,
                          size_t err_sz);

void orb_ota_stream_abort_ex(orb_ota_txn_handle_t handle);

/**
 * Return true iff an OTA transaction is fully committed and ready for reboot
 * (owner == READY_REBOOT, state == ORB_OTA_STATE_READY_REBOOT, reboot_required == true,
 * no active stream or online worker, not already rebooting).
 */
bool orb_ota_can_reboot(void);

/**
 * Atomically check READY_REBOOT ownership, persist any pending OTA transaction
 * record to NVS, activate the candidate boot partition (esp_ota_set_boot_partition
 * is deferred until this explicit reboot confirmation), transition owner to
 * REBOOTING, and schedule device reboot after `delay_ms`.
 * Returns false (leaving otadata untouched and not rebooting) if not ready or
 * if NVS/otadata commit fails.
 */
bool orb_ota_commit_reboot(uint32_t delay_ms);

/**
 * Explicitly and safely cancel a READY_REBOOT OTA transaction:
 *   - Because boot-slot switching is deferred to `orb_ota_commit_reboot()`, normal
 *     cancellation leaves the running VALID otadata entry completely untouched.
 *   - Defensively, if boot partition was somehow already switched away from the
 *     running slot, reverts to running slot, marks running slot VALID (not NEW),
 *     and invalidates the cancelled slot's otadata sector; if that revert fails,
 *     aborts immediately WITHOUT clearing NVS txn or staged files.
 * Returns false if reboot already started or cancellation/revert fails.
 */
bool orb_ota_cancel_pending(void);

/**
 * Stop/cancel any active OTA worker or manual stream and wait up to `timeout_ms`
 * for the worker thread to exit before factory reset wipes persistent storage.
 * Returns true once no OTA worker/stream is active.
 */
bool orb_ota_quiesce_for_reset(uint32_t timeout_ms);

/**
 * Validate a user-configured OTA manifest/download URL (< ORB_OTA_CONFIG_URL_MAX):
 *   - Firmware: strictly https://, non-empty host, no control/whitespace chars.
 *   - Simulator: https:// or loopback http:// (127.0.0.1 / localhost / [::1]) for offline tests.
 */
bool orb_ota_is_url_allowed(const char *url);

/**
 * Validate a server-issued HTTP 3xx redirect target URL (< ORB_OTA_REDIRECT_URL_MAX):
 * enforces the same per-hop HTTPS / syntax policy with a signed-URL-safe length cap (2 KiB).
 */
bool orb_ota_is_redirect_url_allowed(const char *url);

/**
 * Factory-reset all OTA-owned persistent state under unified ownership coordination:
 *   - Cancels & waits for any active online worker; aborts active manual stream;
 *     reverts any READY_REBOOT boot partition switch back to running slot
 *   - Removes staged & backup assets files under /media/
 *   - Erases all OTA KV keys (custom manifest URL, atomic txn blob & legacy keys)
 *     verifying ORB_KV_NOT_FOUND (treating KV I/O errors as failure)
 *   - Clears cached manifest and resets runtime OTA status to IDLE
 * Returns true iff all OTA keys and staging files are verified absent.
 */
bool orb_ota_factory_reset(void);

/* ---- Non-destructive /media mount policy (implemented in orb_hal_fs.c & sim_fs.c) ---- */

/**
 * Mount `/media` with explicit format policy:
 *   - Always attempts non-destructive mount (`format_if_mount_failed = false`) first.
 *   - Only formats if `allow_format == true` (permitted solely when NVS confirms
 *     no active OTA transaction and no NVS I/O error, protecting recovery backups).
 */
bool orb_platform_fs_init_with_policy(bool allow_format);

/**
 * Returns true if NVS initialization on this boot had to erase the NVS partition
 * (`ESP_ERR_NVS_NO_FREE_PAGES` / `ESP_ERR_NVS_NEW_VERSION_FOUND`), losing any
 * prior `ota_txn` record. Boot recovery uses this to stay on the conservative
 * path (`allow_format=false`, no destructive assets flash, fail `PENDING_VERIFY`
 * self-test to trigger rollback).
 * Implemented in `orb_hal_platform.c` (firmware) and `sim_platform.c` (simulator).
 */
bool orb_platform_nvs_was_erased_on_boot(void);

/* ---- Factory-Reset Web/System Write-Freeze & Generation Epoch Coordinator ---- */

/**
 * Engage factory-reset mutation freeze and monotonically bump the reset epoch.
 * All Web/OTA mutating entrypoints reject new requests while frozen, and any
 * already-validated in-flight request (e.g. /api/setup/key awaiting /v1/models)
 * fails its commit epoch check before mutating NVS or /media.
 */
uint32_t orb_reset_barrier_begin(void);

/**
 * Release the freeze flag (e.g. if factory reset fails so user may retry, or
 * between simulator tests). The bumped epoch is never decremented.
 */
void orb_reset_barrier_end(void);

/** Return true if factory-reset mutation freeze is currently engaged. */
bool orb_reset_barrier_active(void);

/** Return current monotonic factory-reset generation epoch. */
uint32_t orb_reset_barrier_epoch(void);

/**
 * Enter a tracked mutating commit critical section iff freeze is NOT active and
 * current epoch == `expected_epoch`. Must be paired with `orb_reset_writer_leave()`.
 */
bool orb_reset_writer_try_enter(uint32_t expected_epoch);
void orb_reset_writer_leave(void);

/** Wait up to `timeout_ms` for all active tracked writers to exit commit sections. */
bool orb_reset_barrier_wait_quiesce(uint32_t timeout_ms);

#ifndef ESP_PLATFORM
/**
 * Simulator fault-injection points for OTA power-loss & rollback regression tests.
 */
typedef enum {
    SIM_OTA_FAULT_NONE = 0,
    /** Cut power during combined OTA AFTER assets staged, BEFORE app completes. */
    SIM_OTA_FAULT_POWER_CUT_AFTER_ASSETS_STAGE,
    /** Cut power AFTER transaction COMMITTED written to KV, BEFORE slot switch. */
    SIM_OTA_FAULT_POWER_CUT_BEFORE_SLOT_SWITCH,
    /** Cut power MID-WRITE while flashing assets partition on boot. */
    SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_FLASH,
    /** Cut power MID-WRITE while restoring old assets backup on rolled-back boot (one-shot). */
    SIM_OTA_FAULT_POWER_CUT_DURING_ASSETS_RESTORE,
} sim_ota_fault_t;

/** Simulator KV fault-injection modes (implemented in sim/src/sim_platform.c). */
typedef enum {
    SIM_KV_FAULT_NONE      = 0,
    SIM_KV_FAULT_READ_IO   = 1,
    SIM_KV_FAULT_WRITE_IO  = 2,
    SIM_KV_FAULT_COMMIT_IO = 3,
} sim_kv_fault_t;

/** Inject KV read/write/commit I/O errors in simulator (`fail_ops < 0` = persistent). */
void sim_kv_test_set_fault(sim_kv_fault_t fault, const char *key_filter,
                           int skip_ops, int fail_ops);

/** Override simulated running firmware OTA transaction protocol version (0 = default 2). */
void sim_ota_test_set_txn_protocol_version(uint32_t proto_ver);

/** Reset simulated OTA slots, installed assets partition, KV transaction, and counters. */
void sim_ota_test_reset(const char *initial_version,
                        const uint8_t *initial_assets_orba,
                        size_t initial_assets_len);

/** Arm a one-shot fault injection point (automatically clears once triggered). */
void sim_ota_test_set_fault(sim_ota_fault_t fault);

/** Copy the simulated installed assets partition bytes into out_buf; returns byte length. */
size_t sim_ota_test_read_assets_partition(uint8_t *out_buf, size_t cap);

/** Inspect simulated assets partition integrity, format version, resource version, and CRC32. */
bool sim_ota_test_inspect_assets_partition(uint32_t *out_format_ver,
                                           uint32_t *out_res_ver,
                                           uint32_t *out_crc32);

/**
 * Simulated ESP-IDF v5.5.5 otadata sector states (matches esp_ota_img_states_t).
 */
typedef enum {
    SIM_OTA_IMG_NEW            = 0x0u,
    SIM_OTA_IMG_PENDING_VERIFY = 0x1u,
    SIM_OTA_IMG_VALID          = 0x2u,
    SIM_OTA_IMG_INVALID        = 0x3u,
    SIM_OTA_IMG_ABORTED        = 0x4u,
    SIM_OTA_IMG_UNDEFINED      = 0xFFFFFFFFu,
} sim_ota_img_state_t;

typedef struct {
    uint32_t ota_seq;   /* 0xFFFFFFFF = erased/empty */
    uint32_t ota_state; /* sim_ota_img_state_t */
    bool     crc_valid;
} sim_ota_otadata_entry_t;

/**
 * Simulate a cold boot cycle using authentic ESP-IDF v5.5.5 two-sector otadata rules
 * (bootloader_utility.c:398-470 & bootloader_common_loader.c:74-171):
 *   - Any otadata sector in PENDING_VERIFY is marked ABORTED before slot selection.
 *   - Selects the valid sector with highest ota_seq; if in NEW, transitions to PENDING_VERIFY.
 *   - Runs orb_ota_apply_pending_assets_on_boot() and refreshes orb_ota_init() state.
 */
void sim_ota_test_simulate_boot(void);

/** Commit READY_REBOOT txn + otadata switch WITHOUT rebooting yet (for boot-fault tests). */
bool sim_ota_test_commit_without_reboot(void);

/** Force early otadata boot switch while remaining in READY_REBOOT (for defensive revert tests). */
bool sim_ota_test_force_early_boot_switch(void);

/** Inject otadata flash write/erase failures in simulator. */
void sim_ota_test_set_otadata_write_fail(bool fail);

/**
 * Simulator-only: inject old-assets partition inspection failures (Flash read I/O / OOM ->
 * ASSETS_INSPECT_ERR_CHECK). `fail_count`: 0 = off, >0 = fail next N calls, -1 = persistent.
 */
void sim_ota_test_set_assets_inspect_fault(int fail_count);

/** Simulator-only: corrupt installed assets partition bytes in-place (simulates confirmed INVALID). */
void sim_ota_test_corrupt_assets_partition(void);

/** Simulator-only: simulate NVS full-erase during boot initialization (wipes KV + sets boot flag). */
void sim_kv_test_set_nvs_erased_on_boot(bool erased);

/** Inspect both simulated otadata sectors and the boot slot Bootloader would select. */
void sim_ota_test_get_otadata(sim_ota_otadata_entry_t out_two[2], int *out_boot_slot);

/** Direct access to simulated FS quota/availability & mount-policy inspection for tests. */
void sim_fs_set_available(bool available);
void sim_fs_set_quota(uint64_t total_bytes); /* 0 = default 6.5 MiB */
bool sim_fs_get_space(uint64_t *out_total, uint64_t *out_free);
bool sim_fs_get_last_allow_format(void);
void sim_fs_set_write_fail(bool fail);

typedef enum {
    SIM_FS_FAULT_NONE = 0,
    SIM_FS_FAULT_OPEN,        /* orb_platform_fs_open() in write mode returns NULL (EIO) */
    SIM_FS_FAULT_SHORT_WRITE, /* orb_platform_fs_write() writes partial bytes & sets EIO */
    SIM_FS_FAULT_CLOSE_FSYNC, /* orb_platform_fs_close() on writable file returns false (EIO) */
    SIM_FS_FAULT_RENAME,      /* orb_platform_fs_rename() returns false (EIO) */
} sim_fs_fault_op_t;

/**
 * Inject targeted filesystem operation failure in simulator.
 *   - `vpath_substr`: virtual path substring filter (NULL = any path).
 *   - `skip_hits`: matching calls to allow before failing (0 = fail immediately).
 *   - `fail_count`: how many matching calls fail (-1 = persistent, 0 = disabled).
 */
void sim_fs_set_op_fault(sim_fs_fault_op_t op, const char *vpath_substr,
                         int skip_hits, int fail_count);
void sim_web_test_set_preverify_cap(size_t max_bytes); /* 0 = default 3 MiB */
#endif

#ifdef __cplusplus
}
#endif
