#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_moss_subtitle.h
 * @brief Display-layer UTF-8 grapheme sanitizer for MOSS subtitles.
 *
 * Strips unsupported emoji grapheme clusters (including ZWJ chains, Fitzpatrick
 * skin-tone modifiers, variation selectors, regional-indicator flag pairs,
 * tag sequences, and keycap combiners) while mapping common semantic symbols
 * to glyphs guaranteed to exist in orb_font_ui_{20,26,36}.bin.
 *
 * Strictly display-only: emotion rules in orb_moss_emotion_rules.c continue
 * evaluating the raw, unmodified transcript text.
 */

/**
 * Sanitize UTF-8 subtitle `src` into NUL-terminated `dst` (capacity `dst_cap`).
 * Returns byte length written (excluding NUL). Pure-emoji inputs yield "".
 */
size_t orb_moss_sanitize_subtitle(const char *src, char *dst, size_t dst_cap);

#ifdef __cplusplus
}
#endif
