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
    const float s0[3] = { 1.000f, 0.494f, 0.373f }; /* #FF7E5F */
    const float s1[3] = { 0.996f, 0.706f, 0.482f }; /* #FEB47B */
    const float s2[3] = { 0.784f, 0.427f, 0.843f }; /* #C86DD7 */
    const float s3[3] = { 0.227f, 0.110f, 0.443f }; /* #3A1C71 */

    const float inv_511     = 1.0f / 511.0f;
    const float sun_r_in2   = 0.085f * 0.085f;
    const float sun_r_out2  = 0.095f * 0.095f;
    const float sun_glow_r2 = 0.25f; /* exp(-28 * 0.25) * 0.35 < 0.0004 (sub-LSB) */
    const float m1_inv_rx   = 1.0f / 0.52f;
    const float m1_inv_ry   = 1.0f / 0.38f;
    const float m2_inv_rx   = 1.0f / 0.58f;
    const float m2_inv_ry   = 1.0f / 0.36f;
    const float ridge_in2   = 0.98f * 0.98f;
    const float ridge_out2  = 1.01f * 1.01f;

    for (uint32_t y = 0; y < 512u; y++) {
        uint16_t *drow = dst_512 + (size_t)y * 512u;
        const uint8_t *brow = bayer8[y & 7u];
        float ty = (float)y * inv_511;
        float sky[3];
        if (ty < 0.38f) {
            float u = ty * (1.0f / 0.38f);
            for (int c = 0; c < 3; c++) sky[c] = s0[c] + (s1[c] - s0[c]) * u;
        } else if (ty < 0.70f) {
            float u = (ty - 0.38f) * (1.0f / 0.32f);
            for (int c = 0; c < 3; c++) sky[c] = s1[c] + (s2[c] - s1[c]) * u;
        } else {
            float u = (ty - 0.70f) * (1.0f / 0.30f);
            for (int c = 0; c < 3; c++) sky[c] = s2[c] + (s3[c] - s2[c]) * u;
        }

        float sdy  = ty - 0.30f;
        float sdy2 = sdy * sdy;
        bool row_has_glow = (sdy2 < sun_glow_r2);
        bool row_has_sun  = (sdy2 < sun_r_out2);

        float e1y  = (ty - 1.08f) * m1_inv_ry;
        float e1y2 = e1y * e1y;
        bool row_has_m1 = (e1y2 < ridge_out2);

        float e2y  = (ty - 1.15f) * m2_inv_ry;
        float e2y2 = e2y * e2y;
        bool row_has_m2 = (e2y2 < ridge_out2);

        if (!row_has_glow && !row_has_m1 && !row_has_m2) {
            uint16_t pat[8];
            for (uint32_t k = 0; k < 8u; k++) {
                float d = (float)brow[k] * (1.0f / 64.0f);
                uint32_t r5 = (uint32_t)(fb_clamp01(sky[0]) * 31.0f + d);
                uint32_t g6 = (uint32_t)(fb_clamp01(sky[1]) * 63.0f + d);
                uint32_t b5 = (uint32_t)(fb_clamp01(sky[2]) * 31.0f + d);
                if (r5 > 31u) r5 = 31u;
                if (g6 > 63u) g6 = 63u;
                if (b5 > 31u) b5 = 31u;
                pat[k] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
            }
            for (uint32_t x = 0; x < 512u; x += 8u) {
                memcpy(drow + x, pat, sizeof(pat));
            }
            continue;
        }

        for (uint32_t x = 0; x < 512u; x++) {
            float tx = (float)x * inv_511;
            float r = sky[0], g = sky[1], b = sky[2];

            /* Glowing sun at (70%, 30%) */
            if (row_has_glow) {
                float sdx = tx - 0.70f;
                float sdist2 = sdx * sdx + sdy2;
                if (sdist2 < sun_glow_r2) {
                    float glow = fb_fast_expf_neg(sdist2 * 28.0f) * 0.35f;
                    r += 1.000f * glow;
                    g += 0.851f * glow;
                    b += 0.627f * glow;
                    if (row_has_sun && sdist2 < sun_r_out2) {
                        float sun = (sdist2 <= sun_r_in2)
                                  ? 1.0f
                                  : (1.0f - fb_smoothstep(0.085f, 0.095f, sqrtf(sdist2)));
                        r = r + (1.000f - r) * sun;
                        g = g + (0.878f - g) * sun;
                        b = b + (0.659f - b) * sun;
                    }
                }
            }

            /* Back mountain ridge */
            if (row_has_m1) {
                float e1x = (tx - 0.20f) * m1_inv_rx;
                float e1d2 = e1x * e1x + e1y2;
                if (e1d2 < ridge_out2) {
                    float e1 = (e1d2 <= ridge_in2)
                             ? 1.0f
                             : (1.0f - fb_smoothstep(0.98f, 1.01f, sqrtf(e1d2)));
                    r = r + (0.169f - r) * e1;
                    g = g + (0.102f - g) * e1;
                    b = b + (0.310f - b) * e1;
                }
            }

            /* Front mountain ridge */
            if (row_has_m2) {
                float e2x = (tx - 0.56f) * m2_inv_rx;
                float e2d2 = e2x * e2x + e2y2;
                if (e2d2 < ridge_out2) {
                    float e2 = (e2d2 <= ridge_in2)
                             ? 1.0f
                             : (1.0f - fb_smoothstep(0.98f, 1.01f, sqrtf(e2d2)));
                    r = r + (0.114f - r) * e2;
                    g = g + (0.071f - g) * e2;
                    b = b + (0.220f - b) * e2;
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
