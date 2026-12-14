#include "orb_test.h"
#include "apps/frame/orb_frame_player.h"
#include "apps/frame/orb_frame_ribbon.h"
#include "media/orb_media.h"
#include "orb_theme.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static uint16_t pack565(uint8_t r8, uint8_t g8, uint8_t b8)
{
    return (uint16_t)((((uint16_t)r8 >> 3) << 11) |
                      (((uint16_t)g8 >> 2) << 5) |
                      ((uint16_t)b8 >> 3));
}

static uint16_t *alloc_textured_canvas(void)
{
    uint16_t *buf = (uint16_t *)malloc(512u * 512u * sizeof(uint16_t));
    if (!buf) return NULL;
    for (uint32_t y = 0; y < 512u; y++) {
        for (uint32_t x = 0; x < 512u; x++) {
            /* Rich 2D multi-frequency pattern so any advection direction causes crisp color shift */
            float r = 128.0f + 110.0f * sinf((float)x * 0.14f + (float)y * 0.05f);
            float g = 128.0f + 110.0f * cosf((float)y * 0.13f - (float)x * 0.06f);
            float b = 128.0f + 100.0f * sinf((float)(x + y) * 0.09f);
            buf[y * 512u + x] = pack565((uint8_t)r, (uint8_t)g, (uint8_t)b);
        }
    }
    return buf;
}

static bool pt_in_dirty_rects(int x, int y, const orb_ribbon_rect_t *rects, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (x >= rects[i].x1 && x <= rects[i].x2 &&
            y >= rects[i].y1 && y <= rects[i].y2) {
            return true;
        }
    }
    return false;
}

static int rgb565_channel_diff(uint16_t a, uint16_t b)
{
    int dr = (int)(a >> 11) - (int)(b >> 11);
    int dg = (int)((a >> 5) & 0x3Fu) - (int)((b >> 5) & 0x3Fu);
    int db = (int)(a & 0x1Fu) - (int)(b & 0x1Fu);
    if (dr < 0) dr = -dr;
    if (dg < 0) dg = -dg;
    if (db < 0) db = -db;
    return dr + dg + db;
}

/* 1. Idle / 0-stroke mode allocates 0 B PSRAM and emits 0 dirty rects */
static void test_idle_zero_copy_and_clear(void)
{
    uint16_t *src = alloc_textured_canvas();
    ORB_TEST_CHECK(src != NULL);

    orb_frame_ribbon_t *rb = orb_frame_ribbon_create();
    ORB_TEST_CHECK(rb != NULL);

    orb_ribbon_stats_t st;
    orb_frame_ribbon_get_stats(rb, &st);
    ORB_TEST_CHECK(!orb_frame_ribbon_is_active(rb));
    ORB_TEST_CHECK(orb_frame_ribbon_get_frame(rb) == NULL);
    ORB_TEST_EQ_INT((int)st.psram_bytes, 0);
    ORB_TEST_EQ_INT((int)st.dirty_rect_count, 0);
    ORB_TEST_CHECK(!orb_frame_ribbon_step(rb, src, 33u));

    orb_media_meta_t meta;
    orb_media_meta_defaults(&meta);
    meta.fx.ribbons.on = true;
    meta.fx.ribbons.stroke_count = 0;

    ORB_TEST_CHECK(orb_frame_ribbon_build(rb, src, &meta));
    ORB_TEST_CHECK(!orb_frame_ribbon_is_active(rb));
    orb_frame_ribbon_get_stats(rb, &st);
    ORB_TEST_EQ_INT((int)st.psram_bytes, 0);
    ORB_TEST_EQ_INT((int)st.pixel_count, 0);

    /* Build 1 stroke, then clear back to 0 B PSRAM */
    meta.fx.ribbons.stroke_count = 1;
    meta.fx.ribbons.strokes[0].count = 2;
    meta.fx.ribbons.strokes[0].pts[0] = (orb_media_pt_t){ 110.0f, 220.0f };
    meta.fx.ribbons.strokes[0].pts[1] = (orb_media_pt_t){ 350.0f, 220.0f };
    ORB_TEST_CHECK(orb_frame_ribbon_build(rb, src, &meta));
    ORB_TEST_CHECK(orb_frame_ribbon_is_active(rb));
    orb_frame_ribbon_get_stats(rb, &st);
    ORB_TEST_CHECK(st.psram_bytes > 524288u);

    orb_frame_ribbon_clear(rb);
    ORB_TEST_CHECK(!orb_frame_ribbon_is_active(rb));
    ORB_TEST_CHECK(orb_frame_ribbon_get_frame(rb) == NULL);
    orb_frame_ribbon_get_stats(rb, &st);
    ORB_TEST_EQ_INT((int)st.psram_bytes, 0);
    ORB_TEST_EQ_INT((int)st.dirty_rect_count, 0);

    orb_frame_ribbon_destroy(rb);
    free(src);
}

/* 2. Dual-phase advection: smooth flow inside, 0 change outside, 100% dirty-rect coverage, 0 sparkles */
static void test_dual_phase_advection_and_dirty_coverage(void)
{
    uint16_t *src = alloc_textured_canvas();
    ORB_TEST_CHECK(src != NULL);

    orb_frame_ribbon_t *rb = orb_frame_ribbon_create();
    ORB_TEST_CHECK(rb != NULL);

    orb_media_meta_t meta;
    orb_media_meta_defaults(&meta);
    meta.fx.ribbons.on = true;
    meta.fx.ribbons.stroke_count = 1;
    meta.fx.ribbons.strokes[0].count = 3;
    meta.fx.ribbons.strokes[0].pts[0] = (orb_media_pt_t){ 100.0f, 200.0f };
    meta.fx.ribbons.strokes[0].pts[1] = (orb_media_pt_t){ 233.0f, 215.0f };
    meta.fx.ribbons.strokes[0].pts[2] = (orb_media_pt_t){ 360.0f, 230.0f };

    ORB_TEST_CHECK(orb_frame_ribbon_build(rb, src, &meta));
    ORB_TEST_CHECK(orb_frame_ribbon_is_active(rb));

    uint32_t rect_n = 0;
    const orb_ribbon_rect_t *rects = orb_frame_ribbon_dirty_rects(rb, &rect_n);
    ORB_TEST_CHECK(rects != NULL && rect_n > 0u && rect_n <= ORB_RIBBON_MAX_DIRTY_RECTS);

    uint16_t *snap_p0    = (uint16_t *)malloc(512u * 512u * sizeof(uint16_t));
    uint16_t *snap_p1024 = (uint16_t *)malloc(512u * 512u * sizeof(uint16_t));
    uint16_t *snap_p2048 = (uint16_t *)malloc(512u * 512u * sizeof(uint16_t));
    uint16_t *snap_p4095 = (uint16_t *)malloc(512u * 512u * sizeof(uint16_t));
    ORB_TEST_CHECK(snap_p0 && snap_p1024 && snap_p2048 && snap_p4095);

    ORB_TEST_CHECK(orb_frame_ribbon_render_phase(rb, src, 0u));
    memcpy(snap_p0, orb_frame_ribbon_get_frame(rb), 512u * 512u * sizeof(uint16_t));

    ORB_TEST_CHECK(orb_frame_ribbon_render_phase(rb, src, 1024u));
    memcpy(snap_p1024, orb_frame_ribbon_get_frame(rb), 512u * 512u * sizeof(uint16_t));

    ORB_TEST_CHECK(orb_frame_ribbon_render_phase(rb, src, 2048u));
    memcpy(snap_p2048, orb_frame_ribbon_get_frame(rb), 512u * 512u * sizeof(uint16_t));

    ORB_TEST_CHECK(orb_frame_ribbon_render_phase(rb, src, 4095u));
    memcpy(snap_p4095, orb_frame_ribbon_get_frame(rb), 512u * 512u * sizeof(uint16_t));

    /* Half-cycle symmetry: phase=0 (w0=0, c1@0.5) MUST match phase=2048 (w0=256, c0@0.5) identically */
    ORB_TEST_CHECK(memcmp(snap_p0, snap_p2048, 512u * 512u * sizeof(uint16_t)) == 0);

    /* Wrap continuity: phase=4095 -> phase=0 MUST have near-zero seam jump (max <= 2 channel steps) */
    int max_wrap_jump = 0;
    uint32_t changed_t0_t1 = 0;
    uint32_t outside_modified = 0;
    uint32_t outside_dirty_modified = 0;

    for (int y = 0; y < 512; y++) {
        for (int x = 0; x < 512; x++) {
            size_t idx = (size_t)y * 512u + (size_t)x;
            bool in_dirty = pt_in_dirty_rects(x, y, rects, rect_n);

            if (snap_p0[idx] != src[idx] || snap_p1024[idx] != src[idx]) {
                if (!in_dirty) outside_dirty_modified++;
            }
            if (snap_p0[idx] != snap_p1024[idx]) {
                changed_t0_t1++;
                if (!in_dirty) outside_modified++;
            }
            int wj = rgb565_channel_diff(snap_p4095[idx], snap_p0[idx]);
            if (wj > max_wrap_jump) max_wrap_jump = wj;
        }
    }

    ORB_TEST_CHECK(changed_t0_t1 > 5000u);      /* Strong unmistakable pixel flow inside ribbon */
    ORB_TEST_EQ_INT((int)outside_modified, 0);   /* ZERO pixels change outside dirty rects */
    ORB_TEST_EQ_INT((int)outside_dirty_modified, 0); /* 100% dirty rect coverage of all modified pixels */
    ORB_TEST_CHECK(max_wrap_jump <= 2);          /* Seamless wrap-around with zero discontinuity */

    /* Pure pixel advection check (ZERO sparkles/particles/fog/sheen):
     * On a uniform solid-color image, output MUST equal source identically at every phase. */
    uint16_t *solid = (uint16_t *)malloc(512u * 512u * sizeof(uint16_t));
    ORB_TEST_CHECK(solid != NULL);
    for (size_t i = 0; i < 512u * 512u; i++) solid[i] = 0x428Cu;

    orb_frame_ribbon_sync_source(rb, solid);
    for (uint32_t ph = 0; ph < 4096u; ph += 341u) {
        ORB_TEST_CHECK(orb_frame_ribbon_render_phase(rb, solid, ph));
        ORB_TEST_CHECK(memcmp(orb_frame_ribbon_get_frame(rb), solid, 512u * 512u * sizeof(uint16_t)) == 0);
    }

    free(solid);
    free(snap_p0);
    free(snap_p1024);
    free(snap_p2048);
    free(snap_p4095);
    orb_frame_ribbon_destroy(rb);
    free(src);
}

/* 3. Verify unidirectional flow direction (+tx along user stroke) */
static void test_flow_direction_matches_stroke_tangent(void)
{
    /* Dark canvas with a single bright vertical bar at canvas x=230..236 */
    uint16_t *src = (uint16_t *)calloc(512u * 512u, sizeof(uint16_t));
    ORB_TEST_CHECK(src != NULL);
    for (int y = 0; y < 512; y++) {
        for (int x = 230; x <= 236; x++) {
            src[y * 512 + x] = 0xFFFFu;
        }
    }

    orb_media_meta_t meta;
    orb_media_meta_defaults(&meta);
    meta.fx.ribbons.on = true;
    meta.fx.ribbons.amp = 8.0f; /* -> 16 px flow amplitude */
    meta.fx.ribbons.stroke_count = 1;
    meta.fx.ribbons.strokes[0].count = 2;
    /* Left-to-right stroke centered on canvas y=256 (screen y=233) */
    meta.fx.ribbons.strokes[0].pts[0] = (orb_media_pt_t){ 120.0f, 233.0f };
    meta.fx.ribbons.strokes[0].pts[1] = (orb_media_pt_t){ 340.0f, 233.0f };

    orb_frame_ribbon_t *rb = orb_frame_ribbon_create();
    ORB_TEST_CHECK(rb != NULL);
    ORB_TEST_CHECK(orb_frame_ribbon_build(rb, src, &meta));

    /* At phase=2048 (p0=0.5, w0=1.0), flow samples src(x - 8, y), so the bright bar
     * originally at x=233 MUST appear downstream at x=241 (and NOT upstream at x=225!). */
    ORB_TEST_CHECK(orb_frame_ribbon_render_phase(rb, src, 2048u));
    const uint16_t *out = orb_frame_ribbon_get_frame(rb);
    ORB_TEST_CHECK(out[256u * 512u + 241u] == 0xFFFFu);
    ORB_TEST_CHECK(out[256u * 512u + 225u] == 0x0000u);

    orb_frame_ribbon_destroy(rb);
    free(src);
}

/* 4. Five cross-screen diagonal strokes: strictly bounded PSRAM (< 900 KB << 1.5 MB) & adaptive throttle */
static void test_five_cross_screen_strokes_bounded_memory_and_benchmark(void)
{
    uint16_t *src = alloc_textured_canvas();
    ORB_TEST_CHECK(src != NULL);

    orb_frame_ribbon_t *rb = orb_frame_ribbon_create();
    ORB_TEST_CHECK(rb != NULL);

    orb_media_meta_t meta;
    orb_media_meta_defaults(&meta);
    meta.fx.ribbons.on = true;
    meta.fx.ribbons.stroke_count = 5;

    /* 5 long cross-screen strokes */
    meta.fx.ribbons.strokes[0].count = 3;
    meta.fx.ribbons.strokes[0].pts[0] = (orb_media_pt_t){ 40.0f,  90.0f };
    meta.fx.ribbons.strokes[0].pts[1] = (orb_media_pt_t){ 233.0f, 140.0f };
    meta.fx.ribbons.strokes[0].pts[2] = (orb_media_pt_t){ 425.0f, 110.0f };

    meta.fx.ribbons.strokes[1].count = 3;
    meta.fx.ribbons.strokes[1].pts[0] = (orb_media_pt_t){ 35.0f,  195.0f };
    meta.fx.ribbons.strokes[1].pts[1] = (orb_media_pt_t){ 233.0f, 233.0f };
    meta.fx.ribbons.strokes[1].pts[2] = (orb_media_pt_t){ 430.0f, 210.0f };

    meta.fx.ribbons.strokes[2].count = 3;
    meta.fx.ribbons.strokes[2].pts[0] = (orb_media_pt_t){ 45.0f,  310.0f };
    meta.fx.ribbons.strokes[2].pts[1] = (orb_media_pt_t){ 233.0f, 285.0f };
    meta.fx.ribbons.strokes[2].pts[2] = (orb_media_pt_t){ 420.0f, 340.0f };

    meta.fx.ribbons.strokes[3].count = 2;
    meta.fx.ribbons.strokes[3].pts[0] = (orb_media_pt_t){ 60.0f,  60.0f };
    meta.fx.ribbons.strokes[3].pts[1] = (orb_media_pt_t){ 405.0f, 405.0f };

    meta.fx.ribbons.strokes[4].count = 2;
    meta.fx.ribbons.strokes[4].pts[0] = (orb_media_pt_t){ 405.0f, 60.0f };
    meta.fx.ribbons.strokes[4].pts[1] = (orb_media_pt_t){ 60.0f,  405.0f };

    double t0 = now_ms();
    ORB_TEST_CHECK(orb_frame_ribbon_build(rb, src, &meta));
    double build_5_ms = now_ms() - t0;

    orb_ribbon_stats_t st5;
    orb_frame_ribbon_get_stats(rb, &st5);
    ORB_TEST_CHECK(st5.pixel_count > 10000u);
    ORB_TEST_CHECK(st5.pixel_count <= ORB_RIBBON_MAX_PIXELS);
    ORB_TEST_CHECK(st5.dirty_rect_count > 0u && st5.dirty_rect_count <= ORB_RIBBON_MAX_DIRTY_RECTS);
    /* Steady-state PSRAM <= 512 KB + 312.5 KB = 844,288 B (<< 1.5 MB OOM bar) */
    ORB_TEST_CHECK(st5.psram_bytes <= (512u * 1024u + ORB_RIBBON_MAX_PIXELS * 8u));
    ORB_TEST_CHECK(st5.target_interval_ms >= 33u && st5.target_interval_ms <= 50u);

    /* Benchmark 100 frames of 5-stroke worst case */
    double r0 = now_ms();
    for (int f = 0; f < 100; f++) {
        ORB_TEST_CHECK(orb_frame_ribbon_step(rb, src, 33u));
    }
    double avg_5_ms = (now_ms() - r0) / 100.0;

    /* Also benchmark typical 1-stroke & 2-stroke cases */
    meta.fx.ribbons.stroke_count = 1;
    meta.fx.ribbons.strokes[0].count = 3;
    meta.fx.ribbons.strokes[0].pts[0] = (orb_media_pt_t){ 95.0f,  175.0f };
    meta.fx.ribbons.strokes[0].pts[1] = (orb_media_pt_t){ 233.0f, 168.0f };
    meta.fx.ribbons.strokes[0].pts[2] = (orb_media_pt_t){ 365.0f, 180.0f };
    double tb1 = now_ms();
    ORB_TEST_CHECK(orb_frame_ribbon_build(rb, src, &meta));
    double build_1_ms = now_ms() - tb1;

    orb_ribbon_stats_t st1;
    orb_frame_ribbon_get_stats(rb, &st1);
    double r1 = now_ms();
    for (int f = 0; f < 100; f++) {
        ORB_TEST_CHECK(orb_frame_ribbon_step(rb, src, 33u));
    }
    double avg_1_ms = (now_ms() - r1) / 100.0;

    meta.fx.ribbons.stroke_count = 2;
    meta.fx.ribbons.strokes[1].count = 3;
    meta.fx.ribbons.strokes[1].pts[0] = (orb_media_pt_t){ 100.0f, 355.0f };
    meta.fx.ribbons.strokes[1].pts[1] = (orb_media_pt_t){ 233.0f, 365.0f };
    meta.fx.ribbons.strokes[1].pts[2] = (orb_media_pt_t){ 360.0f, 350.0f };
    double tb2 = now_ms();
    ORB_TEST_CHECK(orb_frame_ribbon_build(rb, src, &meta));
    double build_2_ms = now_ms() - tb2;

    orb_ribbon_stats_t st2;
    orb_frame_ribbon_get_stats(rb, &st2);
    double r2 = now_ms();
    for (int f = 0; f < 100; f++) {
        ORB_TEST_CHECK(orb_frame_ribbon_step(rb, src, 33u));
    }
    double avg_2_ms = (now_ms() - r2) / 100.0;

    printf("  [bench] 1-stroke: px=%u tiles=%u rects=%u dirty_area=%u (%.1f%% scr) psram=%zu B build=%.2f ms render=%.3f ms/frame interval=%u ms\n",
           st1.pixel_count, st1.tile_count, st1.dirty_rect_count, st1.dirty_area_px,
           (double)st1.dirty_area_px * 100.0 / (466.0 * 466.0),
           st1.psram_bytes, build_1_ms, avg_1_ms, st1.target_interval_ms);
    printf("  [bench] 2-stroke: px=%u tiles=%u rects=%u dirty_area=%u (%.1f%% scr) psram=%zu B build=%.2f ms render=%.3f ms/frame interval=%u ms\n",
           st2.pixel_count, st2.tile_count, st2.dirty_rect_count, st2.dirty_area_px,
           (double)st2.dirty_area_px * 100.0 / (466.0 * 466.0),
           st2.psram_bytes, build_2_ms, avg_2_ms, st2.target_interval_ms);
    printf("  [bench] 5-stroke: px=%u tiles=%u rects=%u dirty_area=%u (%.1f%% scr) psram=%zu B build=%.2f ms render=%.3f ms/frame interval=%u ms capped=%d\n",
           st5.pixel_count, st5.tile_count, st5.dirty_rect_count, st5.dirty_area_px,
           (double)st5.dirty_area_px * 100.0 / (466.0 * 466.0),
           st5.psram_bytes, build_5_ms, avg_5_ms, st5.target_interval_ms, (int)st5.capped);

    ORB_TEST_CHECK(build_1_ms < 20.0);
    ORB_TEST_CHECK(build_2_ms < 30.0);
    ORB_TEST_CHECK(build_5_ms < 50.0);
    ORB_TEST_CHECK(st1.target_interval_ms == 33u);
    ORB_TEST_CHECK(st2.target_interval_ms == 33u || st2.target_interval_ms == 40u);

    orb_frame_ribbon_destroy(rb);
    free(src);
}

/* 5. Built-in sunset fallback art renders fast (<= 250 ms) and shows clear flow in BOTH sky clouds & lake */
static void test_fallback_sunset_cloud_and_water_flow_visible(void)
{
    orb_frame_player_t *p = orb_frame_player_create();
    ORB_TEST_CHECK(p != NULL);

    double t0 = now_ms();
    orb_frame_player_load_fallback(p);
    double fb_ms = now_ms() - t0;
    printf("  [bench] fallback sunset 512x512 render: %.2f ms\n", fb_ms);
    ORB_TEST_CHECK(fb_ms < 250.0);

    const uint16_t *src = orb_frame_player_get_frame(p);
    ORB_TEST_CHECK(src != NULL);

    orb_media_meta_t meta;
    orb_media_meta_defaults(&meta);
    meta.fx.ribbons.on = true;
    meta.fx.ribbons.stroke_count = 2;
    /* Horizontal stroke across mid-sky clouds */
    meta.fx.ribbons.strokes[0].count = 3;
    meta.fx.ribbons.strokes[0].pts[0] = (orb_media_pt_t){ 95.0f,  175.0f };
    meta.fx.ribbons.strokes[0].pts[1] = (orb_media_pt_t){ 225.0f, 168.0f };
    meta.fx.ribbons.strokes[0].pts[2] = (orb_media_pt_t){ 360.0f, 180.0f };
    /* Horizontal stroke across shimmering twilight lake */
    meta.fx.ribbons.strokes[1].count = 3;
    meta.fx.ribbons.strokes[1].pts[0] = (orb_media_pt_t){ 105.0f, 365.0f };
    meta.fx.ribbons.strokes[1].pts[1] = (orb_media_pt_t){ 233.0f, 370.0f };
    meta.fx.ribbons.strokes[1].pts[2] = (orb_media_pt_t){ 355.0f, 362.0f };

    orb_frame_ribbon_t *rb = orb_frame_ribbon_create();
    ORB_TEST_CHECK(rb != NULL);
    ORB_TEST_CHECK(orb_frame_ribbon_build(rb, src, &meta));

    uint16_t *f0 = (uint16_t *)malloc(512u * 512u * sizeof(uint16_t));
    uint16_t *f1 = (uint16_t *)malloc(512u * 512u * sizeof(uint16_t));
    ORB_TEST_CHECK(f0 && f1);

    ORB_TEST_CHECK(orb_frame_ribbon_render_phase(rb, src, 0u));
    memcpy(f0, orb_frame_ribbon_get_frame(rb), 512u * 512u * sizeof(uint16_t));
    ORB_TEST_CHECK(orb_frame_ribbon_render_phase(rb, src, 1024u));
    memcpy(f1, orb_frame_ribbon_get_frame(rb), 512u * 512u * sizeof(uint16_t));

    uint32_t sky_diff1 = 0, sky_diff2 = 0;
    uint32_t lake_diff1 = 0, lake_diff2 = 0;
    for (int y = 140; y < 250; y++) {
        for (int x = 90; x < 420; x++) {
            int d = rgb565_channel_diff(f0[y * 512 + x], f1[y * 512 + x]);
            if (d >= 1) sky_diff1++;
            if (d >= 2) sky_diff2++;
        }
    }
    for (int y = 355; y < 445; y++) {
        for (int x = 100; x < 410; x++) {
            int d = rgb565_channel_diff(f0[y * 512 + x], f1[y * 512 + x]);
            if (d >= 1) lake_diff1++;
            if (d >= 2) lake_diff2++;
        }
    }
    printf("  [fallback flow visibility] sky(>=1:%u >=2:%u) lake(>=1:%u >=2:%u)\n",
           sky_diff1, sky_diff2, lake_diff1, lake_diff2);
    ORB_TEST_CHECK(sky_diff1 > 3000u && sky_diff2 > 750u);
    ORB_TEST_CHECK(lake_diff1 > 3000u && lake_diff2 > 1000u);

    free(f0);
    free(f1);
    orb_frame_ribbon_destroy(rb);
    orb_frame_player_destroy(p);
}

int main(void)
{
    ORB_TEST_RUN(test_idle_zero_copy_and_clear);
    ORB_TEST_RUN(test_dual_phase_advection_and_dirty_coverage);
    ORB_TEST_RUN(test_flow_direction_matches_stroke_tangent);
    ORB_TEST_RUN(test_five_cross_screen_strokes_bounded_memory_and_benchmark);
    ORB_TEST_RUN(test_fallback_sunset_cloud_and_water_flow_visible);

    ORB_TEST_SUMMARY("test_frame_ribbon");
}
