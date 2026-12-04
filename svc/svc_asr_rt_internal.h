#pragma once

#include "svc_asr_rt.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file svc_asr_rt_internal.h
 * @brief Internal testable protocol helpers extracted from svc_asr_rt.c.
 *
 * Kept separate from svc_asr_rt.h so public API semantics remain unchanged.
 */

/**
 * Return the exact wire JSON payload sent by svc_asr_rt_stop().
 * Per docs/api-notes.md §2.2, MUST NOT contain `event_id`.
 */
const char *svc_asr_rt_stop_payload(void);

/**
 * Feed a single server JSON text frame directly into the ASR parser/state
 * machine (same handler invoked on ORB_WS_EVT_TEXT).
 */
void svc_asr_rt_handle_text_event(svc_asr_rt_t *asr, const char *json, size_t len);

#ifdef __cplusplus
}
#endif
