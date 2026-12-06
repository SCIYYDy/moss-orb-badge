#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_notes_policy.h
 * @brief Retention and pre-write space-reclaim policy for `/media/notes/`.
 *
 * Policy:
 *   - Keep at most ORB_NOTES_MAX_COUNT (20) most recent Markdown notes AND
 *     at most ORB_NOTES_MAX_TOTAL_BYTES (1 MiB), whichever limit is hit first.
 *   - Evict oldest files first (sorted by mtime ascending, filename ascending).
 *   - Never delete meeting notes BEFORE a new Electronic Frame ORBM or staged
 *     OTA assets file has been written, fsync'd, and atomically committed. If
 *     `/media` free space cannot hold the new file without deleting notes
 *     first, fail immediately with HTTP 507 / ORB_OTA_ERR_SPACE; trim oldest
 *     notes ONLY after commit succeeds to restore post-commit reserve margin.
 *
 * Implementation lives in `ui/apps/meeting/orb_meeting_live.c`.
 */

#define ORB_NOTES_DIR_PATH        "/media/notes"
#define ORB_NOTES_MAX_COUNT       20u
#define ORB_NOTES_MAX_TOTAL_BYTES (1024u * 1024u) /* 1 MiB */

typedef struct {
    size_t file_count;
    size_t total_bytes;
    size_t removed_count;
    size_t removed_bytes;
} orb_notes_prune_stats_t;

/**
 * Enforce retention limits on `/media/notes/` (`.md` files):
 * Keeps at most `max_count` files and at most `max_total_bytes` total bytes
 * (whichever is reached first), deleting oldest files first.
 * Must be called from a task with internal SRAM stack on ESP32-S3 (touches FATFS).
 */
bool orb_meeting_notes_enforce_limits(size_t max_count,
                                      size_t max_total_bytes,
                                      orb_notes_prune_stats_t *out_stats);

/** Enforce default limits (20 files / 1 MiB). */
bool orb_meeting_notes_enforce_default_retention(orb_notes_prune_stats_t *out_stats);

/**
 * Reclaim at least `bytes_needed` bytes by deleting oldest notes in `/media/notes/` (`.md` files).
 * Returns actual bytes reclaimed (sum of deleted file sizes).
 * Intended to be called before Frame ORBM upload/write when `/media` free space is low.
 */
size_t orb_meeting_notes_reclaim_bytes(size_t bytes_needed, size_t *out_deleted_count);

/**
 * Compute current count and total byte size of `.md` notes under `/media/notes/`
 * without deleting any files. Returns false if `/media` is unavailable.
 */
bool orb_meeting_notes_total_bytes(size_t *out_count, size_t *out_total_bytes);

/**
 * Factory-reset cleanup API for Meeting Notes:
 *   - Removes all `.md` files under `/media/notes/` and verifies none remain.
 *   - Erases Meeting last-summary KV keys (`mtg_last_*`) and verifies absence.
 * Returns true iff `/media` is accessible and all notes and KV keys are cleared.
 */
bool orb_meeting_notes_wipe_all(void);

/**
 * Engage factory-reset persistence write barrier for Meeting Notes:
 *   - Latches write barrier so no meeting note can be written to `/media/notes/`
 *     or pushed to summary KV.
 *   - Increments independent invalidation epoch so any in-flight LLM summary or
 *     already-queued LVGL completion message from prior sessions is rejected.
 *   - Requests immediate abort (not summarize) on any active meeting worker.
 * Returns the new invalidation epoch.
 */
uint32_t orb_meeting_persist_barrier_begin(void);

/**
 * Release the persistence write barrier (e.g. if factory reset fails or between
 * simulator tests). The incremented invalidation epoch remains bumped so stale
 * pre-barrier completion messages stay rejected.
 */
void orb_meeting_persist_barrier_end(void);

/** Query whether the meeting persistence write barrier is currently engaged. */
bool orb_meeting_persist_barrier_active(void);

/** Query current meeting persistence invalidation epoch. */
uint32_t orb_meeting_persist_epoch(void);

#ifndef ESP_PLATFORM
/** Simulator-only helper (implemented in sim/src/sim_fs.c) to map `/media/...` to host path. */
bool orb_platform_fs_sim_resolve_path(const char *vpath, char *out, size_t out_cap);

/**
 * Simulator regression test helper: runs the exact LVGL completion handler path
 * (`MTG_UI_SAVE_AND_SUMMARY`) with a caller-supplied `persist_epoch`.
 * Returns true if persisted, false if rejected by the write barrier or epoch check.
 */
bool orb_meeting_live_test_dispatch_summary(uint32_t persist_epoch,
                                            const char *note_id,
                                            const char *title,
                                            const char *md_data,
                                            size_t md_len);
#endif

#ifdef __cplusplus
}
#endif
