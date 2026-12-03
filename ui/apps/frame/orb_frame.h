#pragma once

#include "media/orb_media.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_frame.h
 * @brief Backend decoupling contract & style preset definitions for Electronic Frame (Task C).
 *
 * Threading rule (docs/p1-wave2-contracts.md):
 *   All `orb_frame_push_*()` functions MUST be called on the LVGL thread.
 *   Backends running on other FreeRTOS/network threads must marshal events
 *   via `lv_async_call()`.
 */

#define ORB_FRAME_PRESET_COUNT 6

typedef enum {
    ORB_FRAME_PRESET_XIANXIA   = 0,
    ORB_FRAME_PRESET_CYBER     = 1,
    ORB_FRAME_PRESET_FAIRYTALE = 2,
    ORB_FRAME_PRESET_COSMOS    = 3,
    ORB_FRAME_PRESET_DARK_EPIC = 4,
    ORB_FRAME_PRESET_ANIME     = 5,
} orb_frame_preset_id_t;

typedef struct {
    orb_frame_preset_id_t enum_id;
    const char           *id;          /**< "xianxia", "cyber", ... (matches docs/api-notes.md §8) */
    const char           *name;        /**< Chinese display name ("国风仙侠", ...) */
    const char           *subtitle;    /**< Short mood/FX summary */
    uint32_t              color_a;     /**< Primary signature hex color */
    uint32_t              color_b;     /**< Secondary signature hex color */
} orb_frame_preset_info_t;

/** Get static descriptor for preset index `0..ORB_FRAME_PRESET_COUNT-1`. */
const orb_frame_preset_info_t *orb_frame_preset_get(int index);

/** Populate `fx` with the preset's recommended default wind/fog/particle/sheen parameters. */
void orb_frame_preset_apply_fx(int index, orb_media_fx_t *fx);

/** Backend request vtable invoked by the Frame UI. */
typedef struct {
    /** Begin recording user speech while screen is held down. */
    void (*start_record)(void *user_data);

    /** Stop recording on finger release and trigger short-utterance ASR. */
    void (*stop_record)(void *user_data);

    /** Request 512x512 image generation from recognized `text` and `preset_id`. */
    void (*generate)(const char *text, const char *preset_id, void *user_data);

    /** Cancel any in-flight recording or image generation (e.g. on exit/discard). */
    void (*cancel)(void *user_data);

    void *user_data;
} orb_frame_backend_t;

/** Register a real backend. Pass NULL to revert to the built-in fake backend. */
void orb_frame_set_backend(const orb_frame_backend_t *backend);

/** Built-in deterministic fake backend (uses docs/probe-logs/imagegen/ samples in sim). */
const orb_frame_backend_t *orb_frame_fake_backend_get(void);

/* ---- Push Callbacks (Backend -> UI, call on LVGL thread) ---- */

/** Push real-time microphone input level [0.0, 1.0] during recording. */
void orb_frame_push_mic_level(float level);

/** Push final recognized speech text after stop_record(). */
void orb_frame_push_asr_text(const char *text);

/** Push generation progress percentage [0..100] and optional UTF-8 stage caption. */
void orb_frame_push_gen_progress(uint8_t percent, const char *stage);

/** Push generated 512x512 baseline JPEG bytes for live-FX preview. */
void orb_frame_push_gen_result(const uint8_t *jpeg_data, size_t jpeg_size);

/** Push human-readable UTF-8 error message to abort current recording/generation. */
void orb_frame_push_error(const char *error_msg);

/** Push upload page URL for the QR code sheet (NULL or "" clears to placeholder). */
void orb_frame_push_upload_url(const char *url);

/** Notify active Frame UI to reload `/media/current.orbm` (e.g. after HTTP upload). */
void orb_frame_reload_media(void);

#ifdef __cplusplus
}
#endif
