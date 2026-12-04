#pragma once

#include "svc_live.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file svc_live_internal.h
 * @brief Internal testable parsing helpers extracted from svc_live.c.
 *
 * Kept separate from svc_live.h so public API semantics remain unchanged.
 */

/**
 * Parse a `set_emotion` tool `arguments` JSON string (e.g.
 * `{"emotion":"happy","intensity":0.7}`) into enum, string label, and
 * clamped intensity in [0.0, 1.0]. Falls back to ("neutral", 0.5) on
 * missing/malformed fields.
 */
void svc_live_parse_emotion_args(const char *args_json,
                                 svc_live_emotion_t *out_emo,
                                 char *out_emo_str,
                                 size_t out_emo_str_cap,
                                 float *out_intensity);

#ifdef __cplusplus
}
#endif
