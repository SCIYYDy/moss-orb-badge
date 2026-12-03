#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Load LVGL binary fonts from assets/fonts/ for the macOS simulator. */
bool sim_fonts_init(void);

/** Release simulator font buffers (after LVGL shutdown). */
void sim_fonts_shutdown(void);

/**
 * Optional headless script commands for font & caption verification:
 *   font_moss <user>|<bot>
 *   font_meeting_seg <seg_id> <speaker> <text>
 *   font_meeting_sum <title>|<b1>|<b2>|<b3>
 *   font_check_fallback
 */
bool sim_fonts_handle_script(const char *cmd, const char *line);

#ifdef __cplusplus
}
#endif
