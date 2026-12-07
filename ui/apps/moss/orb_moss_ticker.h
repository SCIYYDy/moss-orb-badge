#pragma once

#include "lvgl.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_moss_ticker.h
 * @brief Single-line horizontal follow-scroll subtitle widget for MOSS.
 *
 * Shared by both the user ASR line (y=326, w=316) and MOSS output line (y=360, w=276):
 *  - Short text (width <= viewport): centered, no left fade.
 *  - Overflowing text (width > viewport): left-aligned viewport smoothly panned so the
 *    active tail stays near 85% of line width, with a 24 px per-pixel left-edge fade
 *    mask and clean right-edge clipping (no ellipsis).
 *  - Eased horizontal tracking (~150-250 ms catch-up); invalidates strictly its own
 *    single-line bounding box and only when visible text, integer X offset, or opacity
 *    actually changes.
 *  - Supports progressive character reveal (`set_visible_chars`) for speech-locked bot
 *    subtitles as well as full-snapshot tail tracking (`SIZE_MAX`) for user ASR.
 */

#define ORB_MOSS_TICKER_TEXT_CAP  512U
#define ORB_MOSS_TICKER_HEIGHT_PX 26
#define ORB_MOSS_TICKER_FADE_PX   24

typedef struct orb_moss_ticker orb_moss_ticker_t;

/** Create a single-line ticker positioned centered horizontally at `y` with width `width`. */
orb_moss_ticker_t *orb_moss_ticker_create(lv_obj_t *parent, int32_t y,
                                          int32_t width, uint32_t color_hex);

/** Destroy ticker and release its state (safe if LVGL parent is already being torn down). */
void orb_moss_ticker_destroy(orb_moss_ticker_t *t);

/**
 * Set the full sanitized UTF-8 text snapshot.
 * If text is revised shorter or changed in place, re-measures and eases smoothly to the
 * new tail without flicker.
 */
void orb_moss_ticker_set_text(orb_moss_ticker_t *t, const char *utf8_text);

/**
 * Set maximum number of UTF-8 codepoints to display (`SIZE_MAX` = show full text).
 * Used by MOSS output line to reveal only spoken characters.
 */
void orb_moss_ticker_set_visible_chars(orb_moss_ticker_t *t, size_t max_chars);

/** Clear text and reset scroll offset. */
void orb_moss_ticker_clear(orb_moss_ticker_t *t);

/** Set overall text opacity [0..255] (drives existing fade-in/out and dim-by-other logic). */
void orb_moss_ticker_set_opa(orb_moss_ticker_t *t, uint8_t opa);

/** Show or hide the ticker object (e.g., sleep / dizzy overlay). */
void orb_moss_ticker_set_hidden(orb_moss_ticker_t *t, bool hidden);

/** Advance smooth horizontal scroll easing by `dt_ms` (invalidates only if moved). */
void orb_moss_ticker_tick(orb_moss_ticker_t *t, uint32_t dt_ms);

/** Query current total UTF-8 character count of stored full text. */
size_t orb_moss_ticker_get_char_count(const orb_moss_ticker_t *t);

/** Query currently visible UTF-8 character count. */
size_t orb_moss_ticker_get_visible_chars(const orb_moss_ticker_t *t);

/** Query whether any visible text is currently non-empty. */
bool orb_moss_ticker_has_visible_text(const orb_moss_ticker_t *t);

/** Query current integer horizontal draw offset (px; >0 centered, <0 scrolled left). */
int32_t orb_moss_ticker_get_drawn_x(const orb_moss_ticker_t *t);

/** Query current left-edge fade mask opacity [0..255]. */
uint8_t orb_moss_ticker_get_fade_opa(const orb_moss_ticker_t *t);

/** Query current overall ticker opacity [0..255]. */
uint8_t orb_moss_ticker_get_opa(const orb_moss_ticker_t *t);

/** Query current NUL-terminated visible UTF-8 text (empty string if none). */
const char *orb_moss_ticker_get_visible_text(const orb_moss_ticker_t *t);

#ifdef __cplusplus
}
#endif
