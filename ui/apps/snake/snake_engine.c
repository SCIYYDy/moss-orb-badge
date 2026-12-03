#include "snake_engine.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SNAKE_BASE_SPEED     92.0f
#define SNAKE_MAX_SPEED      196.0f
#define SNAKE_MAX_TURN_RATE  4.4f  /* rad/s */
#define SNAKE_TILT_DEADZONE  0.14f
#define SNAKE_INIT_PTS       15
#define SNAKE_PLAY_R         (SNAKE_ARENA_R - SNAKE_HEAD_R - 2.0f)

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float smoothstep_f(float e0, float e1, float x)
{
    float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static float wrap_pi(float a)
{
    while (a >  (float)M_PI) a -= 2.0f * (float)M_PI;
    while (a < -(float)M_PI) a += 2.0f * (float)M_PI;
    return a;
}

static inline uint32_t xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x ? x : 0xCAFEBABEu;
    return *state;
}

static inline float rand_f01(uint32_t *state)
{
    return (float)(xorshift32(state) & 0xFFFFu) / 65535.0f;
}

static inline uint16_t rgb565_make(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((uint16_t)(r & 0xF8) << 8) |
                      ((uint16_t)(g & 0xFC) << 3) |
                      ((uint16_t)(b >> 3)));
}

static inline uint16_t rgb565_blend(uint16_t dst, uint8_t sr, uint8_t sg, uint8_t sb, float alpha)
{
    if (alpha <= 0.004f) return dst;
    if (alpha >= 0.996f) return rgb565_make(sr, sg, sb);
    int dr = ((dst >> 11) & 0x1F) * 255 / 31;
    int dg = ((dst >> 5)  & 0x3F) * 255 / 63;
    int db = ( dst        & 0x1F) * 255 / 31;
    int r = dr + (int)lroundf((float)(sr - dr) * alpha);
    int g = dg + (int)lroundf((float)(sg - dg) * alpha);
    int b = db + (int)lroundf((float)(sb - db) * alpha);
    return rgb565_make((uint8_t)r, (uint8_t)g, (uint8_t)b);
}

static inline uint16_t rgb565_add(uint16_t dst, uint8_t ar, uint8_t ag, uint8_t ab, float weight)
{
    if (weight <= 0.004f) return dst;
    int dr = ((dst >> 11) & 0x1F) * 255 / 31;
    int dg = ((dst >> 5)  & 0x3F) * 255 / 63;
    int db = ( dst        & 0x1F) * 255 / 31;
    int r = dr + (int)lroundf((float)ar * weight);
    int g = dg + (int)lroundf((float)ag * weight);
    int b = db + (int)lroundf((float)ab * weight);
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return rgb565_make((uint8_t)r, (uint8_t)g, (uint8_t)b);
}

static void render_arena_bg(snake_engine_t *eng)
{
    static const float bayer4[4][4] = {
        { 0.0f / 16.0f,  8.0f / 16.0f,  2.0f / 16.0f, 10.0f / 16.0f},
        {12.0f / 16.0f,  4.0f / 16.0f, 14.0f / 16.0f,  6.0f / 16.0f},
        { 3.0f / 16.0f, 11.0f / 16.0f,  1.0f / 16.0f,  9.0f / 16.0f},
        {15.0f / 16.0f,  7.0f / 16.0f, 13.0f / 16.0f,  5.0f / 16.0f},
    };
    for (int y = 0; y < SNAKE_ARENA_SIZE; y++) {
        float dy = ((float)y + 0.5f) - SNAKE_ARENA_CY;
        for (int x = 0; x < SNAKE_ARENA_SIZE; x++) {
            float dx = ((float)x + 0.5f) - SNAKE_ARENA_CX;
            float r = sqrtf(dx * dx + dy * dy);
            uint16_t c = 0x0000;

            if (r <= SNAKE_ARENA_R + 5.0f) {
                /* Deep obsidian-emerald floor with subtle dither to avoid RGB565 rings */
                float rn = clampf(r / SNAKE_ARENA_R, 0.0f, 1.0f);
                float floor_cov = 1.0f - smoothstep_f(SNAKE_ARENA_R - 1.0f, SNAKE_ARENA_R + 1.0f, r);
                float dith = (bayer4[y & 3][x & 3] - 0.5f) * 3.2f;
                uint8_t fr = (uint8_t)clampf(9.0f  * (1.0f - rn * 0.60f) + dith, 0.0f, 255.0f);
                uint8_t fg = (uint8_t)clampf(26.0f * (1.0f - rn * 0.60f) + dith * 0.6f, 0.0f, 255.0f);
                uint8_t fb = (uint8_t)clampf(17.0f * (1.0f - rn * 0.60f) + dith, 0.0f, 255.0f);
                c = rgb565_blend(0x0000, fr, fg, fb, floor_cov);

                /* Subtle inner concentric rings (R=66, R=132) */
                float d_r1 = fabsf(r - 66.0f);
                float d_r2 = fabsf(r - 132.0f);
                float grid_w = (1.0f - smoothstep_f(0.0f, 1.4f, d_r1)) * 0.20f +
                               (1.0f - smoothstep_f(0.0f, 1.4f, d_r2)) * 0.22f;
                if (grid_w > 0.005f) {
                    c = rgb565_add(c, 74, 222, 128, grid_w);
                }

                /* Cardinal rim tick marks (N/E/S/W) */
                if (r >= SNAKE_ARENA_R - 11.0f && r <= SNAKE_ARENA_R - 3.0f &&
                    (fabsf(dx) <= 1.2f || fabsf(dy) <= 1.2f)) {
                    c = rgb565_add(c, 74, 222, 128, 0.35f);
                }

                /* Luminous circular arena border */
                float d_rim = fabsf(r - SNAKE_ARENA_R);
                float rim_line = 1.0f - smoothstep_f(0.7f, 2.2f, d_rim);
                float rim_glow = expf(-d_rim * d_rim * 0.14f) * 0.26f;
                c = rgb565_add(c, 74, 222, 128, rim_line * 0.58f + rim_glow);
            }

            eng->bg_pixels[y * SNAKE_ARENA_SIZE + x] = c;
        }
    }
}

static float dist_point_seg(float px, float py, float ax, float ay, float bx, float by, float *out_h)
{
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = (denom > 1e-5f) ? clampf((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
    if (out_h) *out_h = h;
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy);
}

static void spawn_food_pos(snake_engine_t *eng, float *out_x, float *out_y)
{
    const float max_r = SNAKE_PLAY_R - 22.0f;
    float best_x = SNAKE_ARENA_CX - 64.0f;
    float best_y = SNAKE_ARENA_CY - 52.0f;
    float best_min_d = -1.0f;

    for (int attempt = 0; attempt < 28; attempt++) {
        float a = rand_f01(&eng->rng_state) * 2.0f * (float)M_PI;
        float r = sqrtf(0.10f + 0.90f * rand_f01(&eng->rng_state)) * max_r;
        float fx = SNAKE_ARENA_CX + cosf(a) * r;
        float fy = SNAKE_ARENA_CY + sinf(a) * r;

        /* Avoid top HUD score band (y < 76 inside arena) */
        if (fy < 76.0f && fabsf(fx - SNAKE_ARENA_CX) < 88.0f) {
            continue;
        }

        float min_d = 1e6f;
        for (int i = 0; i < eng->pt_count; i++) {
            float d = hypotf(fx - eng->pts[i].x, fy - eng->pts[i].y);
            if (d < min_d) min_d = d;
        }
        if (min_d > best_min_d) {
            best_min_d = min_d;
            best_x = fx;
            best_y = fy;
        }
        if (min_d >= 44.0f) {
            break;
        }
    }

    *out_x = best_x;
    *out_y = best_y;
}

static void composite_rect(snake_engine_t *eng, int x1, int y1, int x2, int y2)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= SNAKE_ARENA_SIZE) x2 = SNAKE_ARENA_SIZE - 1;
    if (y2 >= SNAKE_ARENA_SIZE) y2 = SNAKE_ARENA_SIZE - 1;
    if (x2 < x1 || y2 < y1) return;

    uint16_t *fb_base = (uint16_t *)eng->fb_buf->data;
    uint32_t stride_px = eng->fb_buf->header.stride / sizeof(uint16_t);

    /* 1. Restore clean background inside rect */
    int rw = x2 - x1 + 1;
    for (int y = y1; y <= y2; y++) {
        memcpy(fb_base + (uint32_t)y * stride_px + x1,
               &eng->bg_pixels[y * SNAKE_ARENA_SIZE + x1],
               (size_t)rw * sizeof(uint16_t));
    }

    float pulse = 0.5f + 0.5f * sinf((float)eng->anim_ms * 0.0065f);

    /* 2. Composite normal pink food if inside rect */
    if (eng->food_x + 18.0f >= (float)x1 && eng->food_x - 18.0f <= (float)x2 &&
        eng->food_y + 18.0f >= (float)y1 && eng->food_y - 18.0f <= (float)y2) {
        int fx1 = (int)floorf(eng->food_x - 18.0f);
        int fy1 = (int)floorf(eng->food_y - 18.0f);
        int fx2 = (int)ceilf(eng->food_x + 18.0f);
        int fy2 = (int)ceilf(eng->food_y + 18.0f);
        if (fx1 < x1) fx1 = x1;
        if (fy1 < y1) fy1 = y1;
        if (fx2 > x2) fx2 = x2;
        if (fy2 > y2) fy2 = y2;

        float core_r = 5.8f + pulse * 1.1f;
        float glow_k = 0.032f - pulse * 0.008f;
        for (int y = fy1; y <= fy2; y++) {
            uint16_t *row = fb_base + (uint32_t)y * stride_px;
            float dy = ((float)y + 0.5f) - eng->food_y;
            for (int x = fx1; x <= fx2; x++) {
                float dx = ((float)x + 0.5f) - eng->food_x;
                float d = sqrtf(dx * dx + dy * dy);
                float glow = expf(-d * d * glow_k) * (0.58f + pulse * 0.24f);
                uint16_t c = rgb565_add(row[x], 244, 114, 182, glow);
                float body = 1.0f - smoothstep_f(core_r - 1.2f, core_r + 0.8f, d);
                if (body > 0.01f) {
                    c = rgb565_blend(c, 249, 168, 212, body);
                    float center = 1.0f - smoothstep_f(1.5f, 3.6f, d);
                    c = rgb565_blend(c, 255, 245, 250, center * 0.8f);
                }
                row[x] = c;
            }
        }
    }

    /* 3. Composite timed bonus golden fruit if active & inside rect */
    if (eng->bonus_active &&
        eng->bonus_x + 18.0f >= (float)x1 && eng->bonus_x - 18.0f <= (float)x2 &&
        eng->bonus_y + 18.0f >= (float)y1 && eng->bonus_y - 18.0f <= (float)y2) {
        int bx1 = (int)floorf(eng->bonus_x - 18.0f);
        int by1 = (int)floorf(eng->bonus_y - 18.0f);
        int bx2 = (int)ceilf(eng->bonus_x + 18.0f);
        int by2 = (int)ceilf(eng->bonus_y + 18.0f);
        if (bx1 < x1) bx1 = x1;
        if (by1 < y1) by1 = y1;
        if (bx2 > x2) bx2 = x2;
        if (by2 > y2) by2 = y2;

        float rem_frac = (eng->bonus_total_ms > 0)
                         ? ((float)eng->bonus_remain_ms / (float)eng->bonus_total_ms)
                         : 0.0f;
        float b_pulse = 0.5f + 0.5f * sinf((float)eng->anim_ms * 0.012f);

        for (int y = by1; y <= by2; y++) {
            uint16_t *row = fb_base + (uint32_t)y * stride_px;
            float dy = ((float)y + 0.5f) - eng->bonus_y;
            for (int x = bx1; x <= bx2; x++) {
                float dx = ((float)x + 0.5f) - eng->bonus_x;
                float d = sqrtf(dx * dx + dy * dy);
                float diamond = fabsf(dx) + fabsf(dy);

                float glow = expf(-d * d * 0.025f) * (0.55f + 0.25f * b_pulse);
                uint16_t c = rgb565_add(row[x], 250, 204, 21, glow);

                /* Countdown ring around bonus fruit */
                float d_ring = fabsf(d - 12.0f);
                if (d_ring < 1.5f) {
                    float ang = atan2f(dy, dx) + (float)M_PI * 0.5f;
                    if (ang < 0.0f) ang += 2.0f * (float)M_PI;
                    if (ang <= rem_frac * 2.0f * (float)M_PI) {
                        float rw_cov = 1.0f - smoothstep_f(0.4f, 1.5f, d_ring);
                        c = rgb565_blend(c, 254, 240, 138, rw_cov * 0.85f);
                    }
                }

                float core = 1.0f - smoothstep_f(6.8f, 8.8f, diamond);
                if (core > 0.01f) {
                    c = rgb565_blend(c, 254, 240, 138, core);
                    float center = 1.0f - smoothstep_f(2.0f, 4.5f, diamond);
                    c = rgb565_blend(c, 255, 255, 255, center * 0.85f);
                }
                row[x] = c;
            }
        }
    }

    /* 4. Composite neon snake body smoothly (nearest-segment SDF prevents joint seams) */
    int n = eng->pt_count;
    if (n >= 2) {
        int active_segs[SNAKE_MAX_PTS];
        int active_cnt = 0;
        float min_sx = (float)x2, max_sx = (float)x1;
        float min_sy = (float)y2, max_sy = (float)y1;

        for (int i = 0; i < n - 1; i++) {
            float ax = eng->pts[i].x, ay = eng->pts[i].y;
            float bx = eng->pts[i + 1].x, by = eng->pts[i + 1].y;
            float r_glow = 12.6f;
            float s_min_x = fminf(ax, bx) - r_glow;
            float s_max_x = fmaxf(ax, bx) + r_glow;
            float s_min_y = fminf(ay, by) - r_glow;
            float s_max_y = fmaxf(ay, by) + r_glow;
            if (s_max_x < (float)x1 || s_min_x > (float)x2 ||
                s_max_y < (float)y1 || s_min_y > (float)y2) {
                continue;
            }
            active_segs[active_cnt++] = i;
            if (s_min_x < min_sx) min_sx = s_min_x;
            if (s_max_x > max_sx) max_sx = s_max_x;
            if (s_min_y < min_sy) min_sy = s_min_y;
            if (s_max_y > max_sy) max_sy = s_max_y;
        }

        if (active_cnt > 0) {
            int sx1 = (int)floorf(min_sx);
            int sy1 = (int)floorf(min_sy);
            int sx2 = (int)ceilf(max_sx);
            int sy2 = (int)ceilf(max_sy);
            if (sx1 < x1) sx1 = x1;
            if (sy1 < y1) sy1 = y1;
            if (sx2 > x2) sx2 = x2;
            if (sy2 > y2) sy2 = y2;

            for (int y = sy1; y <= sy2; y++) {
                uint16_t *row = fb_base + (uint32_t)y * stride_px;
                float py = (float)y + 0.5f;
                for (int x = sx1; x <= sx2; x++) {
                    float px = (float)x + 0.5f;
                    float best_score = 1e6f;
                    float best_d = 1e6f;
                    float best_t = 0.0f;

                    for (int k = 0; k < active_cnt; k++) {
                        int i = active_segs[k];
                        float h = 0.0f;
                        float d = dist_point_seg(px, py,
                                                 eng->pts[i].x, eng->pts[i].y,
                                                 eng->pts[i + 1].x, eng->pts[i + 1].y,
                                                 &h);
                        float t = ((float)i + h) / (float)(n - 1);
                        float r_core = 2.2f + 4.4f * smoothstep_f(0.0f, 0.36f, t);
                        float norm_d = d - r_core;
                        if (norm_d < best_score) {
                            best_score = norm_d;
                            best_d = d;
                            best_t = t;
                        }
                    }

                    float r_core = 2.2f + 4.4f * smoothstep_f(0.0f, 0.36f, best_t);
                    if (best_d > r_core + 6.0f) continue;

                    float trail_fade = smoothstep_f(0.0f, 0.28f, best_t);
                    float d_out = fmaxf(best_d - r_core, 0.0f);
                    float glow = expf(-d_out * d_out * 0.085f) * (0.44f * (0.20f + 0.80f * trail_fade));
                    uint16_t c = rgb565_add(row[x], 74, 222, 128, glow);

                    float body = 1.0f - smoothstep_f(r_core - 1.1f, r_core + 0.8f, best_d);
                    if (body > 0.01f) {
                        uint8_t cr = (uint8_t)lroundf(20.0f + 62.0f * best_t);
                        uint8_t cg = (uint8_t)lroundf(165.0f + 78.0f * best_t);
                        uint8_t cb = (uint8_t)lroundf(82.0f + 66.0f * best_t);
                        float alpha = body * (0.22f + 0.78f * trail_fade);
                        c = rgb565_blend(c, cr, cg, cb, alpha);
                        if (best_t > 0.22f) {
                            float spine = (1.0f - smoothstep_f(0.0f, r_core * 0.58f, best_d)) * 0.48f * trail_fade;
                            c = rgb565_blend(c, 220, 252, 231, spine);
                        }
                    }
                    row[x] = c;
                }
            }
        }
    }

    /* 5. Composite snake head + subtle directional eyes */
    if (eng->head_x + 16.0f >= (float)x1 && eng->head_x - 16.0f <= (float)x2 &&
        eng->head_y + 16.0f >= (float)y1 && eng->head_y - 16.0f <= (float)y2) {
        int hx1 = (int)floorf(eng->head_x - 16.0f);
        int hy1 = (int)floorf(eng->head_y - 16.0f);
        int hx2 = (int)ceilf(eng->head_x + 16.0f);
        int hy2 = (int)ceilf(eng->head_y + 16.0f);
        if (hx1 < x1) hx1 = x1;
        if (hy1 < y1) hy1 = y1;
        if (hx2 > x2) hx2 = x2;
        if (hy2 > y2) hy2 = y2;

        float fwd_x = cosf(eng->heading_rad);
        float fwd_y = sinf(eng->heading_rad);
        float side_x = -fwd_y;
        float side_y =  fwd_x;
        float e1x = eng->head_x + fwd_x * 2.8f + side_x * 2.9f;
        float e1y = eng->head_y + fwd_y * 2.8f + side_y * 2.9f;
        float e2x = eng->head_x + fwd_x * 2.8f - side_x * 2.9f;
        float e2y = eng->head_y + fwd_y * 2.8f - side_y * 2.9f;

        for (int y = hy1; y <= hy2; y++) {
            uint16_t *row = fb_base + (uint32_t)y * stride_px;
            float py = (float)y + 0.5f;
            for (int x = hx1; x <= hx2; x++) {
                float px = (float)x + 0.5f;
                float d = hypotf(px - eng->head_x, py - eng->head_y);
                float glow = expf(-d * d * 0.025f) * 0.42f;
                uint16_t c = rgb565_add(row[x], 74, 222, 128, glow);

                float head_cov = 1.0f - smoothstep_f(SNAKE_HEAD_R - 1.0f, SNAKE_HEAD_R + 0.8f, d);
                if (head_cov > 0.01f) {
                    c = rgb565_blend(c, 187, 247, 208, head_cov);
                    float d_eye1 = hypotf(px - e1x, py - e1y);
                    float d_eye2 = hypotf(px - e2x, py - e2y);
                    float eye = fmaxf(1.0f - smoothstep_f(1.0f, 1.9f, d_eye1),
                                      1.0f - smoothstep_f(1.0f, 1.9f, d_eye2));
                    if (eye > 0.01f) {
                        c = rgb565_blend(c, 5, 46, 22, eye);
                    }
                }
                row[x] = c;
            }
        }
    }
}

static void invalidate_local_rect(snake_engine_t *eng, lv_obj_t *img_obj, int x1, int y1, int x2, int y2)
{
    if (x1 < 0) x1 = 0;
    if (y1 < 0) y1 = 0;
    if (x2 >= SNAKE_ARENA_SIZE) x2 = SNAKE_ARENA_SIZE - 1;
    if (y2 >= SNAKE_ARENA_SIZE) y2 = SNAKE_ARENA_SIZE - 1;
    if (x2 < x1 || y2 < y1) return;

    composite_rect(eng, x1, y1, x2, y2);

    lv_area_t local_a = { .x1 = x1, .y1 = y1, .x2 = x2, .y2 = y2 };
    lv_draw_buf_flush_cache(eng->fb_buf, &local_a);

    if (img_obj) {
        lv_area_t obj_coords;
        lv_obj_get_coords(img_obj, &obj_coords);
        lv_area_t scr_a = {
            .x1 = obj_coords.x1 + x1,
            .y1 = obj_coords.y1 + y1,
            .x2 = obj_coords.x1 + x2,
            .y2 = obj_coords.y1 + y2,
        };
        lv_obj_invalidate_area(img_obj, &scr_a);
    }
}

static void compute_tail_box(const snake_engine_t *eng, lv_area_t *out)
{
    int count = eng->pt_count < 10 ? eng->pt_count : 10;
    float min_x = eng->pts[0].x, max_x = eng->pts[0].x;
    float min_y = eng->pts[0].y, max_y = eng->pts[0].y;
    for (int i = 1; i < count; i++) {
        if (eng->pts[i].x < min_x) min_x = eng->pts[i].x;
        if (eng->pts[i].x > max_x) max_x = eng->pts[i].x;
        if (eng->pts[i].y < min_y) min_y = eng->pts[i].y;
        if (eng->pts[i].y > max_y) max_y = eng->pts[i].y;
    }
    out->x1 = (int32_t)floorf(min_x - 16.0f);
    out->y1 = (int32_t)floorf(min_y - 16.0f);
    out->x2 = (int32_t)ceilf(max_x + 16.0f);
    out->y2 = (int32_t)ceilf(max_y + 16.0f);
}

bool snake_engine_init(snake_engine_t *eng)
{
    if (!eng) return false;
    memset(eng, 0, sizeof(*eng));
    eng->rng_state = 0x5EED1234u;

    eng->fb_buf = lv_draw_buf_create(SNAKE_ARENA_SIZE, SNAKE_ARENA_SIZE, LV_COLOR_FORMAT_RGB565, 0);
    eng->bg_pixels = (uint16_t *)lv_malloc(SNAKE_ARENA_SIZE * SNAKE_ARENA_SIZE * sizeof(uint16_t));
    if (!eng->fb_buf || !eng->bg_pixels) {
        snake_engine_deinit(eng);
        return false;
    }

    render_arena_bg(eng);
    snake_engine_reset(eng, NULL);
    return true;
}

void snake_engine_deinit(snake_engine_t *eng)
{
    if (!eng) return;
    if (eng->fb_buf) {
        lv_draw_buf_destroy(eng->fb_buf);
        eng->fb_buf = NULL;
    }
    if (eng->bg_pixels) {
        lv_free(eng->bg_pixels);
        eng->bg_pixels = NULL;
    }
}

void snake_engine_reset(snake_engine_t *eng, lv_obj_t *img_obj)
{
    if (!eng || !eng->fb_buf) return;

    eng->score = 0;
    eng->foods_eaten = 0;
    eng->anim_ms = 0;
    eng->speed_px_s = SNAKE_BASE_SPEED;
    eng->heading_rad = -0.78f; /* Up-right opening posture */
    eng->target_pts = SNAKE_INIT_PTS;
    eng->pt_count = SNAKE_INIT_PTS;
    eng->dist_accum = 0.0f;
    eng->bonus_active = false;
    eng->bonus_remain_ms = 0;
    eng->has_prev_bonus = false;

    /* Graceful curved initial snake body below center */
    float start_hx = SNAKE_ARENA_CX + 18.0f;
    float start_hy = SNAKE_ARENA_CY + 24.0f;
    for (int i = 0; i < eng->pt_count; i++) {
        float back = (float)(eng->pt_count - 1 - i);
        float a = eng->heading_rad + 0.045f * back;
        eng->pts[i].x = start_hx - cosf(a) * back * SNAKE_SEG_DS;
        eng->pts[i].y = start_hy - sinf(a) * back * SNAKE_SEG_DS;
    }
    eng->head_x = eng->pts[eng->pt_count - 1].x;
    eng->head_y = eng->pts[eng->pt_count - 1].y;

    /* Initial photogenic pink food in upper-left quadrant */
    eng->food_x = SNAKE_ARENA_CX - 66.0f;
    eng->food_y = SNAKE_ARENA_CY - 48.0f;

    compute_tail_box(eng, &eng->prev_tail_box);
    eng->has_prev_tail = true;

    composite_rect(eng, 0, 0, SNAKE_ARENA_SIZE - 1, SNAKE_ARENA_SIZE - 1);
    lv_draw_buf_flush_cache(eng->fb_buf, NULL);
    if (img_obj) {
        lv_obj_invalidate(img_obj);
    }
}

void snake_engine_spawn_bonus(snake_engine_t *eng)
{
    if (!eng) return;
    spawn_food_pos(eng, &eng->bonus_x, &eng->bonus_y);
    eng->bonus_active = true;
    eng->bonus_total_ms = 8500;
    eng->bonus_remain_ms = 8500;
    eng->prev_bonus_box.x1 = (int32_t)floorf(eng->bonus_x - 20.0f);
    eng->prev_bonus_box.y1 = (int32_t)floorf(eng->bonus_y - 20.0f);
    eng->prev_bonus_box.x2 = (int32_t)ceilf(eng->bonus_x + 20.0f);
    eng->prev_bonus_box.y2 = (int32_t)ceilf(eng->bonus_y + 20.0f);
    eng->has_prev_bonus = true;
}

snake_step_event_t snake_engine_step(snake_engine_t *eng,
                                     uint32_t dt_ms,
                                     float tilt_x,
                                     float tilt_y,
                                     bool moving,
                                     lv_obj_t *img_obj)
{
    if (!eng || !eng->fb_buf) return SNAKE_EVT_NONE;

    eng->anim_ms += dt_ms;
    float dt_s = (float)dt_ms * 0.001f;
    if (dt_s > 0.05f) dt_s = 0.05f;

    snake_step_event_t evt = SNAKE_EVT_NONE;
    float old_hx = eng->head_x;
    float old_hy = eng->head_y;

    bool food_moved = false;
    float old_fx = eng->food_x, old_fy = eng->food_y;

    if (moving) {
        /* 1. Continuous angle steering with angular turn-rate limit */
        float mag = hypotf(tilt_x, tilt_y);
        if (mag > SNAKE_TILT_DEADZONE) {
            float target_ang = atan2f(tilt_y, tilt_x);
            float diff = wrap_pi(target_ang - eng->heading_rad);
            float rate_scale = clampf((mag - SNAKE_TILT_DEADZONE) / 0.45f, 0.35f, 1.0f);
            float max_step = SNAKE_MAX_TURN_RATE * rate_scale * dt_s;
            if (diff >  max_step) diff =  max_step;
            if (diff < -max_step) diff = -max_step;
            eng->heading_rad = wrap_pi(eng->heading_rad + diff);
        }

        /* 2. Advance head */
        float step_dist = eng->speed_px_s * dt_s;
        eng->head_x += cosf(eng->heading_rad) * step_dist;
        eng->head_y += sinf(eng->heading_rad) * step_dist;
        eng->dist_accum += step_dist;

        while (eng->dist_accum >= SNAKE_SEG_DS) {
            eng->dist_accum -= SNAKE_SEG_DS;
            if (eng->pt_count < SNAKE_MAX_PTS) {
                eng->pts[eng->pt_count].x = eng->head_x;
                eng->pts[eng->pt_count].y = eng->head_y;
                eng->pt_count++;
            }
            while (eng->pt_count > eng->target_pts) {
                memmove(&eng->pts[0], &eng->pts[1],
                        (size_t)(eng->pt_count - 1) * sizeof(snake_pt_t));
                eng->pt_count--;
            }
        }
        /* Keep tip synced smoothly between samples */
        if (eng->pt_count > 0) {
            eng->pts[eng->pt_count - 1].x = eng->head_x;
            eng->pts[eng->pt_count - 1].y = eng->head_y;
        }

        /* 3. Circular boundary collision */
        float r_head = hypotf(eng->head_x - SNAKE_ARENA_CX, eng->head_y - SNAKE_ARENA_CY);
        if (r_head >= SNAKE_PLAY_R) {
            evt = SNAKE_EVT_CRASHED;
        }

        /* 4. Self-collision (skip recent ~28px neck) */
        if (evt == SNAKE_EVT_NONE && eng->pt_count > 12) {
            int limit = eng->pt_count - 9;
            for (int i = 0; i < limit; i++) {
                float d = hypotf(eng->head_x - eng->pts[i].x, eng->head_y - eng->pts[i].y);
                if (d < 8.5f) {
                    evt = SNAKE_EVT_CRASHED;
                    break;
                }
            }
        }

        /* 5. Food collision */
        if (evt == SNAKE_EVT_NONE) {
            float df = hypotf(eng->head_x - eng->food_x, eng->head_y - eng->food_y);
            if (df <= SNAKE_HEAD_R + 8.0f) {
                evt = SNAKE_EVT_ATE_FOOD;
                eng->score += 10;
                eng->foods_eaten++;
                if (eng->target_pts + 6 < SNAKE_MAX_PTS) {
                    eng->target_pts += 6;
                }
                eng->speed_px_s = SNAKE_BASE_SPEED + (float)eng->foods_eaten * 4.5f;
                if (eng->speed_px_s > SNAKE_MAX_SPEED) eng->speed_px_s = SNAKE_MAX_SPEED;

                food_moved = true;
                spawn_food_pos(eng, &eng->food_x, &eng->food_y);

                if (!eng->bonus_active && (eng->foods_eaten % 3 == 0)) {
                    snake_engine_spawn_bonus(eng);
                }
            }
        }

        /* 6. Bonus fruit collision & timer */
        if (eng->bonus_active) {
            if (evt != SNAKE_EVT_CRASHED &&
                hypotf(eng->head_x - eng->bonus_x, eng->head_y - eng->bonus_y) <= SNAKE_HEAD_R + 9.5f) {
                evt = SNAKE_EVT_ATE_BONUS;
                eng->score += 30;
                if (eng->target_pts + 8 < SNAKE_MAX_PTS) {
                    eng->target_pts += 8;
                }
                eng->speed_px_s += 3.0f;
                if (eng->speed_px_s > SNAKE_MAX_SPEED) eng->speed_px_s = SNAKE_MAX_SPEED;
                eng->bonus_active = false;
            } else if (eng->bonus_remain_ms > dt_ms) {
                eng->bonus_remain_ms -= dt_ms;
            } else {
                eng->bonus_active = false;
            }
        }
    }

    /* 7. Dirty-rect partial redraws (head, tail fade zone, foods) */
    int hx1 = (int)floorf(fminf(old_hx, eng->head_x) - 18.0f);
    int hy1 = (int)floorf(fminf(old_hy, eng->head_y) - 18.0f);
    int hx2 = (int)ceilf(fmaxf(old_hx, eng->head_x) + 18.0f);
    int hy2 = (int)ceilf(fmaxf(old_hy, eng->head_y) + 18.0f);
    invalidate_local_rect(eng, img_obj, hx1, hy1, hx2, hy2);

    if (moving) {
        lv_area_t cur_tail;
        compute_tail_box(eng, &cur_tail);
        int tx1 = eng->has_prev_tail ? (int)(eng->prev_tail_box.x1 < cur_tail.x1 ? eng->prev_tail_box.x1 : cur_tail.x1)
                                     : (int)cur_tail.x1;
        int ty1 = eng->has_prev_tail ? (int)(eng->prev_tail_box.y1 < cur_tail.y1 ? eng->prev_tail_box.y1 : cur_tail.y1)
                                     : (int)cur_tail.y1;
        int tx2 = eng->has_prev_tail ? (int)(eng->prev_tail_box.x2 > cur_tail.x2 ? eng->prev_tail_box.x2 : cur_tail.x2)
                                     : (int)cur_tail.x2;
        int ty2 = eng->has_prev_tail ? (int)(eng->prev_tail_box.y2 > cur_tail.y2 ? eng->prev_tail_box.y2 : cur_tail.y2)
                                     : (int)cur_tail.y2;
        invalidate_local_rect(eng, img_obj, tx1, ty1, tx2, ty2);
        eng->prev_tail_box = cur_tail;
        eng->has_prev_tail = true;
    }

    if (food_moved) {
        invalidate_local_rect(eng, img_obj,
                              (int)floorf(old_fx - 19.0f), (int)floorf(old_fy - 19.0f),
                              (int)ceilf(old_fx + 19.0f),  (int)ceilf(old_fy + 19.0f));
    }
    invalidate_local_rect(eng, img_obj,
                          (int)floorf(eng->food_x - 19.0f), (int)floorf(eng->food_y - 19.0f),
                          (int)ceilf(eng->food_x + 19.0f),  (int)ceilf(eng->food_y + 19.0f));

    if (eng->bonus_active || eng->has_prev_bonus) {
        if (eng->has_prev_bonus) {
            invalidate_local_rect(eng, img_obj,
                                  eng->prev_bonus_box.x1, eng->prev_bonus_box.y1,
                                  eng->prev_bonus_box.x2, eng->prev_bonus_box.y2);
        }
        if (eng->bonus_active) {
            int bx1 = (int)floorf(eng->bonus_x - 20.0f);
            int by1 = (int)floorf(eng->bonus_y - 20.0f);
            int bx2 = (int)ceilf(eng->bonus_x + 20.0f);
            int by2 = (int)ceilf(eng->bonus_y + 20.0f);
            invalidate_local_rect(eng, img_obj, bx1, by1, bx2, by2);
            eng->prev_bonus_box.x1 = bx1;
            eng->prev_bonus_box.y1 = by1;
            eng->prev_bonus_box.x2 = bx2;
            eng->prev_bonus_box.y2 = by2;
            eng->has_prev_bonus = true;
        } else {
            eng->has_prev_bonus = false;
        }
    }

    return evt;
}
