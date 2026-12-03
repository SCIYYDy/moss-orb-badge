#pragma once

#include "media/orb_media.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_frame_player.h
 * @brief 512x512 RGB565 ORBM media player with double-buffered multi-frame prefetch.
 */

typedef struct orb_frame_player orb_frame_player_t;

orb_frame_player_t *orb_frame_player_create(void);
void                orb_frame_player_destroy(orb_frame_player_t *p);

/** Load an ORBM file (typically `/media/current.orbm`). Decodes frame 0 and starts prefetch if multi-frame. */
bool orb_frame_player_load_orbm(orb_frame_player_t *p, const char *path);

/** Load a single baseline JPEG from memory (e.g. image-gen preview). */
bool orb_frame_player_load_jpeg_mem(orb_frame_player_t *p, const uint8_t *jpeg_data, size_t jpeg_size);

/** Populate 512x512 buffer from the built-in sunset fallback art when no ORBM exists yet. */
void orb_frame_player_load_fallback(orb_frame_player_t *p);

/** Advance animation clock by `dt_ms` and swap prefetched frame when due. Returns true if frame changed. */
bool orb_frame_player_tick(orb_frame_player_t *p, uint32_t dt_ms);

/** Get current 512x512 RGB565 frame buffer (never NULL once created). */
const uint16_t *orb_frame_player_get_frame(const orb_frame_player_t *p);

/** Access loaded ORBM metadata (mutable so UI can update FX / ribbon strokes and save back). */
orb_media_meta_t *orb_frame_player_meta(orb_frame_player_t *p);

/** True if backed by a loaded ORBM file on `/media`. */
bool orb_frame_player_has_file(const orb_frame_player_t *p);

/** Number of frames in current media (1 for static/fallback). */
uint16_t orb_frame_player_frame_count(const orb_frame_player_t *p);

/** Current displayed frame index. */
uint16_t orb_frame_player_frame_index(const orb_frame_player_t *p);

#ifdef __cplusplus
}
#endif
