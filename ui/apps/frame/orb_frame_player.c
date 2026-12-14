#include "orb_frame_player.h"
#include "orb_frame_jpeg.h"
#include "orb_orb_art.h"
#include "orb_theme.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#endif

struct orb_frame_player {
    orb_media_reader_t reader;
    orb_media_meta_t   meta;
    bool               has_file;
    bool               fallback_loaded;

    uint16_t *front_buf;     /**< 512x512 RGB565 currently displayed (PSRAM) */
    uint16_t *prefetch_buf;  /**< 512x512 RGB565 next-frame decode target (PSRAM, lazy) */
    uint8_t  *io_buf;        /**< Compressed frame read buffer (PSRAM) */
    size_t    io_cap;

    uint16_t  cur_frame;
    uint16_t  prefetch_frame;
    bool      prefetch_ready;
    bool      prefetch_pending;
    uint32_t  frame_accum_ms;
    uint32_t  frame_interval_ms;

#ifdef ESP_PLATFORM
    TaskHandle_t      worker_task;
    SemaphoreHandle_t req_sem;
    SemaphoreHandle_t done_sem;
    SemaphoreHandle_t exit_sem;
    volatile bool     stop_worker;
#endif
};

static bool ensure_io_buf(orb_frame_player_t *p, size_t need)
{
    if (need <= p->io_cap && p->io_buf) return true;
    orb_frame_psram_free(p->io_buf);
    p->io_buf = (uint8_t *)orb_frame_psram_malloc(need);
    p->io_cap = p->io_buf ? need : 0;
    return p->io_buf != NULL;
}

static bool decode_frame_into(orb_frame_player_t *p, uint16_t idx, uint16_t *dst_512)
{
    if (!p->has_file || !p->reader.open || idx >= p->reader.header.frame_count) {
        return false;
    }
    size_t fsz = p->reader.index[idx].size;
    if (!ensure_io_buf(p, fsz)) return false;

    size_t got = 0;
    if (orb_media_read_frame(&p->reader, idx, p->io_buf, p->io_cap, &got) != ORB_MEDIA_OK) {
        return false;
    }
    return orb_frame_jpeg_decode_512(p->io_buf, got, dst_512);
}

#ifdef ESP_PLATFORM
static void prefetch_worker_task(void *arg)
{
    orb_frame_player_t *p = (orb_frame_player_t *)arg;
    for (;;) {
        if (xSemaphoreTake(p->req_sem, portMAX_DELAY) != pdTRUE) continue;
        if (p->stop_worker) break;

        bool ok = decode_frame_into(p, p->prefetch_frame, p->prefetch_buf);
        p->prefetch_ready = ok;
        xSemaphoreGive(p->done_sem);
    }
    if (p->exit_sem) {
        xSemaphoreGive(p->exit_sem);
    }
    vTaskDelete(NULL);
}

static void stop_worker(orb_frame_player_t *p)
{
    if (p->worker_task) {
        p->stop_worker = true;
        xSemaphoreGive(p->req_sem);
        if (p->exit_sem) {
            (void)xSemaphoreTake(p->exit_sem, pdMS_TO_TICKS(3000));
        }
        p->worker_task = NULL;
    }
    if (p->req_sem)  { vSemaphoreDelete(p->req_sem);  p->req_sem  = NULL; }
    if (p->done_sem) { vSemaphoreDelete(p->done_sem); p->done_sem = NULL; }
    if (p->exit_sem) { vSemaphoreDelete(p->exit_sem); p->exit_sem = NULL; }
    p->stop_worker = false;
    p->prefetch_pending = false;
    p->prefetch_ready = false;
}

static void start_worker_if_needed(orb_frame_player_t *p)
{
    if (p->worker_task) return;
    p->req_sem  = xSemaphoreCreateBinary();
    p->done_sem = xSemaphoreCreateBinary();
    p->exit_sem = xSemaphoreCreateBinary();
    p->stop_worker = false;
    if (p->req_sem && p->done_sem && p->exit_sem) {
        if (xTaskCreate(prefetch_worker_task, "orb_prefetch", 6144, p,
                        tskIDLE_PRIORITY + 2, &p->worker_task) == pdPASS) {
            return;
        }
    }
    stop_worker(p);
}
#endif

static void request_prefetch_next(orb_frame_player_t *p)
{
    if (!p->has_file || p->reader.header.frame_count <= 1 || !p->prefetch_buf) return;
    p->prefetch_frame = (uint16_t)((p->cur_frame + 1u) % p->reader.header.frame_count);
    p->prefetch_ready = false;
    p->prefetch_pending = true;
#ifdef ESP_PLATFORM
    if (p->worker_task) {
        while (xSemaphoreTake(p->done_sem, 0) == pdTRUE) { /* drain any stale token */ }
        xSemaphoreGive(p->req_sem);
        return;
    }
#endif
}

orb_frame_player_t *orb_frame_player_create(void)
{
    orb_frame_player_t *p = (orb_frame_player_t *)calloc(1, sizeof(orb_frame_player_t));
    if (!p) return NULL;
    orb_media_meta_defaults(&p->meta);

    p->front_buf = (uint16_t *)orb_frame_psram_calloc(512u * 512u, sizeof(uint16_t));
    if (!p->front_buf) {
        free(p);
        return NULL;
    }
    return p;
}

void orb_frame_player_destroy(orb_frame_player_t *p)
{
    if (!p) return;
#ifdef ESP_PLATFORM
    stop_worker(p);
#endif
    orb_media_close(&p->reader);
    orb_frame_psram_free(p->front_buf);
    orb_frame_psram_free(p->prefetch_buf);
    orb_frame_psram_free(p->io_buf);
    free(p);
}

static inline float fb_clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

static inline float fb_smoothstep(float e0, float e1, float x)
{
    float t = fb_clamp01((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

/* Fast exp(-x) for x >= 0 via base-2 range reduction (<0.05% error, far below RGB565 LSB). */
static inline float fb_fast_expf_neg(float x)
{
    if (x <= 0.0f) return 1.0f;
    if (x >= 16.0f) return 0.0f;
    float y = x * 1.44269504f;
    int k = (int)y;
    float f = y - (float)k;
    float p = 1.0f + f * (-0.693147f + f * (0.240226f - f * 0.0520f));
    union { uint32_t u; float f; } scale;
    scale.u = (uint32_t)(127 - k) << 23;
    return p * scale.f;
}

/* 256-entry sin LUT in Flash (.rodata, 0 B stack/RAM) for fast procedural clouds & ripples */
static const int16_t k_fb_sin256[256] = {
         0,    804,   1608,   2410,   3212,   4011,   4808,   5602,
      6393,   7179,   7962,   8739,   9512,  10278,  11039,  11793,
     12539,  13279,  14010,  14732,  15446,  16151,  16846,  17530,
     18204,  18868,  19519,  20159,  20787,  21403,  22005,  22594,
     23170,  23731,  24279,  24811,  25329,  25832,  26319,  26790,
     27245,  27683,  28105,  28510,  28898,  29268,  29621,  29956,
     30273,  30571,  30852,  31113,  31356,  31580,  31785,  31971,
     32137,  32285,  32412,  32521,  32609,  32678,  32728,  32757,
     32767,  32757,  32728,  32678,  32609,  32521,  32412,  32285,
     32137,  31971,  31785,  31580,  31356,  31113,  30852,  30571,
     30273,  29956,  29621,  29268,  28898,  28510,  28105,  27683,
     27245,  26790,  26319,  25832,  25329,  24811,  24279,  23731,
     23170,  22594,  22005,  21403,  20787,  20159,  19519,  18868,
     18204,  17530,  16846,  16151,  15446,  14732,  14010,  13279,
     12539,  11793,  11039,  10278,   9512,   8739,   7962,   7179,
      6393,   5602,   4808,   4011,   3212,   2410,   1608,    804,
         0,   -804,  -1608,  -2410,  -3212,  -4011,  -4808,  -5602,
     -6393,  -7179,  -7962,  -8739,  -9512, -10278, -11039, -11793,
    -12539, -13279, -14010, -14732, -15446, -16151, -16846, -17530,
    -18204, -18868, -19519, -20159, -20787, -21403, -22005, -22594,
    -23170, -23731, -24279, -24811, -25329, -25832, -26319, -26790,
    -27245, -27683, -28105, -28510, -28898, -29268, -29621, -29956,
    -30273, -30571, -30852, -31113, -31356, -31580, -31785, -31971,
    -32137, -32285, -32412, -32521, -32609, -32678, -32728, -32757,
    -32767, -32757, -32728, -32678, -32609, -32521, -32412, -32285,
    -32137, -31971, -31785, -31580, -31356, -31113, -30852, -30571,
    -30273, -29956, -29621, -29268, -28898, -28510, -28105, -27683,
    -27245, -26790, -26319, -25832, -25329, -24811, -24279, -23731,
    -23170, -22594, -22005, -21403, -20787, -20159, -19519, -18868,
    -18204, -17530, -16846, -16151, -15446, -14732, -14010, -13279,
    -12539, -11793, -11039, -10278,  -9512,  -8739,  -7962,  -7179,
     -6393,  -5602,  -4808,  -4011,  -3212,  -2410,  -1608,   -804,
};

static inline float fb_sin_u8(uint32_t idx)
{
    return (float)k_fb_sin256[idx & 255u] * (1.0f / 32767.0f);
}

static inline float fb_hash2(int32_t ix, int32_t iy)
{
    uint32_t h = (uint32_t)ix * 374761393u + (uint32_t)iy * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (float)((h ^ (h >> 16)) & 0xFFFFu) * (1.0f / 65535.0f);
}

static inline float fb_vnoise(float x, float y)
{
    int32_t ix = (int32_t)floorf(x);
    int32_t iy = (int32_t)floorf(y);
    float fx = x - (float)ix;
    float fy = y - (float)iy;
    float ux = fx * fx * (3.0f - 2.0f * fx);
    float uy = fy * fy * (3.0f - 2.0f * fy);
    float a  = fb_hash2(ix,     iy);
    float b  = fb_hash2(ix + 1, iy);
    float c  = fb_hash2(ix,     iy + 1);
    float d  = fb_hash2(ix + 1, iy + 1);
    float ab = a + (b - a) * ux;
    float cd = c + (d - c) * ux;
    return ab + (cd - ab) * uy;
}

static void render_fallback_sunset_512_dither(uint16_t *dst_512)
{
    static const uint8_t bayer8[8][8] = {
        {  0, 32,  8, 40,  2, 34, 10, 42 },
        { 48, 16, 56, 24, 50, 18, 58, 26 },
        { 12, 44,  4, 36, 14, 46,  6, 38 },
        { 60, 28, 52, 20, 62, 30, 54, 22 },
        {  3, 35, 11, 43,  1, 33,  9, 41 },
        { 51, 19, 59, 27, 49, 17, 57, 25 },
        { 15, 47,  7, 39, 13, 45,  5, 37 },
        { 63, 31, 55, 23, 61, 29, 53, 21 },
    };
    const float s0[3] = { 0.890f, 0.376f, 0.388f }; /* Deep warm coral twilight zenith */
    const float s1[3] = { 0.992f, 0.659f, 0.451f }; /* Luminous sunset peach-gold */
    const float s2[3] = { 0.725f, 0.376f, 0.745f }; /* Soft evening orchid */
    const float s3[3] = { 0.212f, 0.118f, 0.384f }; /* Deep twilight indigo */

    const float inv_511     = 1.0f / 511.0f;
    const float sun_cx      = 0.67f;
    const float sun_cy      = 0.31f;
    const float sun_r_in2   = 0.072f * 0.072f;
    const float sun_r_out2  = 0.082f * 0.082f;
    const float sun_glow_r2 = 0.28f;

    for (uint32_t y = 0; y < 512u; y++) {
        uint16_t *drow = dst_512 + (size_t)y * 512u;
        const uint8_t *brow = bayer8[y & 7u];
        float ty = (float)y * inv_511;

        /* Base twilight sky gradient */
        float sky[3];
        if (ty < 0.34f) {
            float u = ty * (1.0f / 0.34f);
            for (int c = 0; c < 3; c++) sky[c] = s0[c] + (s1[c] - s0[c]) * u;
        } else if (ty < 0.62f) {
            float u = (ty - 0.34f) * (1.0f / 0.28f);
            for (int c = 0; c < 3; c++) sky[c] = s1[c] + (s2[c] - s1[c]) * u;
        } else {
            float u = (ty - 0.62f) * (1.0f / 0.38f);
            for (int c = 0; c < 3; c++) sky[c] = s2[c] + (s3[c] - s2[c]) * u;
        }

        float sdy  = ty - sun_cy;
        float sdy2 = sdy * sdy;
        bool row_has_glow   = (sdy2 < sun_glow_r2);
        bool row_has_sun    = (sdy2 < sun_r_out2);
        float cloud_env     = fb_smoothstep(0.05f, 0.17f, ty) * (1.0f - fb_smoothstep(0.50f, 0.66f, ty));
        bool row_has_clouds = (cloud_env > 0.005f);
        bool row_has_mtn    = (ty >= 0.50f && ty <= 0.72f);
        bool row_has_water  = (ty >= 0.655f);

        float cy1 = ty * 13.5f + 1.7f;
        float cy2 = ty * 27.0f + 4.3f;
        float cy3 = ty * 54.0f + 9.1f;

        for (uint32_t x = 0; x < 512u; x++) {
            float tx = (float)x * inv_511;
            float r = sky[0], g = sky[1], b = sky[2];

            /* 1. Radiant sunset glow & sun disc */
            float sdx = tx - sun_cx;
            float sdist2 = sdx * sdx + sdy2;
            if (row_has_glow && sdist2 < sun_glow_r2) {
                float glow = fb_fast_expf_neg(sdist2 * 20.0f) * 0.42f;
                r += 1.000f * glow;
                g += 0.855f * glow;
                b += 0.580f * glow;
                if (row_has_sun && sdist2 < sun_r_out2) {
                    float sun = (sdist2 <= sun_r_in2)
                              ? 1.0f
                              : (1.0f - fb_smoothstep(0.072f, 0.082f, sqrtf(sdist2)));
                    r = r + (1.000f - r) * sun;
                    g = g + (0.918f - g) * sun;
                    b = b + (0.720f - b) * sun;
                }
            }

            /* 2. Horizontally stretched organic 3-octave fBm sunset cloud ribbons */
            if (row_has_clouds) {
                float cx1 = tx * 6.8f + 2.1f;
                float n1  = fb_vnoise(cx1, cy1);
                float n2  = fb_vnoise(cx1 * 2.1f + 3.7f + 0.55f * n1, cy2);
                float n3  = fb_vnoise(cx1 * 4.2f + 7.9f, cy3);
                float fbm = 0.48f * n1 + 0.34f * n2 + 0.18f * n3;
                float density = fb_smoothstep(0.38f, 0.68f, fbm) * cloud_env;
                /* Keep bright sun disc clear & softly veiled rather than occluded */
                if (sdist2 < 0.030f) {
                    density *= (0.30f + 0.70f * fb_smoothstep(0.005f, 0.030f, sdist2));
                }
                if (density > 0.003f) {
                    /* Sunlit golden-cream rim vs rich dusk coral-plum underside for crisp cloud drift */
                    float n_above  = fb_vnoise(cx1 * 2.1f + 3.7f, cy2 - 0.60f);
                    float sun_prox = fb_fast_expf_neg(sdist2 * 4.0f);
                    float rim_lit  = fb_clamp01(0.36f + 0.68f * (n2 - n_above + 0.22f) + 0.40f * sun_prox);
                    float cr = 0.44f + 0.56f * rim_lit;
                    float cg = 0.19f + 0.75f * rim_lit;
                    float cb = 0.46f + 0.36f * rim_lit;
                    float a  = density * 0.84f;
                    r += (cr - r) * a;
                    g += (cg - g) * a;
                    b += (cb - b) * a;
                }
            }

            /* 3. Layered twilight mountain silhouettes with warm sunset rim & mist */
            if (row_has_mtn) {
                float h_back = 0.600f
                             - 0.056f * fb_sin_u8((x * 3u) >> 2)
                             - 0.024f * fb_sin_u8((x * 2u) + 88u)
                             - 0.016f * (fb_vnoise(tx * 11.0f + 1.4f, 0.5f) - 0.5f);
                if (ty > h_back - 0.009f) {
                    float m1  = fb_smoothstep(h_back - 0.007f, h_back + 0.006f, ty);
                    float rim = fb_clamp01(1.0f - (ty - h_back) * 32.0f) * m1;
                    float mr  = 0.205f + 0.24f * rim;
                    float mg  = 0.122f + 0.12f * rim;
                    float mb  = 0.365f + 0.07f * rim;
                    r += (mr - r) * m1;
                    g += (mg - g) * m1;
                    b += (mb - b) * m1;
                }

                float h_front = 0.642f
                              - 0.044f * fb_sin_u8(((x * 7u) >> 3) + 150u)
                              - 0.020f * (fb_vnoise(tx * 9.0f + 4.2f, 2.5f) - 0.5f);
                if (ty > h_front - 0.009f) {
                    float m2   = fb_smoothstep(h_front - 0.006f, h_front + 0.006f, ty);
                    float mist = fb_smoothstep(0.625f, 0.675f, ty) * 0.20f;
                    float mr   = 0.125f + 0.35f * mist;
                    float mg   = 0.082f + 0.20f * mist;
                    float mb   = 0.245f + 0.32f * mist;
                    r += (mr - r) * m2;
                    g += (mg - g) * m2;
                    b += (mb - b) * m2;
                }
            }

            /* 4. Serene twilight lake with organic horizontal golden water ripples */
            if (row_has_water) {
                float shore = 0.672f + 0.003f * fb_sin_u8((x * 3u) >> 1);
                if (ty > shore - 0.006f) {
                    float wm    = fb_smoothstep(shore - 0.005f, shore + 0.008f, ty);
                    float depth = fb_clamp01((ty - shore) * 3.1f);
                    /* Perspective-foreshortened horizontal ripple bands (wide in X, crisp in Y) */
                    float wy = depth * (24.0f - 8.0f * depth);
                    float w1 = fb_vnoise(tx * 6.5f + 1.3f,  wy * 1.1f + 0.7f);
                    float w2 = fb_vnoise(tx * 15.0f + 5.7f, wy * 2.4f + 3.1f);
                    float rip = 0.60f * w1 + 0.40f * w2;

                    /* Shimmering golden sunset path reflected vertically under the sun */
                    float wobble  = (w1 - 0.5f) * 0.055f;
                    float sun_dx  = (tx - sun_cx + wobble) / (0.11f + 0.22f * depth);
                    float sun_col = fb_fast_expf_neg(sun_dx * sun_dx * 2.6f);
                    float glint   = sun_col * fb_smoothstep(0.36f, 0.76f, rip);

                    /* Soft coral-orchid sky reflection ribbons across entire lake width */
                    float sky_ref = fb_smoothstep(0.40f, 0.80f, rip) * (1.0f - 0.45f * depth);
                    float wr = 0.128f + 0.310f * sky_ref + 0.84f * glint;
                    float wg = 0.080f + 0.165f * sky_ref + 0.62f * glint;
                    float wb = 0.258f + 0.235f * sky_ref + 0.26f * glint;
                    r += (wr - r) * wm;
                    g += (wg - g) * wm;
                    b += (wb - b) * wm;
                }
            }

            float d = (float)brow[x & 7u] * (1.0f / 64.0f);
            uint32_t r5 = (uint32_t)(fb_clamp01(r) * 31.0f + d);
            uint32_t g6 = (uint32_t)(fb_clamp01(g) * 63.0f + d);
            uint32_t b5 = (uint32_t)(fb_clamp01(b) * 31.0f + d);
            if (r5 > 31u) r5 = 31u;
            if (g6 > 63u) g6 = 63u;
            if (b5 > 31u) b5 = 31u;
            drow[x] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
        }
    }
}

void orb_frame_player_load_fallback(orb_frame_player_t *p)
{
    if (!p || !p->front_buf) return;
#ifdef ESP_PLATFORM
    stop_worker(p);
#endif
    orb_media_close(&p->reader);
    p->has_file = false;
    p->cur_frame = 0;
    p->frame_accum_ms = 0;
    p->frame_interval_ms = 0;
    orb_media_meta_defaults(&p->meta);

    if (!p->fallback_loaded) {
        /* Render 512x512 sunset sky natively with 8x8 Bayer ordered dithering (zero sky banding) */
        render_fallback_sunset_512_dither(p->front_buf);
        p->fallback_loaded = true;
    }
}

bool orb_frame_player_load_orbm(orb_frame_player_t *p, const char *path)
{
    if (!p || !path) return false;
#ifdef ESP_PLATFORM
    stop_worker(p);
#endif
    orb_media_close(&p->reader);
    p->has_file = false;

    if (orb_media_open(&p->reader, path, true) != ORB_MEDIA_OK) {
        return false;
    }
    p->has_file = true;
    p->meta = p->reader.meta;
    p->cur_frame = 0;
    p->frame_accum_ms = 0;
    p->frame_interval_ms = (p->reader.header.frame_count > 1 && p->reader.header.fps_x100 > 0)
                         ? (100000u / p->reader.header.fps_x100)
                         : 0u;

    /* Find max frame size for reusable read buffer */
    size_t max_fsz = 0;
    for (uint16_t i = 0; i < p->reader.header.frame_count; i++) {
        if (p->reader.index[i].size > max_fsz) max_fsz = p->reader.index[i].size;
    }
    if (max_fsz == 0 || max_fsz > ORBM_MAX_FRAME_BYTES || !ensure_io_buf(p, max_fsz)) {
        orb_media_close(&p->reader);
        p->has_file = false;
        return false;
    }

    p->fallback_loaded = false;
    if (!decode_frame_into(p, 0, p->front_buf)) {
        orb_media_close(&p->reader);
        p->has_file = false;
        return false;
    }

    /* Multi-frame: allocate second PSRAM buffer and start prefetching frame 1 */
    if (p->reader.header.frame_count > 1) {
        if (!p->prefetch_buf) {
            p->prefetch_buf = (uint16_t *)orb_frame_psram_calloc(512u * 512u, sizeof(uint16_t));
        }
        if (p->prefetch_buf) {
#ifdef ESP_PLATFORM
            start_worker_if_needed(p);
#endif
            request_prefetch_next(p);
        }
    }
    return true;
}

bool orb_frame_player_load_jpeg_mem(orb_frame_player_t *p, const uint8_t *jpeg_data, size_t jpeg_size)
{
    if (!p || !jpeg_data || jpeg_size == 0) return false;
#ifdef ESP_PLATFORM
    stop_worker(p);
#endif
    orb_media_close(&p->reader);
    p->has_file = false;
    p->fallback_loaded = false;
    p->cur_frame = 0;
    p->frame_accum_ms = 0;
    p->frame_interval_ms = 0;
    return orb_frame_jpeg_decode_512(jpeg_data, jpeg_size, p->front_buf);
}

bool orb_frame_player_tick(orb_frame_player_t *p, uint32_t dt_ms)
{
    if (!p || !p->has_file || p->reader.header.frame_count <= 1 || p->frame_interval_ms == 0) {
        return false;
    }

#ifndef ESP_PLATFORM
    /* Simulator synchronous prefetch into back buffer before swap deadline */
    if (p->prefetch_pending && !p->prefetch_ready && p->prefetch_buf) {
        p->prefetch_ready = decode_frame_into(p, p->prefetch_frame, p->prefetch_buf);
        p->prefetch_pending = false;
    }
#endif

    p->frame_accum_ms += dt_ms;
    if (p->frame_accum_ms < p->frame_interval_ms) {
        return false;
    }

#ifdef ESP_PLATFORM
    /* Wait non-blocking if worker hasn't finished yet (keep current frame, don't stall UI) */
    if (p->worker_task && p->prefetch_pending) {
        if (xSemaphoreTake(p->done_sem, 0) != pdTRUE) {
            return false;
        }
        p->prefetch_pending = false;
    }
#endif

    if (!p->prefetch_ready || !p->prefetch_buf) {
        return false;
    }

    /* O(1) buffer pointer swap */
    uint16_t *tmp = p->front_buf;
    p->front_buf = p->prefetch_buf;
    p->prefetch_buf = tmp;
    p->cur_frame = p->prefetch_frame;
    p->frame_accum_ms %= p->frame_interval_ms;

    request_prefetch_next(p);
    return true;
}

const uint16_t *orb_frame_player_get_frame(const orb_frame_player_t *p)
{
    return p ? p->front_buf : NULL;
}

orb_media_meta_t *orb_frame_player_meta(orb_frame_player_t *p)
{
    return p ? &p->meta : NULL;
}

bool orb_frame_player_has_file(const orb_frame_player_t *p)
{
    return p ? p->has_file : false;
}

uint16_t orb_frame_player_frame_count(const orb_frame_player_t *p)
{
    return (p && p->has_file && p->reader.open) ? p->reader.header.frame_count : 1u;
}

uint16_t orb_frame_player_frame_index(const orb_frame_player_t *p)
{
    return p ? p->cur_frame : 0u;
}
