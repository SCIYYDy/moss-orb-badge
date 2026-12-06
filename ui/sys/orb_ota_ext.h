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

/**
 * Return true iff an OTA transaction is fully committed and ready for reboot
 * (state == ORB_OTA_STATE_READY_REBOOT, reboot_required == true, no active
 * stream or online download worker).
 */
bool orb_ota_can_reboot(void);

/**
 * Validate a custom OTA manifest/download URL against protocol & syntax policy:
 *   - Firmware: strictly https://, non-empty host, no control/whitespace chars, < 240 chars.
 *   - Simulator: https:// or loopback http:// (127.0.0.1 / localhost / [::1]) for offline tests.
 */
bool orb_ota_is_url_allowed(const char *url);

/**
 * Factory-reset all OTA-owned persistent state:
 *   - Aborts any active stream
 *   - Removes staged & backup assets files under /media/
 *   - Erases all OTA KV keys (custom manifest URL, pending transaction metadata)
 *   - Clears cached manifest and resets runtime OTA status to IDLE
 * Returns true iff all OTA keys and staging files are verified absent.
 */
bool orb_ota_factory_reset(void);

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
 * Simulate a cold boot cycle:
 *   - Mirrors ESP-IDF bootloader rollback: if current running slot is still
 *     PENDING_VERIFY when reset occurs, bootloader marks it ABORTED and boots
 *     the previous slot.
 *   - Otherwise, if a new boot slot was committed, boots into that slot in
 *     PENDING_VERIFY state.
 *   - Runs orb_ota_apply_pending_assets_on_boot() and refreshes orb_ota_init() state.
 */
void sim_ota_test_simulate_boot(void);

/** Direct access to simulated FS quota/availability for Blocker 4 & pre-reclaim tests. */
void sim_fs_set_available(bool available);
void sim_fs_set_quota(uint64_t total_bytes); /* 0 = default 6.5 MiB */
bool sim_fs_get_space(uint64_t *out_total, uint64_t *out_free);
#endif

#ifdef __cplusplus
}
#endif
