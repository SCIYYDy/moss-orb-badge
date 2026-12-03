#pragma once

#include "lvgl.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Logical font slots backed by zero-copy LVGL binary fonts (.bin) stored in
 * the ESP32-S3 'assets' Flash partition (esp_partition_mmap) or loaded from
 * assets/fonts/ in the macOS simulator.
 *
 * Fallback chain (wired automatically by orb_fonts_apply_fallbacks()):
 *   orb_font_display_76 -> orb_font_ui_20 -> lv_font_montserrat_14
 *   orb_font_ui_36      -> orb_font_ui_20 -> lv_font_montserrat_14
 *   orb_font_ui_26      -> orb_font_ui_20 -> lv_font_montserrat_14
 *   orb_font_ui_20      -> lv_font_montserrat_14
 */
typedef enum {
    ORB_FONT_ID_UI_20 = 0,
    ORB_FONT_ID_UI_26 = 1,
    ORB_FONT_ID_UI_36 = 2,
    ORB_FONT_ID_DISPLAY_76 = 3,
    ORB_FONT_ID_COUNT = 4,
} orb_font_id_t;

/** 20px Regular: Outfit Regular (ASCII) + Noto Sans SC Regular (full GB2312 + chat extras) */
extern lv_font_t orb_font_ui_20;

/** 26px Medium/SemiBold: Outfit SemiBold (ASCII) + Noto Sans SC Medium (UI subset, falls back to 20px) */
extern lv_font_t orb_font_ui_26;

/** 36px Medium/SemiBold: Outfit SemiBold (ASCII) + Noto Sans SC Medium (UI subset, falls back to 20px) */
extern lv_font_t orb_font_ui_36;

/** 76px ExtraLight: Outfit ExtraLight (ASCII/numerals, falls back to 20px) */
extern lv_font_t orb_font_display_76;

/**
 * Bind a single zero-copy LVGL binary font buffer (lv_font_conv --format bin)
 * to a logical font slot. The caller must keep `data` mapped/alive for the
 * lifetime of the UI (or until orb_fonts_deinit() is called).
 */
bool orb_fonts_load_buffer(orb_font_id_t id, const uint8_t *data, size_t size);

/**
 * Parse an ORBA v1 packed assets image (e.g. from esp_partition_mmap of the
 * 'assets' partition), verify header + IEEE CRC32, and bind all 4 fonts
 * zero-copy.
 */
bool orb_fonts_init_from_pack(const uint8_t *pack_data, size_t pack_size);

/**
 * Ensure the fallback chain is wired cleanly (safe to call repeatedly).
 */
void orb_fonts_apply_fallbacks(void);

/**
 * Returns true if all 4 external binary fonts have been loaded successfully.
 */
bool orb_fonts_is_ready(void);

/**
 * Returns the asset filename corresponding to `id` (e.g. "orb_font_ui_20.bin").
 */
const char *orb_fonts_filename(orb_font_id_t id);

/**
 * Release internal cmap index descriptors (does not unmap/free caller buffers).
 */
void orb_fonts_deinit(void);

#ifdef __cplusplus
}
#endif
