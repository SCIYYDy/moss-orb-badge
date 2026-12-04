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
 *   - Before writing Electronic Frame media (`/media/incoming.orbm`), if free
 *     space on `/media` is insufficient, evict oldest meeting notes first to
 *     reclaim space before failing with ENOSPC / HTTP 413.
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

#ifndef ESP_PLATFORM
/** Simulator-only helper (implemented in sim/src/sim_fs.c) to map `/media/...` to host path. */
bool orb_platform_fs_sim_resolve_path(const char *vpath, char *out, size_t out_cap);
#endif

#ifdef __cplusplus
}
#endif
