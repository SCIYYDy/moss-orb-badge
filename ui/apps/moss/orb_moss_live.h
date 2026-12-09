#pragma once

#include "orb_moss.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_moss_live.h
 * @brief Real MOSS Live cloud backend (`svc_live` + `orb_platform_audio`).
 *
 * Firmware task placement:
 *   - Worker task `"orb_moss_live"`: Core 0, Priority 4, 6144 B stack in PSRAM.
 *   - All UI updates marshaled to LVGL thread via `orb_live_async_call()` (`lv_async_call`).
 */

/** Return the real MOSS Live backend vtable for `orb_moss_set_backend()`. */
const orb_moss_backend_t *orb_moss_live_backend(void);

/** Stop any active session and terminate the worker thread cleanly (simulator exit). */
void orb_moss_live_shutdown(void);

/** Diagnostics / verification snapshot for simulator tests. */
typedef struct {
    orb_moss_state_t ui_state;
    bool             session_active;
    uint32_t         emotion_events;
    uint32_t         chunks_received;
    uint32_t         chunks_acked;
    uint32_t         runs_completed;
    uint32_t         barge_in_stops;
    uint32_t         interrupted_events;
    uint32_t         watchdog_timeouts;
    uint32_t         input_speech_started;
    uint32_t         input_speech_stopped;
    uint32_t         transcript_revised;
    uint32_t         barge_in_rejections;
    uint32_t         local_duck_triggers;
    uint32_t         local_duck_restores_reject;
    uint32_t         local_duck_restores_timeout;
    uint32_t         local_duck_stops;
    uint32_t         speaking_spans;
    uint64_t         uplink_ready_bytes_sent;
    uint64_t         uplink_ready_bytes_dropped;
    uint32_t         uplink_ready_max_gap_ms;
    uint64_t         uplink_speaking_bytes_sent;
    uint64_t         uplink_speaking_bytes_dropped;
    uint32_t         uplink_speaking_max_gap_ms;
    char             last_emotion[24];
    float            last_intensity;
    char             last_user_text[192];
    char             last_bot_text[192];
} orb_moss_live_stats_t;

void orb_moss_live_get_stats(orb_moss_live_stats_t *out);

#ifdef __cplusplus
}
#endif
