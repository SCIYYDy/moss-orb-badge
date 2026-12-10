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

/** Returns true if URL targets the poc05 playground realtime endpoint. */
bool svc_live_url_is_poc05(const char *url);

/**
 * Infer downlink PCM16 sample rate (48000 / 24000 / 16000 Hz) from frame
 * byte length, channel count, and response.audio.context duration_ms.
 * Returns 0 if duration_ms is missing or rate does not match a known rate.
 */
uint32_t svc_live_infer_sample_rate(size_t pcm_bytes, uint16_t channels, uint32_t duration_ms);

/** Stateful 21-tap symmetric Q15 low-pass FIR + 3:1 decimator (48 kHz -> 16 kHz). */
#define SVC_LIVE_DECIM3_TAPS     21U
#define SVC_LIVE_DECIM3_HIST_LEN (SVC_LIVE_DECIM3_TAPS - 1U)

typedef struct {
    int16_t hist[SVC_LIVE_DECIM3_HIST_LEN];
    uint8_t phase;
} svc_live_decim3_t;

void svc_live_decim3_reset(svc_live_decim3_t *st);

/**
 * Downsample mono s16le 48 kHz PCM to 16 kHz (3:1) while preserving FIR history
 * and decimation phase across arbitrary chunk boundaries (including non-multiples of 3).
 * Returns the number of 16 kHz output samples written to `out_samples`.
 */
size_t svc_live_decim3_process(svc_live_decim3_t *st,
                               const int16_t *in_samples,
                               size_t in_count,
                               int16_t *out_samples,
                               size_t out_cap);

#ifdef __cplusplus
}
#endif
