#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_frame_jpeg.h
 * @brief Memory-based baseline JPEG decoder outputting 512x512 RGB565 (PSRAM friendly).
 */

/** Allocate a large buffer preferring PSRAM on ESP32-S3, regular malloc on host. */
void *orb_frame_psram_malloc(size_t size);
void *orb_frame_psram_calloc(size_t count, size_t size);
void  orb_frame_psram_free(void *ptr);

/**
 * Decode a baseline JPEG in memory into a 512x512 RGB565 buffer (`dst_512`).
 * - Fast 1:1 direct decode when input is already 512x512.
 * - Automatic center-crop + smooth resize to 512x512 for other dimensions
 *   (e.g. 466x466 sample JPEGs in docs/probe-logs/imagegen/).
 */
bool orb_frame_jpeg_decode_512(const uint8_t *jpeg_data, size_t jpeg_size, uint16_t *dst_512);

#ifdef __cplusplus
}
#endif
