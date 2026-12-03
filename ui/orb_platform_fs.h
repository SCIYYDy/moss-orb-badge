#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_platform_fs.h
 * @brief Platform filesystem abstraction for `/media` storage (ORBM files).
 *
 * Firmware (`firmware/components/orb_hal/orb_hal_fs.c`):
 *   Mounts the `media` FAT partition at `/media` with ESP-IDF wear levelling.
 * Simulator (`sim/src/sim_fs.c`):
 *   Maps `/media/...` paths to `sim/data/media/...` on the host filesystem.
 */

#define ORB_MEDIA_MOUNT_POINT    "/media"
#define ORB_MEDIA_CURRENT_PATH   "/media/current.orbm"
#define ORB_MEDIA_INCOMING_PATH  "/media/incoming.orbm"

typedef struct orb_fs_file orb_fs_file_t;

typedef enum {
    ORB_FS_SEEK_SET = 0,
    ORB_FS_SEEK_CUR = 1,
    ORB_FS_SEEK_END = 2,
} orb_fs_seek_t;

/** Validator callback invoked on `incoming_path` before atomic rename. */
typedef bool (*orb_fs_validate_fn)(const char *path, void *ctx);

/** Mount / initialize media filesystem (idempotent; also auto-invoked lazily). */
bool orb_platform_fs_init(void);

/** Return true if the media filesystem is mounted and writable. */
bool orb_platform_fs_is_ready(void);

/** Open a file under `/media/...` with standard fopen-style modes ("rb", "wb", "r+b"). */
orb_fs_file_t *orb_platform_fs_open(const char *path, const char *mode);

/** Read up to `len` bytes. Returns number of bytes read. */
size_t orb_platform_fs_read(orb_fs_file_t *f, void *buf, size_t len);

/** Write `len` bytes. Returns number of bytes written. */
size_t orb_platform_fs_write(orb_fs_file_t *f, const void *buf, size_t len);

/** Seek within an open file. */
bool orb_platform_fs_seek(orb_fs_file_t *f, int64_t offset, orb_fs_seek_t whence);

/** Return current byte offset, or -1 on error. */
int64_t orb_platform_fs_tell(orb_fs_file_t *f);

/** Flush buffered writes and sync to underlying storage. */
bool orb_platform_fs_flush(orb_fs_file_t *f);

/** Flush, sync (if writable), and close file handle. */
bool orb_platform_fs_close(orb_fs_file_t *f);

/** Check whether a file exists. */
bool orb_platform_fs_exists(const char *path);

/** Query file size in bytes. */
bool orb_platform_fs_size(const char *path, size_t *out_size);

/** Remove a file. Returns true if removed or already absent. */
bool orb_platform_fs_remove(const char *path);

/** Rename/move `old_path` to `new_path`, replacing `new_path` if present. */
bool orb_platform_fs_rename(const char *old_path, const char *new_path);

/**
 * Atomic replace helper:
 *   1. If `validator != NULL`, calls `validator(incoming_path, ctx)`.
 *      On failure, removes `incoming_path` and leaves `target_path` untouched.
 *   2. Replaces `target_path` with `incoming_path` safely (power-loss-safe
 *      backup swap on FATFS, atomic rename on POSIX).
 */
bool orb_platform_fs_atomic_replace(const char *incoming_path,
                                    const char *target_path,
                                    orb_fs_validate_fn validator,
                                    void *ctx);

/** Write a complete buffer to `incoming_path`, validate, and atomically replace `target_path`. */
bool orb_platform_fs_write_atomic(const char *incoming_path,
                                  const char *target_path,
                                  const void *data,
                                  size_t len,
                                  orb_fs_validate_fn validator,
                                  void *ctx);

#ifndef ESP_PLATFORM
/** Simulator/test helper: override host directory mapped to `/media`. */
void orb_platform_fs_sim_set_root(const char *host_dir);
#endif

#ifdef __cplusplus
}
#endif
