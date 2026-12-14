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
#define ORB_IMG_MAX_DIM 2048U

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
    if (!r || count > r->len || r->off > r->len - count) {
        png_error(png_ptr, "PNG EOF");
        return;
    }
    memcpy(out, r->data + r->off, count);
    r->off += count;
}

static void configure_png_rgb888(png_structp png_ptr, png_infop info_ptr)
{
    int bit_depth = png_get_bit_depth(png_ptr, info_ptr);
    int color_type = png_get_color_type(png_ptr, info_ptr);

    if (bit_depth == 16) png_set_strip_16(png_ptr);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png_ptr);
    if (color_type & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png_ptr);
    if (png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS)) png_set_strip_alpha(png_ptr);
    png_read_update_info(png_ptr, info_ptr);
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

typedef struct {
    png_structp       png_ptr;
    png_infop         info_ptr;
    png_mem_reader_t  reader;
    jpeg_enc_handle_t enc;
    uint8_t          *strip_rgb;
    png_bytep        *strip_rows;
} stream_pass_state_t;

static void stream_pass_cleanup(stream_pass_state_t *st)
{
    if (st->enc) {
        jpeg_enc_close(st->enc);
        st->enc = NULL;
    }
    if (st->png_ptr) {
        png_destroy_read_struct(&st->png_ptr, st->info_ptr ? &st->info_ptr : NULL, NULL);
        st->png_ptr = NULL;
        st->info_ptr = NULL;
    }
    heap_caps_free(st->strip_rgb);
    st->strip_rgb = NULL;
    orb_net_free(st->strip_rows);
    st->strip_rows = NULL;
}

/*
 * Fast low-memory block-streaming PNG -> 4:2:0 JPEG transcode (one 16-row MCU strip = 24 KB
 * for 512x512 RGB888, avoiding a contiguous 768 KB full-frame RGB buffer in PSRAM).
 *
 * Returns:
 *   ORB_NET_OK              : encoded into jbuf[0..*out_len)
 *   ORB_NET_ERR_UNSUPPORTED : image needs full-frame decode (resize or interlaced PNG)
 *   ORB_NET_ERR_NOMEM       : allocation failed OR output exceeded out_cap (caller may retry lower q)
 *   ORB_NET_ERR_IO          : corrupt PNG or encoder failure
 */
static int transcode_png_streaming_pass(const uint8_t *png_data,
                                        size_t png_len,
                                        uint32_t target_w,
                                        uint32_t target_h,
                                        uint8_t quality,
                                        uint8_t *jbuf,
                                        size_t out_cap,
                                        int *out_len,
                                        bool *out_buf_overflow)
{
    stream_pass_state_t *st = (stream_pass_state_t *)orb_net_calloc(1, sizeof(*st));
    if (!st) return ORB_NET_ERR_NOMEM;

    *out_len = 0;
    *out_buf_overflow = false;

    st->png_ptr = png_create_read_struct_2(
        PNG_LIBPNG_VER_STRING, NULL, NULL, NULL,
        NULL, psram_png_malloc, psram_png_free
    );
    if (!st->png_ptr) {
        orb_net_free(st);
        return ORB_NET_ERR_NOMEM;
    }
    st->info_ptr = png_create_info_struct(st->png_ptr);
    if (!st->info_ptr) {
        stream_pass_cleanup(st);
        orb_net_free(st);
        return ORB_NET_ERR_NOMEM;
    }

    if (setjmp(png_jmpbuf(st->png_ptr))) {
        ESP_LOGE(TAG, "libpng streaming decode error");
        stream_pass_cleanup(st);
        orb_net_free(st);
        return ORB_NET_ERR_IO;
    }

    st->reader.data = png_data;
    st->reader.len = png_len;
    st->reader.off = 0;
    png_set_read_fn(st->png_ptr, &st->reader, png_read_mem_fn);
    png_read_info(st->png_ptr, st->info_ptr);

    png_uint_32 w = png_get_image_width(st->png_ptr, st->info_ptr);
    png_uint_32 h = png_get_image_height(st->png_ptr, st->info_ptr);
    int interlace = png_get_interlace_type(st->png_ptr, st->info_ptr);
    if (w == 0 || h == 0 || w > ORB_IMG_MAX_DIM || h > ORB_IMG_MAX_DIM) {
        stream_pass_cleanup(st);
        orb_net_free(st);
        return ORB_NET_ERR_INVALID;
    }

    uint32_t out_w = target_w ? target_w : (uint32_t)w;
    uint32_t out_h = target_h ? target_h : (uint32_t)h;
    if ((uint32_t)w != out_w || (uint32_t)h != out_h ||
        interlace != PNG_INTERLACE_NONE ||
        (out_w % 16U) != 0U || (out_h % 16U) != 0U) {
        stream_pass_cleanup(st);
        orb_net_free(st);
        return ORB_NET_ERR_UNSUPPORTED;
    }

    configure_png_rgb888(st->png_ptr, st->info_ptr);

    jpeg_enc_config_t jcfg = DEFAULT_JPEG_ENC_CONFIG();
    jcfg.width = (int)out_w;
    jcfg.height = (int)out_h;
    jcfg.src_type = JPEG_PIXEL_FORMAT_RGB888;
    jcfg.subsampling = JPEG_SUBSAMPLE_420;
    jcfg.quality = quality ? quality : 88;
    jcfg.rotate = JPEG_ROTATE_0D;
    jcfg.task_enable = false;

    jpeg_error_t je = jpeg_enc_open(&jcfg, &st->enc);
    if (je != JPEG_ERR_OK || !st->enc) {
        ESP_LOGE(TAG, "jpeg_enc_open(stream) failed: %d", (int)je);
        stream_pass_cleanup(st);
        orb_net_free(st);
        return (je == JPEG_ERR_NO_MEM) ? ORB_NET_ERR_NOMEM : ORB_NET_ERR_IO;
    }

    int block_size = jpeg_enc_get_block_size(st->enc);
    size_t row_bytes = (size_t)out_w * 3U;
    if (block_size <= 0 || (size_t)block_size < row_bytes || ((size_t)block_size % row_bytes) != 0U) {
        stream_pass_cleanup(st);
        orb_net_free(st);
        return ORB_NET_ERR_UNSUPPORTED;
    }
    uint32_t strip_h = (uint32_t)((size_t)block_size / row_bytes);
    if (strip_h == 0U || (out_h % strip_h) != 0U) {
        stream_pass_cleanup(st);
        orb_net_free(st);
        return ORB_NET_ERR_UNSUPPORTED;
    }

    st->strip_rgb = (uint8_t *)heap_caps_aligned_alloc(16, (size_t)block_size,
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    st->strip_rows = (png_bytep *)orb_net_malloc((size_t)strip_h * sizeof(png_bytep));
    if (!st->strip_rgb || !st->strip_rows) {
        stream_pass_cleanup(st);
        orb_net_free(st);
        return ORB_NET_ERR_NOMEM;
    }
    for (uint32_t r = 0; r < strip_h; r++) {
        st->strip_rows[r] = st->strip_rgb + (size_t)r * row_bytes;
    }

    int enc_len = 0;
    jpeg_error_t last_ret = JPEG_ERR_FAIL;
    for (uint32_t y = 0; y < out_h; y += strip_h) {
        png_read_rows(st->png_ptr, st->strip_rows, NULL, strip_h);
        last_ret = jpeg_enc_process_with_block(st->enc, st->strip_rgb, block_size,
                                               jbuf, (int)out_cap, &enc_len);
        if (last_ret < JPEG_ERR_OK) {
            if (last_ret == JPEG_ERR_NO_MEM) {
                *out_buf_overflow = true;
            } else {
                ESP_LOGE(TAG, "jpeg_enc_process_with_block failed at y=%u: %d",
                         (unsigned)y, (int)last_ret);
            }
            stream_pass_cleanup(st);
            orb_net_free(st);
            return (last_ret == JPEG_ERR_NO_MEM) ? ORB_NET_ERR_NOMEM : ORB_NET_ERR_IO;
        }
    }

    png_read_end(st->png_ptr, NULL);
    stream_pass_cleanup(st);
    orb_net_free(st);

    if (last_ret != JPEG_ERR_OK || enc_len <= 0) {
        ESP_LOGE(TAG, "jpeg_enc_process_with_block incomplete: ret=%d len=%d",
                 (int)last_ret, enc_len);
        return ORB_NET_ERR_IO;
    }

    *out_len = enc_len;
    return ORB_NET_OK;
}

typedef struct {
    png_structp      png_ptr;
    png_infop        info_ptr;
    png_mem_reader_t reader;
    uint8_t         *src_rgb;
    png_bytep       *rows;
} full_decode_state_t;

static void full_decode_cleanup(full_decode_state_t *st, bool free_src_rgb)
{
    if (st->png_ptr) {
        png_destroy_read_struct(&st->png_ptr, st->info_ptr ? &st->info_ptr : NULL, NULL);
        st->png_ptr = NULL;
        st->info_ptr = NULL;
    }
    orb_net_free(st->rows);
    st->rows = NULL;
    if (free_src_rgb) {
        heap_caps_free(st->src_rgb);
        st->src_rgb = NULL;
    }
}

static int transcode_png_full_fallback(const uint8_t *png_data,
                                       size_t png_len,
                                       uint32_t target_w,
                                       uint32_t target_h,
                                       uint8_t quality,
                                       size_t max_jpeg_bytes,
                                       uint8_t *jbuf,
                                       size_t out_cap,
                                       int *out_len)
{
    full_decode_state_t *st = (full_decode_state_t *)orb_net_calloc(1, sizeof(*st));
    if (!st) return ORB_NET_ERR_NOMEM;

    *out_len = 0;

    st->png_ptr = png_create_read_struct_2(
        PNG_LIBPNG_VER_STRING, NULL, NULL, NULL,
        NULL, psram_png_malloc, psram_png_free
    );
    if (!st->png_ptr) {
        orb_net_free(st);
        return ORB_NET_ERR_NOMEM;
    }
    st->info_ptr = png_create_info_struct(st->png_ptr);
    if (!st->info_ptr) {
        full_decode_cleanup(st, true);
        orb_net_free(st);
        return ORB_NET_ERR_NOMEM;
    }

    if (setjmp(png_jmpbuf(st->png_ptr))) {
        ESP_LOGE(TAG, "libpng full decode error");
        full_decode_cleanup(st, true);
        orb_net_free(st);
        return ORB_NET_ERR_IO;
    }

    st->reader.data = png_data;
    st->reader.len = png_len;
    st->reader.off = 0;
    png_set_read_fn(st->png_ptr, &st->reader, png_read_mem_fn);
    png_read_info(st->png_ptr, st->info_ptr);

    png_uint_32 w = png_get_image_width(st->png_ptr, st->info_ptr);
    png_uint_32 h = png_get_image_height(st->png_ptr, st->info_ptr);
    if (w == 0 || h == 0 || w > ORB_IMG_MAX_DIM || h > ORB_IMG_MAX_DIM) {
        full_decode_cleanup(st, true);
        orb_net_free(st);
        return ORB_NET_ERR_INVALID;
    }
    configure_png_rgb888(st->png_ptr, st->info_ptr);

    /* 16-byte aligned PSRAM buffer (required by esp_new_jpeg SIMD encoder on ESP32-S3) */
    st->src_rgb = (uint8_t *)heap_caps_aligned_alloc(16, (size_t)w * (size_t)h * 3U,
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    st->rows = (png_bytep *)orb_net_malloc((size_t)h * sizeof(png_bytep));
    if (!st->src_rgb || !st->rows) {
        full_decode_cleanup(st, true);
        orb_net_free(st);
        return ORB_NET_ERR_NOMEM;
    }
    for (png_uint_32 y = 0; y < h; y++) {
        st->rows[y] = st->src_rgb + (size_t)y * (size_t)w * 3U;
    }
    png_read_image(st->png_ptr, st->rows);
    png_read_end(st->png_ptr, NULL);

    uint8_t *src_rgb = st->src_rgb;
    full_decode_cleanup(st, false);
    orb_net_free(st);

    uint32_t out_w = target_w ? target_w : (uint32_t)w;
    uint32_t out_h = target_h ? target_h : (uint32_t)h;
    uint8_t *final_rgb = src_rgb;
    if ((uint32_t)w != out_w || (uint32_t)h != out_h) {
        final_rgb = (uint8_t *)heap_caps_aligned_alloc(16, (size_t)out_w * (size_t)out_h * 3U,
                                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!final_rgb) {
            heap_caps_free(src_rgb);
            return ORB_NET_ERR_NOMEM;
        }
        resize_rgb_bilinear(src_rgb, (uint32_t)w, (uint32_t)h, final_rgb, out_w, out_h);
        heap_caps_free(src_rgb);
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
        heap_caps_free(final_rgb);
        return (je == JPEG_ERR_NO_MEM) ? ORB_NET_ERR_NOMEM : ORB_NET_ERR_IO;
    }

    int enc_len = 0;
    uint8_t q = jcfg.quality;
    for (int attempt = 0; attempt < 5; attempt++) {
        je = jpeg_enc_process(enc, final_rgb, (int)(out_w * out_h * 3U), jbuf, (int)out_cap, &enc_len);
        if (je == JPEG_ERR_OK && (max_jpeg_bytes == 0 || (size_t)enc_len <= max_jpeg_bytes)) {
            break;
        }
        if (q <= 55) break;
        q = (uint8_t)(q > 10 ? q - 10 : 55);
        jpeg_enc_set_quality(enc, q);
    }

    jpeg_enc_close(enc);
    heap_caps_free(final_rgb);

    if (je != JPEG_ERR_OK || enc_len <= 0) {
        ESP_LOGE(TAG, "jpeg_enc_process failed: %d", (int)je);
        return (je == JPEG_ERR_NO_MEM) ? ORB_NET_ERR_NOMEM : ORB_NET_ERR_IO;
    }

    if (max_jpeg_bytes > 0 && (size_t)enc_len > max_jpeg_bytes) {
        ESP_LOGW(TAG, "jpeg_enc_process exceeded max_jpeg_bytes (%d > %u)",
                 enc_len, (unsigned)max_jpeg_bytes);
        return ORB_NET_ERR_NOMEM;
    }

    *out_len = enc_len;
    return ORB_NET_OK;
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

    size_t out_cap = max_jpeg_bytes ? max_jpeg_bytes : (256U * 1024U);
    if (out_cap < 64U * 1024U) out_cap = 64U * 1024U;
    uint8_t *jbuf = (uint8_t *)orb_net_malloc(out_cap);
    if (!jbuf) return ORB_NET_ERR_NOMEM;

    uint8_t q = quality ? quality : 88;
    int enc_len = 0;
    int rc = ORB_NET_ERR_IO;
    bool need_fallback = false;

    for (int attempt = 0; attempt < 5; attempt++) {
        bool overflow = false;
        rc = transcode_png_streaming_pass(png_data, png_len, target_w, target_h,
                                          q, jbuf, out_cap, &enc_len, &overflow);
        if (rc == ORB_NET_ERR_UNSUPPORTED) {
            need_fallback = true;
            break;
        }
        if (rc == ORB_NET_OK && (max_jpeg_bytes == 0 || (size_t)enc_len <= max_jpeg_bytes)) {
            break;
        }
        if (!overflow && rc != ORB_NET_OK) {
            break;
        }
        if (q <= 55) {
            if (rc == ORB_NET_OK && max_jpeg_bytes > 0 && (size_t)enc_len > max_jpeg_bytes) {
                rc = ORB_NET_ERR_NOMEM;
            }
            break;
        }
        q = (uint8_t)(q > 10 ? q - 10 : 55);
    }

    if (need_fallback) {
        rc = transcode_png_full_fallback(png_data, png_len, target_w, target_h,
                                         quality ? quality : 88, max_jpeg_bytes,
                                         jbuf, out_cap, &enc_len);
    }

    if (rc != ORB_NET_OK || enc_len <= 0) {
        orb_net_free(jbuf);
        return (rc != ORB_NET_OK) ? rc : ORB_NET_ERR_IO;
    }

    /* Shrink output buffer from 256 KB cap down to actual JPEG size (~80-110 KB) */
    if ((size_t)enc_len < out_cap) {
        uint8_t *shrunk = (uint8_t *)orb_net_realloc(jbuf, (size_t)enc_len);
        if (shrunk) {
            jbuf = shrunk;
        }
    }

    *out_jpeg = jbuf;
    *out_jpeg_len = (size_t)enc_len;
    return ORB_NET_OK;
}
