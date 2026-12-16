#pragma once

#include "orb_meeting.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_meeting_live.h
 * @brief Real Meeting Notes cloud backend (`svc_asr_rt` + `svc_llm` Nex-N2.6 + `/media/notes/<id>.md`).
 *
 * Firmware task placement:
 *   - Worker task `"orb_meeting_live"`: Core 0, Priority 4, 8192 B stack in PSRAM.
 *   - All UI pushes and the final `/media/notes/<id>.md` FATFS write are marshaled
 *     to the LVGL thread (internal SRAM stack) via `orb_live_async_call()`.
 */

/** Return the real Meeting Notes backend vtable for `orb_meeting_set_backend()`. */
const orb_meeting_backend_t *orb_meeting_live_backend(void);

/**
 * Configure the board HTTP base URL used to construct meeting note QR URLs,
 * e.g. `"http://192.168.1.42"` or `"http://127.0.0.1:8787"`.
 * Resulting note URL is `<base_url>/notes/<note_id>`.
 */
void orb_meeting_live_set_base_url(const char *base_url);

/** Abort any active recording/reconnecting session without stopping the worker thread. */
void orb_meeting_live_abort(void);

/** Gracefully stop any active session and terminate the worker thread (simulator exit). */
void orb_meeting_live_shutdown(void);

/** Diagnostics / verification snapshot for simulator tests. */
typedef struct {
    orb_meeting_state_t ui_state;
    uint32_t            partial_events;
    uint32_t            done_segments;
    uint32_t            speaker_updates;
    uint32_t            llm_elapsed_ms;
    uint32_t            llm_ttft_content_ms;
    size_t              md_bytes;
    uint32_t            dropped_audio_frames;
    uint32_t            dropped_audio_bytes;
    uint32_t            dropped_audio_ms;
    uint32_t            drop_gap_count;
    char                last_note_id[64];
    char                last_note_path[128];
    char                last_note_url[192];
    char                last_title[128];
    char                speakers[128];
} orb_meeting_live_stats_t;

void orb_meeting_live_get_stats(orb_meeting_live_stats_t *out);

#ifdef __cplusplus
}
#endif
