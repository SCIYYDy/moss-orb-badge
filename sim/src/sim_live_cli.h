#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file sim_live_cli.h
 * @brief Simulator live-cloud integration: recursive LVGL lock, real vs fake backend
 *        selection, embedded `sim_web` linkage, and `--live --script` verification helpers.
 */

/** Acquire/release the recursive pthread mutex protecting LVGL calls in simulator. */
bool sim_live_lvgl_lock(uint32_t timeout_ms);
void sim_live_lvgl_unlock(void);

/**
 * Initialize backend mode (call AFTER `orb_ui_init()` while holding LVGL lock).
 * - live_mode = true : initializes `orb_net_init()`, registers real MOSS/Meeting/Frame
 *                      backends, starts `sim_web`, and pushes local URLs to UI.
 * - live_mode = false: keeps/restores deterministic fake backends (`--fake`).
 */
void sim_live_init(bool live_mode, uint16_t web_port);

/** Cleanly stop `sim_web`, live worker threads, and `orb_net` (call WITHOUT LVGL lock). */
void sim_live_shutdown(void);

/** Return true if simulator is currently running in real-cloud live mode. */
bool sim_live_is_enabled(void);

/**
 * Handle live verification commands in headless scripts (`--live --script`):
 *   - `mic_file <wav_path|none>`
 *   - `wait_until <cond> <timeout_ms>`
 *   - `http_get_note`
 *   - `http_test_upload`
 *   - `print_stats`
 * Returns true if `cmd` was recognized and handled.
 */
bool sim_live_cli_handle_script(const char *cmd, const char *line, void (*step_fn)(uint32_t ms));

#ifdef __cplusplus
}
#endif
