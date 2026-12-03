#pragma once

#include "lvgl.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_launcher.h
 * @brief Circular single-app-per-screen Home carousel with follow-finger swipe.
 */

typedef void (*orb_launcher_select_cb_t)(uint32_t app_index);

/** Create the launcher hierarchy inside `parent` (466x466 pure black screen). */
void orb_launcher_create(lv_obj_t *parent, orb_launcher_select_cb_t on_select);

/** Update launcher subtle breathing / blink animations (~60Hz tick). */
void orb_launcher_tick(uint32_t now_ms);

/** Forward pointer state when Home is active and not covered by an app. */
void orb_launcher_handle_pointer(bool pressed, int32_t x, int32_t y, uint32_t now_ms);

/** Set dim/recede factor [0..255] when an app slides over/away from Home. */
void orb_launcher_set_backdrop_progress(int32_t reveal_opa);

/** Jump or animate directly to an app index (0..count-1). */
void orb_launcher_set_index(uint32_t index, bool animated);

/** Get currently focused app index. */
uint32_t orb_launcher_get_index(void);

#ifdef __cplusplus
}
#endif
