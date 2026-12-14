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
#include "sdkconfig.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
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

/* 128-entry exp(-i/16) Q8 LUT in Flash (.rodata, 0 B RAM/stack) */
static const uint16_t k_fb_exp128[128] = {
    256, 240, 226, 212, 199, 187, 176, 165, 155, 146, 137, 129, 121, 114, 107, 100,
     94,  88,  83,  78,  73,  69,  65,  61,  57,  54,  50,  47,  44,  42,  39,  37,
     35,  33,  31,  29,  27,  25,  24,  22,  21,  20,  19,  17,  16,  15,  14,  14,
     13,  12,  11,  11,  10,   9,   9,   8,   8,   7,   7,   6,   6,   6,   5,   5,
      5,   4,   4,   4,   4,   3,   3,   3,   3,   3,   3,   2,   2,   2,   2,   2,
      2,   2,   2,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,   1,
      1,   1,   1,   1,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
};

/* 256-entry sin LUT in Flash (.rodata, 0 B stack/RAM) for fast mountains & shoreline */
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

static inline int32_t fb_clamp_q8(int32_t v)
{
    return (v < 0) ? 0 : ((v > 256) ? 256 : v);
}

static inline uint32_t fb_smooth_q8(int32_t t)
{
    if (t <= 0) return 0u;
    if (t >= 256) return 256u;
    uint32_t u = (uint32_t)t;
    return (u * u * (768u - 2u * u)) >> 16;
}

static inline uint32_t fb_exp_lut_q8(uint32_t x_q4)
{
    return (x_q4 < 128u) ? (uint32_t)k_fb_exp128[x_q4] : 0u;
}

static inline uint32_t fb_hash2_q8(uint32_t ix, uint32_t iy_mul)
{
    uint32_t h = ix * 374761393u + iy_mul;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (h ^ (h >> 16)) & 0xFFu;
}

/* Row-hoisted fixed-point Q8 2D value noise (zero floorf, zero float) */
typedef struct {
    uint32_t iy0_mul;
    uint32_t iy1_mul;
    uint32_t uy;
} fb_noise_row_t;

static inline fb_noise_row_t fb_noise_prep_row(uint32_t y_q8)
{
    uint32_t iy = y_q8 >> 8;
    uint32_t fy = y_q8 & 0xFFu;
    fb_noise_row_t nr = {
        .iy0_mul = iy * 668265263u,
        .iy1_mul = (iy + 1u) * 668265263u,
        .uy      = (fy * fy * (768u - 2u * fy)) >> 16,
    };
    return nr;
}

static inline uint32_t fb_vnoise_row_q8(uint32_t x_q8, const fb_noise_row_t *nr)
{
    uint32_t ix = x_q8 >> 8;
    uint32_t fx = x_q8 & 0xFFu;
    uint32_t ux = (fx * fx * (768u - 2u * fx)) >> 16;

    uint32_t a  = fb_hash2_q8(ix,      nr->iy0_mul);
    uint32_t b  = fb_hash2_q8(ix + 1u, nr->iy0_mul);
    uint32_t c  = fb_hash2_q8(ix,      nr->iy1_mul);
    uint32_t d  = fb_hash2_q8(ix + 1u, nr->iy1_mul);

    uint32_t ab = a + (((int32_t)(b - a) * (int32_t)ux) >> 8);
    uint32_t cd = c + (((int32_t)(d - c) * (int32_t)ux) >> 8);
    return ab + (((int32_t)(cd - ab) * (int32_t)nr->uy) >> 8);
}

#if defined(__GNUC__) || defined(__clang__)
#define FB_NOINLINE __attribute__((noinline))
#else
#define FB_NOINLINE
#endif

static FB_NOINLINE void render_fallback_sunset_512_dither(uint16_t *dst_512)
{
#if defined(ESP_PLATFORM) && CONFIG_PM_ENABLE
    esp_pm_lock_handle_t pm_lock = NULL;
    if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "orb_sunset", &pm_lock) == ESP_OK && pm_lock) {
        (void)esp_pm_lock_acquire(pm_lock);
    }
#endif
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

    /* Twilight sky gradient stops in Q8 [0..256] */
    static const int32_t s0[3] = { 228,  96,  99 }; /* Warm coral twilight zenith */
    static const int32_t s1[3] = { 254, 169, 115 }; /* Luminous sunset peach-gold */
    static const int32_t s2[3] = { 186,  96, 191 }; /* Soft evening orchid */
    static const int32_t s3[3] = {  54,  30,  98 }; /* Deep twilight indigo */

    const int32_t sun_cx_px   = 343; /* 0.67 * 512 */
    const int32_t sun_cy_px   = 159; /* 0.31 * 512 */
    const int32_t sun_r_in2   = 37 * 37;
    const int32_t sun_r_out2  = 42 * 42;
    const int32_t sun_glow_r2 = 73400; /* 0.28 * 512^2 */

    /* Fixed mountain ridge noise rows (Flash .rodata, 0 B stack) */
    static const fb_noise_row_t mtn_nr1 = { 0u, 668265263u, 128u };
    static const fb_noise_row_t mtn_nr2 = { 2u * 668265263u, 3u * 668265263u, 128u };

    for (uint32_t y = 0; y < 512u; y++) {
        uint16_t *drow = dst_512 + (size_t)y * 512u;
        const uint8_t *brow = bayer8[y & 7u];

        /* Base twilight sky gradient (Q8) */
        int32_t sky_r, sky_g, sky_b;
        if (y < 174u) {
            int32_t u = (int32_t)((y * 256u) / 174u);
            sky_r = s0[0] + (((s1[0] - s0[0]) * u) >> 8);
            sky_g = s0[1] + (((s1[1] - s0[1]) * u) >> 8);
            sky_b = s0[2] + (((s1[2] - s0[2]) * u) >> 8);
        } else if (y < 317u) {
            int32_t u = (int32_t)(((y - 174u) * 256u) / 143u);
            sky_r = s1[0] + (((s2[0] - s1[0]) * u) >> 8);
            sky_g = s1[1] + (((s2[1] - s1[1]) * u) >> 8);
            sky_b = s1[2] + (((s2[2] - s1[2]) * u) >> 8);
        } else {
            int32_t u = (int32_t)(((y - 317u) * 256u) / 195u);
            sky_r = s2[0] + (((s3[0] - s2[0]) * u) >> 8);
            sky_g = s2[1] + (((s3[1] - s2[1]) * u) >> 8);
            sky_b = s2[2] + (((s3[2] - s2[2]) * u) >> 8);
        }

        int32_t sdy  = (int32_t)y - sun_cy_px;
        int32_t sdy2 = sdy * sdy;
        bool row_has_glow = (sdy2 < sun_glow_r2);
        bool row_has_sun  = (sdy2 < sun_r_out2);

        /* Cloud vertical envelope: smooth fade in [26..87], fade out [256..338] */
        uint32_t ce_in  = fb_smooth_q8(((int32_t)y - 26) * 256 / 61);
        uint32_t ce_out = 256u - fb_smooth_q8(((int32_t)y - 256) * 256 / 82);
        uint32_t cloud_env = (ce_in * ce_out) >> 8;
        bool row_has_clouds = (cloud_env > 2u);
        bool row_has_mtn    = (y >= 256u && y <= 368u);
        bool row_has_water  = (y >= 335u);

        /* Precompute row-invariant noise rows (clouds & water occupy disjoint Y bands
         * with only a 3-row overlap at y=335..337, sharing minimal stack slots) */
        fb_noise_row_t nr1 = {0}, nr2 = {0}, cnr3 = {0}, cnr_abv = {0};
        int32_t water_inv_col = 0;
        int32_t water_fade_q8 = 256;
        if (row_has_clouds && !row_has_water) {
            uint32_t cy1_q8 = (y * 27u >> 2) + 435u;    /* ty*13.5 + 1.7 */
            uint32_t cy2_q8 = (y * 27u >> 1) + 1101u;   /* ty*27.0 + 4.3 */
            uint32_t cy3_q8 = (y * 27u)      + 2330u;   /* ty*54.0 + 9.1 */
            nr1     = fb_noise_prep_row(cy1_q8);
            nr2     = fb_noise_prep_row(cy2_q8);
            cnr3    = fb_noise_prep_row(cy3_q8);
            cnr_abv = fb_noise_prep_row(cy2_q8 - 154u); /* cy2 - 0.60 */
        } else if (row_has_water) {
            row_has_clouds = false; /* Clouds fully faded out above lake horizon */
            int32_t dy_w = (int32_t)y - 344;
            if (dy_w < 0) dy_w = 0;
            int32_t water_depth_q8 = (dy_w * 397) >> 8; /* ~3.1 * (ty - 0.672) in Q8 */
            if (water_depth_q8 > 256) water_depth_q8 = 256;
            uint32_t wy_q8 = (uint32_t)((water_depth_q8 * (6144 - (water_depth_q8 << 3))) >> 8);
            nr1 = fb_noise_prep_row(((wy_q8 * 282u) >> 8) + 179u);
            nr2 = fb_noise_prep_row(((wy_q8 * 614u) >> 8) + 794u);
            int32_t col_w_px = 56 + ((112 * water_depth_q8) >> 8);
            water_inv_col = (256 * 256) / col_w_px;
            water_fade_q8 = 256 - ((115 * water_depth_q8) >> 8);
        }

        uint32_t row_mist = row_has_mtn ? ((fb_smooth_q8(((int32_t)y - 320) * 256 / 26) * 51u) >> 8) : 0u;
        int32_t  m2_mr = 32 + ((90 * (int32_t)row_mist) >> 8);
        int32_t  m2_mg = 21 + ((51 * (int32_t)row_mist) >> 8);
        int32_t  m2_mb = 63 + ((82 * (int32_t)row_mist) >> 8);

        /* Shared 4-pixel piecewise-linear noise state (clouds OR water — never both on same row) */
        int32_t p0_q10 = 0, p0_step = 0, p1_q10 = 0, p1_step = 0;
        int32_t p0_next = 0, p1_next = 0;
        if (row_has_clouds) {
            uint32_t cx1 = 538u;
            uint32_t n1  = fb_vnoise_row_q8(cx1, &nr1);
            uint32_t cx2 = ((cx1 * 538u) >> 8) + 947u;
            uint32_t n2  = fb_vnoise_row_q8(cx2 + ((n1 * 141u) >> 8), &nr2);
            uint32_t n3  = fb_vnoise_row_q8(((cx1 * 1075u) >> 8) + 2022u, &cnr3);
            uint32_t nab = fb_vnoise_row_q8(cx2, &cnr_abv);
            p0_next = (int32_t)((n1 * 123u + n2 * 87u + n3 * 46u) >> 8);
            p1_next = (int32_t)n2 - (int32_t)nab;
        } else if (row_has_water) {
            uint32_t w1 = fb_vnoise_row_q8(333u, &nr1);
            uint32_t w2 = fb_vnoise_row_q8(1459u, &nr2);
            p0_next = (int32_t)w1;
            p1_next = (int32_t)((w1 * 154u + w2 * 102u) >> 8);
        }

        for (uint32_t x = 0; x < 512u; x++) {
            int32_t r = sky_r, g = sky_g, b = sky_b;

            /* Advance 4-pixel piecewise-linear cloud or water noise knot */
            if ((x & 3u) == 0u) {
                uint32_t xn = x + 4u;
                if (row_has_clouds) {
                    int32_t f0 = p0_next;
                    int32_t d0 = p1_next;
                    uint32_t cx1 = ((xn * 870u) >> 8) + 538u;
                    uint32_t n1  = fb_vnoise_row_q8(cx1, &nr1);
                    uint32_t cx2 = ((cx1 * 538u) >> 8) + 947u;
                    uint32_t n2  = fb_vnoise_row_q8(cx2 + ((n1 * 141u) >> 8), &nr2);
                    uint32_t base_sum = n1 * 123u + n2 * 87u;
                    if (base_sum >= 12000u) {
                        uint32_t n3  = fb_vnoise_row_q8(((cx1 * 1075u) >> 8) + 2022u, &cnr3);
                        uint32_t nab = fb_vnoise_row_q8(cx2, &cnr_abv);
                        p0_next = (int32_t)((base_sum + n3 * 46u) >> 8);
                        p1_next = (int32_t)n2 - (int32_t)nab;
                    } else {
                        p0_next = (int32_t)(base_sum >> 8);
                        p1_next = 0;
                    }
                    p0_q10  = f0 << 2;
                    p0_step = p0_next - f0;
                    p1_q10  = d0 << 2;
                    p1_step = p1_next - d0;
                } else if (row_has_water) {
                    int32_t a0 = p0_next;
                    int32_t r0 = p1_next;
                    uint32_t w1 = fb_vnoise_row_q8(((xn * 832u) >> 8) + 333u, &nr1);
                    uint32_t w2 = fb_vnoise_row_q8(((xn * 1920u) >> 8) + 1459u, &nr2);
                    p0_next = (int32_t)w1;
                    p1_next = (int32_t)((w1 * 154u + w2 * 102u) >> 8);
                    p0_q10  = a0 << 2;
                    p0_step = p0_next - a0;
                    p1_q10  = r0 << 2;
                    p1_step = p1_next - r0;
                }
            }

            /* 1. Radiant sunset glow & sun disc (full 512x512 sharpness) */
            int32_t sdx    = (int32_t)x - sun_cx_px;
            int32_t sdist2 = sdx * sdx + sdy2;
            if (row_has_glow && sdist2 < sun_glow_r2) {
                uint32_t glow_q8 = (fb_exp_lut_q8((uint32_t)(sdist2 * 5) >> 12) * 108u) >> 8;
                r += (int32_t)glow_q8;
                g += (int32_t)((glow_q8 * 219u) >> 8);
                b += (int32_t)((glow_q8 * 148u) >> 8);
                if (row_has_sun && sdist2 < sun_r_out2) {
                    uint32_t sun_q8;
                    if (sdist2 <= sun_r_in2) {
                        sun_q8 = 256u;
                    } else {
                        sun_q8 = 256u - fb_smooth_q8(((sdist2 - sun_r_in2) * 166) >> 8);
                    }
                    r += ((256 - r) * (int32_t)sun_q8) >> 8;
                    g += ((235 - g) * (int32_t)sun_q8) >> 8;
                    b += ((184 - b) * (int32_t)sun_q8) >> 8;
                }
            }

            /* 2. Horizontally stretched organic 3-octave fBm sunset cloud ribbons */
            if (row_has_clouds) {
                int32_t fbm  = p0_q10 >> 2;
                int32_t diff = p1_q10 >> 2;
                p0_q10 += p0_step;
                p1_q10 += p1_step;

                if (fbm > 97) {
                    uint32_t dens = (fb_smooth_q8(((fbm - 97) * 851) >> 8) * cloud_env) >> 8;
                    if (sdist2 < 7864) {
                        uint32_t veil = 77u + ((179u * fb_smooth_q8(((sdist2 - 1311) * 10) >> 8)) >> 8);
                        dens = (dens * veil) >> 8;
                    }
                    if (dens > 1u) {
                        uint32_t sun_prox = fb_exp_lut_q8((uint32_t)sdist2 >> 12);
                        int32_t  rim_lit  = 92 + (((diff + 56) * 174) >> 8)
                                               + (int32_t)((sun_prox * 102u) >> 8);
                        rim_lit = fb_clamp_q8(rim_lit);
                        int32_t cr = 113 + ((143 * rim_lit) >> 8);
                        int32_t cg =  49 + ((192 * rim_lit) >> 8);
                        int32_t cb = 118 + (( 92 * rim_lit) >> 8);
                        int32_t a  = (int32_t)((dens * 215u) >> 8);
                        r += ((cr - r) * a) >> 8;
                        g += ((cg - g) * a) >> 8;
                        b += ((cb - b) * a) >> 8;
                    }
                }
            }

            /* 3. Layered twilight mountain silhouettes (full 512x512 crisp ridgeline) */
            if (row_has_mtn) {
                int32_t hb_q4 = (307 << 4)
                              - (((int32_t)k_fb_sin256[((x * 3u) >> 2) & 255u] * 459) >> 15)
                              - (((int32_t)k_fb_sin256[((x * 2u) + 88u) & 255u] * 197) >> 15)
                              - ((((int32_t)fb_vnoise_row_q8(((x * 1408u) >> 8) + 358u, &mtn_nr1) - 128) * 131) >> 8);
                int32_t y_q4 = (int32_t)(y << 4);
                if (y_q4 > hb_q4 - 72) {
                    uint32_t m1  = fb_smooth_q8(((y_q4 - (hb_q4 - 56)) * 618) >> 8);
                    int32_t  rim = (int32_t)((fb_clamp_q8(256 - (y_q4 - hb_q4)) * (int32_t)m1) >> 8);
                    int32_t  mr  = 52 + ((61 * rim) >> 8);
                    int32_t  mg  = 31 + ((31 * rim) >> 8);
                    int32_t  mb  = 93 + ((18 * rim) >> 8);
                    r += ((mr - r) * (int32_t)m1) >> 8;
                    g += ((mg - g) * (int32_t)m1) >> 8;
                    b += ((mb - b) * (int32_t)m1) >> 8;
                }

                int32_t hf_q4 = (329 << 4)
                              - (((int32_t)k_fb_sin256[(((x * 7u) >> 3) + 150u) & 255u] * 360) >> 15)
                              - ((((int32_t)fb_vnoise_row_q8(((x * 1152u) >> 8) + 1075u, &mtn_nr2) - 128) * 164) >> 8);
                if (y_q4 > hf_q4 - 72) {
                    uint32_t m2 = fb_smooth_q8(((y_q4 - (hf_q4 - 48)) * 669) >> 8);
                    r += ((m2_mr - r) * (int32_t)m2) >> 8;
                    g += ((m2_mg - g) * (int32_t)m2) >> 8;
                    b += ((m2_mb - b) * (int32_t)m2) >> 8;
                }
            }

            /* 4. Serene twilight lake with organic horizontal golden water ripples */
            if (row_has_water) {
                int32_t w1_v = p0_q10 >> 2;
                int32_t rip  = p1_q10 >> 2;
                p0_q10 += p0_step;
                p1_q10 += p1_step;

                int32_t sh_q4 = (344 << 4) + (((int32_t)k_fb_sin256[((x * 3u) >> 1) & 255u] * 25) >> 15);
                int32_t y_q4  = (int32_t)(y << 4);
                if (y_q4 > sh_q4 - 48) {
                    uint32_t wm = fb_smooth_q8(((y_q4 - (sh_q4 - 40)) * 618) >> 8);
                    int32_t wobble_px  = ((w1_v - 128) * 28) >> 8;
                    int32_t sdx_col    = ((sdx + wobble_px) * water_inv_col) >> 8;
                    uint32_t col_x2_q4 = (uint32_t)((sdx_col * sdx_col * 42) >> 16);
                    uint32_t sun_col   = fb_exp_lut_q8(col_x2_q4);
                    uint32_t glint     = (sun_col * fb_smooth_q8(((rip - 92) * 642) >> 8)) >> 8;
                    uint32_t sky_ref   = (fb_smooth_q8(((rip - 102) * 642) >> 8) * (uint32_t)water_fade_q8) >> 8;
                    int32_t wr = 33 + ((79 * (int32_t)sky_ref + 215 * (int32_t)glint) >> 8);
                    int32_t wg = 20 + ((42 * (int32_t)sky_ref + 159 * (int32_t)glint) >> 8);
                    int32_t wb = 66 + ((60 * (int32_t)sky_ref +  67 * (int32_t)glint) >> 8);
                    r += ((wr - r) * (int32_t)wm) >> 8;
                    g += ((wg - g) * (int32_t)wm) >> 8;
                    b += ((wb - b) * (int32_t)wm) >> 8;
                }
            }

            uint32_t d_q8 = (uint32_t)brow[x & 7u] << 2; /* 0..252 */
            uint32_t r5 = ((uint32_t)fb_clamp_q8(r) * 31u + d_q8) >> 8;
            uint32_t g6 = ((uint32_t)fb_clamp_q8(g) * 63u + d_q8) >> 8;
            uint32_t b5 = ((uint32_t)fb_clamp_q8(b) * 31u + d_q8) >> 8;
            if (r5 > 31u) r5 = 31u;
            if (g6 > 63u) g6 = 63u;
            if (b5 > 31u) b5 = 31u;
            drow[x] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
        }
    }
#if defined(ESP_PLATFORM) && CONFIG_PM_ENABLE
    if (pm_lock) {
        (void)esp_pm_lock_release(pm_lock);
        (void)esp_pm_lock_delete(pm_lock);
    }
#endif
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
