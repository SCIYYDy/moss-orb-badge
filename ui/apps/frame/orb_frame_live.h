#pragma once

#include "orb_frame.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_frame_live.h
 * @brief Real Electronic Frame cloud backend (`svc_asr_file` + `svc_imagegen` 512x512).
 *
 * Firmware task placement:
 *   - Worker task `"orb_frame_live"`: Core 0, Priority 4, 8192 B stack in PSRAM.
 *   - All UI pushes marshaled to LVGL thread via `orb_live_async_call()`.
 *   - ORBM v1 atomic save (`/media/incoming.orbm` -> `/media/current.orbm`) executes
 *     on LVGL thread (internal SRAM stack) when user taps "保留挂画".
 */

/** Return the real Electronic Frame backend vtable for `orb_frame_set_backend()`. */
const orb_frame_backend_t *orb_frame_live_backend(void);

/** Gracefully stop any active recording/generation and terminate worker (simulator exit). */
void orb_frame_live_shutdown(void);

/** Diagnostics / verification snapshot for simulator tests. */
typedef struct {
    bool     busy;
    bool     asr_done;
    bool     gen_done;
    bool     has_error;
    uint32_t asr_elapsed_ms;
    uint32_t gen_api_ms;
    uint32_t gen_download_ms;
    uint32_t gen_transcode_ms;
    size_t   gen_png_bytes;
    size_t   gen_jpeg_bytes;
    char     last_asr_text[160];
    char     last_error[128];
} orb_frame_live_stats_t;

void orb_frame_live_get_stats(orb_frame_live_stats_t *out);

/**
 * Format user-facing Chinese error messages for Frame ASR and ImageGen failures.
 * Exposed for direct offline unit testing of error-to-toast mapping.
 */
void orb_frame_live_format_asr_error(int rc, int http_status, bool empty_text,
                                     char *out_buf, size_t out_cap);

void orb_frame_live_format_gen_error(int rc, int api_http_status, int dl_http_status,
                                     int fail_stage, char *out_buf, size_t out_cap);

#ifdef __cplusplus
}
#endif
