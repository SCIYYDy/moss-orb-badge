#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Convert an RGB565 466x466 LVGL framebuffer to ARGB8888 (for SDL2) or RGB888 (for PNG)
 * with a crisp anti-aliased circular AMOLED bezel mask.
 * Pixels outside the circular screen are rendered in dark anodized chassis color (#16161B)
 * with a subtle metallic hairline rim (#30303A) matching the concept mockup.
 */
void sim_apply_circle_mask_argb(const uint16_t *src_rgb565, uint32_t *dst_argb, int w, int h);

/** Write an RGB565 framebuffer with circular bezel mask directly to a PNG file. */
bool sim_save_png_masked(const char *path, const uint16_t *src_rgb565, int w, int h);

#ifdef __cplusplus
}
#endif
