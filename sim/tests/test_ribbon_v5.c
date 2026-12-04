#include "orb_test.h"
#include "media/orb_media.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Provide host PSRAM allocator stubs for white-box inclusion of orb_frame_fx.c */
void *orb_frame_psram_malloc(size_t size) { return size ? malloc(size) : NULL; }
void *orb_frame_psram_calloc(size_t count, size_t size) { return calloc(count, size); }
void  orb_frame_psram_free(void *ptr) { free(ptr); }

/* White-box include keeps ui/apps/frame/orb_frame_fx.c unmodified while exposing v5 internals */
#include "../../ui/apps/frame/orb_frame_fx.c"

static const ribbon_pix_t *find_ribbon_pix(const orb_frame_fx_t *fx, int x, int y)
{
    for (uint32_t i = 0; i < fx->r_count; i++) {
        if ((int)fx->r_list[i].x == x && (int)fx->r_list[i].y == y) {
            return &fx->r_list[i];
        }
    }
    return NULL;
}

static void test_fx_defaults_match_media_format_doc(void)
{
    /* Verify orb_media_fx_defaults() matches every single value in docs/media-format.md */
    orb_media_fx_t fx;
    orb_media_fx_defaults(&fx);

    ORB_TEST_CHECK(fx.enabled == true);

    /* wind: {"on": false, "mode": "field", "amp": 4, "wavelength": 150, "speed": 0.8, "anchor": 0.6} */
    ORB_TEST_CHECK(fx.wind.on == false);
    ORB_TEST_EQ_INT(fx.wind.mode, ORB_FX_WIND_FIELD);
    ORB_TEST_NEAR(fx.wind.amp, 4.0, 1e-5);
    ORB_TEST_NEAR(fx.wind.wavelength, 150.0, 1e-5);
    ORB_TEST_NEAR(fx.wind.speed, 0.8, 1e-5);
    ORB_TEST_NEAR(fx.wind.anchor, 0.6, 1e-5);

    /* ribbons: {"on": true, "alg": "v5", "feather": 1.5, "amp": 8, "radius": 12, "wavelength": 200, "speed": 0.5} */
    ORB_TEST_CHECK(fx.ribbons.on == true);
    ORB_TEST_EQ_INT(fx.ribbons.alg, ORB_FX_RIBBON_V5);
    ORB_TEST_NEAR(fx.ribbons.feather, 1.5, 1e-5);
    ORB_TEST_NEAR(fx.ribbons.amp, 8.0, 1e-5);
    ORB_TEST_NEAR(fx.ribbons.radius, 12.0, 1e-5);
    ORB_TEST_NEAR(fx.ribbons.wavelength, 200.0, 1e-5);
    ORB_TEST_NEAR(fx.ribbons.speed, 0.5, 1e-5);
    ORB_TEST_EQ_INT(fx.ribbons.stroke_count, 0);

    /* sheen: {"on": true, "style": "holo", "strength": 0.26, "width": 0.45, "gyro": true, "auto": true} */
    ORB_TEST_CHECK(fx.sheen.on == true);
    ORB_TEST_EQ_INT(fx.sheen.style, ORB_FX_SHEEN_HOLO);
    ORB_TEST_NEAR(fx.sheen.strength, 0.26, 1e-5);
    ORB_TEST_NEAR(fx.sheen.width, 0.45, 1e-5);
    ORB_TEST_CHECK(fx.sheen.gyro == true);
    ORB_TEST_CHECK(fx.sheen.auto_sweep == true);

    /* fog: {"on": true, "density": 0.5, "color": "#fff6ec"} */
    ORB_TEST_CHECK(fx.fog.on == true);
    ORB_TEST_NEAR(fx.fog.density, 0.5, 1e-5);
    ORB_TEST_EQ_INT(fx.fog.color_rgb, 0xFFF6ECu);

    /* particles: {"on": true, "type": "dust", "color": "#ffd68c", "count": 40, "dir": "up"} */
    ORB_TEST_CHECK(fx.particles.on == true);
    ORB_TEST_EQ_INT(fx.particles.type, ORB_FX_PARTICLE_DUST);
    ORB_TEST_EQ_INT(fx.particles.color_rgb, 0xFFD68Cu);
    ORB_TEST_EQ_INT(fx.particles.count, 40);
    ORB_TEST_EQ_INT(fx.particles.dir, ORB_FX_DIR_UP);

    /* parallax: {"on": true, "depth": 1.0} */
    ORB_TEST_CHECK(fx.parallax.on == true);
    ORB_TEST_NEAR(fx.parallax.depth, 1.0, 1e-5);
}

static void test_ribbon_v5_fixed_stroke_displacement_field(void)
{
    orb_media_fx_t cfg;
    orb_media_fx_defaults(&cfg);

    /* Fixed straight horizontal stroke centered inside the 466x466 circular screen:
     * root=(120, 233) -> tip=(340, 233), length = 220 px */
    cfg.ribbons.stroke_count = 1;
    cfg.ribbons.strokes[0].count = 4;
    cfg.ribbons.strokes[0].pts[0] = (orb_media_pt_t){ 120.0f, 233.0f };
    cfg.ribbons.strokes[0].pts[1] = (orb_media_pt_t){ 193.0f, 233.0f };
    cfg.ribbons.strokes[0].pts[2] = (orb_media_pt_t){ 267.0f, 233.0f };
    cfg.ribbons.strokes[0].pts[3] = (orb_media_pt_t){ 340.0f, 233.0f };

    /* 1. Verify smooth_stroke_v5 produces finite, non-NaN geometry & unit tangents */
    v5_stroke_t st;
    float Re = cfg.ribbons.radius * (1.0f + cfg.ribbons.feather); /* 12 * 2.5 = 30 px */
    ORB_TEST_CHECK(smooth_stroke_v5(&cfg.ribbons.strokes[0], Re, &st));
    ORB_TEST_CHECK(st.pt_count >= 10 && st.seg_count == st.pt_count - 1);
    ORB_TEST_CHECK(isfinite(st.tot_len) && !isnan(st.tot_len) && st.tot_len > 215.0f && st.tot_len < 225.0f);
    for (uint16_t i = 0; i < st.pt_count; i++) {
        ORB_TEST_CHECK(isfinite(st.pts[i].x) && !isnan(st.pts[i].x));
        ORB_TEST_CHECK(isfinite(st.pts[i].y) && !isnan(st.pts[i].y));
        ORB_TEST_CHECK(isfinite(st.tg[i].x) && !isnan(st.tg[i].x));
        ORB_TEST_CHECK(isfinite(st.tg[i].y) && !isnan(st.tg[i].y));
        float tlen = sqrtf(st.tg[i].x * st.tg[i].x + st.tg[i].y * st.tg[i].y);
        ORB_TEST_NEAR(tlen, 1.0, 1e-4);
    }
    v5_free_stroke(&st);

    /* 2. Build v5 ribbon influence zone and verify pixel count */
    orb_frame_fx_t *fx = orb_frame_fx_create();
    ORB_TEST_CHECK(fx != NULL);
    orb_frame_fx_rebuild_ribbons(fx, &cfg);

    orb_frame_fx_stats_t stats;
    orb_frame_fx_get_stats(fx, &stats);
    ORB_TEST_CHECK(fx->has_ribbons);
    ORB_TEST_EQ_INT(fx->r_count, stats.ribbon_pixels);
    /* For L=220, Re=30, blur radius=6: influence capsule area is ~16k..24k pixels */
    ORB_TEST_CHECK_MSG(fx->r_count >= 12000u && fx->r_count <= 30000u,
                       "r_count=%u", (unsigned)fx->r_count);

    /* 3. Verify root gain == 0 and tip gain == max (4096) across the entire zone */
    const ribbon_pix_t *p_root = find_ribbon_pix(fx, 120, 233);
    const ribbon_pix_t *p_q1   = find_ribbon_pix(fx, 175, 233);
    const ribbon_pix_t *p_mid  = find_ribbon_pix(fx, 230, 233);
    const ribbon_pix_t *p_q3   = find_ribbon_pix(fx, 285, 233);
    const ribbon_pix_t *p_tip  = find_ribbon_pix(fx, 340, 233);
    ORB_TEST_CHECK(p_root != NULL && p_q1 != NULL && p_mid != NULL && p_q3 != NULL && p_tip != NULL);
    ORB_TEST_EQ_INT(p_root->gain_q12, 0);
    ORB_TEST_CHECK(p_root->gain_q12 < p_q1->gain_q12);
    ORB_TEST_CHECK(p_q1->gain_q12   < p_mid->gain_q12);
    ORB_TEST_CHECK(p_mid->gain_q12  < p_q3->gain_q12);
    ORB_TEST_CHECK(p_q3->gain_q12   < p_tip->gain_q12);
    ORB_TEST_EQ_INT(p_tip->gain_q12, 4096);

    /* 4. Evaluate displacement field across a full wave cycle (32 phases):
     *    - root displacement MUST be exact 0 at every single time step
     *    - displacement amplitude grows monotonically from root toward tip
     *    - tip / terminal section achieves the global maximum displacement
     *    - zero NaN / Inf across entire 466x466 field; pixels outside zone are 0 */
    const int sample_xs[5] = { 120, 175, 230, 285, 340 };
    float peak_disp[5] = { 0, 0, 0, 0, 0 };
    float global_max_disp = 0.0f;
    int   global_max_x = -1;
    const float period_s = (float)(2.0 * M_PI) / (cfg.ribbons.speed * 3.0f);

    for (int step = 0; step < 32; step++) {
        fx->t_sec = period_s * ((float)step / 32.0f);
        compute_ribbons(fx, &cfg);

        /* Root pixel must have exact zero displacement at every instant */
        size_t root_idx = (size_t)233 * FW + 120u;
        ORB_TEST_EQ_INT(fx->rdx_map[root_idx], 0);
        ORB_TEST_EQ_INT(fx->rdy_map[root_idx], 0);

        /* Far outside influence zone must remain exact zero */
        size_t far_idx = (size_t)60 * FW + 233u;
        ORB_TEST_EQ_INT(fx->rdx_map[far_idx], 0);
        ORB_TEST_EQ_INT(fx->rdy_map[far_idx], 0);

        for (int k = 0; k < 5; k++) {
            size_t idx = (size_t)233 * FW + (size_t)sample_xs[k];
            float dx = (float)fx->rdx_map[idx] / 256.0f;
            float dy = (float)fx->rdy_map[idx] / 256.0f;
            float mag = sqrtf(dx * dx + dy * dy);
            ORB_TEST_CHECK(isfinite(dx) && !isnan(dx) && isfinite(dy) && !isnan(dy) && isfinite(mag));
            if (mag > peak_disp[k]) peak_disp[k] = mag;
        }

        /* Scan entire 466x466 displacement field for NaN / Inf / bounds & global peak */
        for (int y = 0; y < FH; y++) {
            const int16_t *rx = fx->rdx_map + (size_t)y * FW;
            const int16_t *ry = fx->rdy_map + (size_t)y * FW;
            for (int x = 0; x < FW; x++) {
                float dx = (float)rx[x] / 256.0f;
                float dy = (float)ry[x] / 256.0f;
                ORB_TEST_CHECK(isfinite(dx) && !isnan(dx));
                ORB_TEST_CHECK(isfinite(dy) && !isnan(dy));
                float mag = sqrtf(dx * dx + dy * dy);
                ORB_TEST_CHECK(isfinite(mag) && !isnan(mag) && mag <= cfg.ribbons.amp * 1.6f);
                if (mag > global_max_disp) {
                    global_max_disp = mag;
                    global_max_x = x;
                }
            }
        }
    }

    ORB_TEST_NEAR(peak_disp[0], 0.0, 1e-6);
    ORB_TEST_CHECK(peak_disp[0] < peak_disp[1]);
    ORB_TEST_CHECK(peak_disp[1] < peak_disp[2]);
    ORB_TEST_CHECK(peak_disp[2] < peak_disp[3]);
    ORB_TEST_CHECK(peak_disp[3] < peak_disp[4]);
    ORB_TEST_CHECK_MSG(peak_disp[4] >= cfg.ribbons.amp * 0.70f,
                       "tip peak=%.3f amp=%.3f", peak_disp[4], cfg.ribbons.amp);
    /* Global maximum displacement occurs at the terminal end of the stroke (near x=340) */
    ORB_TEST_CHECK_MSG(global_max_x >= 320 && global_max_x <= 345,
                       "global_max_x=%d max_disp=%.3f", global_max_x, global_max_disp);

    /* 5. Full render smoke check (exercises warp + fog + particles + sheen) */
    uint16_t *src_512 = (uint16_t *)malloc(SRC_S * SRC_S * sizeof(uint16_t));
    uint16_t *dst_466 = (uint16_t *)calloc(FW * FH, sizeof(uint16_t));
    ORB_TEST_CHECK(src_512 != NULL && dst_466 != NULL);
    for (int y = 0; y < SRC_S; y++) {
        for (int x = 0; x < SRC_S; x++) {
            src_512[(size_t)y * SRC_S + (size_t)x] =
                (uint16_t)(((x >> 4) << 11) | ((y >> 3) << 5) | ((x + y) & 31));
        }
    }
    orb_frame_fx_render(fx, src_512, dst_466, FW, &cfg, 33, 0.2f, -0.1f, true, NULL);
    orb_frame_fx_get_stats(fx, &stats);
    ORB_TEST_EQ_INT(stats.frames_rendered, 1);
    ORB_TEST_CHECK(dst_466[233 * FW + 233] != 0);

    free(src_512);
    free(dst_466);
    orb_frame_fx_destroy(fx);
}

static void test_ribbon_v5_async_parity_and_degenerate_strokes(void)
{
    orb_media_fx_t cfg;
    orb_media_fx_defaults(&cfg);

    /* Example stroke from docs/media-format.md */
    cfg.ribbons.stroke_count = 1;
    cfg.ribbons.strokes[0].count = 4;
    cfg.ribbons.strokes[0].pts[0] = (orb_media_pt_t){ 218.0f, 109.0f };
    cfg.ribbons.strokes[0].pts[1] = (orb_media_pt_t){ 273.0f, 127.0f };
    cfg.ribbons.strokes[0].pts[2] = (orb_media_pt_t){ 364.0f, 105.0f };
    cfg.ribbons.strokes[0].pts[3] = (orb_media_pt_t){ 452.0f, 134.0f };

    orb_frame_fx_t *fx_sync = orb_frame_fx_create();
    orb_frame_fx_t *fx_async = orb_frame_fx_create();
    ORB_TEST_CHECK(fx_sync != NULL && fx_async != NULL);

    orb_frame_fx_rebuild_ribbons(fx_sync, &cfg);
    orb_frame_fx_rebuild_ribbons_async(fx_async, &cfg);
    ORB_TEST_CHECK(orb_frame_fx_is_rebuilding(fx_async));

    int guard = 0;
    while (orb_frame_fx_is_rebuilding(fx_async) && guard < 10000) {
        (void)orb_frame_fx_rebuild_step(fx_async, 200);
        guard++;
    }
    ORB_TEST_CHECK(!orb_frame_fx_is_rebuilding(fx_async));
    ORB_TEST_EQ_INT(fx_async->r_count, fx_sync->r_count);
    ORB_TEST_CHECK(fx_sync->r_count > 0);
    ORB_TEST_EQ_INT(memcmp(fx_async->r_list, fx_sync->r_list,
                           (size_t)fx_sync->r_count * sizeof(ribbon_pix_t)), 0);

    /* Degenerate coincident-point stroke must not crash or produce NaN */
    cfg.ribbons.stroke_count = 1;
    cfg.ribbons.strokes[0].count = 3;
    cfg.ribbons.strokes[0].pts[0] = (orb_media_pt_t){ 233.0f, 233.0f };
    cfg.ribbons.strokes[0].pts[1] = (orb_media_pt_t){ 233.0f, 233.0f };
    cfg.ribbons.strokes[0].pts[2] = (orb_media_pt_t){ 233.0f, 233.0f };

    v5_stroke_t deg;
    ORB_TEST_CHECK(smooth_stroke_v5(&cfg.ribbons.strokes[0], 30.0f, &deg));
    for (uint16_t i = 0; i < deg.pt_count; i++) {
        ORB_TEST_CHECK(isfinite(deg.pts[i].x) && !isnan(deg.pts[i].x));
        ORB_TEST_CHECK(isfinite(deg.tg[i].x) && !isnan(deg.tg[i].x));
        ORB_TEST_CHECK(isfinite(deg.tg[i].y) && !isnan(deg.tg[i].y));
    }
    v5_free_stroke(&deg);

    orb_frame_fx_rebuild_ribbons(fx_sync, &cfg);
    fx_sync->t_sec = 0.5f;
    compute_ribbons(fx_sync, &cfg);

    /* Empty stroke list clears influence zone cleanly */
    cfg.ribbons.stroke_count = 0;
    orb_frame_fx_rebuild_ribbons(fx_sync, &cfg);
    ORB_TEST_EQ_INT(fx_sync->r_count, 0);
    ORB_TEST_CHECK(!fx_sync->has_ribbons);

    orb_frame_fx_destroy(fx_sync);
    orb_frame_fx_destroy(fx_async);
}

int main(void)
{
    ORB_TEST_RUN(test_fx_defaults_match_media_format_doc);
    ORB_TEST_RUN(test_ribbon_v5_fixed_stroke_displacement_field);
    ORB_TEST_RUN(test_ribbon_v5_async_parity_and_degenerate_strokes);
    ORB_TEST_SUMMARY("test_ribbon_v5");
}
