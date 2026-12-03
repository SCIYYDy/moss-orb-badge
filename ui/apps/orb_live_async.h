#pragma once

#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_live_async.h
 * @brief Thread-safe LVGL async marshaling and lifecycle entry points for
 *        the shared MOSS / Meeting / Frame real cloud backends.
 *
 * Firmware (`firmware/main/main.c`) registers `orb_hal_display_lock/unlock`
 * (recursive `esp_lv_adapter_lock`). Simulator (`sim/src/main.c`) registers a
 * recursive pthread mutex protecting `lv_timer_handler()`.
 */

typedef bool (*orb_lvgl_lock_fn)(uint32_t timeout_ms);
typedef void (*orb_lvgl_unlock_fn)(void);

/** Register platform recursive LVGL lock used to serialize `lv_async_call()`. */
void orb_live_set_lvgl_lock(orb_lvgl_lock_fn lock_fn, orb_lvgl_unlock_fn unlock_fn);

/**
 * Thread-safe wrapper around `lv_async_call()`.
 * Safe to invoke from WebSocket, HTTP, audio, and local HTTP server threads.
 */
bool orb_live_async_call(lv_async_cb_t cb, void *user_data);

/** Register all 3 real cloud backends (MOSS, Meeting, Frame). */
void orb_live_register_all(void);

/** Restore all 3 built-in fake backends (MOSS, Meeting, Frame). */
void orb_live_use_fake_all(void);

/** Gracefully stop all live backend worker threads (call after LVGL loop stops). */
void orb_live_shutdown_all(void);

/** Map raw 16-bit PCM RMS [0.0, 1.0] to responsive UI level [0.0, 1.0] with noise gate. */
float orb_live_rms_to_level(float rms);

#ifdef __cplusplus
}
#endif
