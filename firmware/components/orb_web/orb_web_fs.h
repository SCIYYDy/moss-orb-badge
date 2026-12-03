#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Internal filesystem shim for orb_web.
 *
 * TODO(task-c): Replace direct stdio/esp_vfs_fat_info calls with
 * `orb_platform_fs.h` once Task C is merged into p1.
 */

typedef struct {
    bool     valid;
    uint16_t version;
    uint16_t frames;
    uint16_t width;
    uint16_t height;
    uint16_t fps_x100;
    size_t   file_size;
    char    *meta_json; /**< Heap-allocated NUL-terminated JSON string (caller frees) */
} orb_web_orbm_summary_t;

/** Query total and free bytes on the media mount directory. */
bool orb_web_fs_stat_media(const char *media_dir, uint64_t *out_total, uint64_t *out_free);

/** Check whether a regular file exists and optionally return its byte size. */
bool orb_web_fs_file_info(const char *path, size_t *out_size);

/** Read ORBM header and optional metadata JSON from an existing file. */
bool orb_web_fs_read_orbm_summary(const char *path, orb_web_orbm_summary_t *out);

/** Free resources allocated inside orb_web_orbm_summary_t. */
void orb_web_fs_free_summary(orb_web_orbm_summary_t *s);

/**
 * Validate ORBM header, frame table offsets/sizes, and CRC32 on `path`.
 * `computed_crc_prefix` is the IEEE CRC32 computed over [0 .. total_size - 4) during streaming.
 */
bool orb_web_fs_validate_orbm(const char *path, size_t total_size,
                              uint32_t computed_crc_prefix, uint32_t expected_crc,
                              orb_web_orbm_summary_t *out_summary,
                              char *err_buf, size_t err_buf_sz);

/**
 * Replace `dst_path` with `src_path`.
 * Handles FatFs f_rename EEXIST by removing `dst_path` only after `src_path` is verified.
 */
bool orb_web_fs_atomic_replace(const char *src_path, const char *dst_path);

#ifdef __cplusplus
}
#endif
