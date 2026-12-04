#include "sim_png.h"
#include "sim_platform.h"
#include <math.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>

static inline void rgb565_to_rgb888(uint16_t p, uint8_t *r, uint8_t *g, uint8_t *b)
{
    uint8_t r5 = (uint8_t)((p >> 11) & 0x1F);
    uint8_t g6 = (uint8_t)((p >> 5)  & 0x3F);
    uint8_t b5 = (uint8_t)( p        & 0x1F);
    *r = (uint8_t)((r5 << 3) | (r5 >> 2));
    *g = (uint8_t)((g6 << 2) | (g6 >> 4));
    *b = (uint8_t)((b5 << 3) | (b5 >> 2));
}

static inline float clamp01(float v)
{
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static inline uint8_t lerp_u8(uint8_t a, uint8_t b, float t)
{
    return (uint8_t)lroundf((float)a + ((float)b - (float)a) * clamp01(t));
}

static void shade_masked_pixel(uint16_t px, int x, int y, int w, int h,
                               uint8_t bright_pct,
                               uint8_t *or_, uint8_t *og, uint8_t *ob)
{
    const float cx = (float)w * 0.5f;
    const float cy = (float)h * 0.5f;
    const float r_screen = (float)w * 0.5f - 2.0f; /* 231px active OLED radius */
    const float dx = ((float)x + 0.5f) - cx;
    const float dy = ((float)y + 0.5f) - cy;
    const float d = sqrtf(dx * dx + dy * dy);

    /* Dark anodized aluminum chassis color outside circle */
    const uint8_t bg_r = 0x16, bg_g = 0x16, bg_b = 0x1B;
    const uint8_t rim_r = 0x34, rim_g = 0x34, rim_b = 0x3D;

    if (d <= r_screen - 1.0f) {
        if (bright_pct == 0u) {
            *or_ = 0; *og = 0; *ob = 0;
            return;
        }
        rgb565_to_rgb888(px, or_, og, ob);
        if (bright_pct < 100u) {
            *or_ = (uint8_t)(((uint32_t)(*or_) * bright_pct + 50u) / 100u);
            *og  = (uint8_t)(((uint32_t)(*og)  * bright_pct + 50u) / 100u);
            *ob  = (uint8_t)(((uint32_t)(*ob)  * bright_pct + 50u) / 100u);
        }
        return;
    }

    if (d >= r_screen + 2.2f) {
        *or_ = bg_r;
        *og  = bg_g;
        *ob  = bg_b;
        return;
    }

    uint8_t sr = 0, sg = 0, sb = 0;
    if (bright_pct > 0u) {
        rgb565_to_rgb888(px, &sr, &sg, &sb);
        if (bright_pct < 100u) {
            sr = (uint8_t)(((uint32_t)sr * bright_pct + 50u) / 100u);
            sg = (uint8_t)(((uint32_t)sg * bright_pct + 50u) / 100u);
            sb = (uint8_t)(((uint32_t)sb * bright_pct + 50u) / 100u);
        }
    }

    /* Inner transition: screen -> subtle metallic bezel rim */
    if (d < r_screen + 0.8f) {
        float t = clamp01((d - (r_screen - 1.0f)) / 1.8f);
        *or_ = lerp_u8(sr, rim_r, t);
        *og  = lerp_u8(sg, rim_g, t);
        *ob  = lerp_u8(sb, rim_b, t);
    } else {
        /* Outer transition: metallic rim -> chassis */
        float t = clamp01((d - (r_screen + 0.8f)) / 1.4f);
        *or_ = lerp_u8(rim_r, bg_r, t);
        *og  = lerp_u8(rim_g, bg_g, t);
        *ob  = lerp_u8(rim_b, bg_b, t);
    }
}

void sim_apply_circle_mask_argb(const uint16_t *src_rgb565, uint32_t *dst_argb, int w, int h)
{
    uint8_t bright = sim_platform_is_screen_off() ? 0u : sim_platform_get_brightness();
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            uint8_t r, g, b;
            shade_masked_pixel(src_rgb565[y * w + x], x, y, w, h, bright, &r, &g, &b);
            dst_argb[y * w + x] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
        }
    }
}

bool sim_save_png_masked(const char *path, const uint16_t *src_rgb565, int w, int h)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "sim_png: failed to open %s for writing\n", path);
        return false;
    }

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) {
        fclose(fp);
        return false;
    }

    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, NULL);
        fclose(fp);
        return false;
    }

    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        return false;
    }

    png_init_io(png, fp);
    png_set_IHDR(png, info, (png_uint_32)w, (png_uint_32)h, 8,
                 PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    uint8_t *row_buf = (uint8_t *)malloc((size_t)w * 3);
    if (!row_buf) {
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        return false;
    }

    uint8_t bright = sim_platform_is_screen_off() ? 0u : sim_platform_get_brightness();
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            shade_masked_pixel(src_rgb565[y * w + x], x, y, w, h, bright,
                               &row_buf[x * 3 + 0],
                               &row_buf[x * 3 + 1],
                               &row_buf[x * 3 + 2]);
        }
        png_write_row(png, row_buf);
    }

    free(row_buf);
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    fclose(fp);
    return true;
}
