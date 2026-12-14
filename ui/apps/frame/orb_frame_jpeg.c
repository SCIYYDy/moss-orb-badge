#include "orb_frame_jpeg.h"
#include "lvgl.h"
#include "src/libs/tjpgd/tjpgd.h"

#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
static const char *TAG = "orb_frame_jpeg";
#define FJPG_LOGW(fmt, ...) ESP_LOGW(TAG, fmt, ##__VA_ARGS__)
#else
#define FJPG_LOGW(fmt, ...) ((void)0)
#endif

void *orb_frame_psram_malloc(size_t size)
{
    if (size == 0) return NULL;
#ifdef ESP_PLATFORM
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) p = malloc(size);
    return p;
#else
    return malloc(size);
#endif
}

void *orb_frame_psram_calloc(size_t count, size_t size)
{
    size_t total = count * size;
    void *p = orb_frame_psram_malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void orb_frame_psram_free(void *ptr)
{
    if (!ptr) return;
#ifdef ESP_PLATFORM
    heap_caps_free(ptr);
#else
    free(ptr);
#endif
}

/* 8x8 Bayer ordered dithering matrix (0..63) to eliminate RGB565 sky gradient banding */
static const uint8_t s_bayer8[8][8] = {
    {  0, 32,  8, 40,  2, 34, 10, 42 },
    { 48, 16, 56, 24, 50, 18, 58, 26 },
    { 12, 44,  4, 36, 14, 46,  6, 38 },
    { 60, 28, 52, 20, 62, 30, 54, 22 },
    {  3, 35, 11, 43,  1, 33,  9, 41 },
    { 51, 19, 59, 27, 49, 17, 57, 25 },
    { 15, 47,  7, 39, 13, 45,  5, 37 },
    { 63, 31, 55, 23, 61, 29, 53, 21 },
};

static inline uint32_t div255_u32(uint32_t x)
{
    return ((x + 1u) + ((x + 1u) >> 8)) >> 8;
}

static inline uint16_t pack_rgb565_dither(uint8_t r, uint8_t g, uint8_t b, uint32_t x, uint32_t y)
{
    uint32_t d  = (uint32_t)s_bayer8[y & 7u][x & 7u] << 2; /* 0..252 */
    uint32_t r5 = div255_u32((uint32_t)r * 31u + d);
    uint32_t g6 = div255_u32((uint32_t)g * 63u + d);
    uint32_t b5 = div255_u32((uint32_t)b * 31u + d);
    return (uint16_t)((r5 << 11) | (g6 << 5) | b5);
}

typedef struct {
    const uint8_t *src;
    size_t         src_len;
    size_t         src_pos;
    uint16_t      *dst_565;
    uint8_t       *dst_rgb888; /* Optional 24-bit staging for non-512 resize before dither */
    uint16_t       dst_w;
    uint16_t       dst_h;
} jpeg_mem_ctx_t;

static size_t jpeg_in_cb(JDEC *jd, uint8_t *buff, size_t nbyte)
{
    jpeg_mem_ctx_t *ctx = (jpeg_mem_ctx_t *)jd->device;
    size_t remain = (ctx->src_pos < ctx->src_len) ? (ctx->src_len - ctx->src_pos) : 0;
    if (nbyte > remain) nbyte = remain;
    if (buff && nbyte > 0) {
        memcpy(buff, ctx->src + ctx->src_pos, nbyte);
    }
    ctx->src_pos += nbyte;
    return nbyte;
}

static int jpeg_out_cb(JDEC *jd, void *bitmap, JRECT *rect)
{
    jpeg_mem_ctx_t *ctx = (jpeg_mem_ctx_t *)jd->device;
    const uint8_t *bgr = (const uint8_t *)bitmap;
    uint16_t rw = (uint16_t)(rect->right - rect->left + 1u);

    if (ctx->dst_rgb888) {
        for (uint16_t y = rect->top; y <= rect->bottom; y++) {
            if (y >= ctx->dst_h) break;
            uint8_t *row = ctx->dst_rgb888 + ((size_t)y * ctx->dst_w + rect->left) * 3u;
            const uint8_t *sp = bgr + (size_t)(y - rect->top) * rw * 3u;
            uint16_t x_end = rect->right < ctx->dst_w ? rect->right : (uint16_t)(ctx->dst_w - 1u);
            for (uint16_t x = rect->left; x <= x_end; x++) {
                /* LVGL's bundled tjpgd outputs BGR888 (sp[0]=B, sp[1]=G, sp[2]=R) */
                row[0] = sp[2];
                row[1] = sp[1];
                row[2] = sp[0];
                row += 3;
                sp += 3;
            }
        }
        return 1;
    }

    for (uint16_t y = rect->top; y <= rect->bottom; y++) {
        if (y >= ctx->dst_h) break;
        uint16_t *row = ctx->dst_565 + (size_t)y * ctx->dst_w;
        const uint8_t *sp = bgr + (size_t)(y - rect->top) * rw * 3u;
        uint16_t x_end = rect->right < ctx->dst_w ? rect->right : (uint16_t)(ctx->dst_w - 1u);
        for (uint16_t x = rect->left; x <= x_end; x++) {
            /* LVGL's bundled tjpgd outputs BGR888 (sp[0]=B, sp[1]=G, sp[2]=R) */
            row[x] = pack_rgb565_dither(sp[2], sp[1], sp[0], x, y);
            sp += 3;
        }
    }
    return 1;
}

static void scale_square_rgb888_to_512_dither(const uint8_t *src, uint16_t sw, uint16_t sh, uint16_t *dst)
{
    uint16_t side = sw < sh ? sw : sh;
    uint16_t off_x = (uint16_t)((sw - side) / 2u);
    uint16_t off_y = (uint16_t)((sh - side) / 2u);

    uint32_t step = ((uint32_t)(side - 1u) << 16) / 511u;

    for (uint32_t dy = 0; dy < 512u; dy++) {
        uint32_t sy_q16 = dy * step;
        uint32_t sy0 = (sy_q16 >> 16) + off_y;
        uint32_t sy1 = (sy0 + 1u < sh) ? (sy0 + 1u) : (sh - 1u);
        uint32_t fy  = (sy_q16 >> 8) & 0xFFu;
        uint32_t ify = 256u - fy;

        const uint8_t *r0 = src + (size_t)sy0 * sw * 3u;
        const uint8_t *r1 = src + (size_t)sy1 * sw * 3u;
        uint16_t *out = dst + (size_t)dy * 512u;

        for (uint32_t dx = 0; dx < 512u; dx++) {
            uint32_t sx_q16 = dx * step;
            uint32_t sx0 = (sx_q16 >> 16) + off_x;
            uint32_t sx1 = (sx0 + 1u < sw) ? (sx0 + 1u) : (sw - 1u);
            uint32_t fx  = (sx_q16 >> 8) & 0xFFu;
            uint32_t ifx = 256u - fx;

            uint32_t w00 = ifx * ify;
            uint32_t w10 = fx  * ify;
            uint32_t w01 = ifx * fy;
            uint32_t w11 = fx  * fy;

            const uint8_t *p00 = r0 + (size_t)sx0 * 3u;
            const uint8_t *p10 = r0 + (size_t)sx1 * 3u;
            const uint8_t *p01 = r1 + (size_t)sx0 * 3u;
            const uint8_t *p11 = r1 + (size_t)sx1 * 3u;

            uint8_t r8 = (uint8_t)((p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 32768u) >> 16);
            uint8_t g8 = (uint8_t)((p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 32768u) >> 16);
            uint8_t b8 = (uint8_t)((p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 32768u) >> 16);
            out[dx] = pack_rgb565_dither(r8, g8, b8, dx, dy);
        }
    }
}

static void scale_square_rgb565_to_512(const uint16_t *src, uint16_t sw, uint16_t sh, uint16_t *dst)
{
    uint16_t side = sw < sh ? sw : sh;
    uint16_t off_x = (uint16_t)((sw - side) / 2u);
    uint16_t off_y = (uint16_t)((sh - side) / 2u);

    /* Fixed-point Q16 bilinear resample with 8x8 Bayer ordered dithering */
    uint32_t step = ((uint32_t)(side - 1u) << 16) / 511u;

    for (uint32_t dy = 0; dy < 512u; dy++) {
        uint32_t sy_q16 = dy * step;
        uint32_t sy0 = (sy_q16 >> 16) + off_y;
        uint32_t sy1 = (sy0 + 1u < sh) ? (sy0 + 1u) : (sh - 1u);
        uint32_t fy  = (sy_q16 >> 8) & 0xFFu;
        uint32_t ify = 256u - fy;

        const uint16_t *r0 = src + (size_t)sy0 * sw;
        const uint16_t *r1 = src + (size_t)sy1 * sw;
        uint16_t *out = dst + (size_t)dy * 512u;

        for (uint32_t dx = 0; dx < 512u; dx++) {
            uint32_t sx_q16 = dx * step;
            uint32_t sx0 = (sx_q16 >> 16) + off_x;
            uint32_t sx1 = (sx0 + 1u < sw) ? (sx0 + 1u) : (sw - 1u);
            uint32_t fx  = (sx_q16 >> 8) & 0xFFu;
            uint32_t ifx = 256u - fx;

            uint16_t c00 = r0[sx0], c10 = r0[sx1];
            uint16_t c01 = r1[sx0], c11 = r1[sx1];

            uint32_t w00 = ifx * ify;
            uint32_t w10 = fx  * ify;
            uint32_t w01 = ifx * fy;
            uint32_t w11 = fx  * fy;

            uint32_t d = (uint32_t)s_bayer8[dy & 7u][dx & 7u] << 10;
            uint32_t r = (((c00 >> 11) * w00 + (c10 >> 11) * w10 +
                           (c01 >> 11) * w01 + (c11 >> 11) * w11) + d) >> 16;
            uint32_t g = ((((c00 >> 5) & 0x3Fu) * w00 + ((c10 >> 5) & 0x3Fu) * w10 +
                           ((c01 >> 5) & 0x3Fu) * w01 + ((c11 >> 5) & 0x3Fu) * w11) + d) >> 16;
            uint32_t b = (((c00 & 0x1Fu) * w00 + (c10 & 0x1Fu) * w10 +
                           (c01 & 0x1Fu) * w01 + (c11 & 0x1Fu) * w11) + d) >> 16;
            if (r > 31u) r = 31u;
            if (g > 63u) g = 63u;
            if (b > 31u) b = 31u;
            out[dx] = (uint16_t)((r << 11) | (g << 5) | b);
        }
    }
}

bool orb_frame_jpeg_decode_512(const uint8_t *jpeg_data, size_t jpeg_size, uint16_t *dst_512)
{
    if (!jpeg_data || jpeg_size < 4 || !dst_512) {
        return false;
    }

    const size_t pool_sz = 8192u;
    void *pool = malloc(pool_sz);
    if (!pool) return false;

    jpeg_mem_ctx_t ctx = {
        .src = jpeg_data,
        .src_len = jpeg_size,
        .src_pos = 0,
        .dst_565 = dst_512,
        .dst_rgb888 = NULL,
        .dst_w = 512u,
        .dst_h = 512u,
    };

    JDEC jd;
    JRESULT res = jd_prepare(&jd, jpeg_in_cb, pool, pool_sz, &ctx);
    if (res != JDR_OK || jd.width == 0 || jd.height == 0) {
        FJPG_LOGW("jd_prepare failed: res=%d w=%u h=%u len=%u",
                  (int)res, (unsigned)jd.width, (unsigned)jd.height, (unsigned)jpeg_size);
        free(pool);
        return false;
    }

    uint8_t  *tmp_rgb = NULL;
    uint16_t *tmp_565 = NULL;
    if (jd.width != 512u || jd.height != 512u) {
        if (jd.width > 1024u || jd.height > 1024u) {
            FJPG_LOGW("JPEG dimensions unsupported: %ux%u", (unsigned)jd.width, (unsigned)jd.height);
            free(pool);
            return false;
        }
        /* Keep full 24-bit RGB888 during resize when size is modest (<= 640^2) to prevent double quantization */
        if ((uint32_t)jd.width * (uint32_t)jd.height <= 640u * 640u) {
            tmp_rgb = (uint8_t *)orb_frame_psram_malloc((size_t)jd.width * (size_t)jd.height * 3u);
        }
        if (tmp_rgb) {
            ctx.dst_rgb888 = tmp_rgb;
            ctx.dst_565 = NULL;
        } else {
            tmp_565 = (uint16_t *)orb_frame_psram_malloc((size_t)jd.width * (size_t)jd.height * sizeof(uint16_t));
            if (!tmp_565) {
                FJPG_LOGW("JPEG resize staging OOM (%ux%u)", (unsigned)jd.width, (unsigned)jd.height);
                free(pool);
                return false;
            }
            ctx.dst_565 = tmp_565;
        }
        ctx.dst_w = jd.width;
        ctx.dst_h = jd.height;
    }

    res = jd_decomp(&jd, jpeg_out_cb, 0);
    free(pool);

    if (res != JDR_OK) {
        FJPG_LOGW("jd_decomp failed: res=%d (%ux%u len=%u)",
                  (int)res, (unsigned)jd.width, (unsigned)jd.height, (unsigned)jpeg_size);
        orb_frame_psram_free(tmp_rgb);
        orb_frame_psram_free(tmp_565);
        return false;
    }

    if (tmp_rgb) {
        scale_square_rgb888_to_512_dither(tmp_rgb, jd.width, jd.height, dst_512);
        orb_frame_psram_free(tmp_rgb);
    } else if (tmp_565) {
        scale_square_rgb565_to_512(tmp_565, jd.width, jd.height, dst_512);
        orb_frame_psram_free(tmp_565);
    }

    return true;
}
