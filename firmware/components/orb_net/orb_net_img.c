#include "orb_platform_net.h"

#include "esp_heap_caps.h"
#include "esp_jpeg_common.h"
#include "esp_jpeg_enc.h"
#include "esp_log.h"
#include "png.h"

#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "orb_net_img";

typedef struct {
    const uint8_t *data;
    size_t         len;
    size_t         off;
} png_mem_reader_t;

static png_voidp psram_png_malloc(png_structp png_ptr, png_alloc_size_t size)
{
    (void)png_ptr;
    return orb_net_malloc((size_t)size);
}

static void psram_png_free(png_structp png_ptr, png_voidp ptr)
{
    (void)png_ptr;
    orb_net_free(ptr);
}

static void png_read_mem_fn(png_structp png_ptr, png_bytep out, png_size_t count)
{
    png_mem_reader_t *r = (png_mem_reader_t *)png_get_io_ptr(png_ptr);
    if (!r || r->off + count > r->len) {
        png_error(png_ptr, "PNG EOF");
        return;
    }
    memcpy(out, r->data + r->off, count);
    r->off += count;
}

static void resize_rgb_bilinear(const uint8_t *src, uint32_t sw, uint32_t sh,
                                uint8_t *dst, uint32_t dw, uint32_t dh)
{
    uint32_t crop = sw < sh ? sw : sh;
    uint32_t ox = (sw - crop) / 2;
    uint32_t oy = (sh - crop) / 2;
    for (uint32_t y = 0; y < dh; y++) {
        float fy = ((float)y + 0.5f) * (float)crop / (float)dh - 0.5f;
        if (fy < 0.0f) fy = 0.0f;
        uint32_t y0 = (uint32_t)fy;
        uint32_t y1 = y0 + 1 < crop ? y0 + 1 : crop - 1;
        float wy = fy - (float)y0;
        for (uint32_t x = 0; x < dw; x++) {
            float fx = ((float)x + 0.5f) * (float)crop / (float)dw - 0.5f;
            if (fx < 0.0f) fx = 0.0f;
            uint32_t x0 = (uint32_t)fx;
            uint32_t x1 = x0 + 1 < crop ? x0 + 1 : crop - 1;
            float wx = fx - (float)x0;
            const uint8_t *p00 = src + ((oy + y0) * sw + (ox + x0)) * 3;
            const uint8_t *p10 = src + ((oy + y0) * sw + (ox + x1)) * 3;
            const uint8_t *p01 = src + ((oy + y1) * sw + (ox + x0)) * 3;
            const uint8_t *p11 = src + ((oy + y1) * sw + (ox + x1)) * 3;
            uint8_t *d = dst + (y * dw + x) * 3;
            for (int c = 0; c < 3; c++) {
                float v0 = (float)p00[c] * (1.0f - wx) + (float)p10[c] * wx;
                float v1 = (float)p01[c] * (1.0f - wx) + (float)p11[c] * wx;
                float v = v0 * (1.0f - wy) + v1 * wy + 0.5f;
                d[c] = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
            }
        }
    }
}

int orb_net_png_to_jpeg(
    const uint8_t *png_data,
    size_t         png_len,
    uint32_t       target_w,
    uint32_t       target_h,
    uint8_t        quality,
    size_t         max_jpeg_bytes,
    uint8_t      **out_jpeg,
    size_t        *out_jpeg_len)
{
    if (!png_data || png_len < 8 || !out_jpeg || !out_jpeg_len) return ORB_NET_ERR_INVALID;
    *out_jpeg = NULL;
    *out_jpeg_len = 0;
    if (png_sig_cmp((png_const_bytep)png_data, 0, 8) != 0) return ORB_NET_ERR_INVALID;

    /* Decode PNG directly in PSRAM via espressif/libpng (already linked by BSP) */
    png_structp png_ptr = png_create_read_struct_2(
        PNG_LIBPNG_VER_STRING, NULL, NULL, NULL,
        NULL, psram_png_malloc, psram_png_free
    );
    if (!png_ptr) return ORB_NET_ERR_NOMEM;
    png_infop info_ptr = png_create_info_struct(png_ptr);
    if (!info_ptr) {
        png_destroy_read_struct(&png_ptr, NULL, NULL);
        return ORB_NET_ERR_NOMEM;
    }

    uint8_t *src_rgb = NULL;
    png_bytep *rows = NULL;
    if (setjmp(png_jmpbuf(png_ptr))) {
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        heap_caps_free(src_rgb);
        orb_net_free(rows);
        return ORB_NET_ERR_IO;
    }

    png_mem_reader_t reader = {.data = png_data, .len = png_len, .off = 0};
    png_set_read_fn(png_ptr, &reader, png_read_mem_fn);
    png_read_info(png_ptr, info_ptr);

    png_uint_32 w = png_get_image_width(png_ptr, info_ptr);
    png_uint_32 h = png_get_image_height(png_ptr, info_ptr);
    int bit_depth = png_get_bit_depth(png_ptr, info_ptr);
    int color_type = png_get_color_type(png_ptr, info_ptr);

    if (bit_depth == 16) png_set_strip_16(png_ptr);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png_ptr);
    if (color_type & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png_ptr);
    if (png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS)) png_set_strip_alpha(png_ptr);
    png_read_update_info(png_ptr, info_ptr);

    /* 16-byte aligned PSRAM buffer (required by esp_new_jpeg SIMD encoder on ESP32-S3) */
    src_rgb = (uint8_t *)heap_caps_aligned_alloc(16, (size_t)w * (size_t)h * 3,
                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    rows = (png_bytep *)orb_net_malloc((size_t)h * sizeof(png_bytep));
    if (!src_rgb || !rows) {
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        heap_caps_free(src_rgb);
        orb_net_free(rows);
        return ORB_NET_ERR_NOMEM;
    }
    for (png_uint_32 y = 0; y < h; y++) {
        rows[y] = src_rgb + (size_t)y * w * 3;
    }
    png_read_image(png_ptr, rows);
    png_read_end(png_ptr, NULL);
    png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
    orb_net_free(rows);

    uint32_t out_w = target_w ? target_w : w;
    uint32_t out_h = target_h ? target_h : h;
    uint8_t *final_rgb = src_rgb;
    if (w != out_w || h != out_h) {
        final_rgb = (uint8_t *)heap_caps_aligned_alloc(16, (size_t)out_w * (size_t)out_h * 3,
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!final_rgb) {
            heap_caps_free(src_rgb);
            return ORB_NET_ERR_NOMEM;
        }
        resize_rgb_bilinear(src_rgb, w, h, final_rgb, out_w, out_h);
        heap_caps_free(src_rgb);
    }

    size_t out_cap = max_jpeg_bytes ? max_jpeg_bytes : (256 * 1024);
    if (out_cap < 64 * 1024) out_cap = 64 * 1024;
    uint8_t *jbuf = (uint8_t *)orb_net_malloc(out_cap);
    if (!jbuf) {
        heap_caps_free(final_rgb);
        return ORB_NET_ERR_NOMEM;
    }

    jpeg_enc_config_t jcfg = DEFAULT_JPEG_ENC_CONFIG();
    jcfg.width = (int)out_w;
    jcfg.height = (int)out_h;
    jcfg.src_type = JPEG_PIXEL_FORMAT_RGB888;
    jcfg.subsampling = JPEG_SUBSAMPLE_420;
    jcfg.quality = quality ? quality : 88;
    jcfg.rotate = JPEG_ROTATE_0D;
    jcfg.task_enable = false;

    jpeg_enc_handle_t enc = NULL;
    jpeg_error_t je = jpeg_enc_open(&jcfg, &enc);
    if (je != JPEG_ERR_OK || !enc) {
        ESP_LOGE(TAG, "jpeg_enc_open failed: %d", (int)je);
        orb_net_free(jbuf);
        heap_caps_free(final_rgb);
        return ORB_NET_ERR_IO;
    }

    int out_len = 0;
    uint8_t q = jcfg.quality;
    for (int attempt = 0; attempt < 5; attempt++) {
        je = jpeg_enc_process(enc, final_rgb, (int)(out_w * out_h * 3), jbuf, (int)out_cap, &out_len);
        if (je == JPEG_ERR_OK && (max_jpeg_bytes == 0 || (size_t)out_len <= max_jpeg_bytes)) {
            break;
        }
        if (q <= 55) break;
        q = (uint8_t)(q > 10 ? q - 10 : 55);
        jpeg_enc_set_quality(enc, q);
    }

    jpeg_enc_close(enc);
    heap_caps_free(final_rgb);

    if (je != JPEG_ERR_OK || out_len <= 0) {
        ESP_LOGE(TAG, "jpeg_enc_process failed: %d", (int)je);
        orb_net_free(jbuf);
        return ORB_NET_ERR_IO;
    }

    *out_jpeg = jbuf;
    *out_jpeg_len = (size_t)out_len;
    return ORB_NET_OK;
}
