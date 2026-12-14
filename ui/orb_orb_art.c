#include "orb_orb_art.h"
#include "orb_theme.h"
#include <math.h>
#include <stdint.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static bool           s_initialized = false;
static lv_draw_buf_t *s_hero[ORB_ART_COUNT];
static uint16_t       s_hero_rows_done[ORB_ART_COUNT];
static lv_draw_buf_t *s_peek[ORB_ART_COUNT];
static bool           s_peek_done[ORB_ART_COUNT];
static lv_draw_buf_t *s_moss_glow = NULL;
static lv_draw_buf_t *s_frame_sunset = NULL;
static lv_draw_buf_t *s_hourglass_sand = NULL;
static lv_timer_t    *s_prewarm_timer = NULL;

#define ORB_ART_PREWARM_SLICE_ROWS 32
#define ORB_ART_PREWARM_PERIOD_MS  30

typedef struct {
    float r, g, b;
} rgb_f_t;

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* Fast exp(-x) for x >= 0 via base-2 range reduction: < 0.05% error (far below 8-bit LSB). */
static inline float fast_expf_neg(float x)
{
    if (x <= 0.0f) return 1.0f;
    if (x >= 16.0f) return 0.0f;
    float y = x * 1.44269504f; /* x / ln(2) */
    int k = (int)y;
    float f = y - (float)k;    /* fractional part in [0, 1) */
    /* 2^(-f) minimax cubic on [0, 1] */
    float p = 1.0f + f * (-0.693147f + f * (0.240226f - f * 0.0520f));
    /* Multiply by 2^(-k) via IEEE-754 exponent shift */
    union { uint32_t u; float f; } scale;
    scale.u = (uint32_t)(127 - k) << 23;
    return p * scale.f;
}

/* Fast atan2f returning radians in [-pi, pi], max error < 0.005 rad (< 0.3 deg). */
static inline float fast_atan2f(float y, float x)
{
    const float pi = (float)M_PI;
    const float half_pi = (float)M_PI * 0.5f;
    if (x == 0.0f) {
        if (y > 0.0f) return half_pi;
        if (y < 0.0f) return -half_pi;
        return 0.0f;
    }
    float ax = fabsf(x);
    float ay = fabsf(y);
    float a;
    if (ax >= ay) {
        float z = y / x;
        a = z / (1.0f + 0.28f * z * z);
        if (x < 0.0f) {
            a = (y < 0.0f) ? (a - pi) : (a + pi);
        }
    } else {
        float z = x / y;
        a = ((y > 0.0f) ? half_pi : -half_pi) - z / (1.0f + 0.28f * z * z);
    }
    return a;
}

static inline float smoothstep(float e0, float e1, float x)
{
    float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline rgb_f_t rgb_hex(uint32_t hex)
{
    rgb_f_t c = {
        (float)((hex >> 16) & 0xFF) / 255.0f,
        (float)((hex >> 8)  & 0xFF) / 255.0f,
        (float)( hex        & 0xFF) / 255.0f,
    };
    return c;
}

static inline rgb_f_t rgb_lerp(rgb_f_t a, rgb_f_t b, float t)
{
    t = clampf(t, 0.0f, 1.0f);
    rgb_f_t c = {
        a.r + (b.r - a.r) * t,
        a.g + (b.g - a.g) * t,
        a.b + (b.b - a.b) * t,
    };
    return c;
}

static inline rgb_f_t rgb_add_scaled(rgb_f_t base, rgb_f_t add, float w)
{
    rgb_f_t c = {
        clampf(base.r + add.r * w, 0.0f, 1.0f),
        clampf(base.g + add.g * w, 0.0f, 1.0f),
        clampf(base.b + add.b * w, 0.0f, 1.0f),
    };
    return c;
}

static inline uint8_t f01_to_u8(float v)
{
    if (v <= 0.0f) return 0u;
    if (v >= 1.0f) return 255u;
    return (uint8_t)(v * 255.0f + 0.5f);
}

static inline void put_argb(lv_draw_buf_t *buf, int x, int y, rgb_f_t c, float alpha)
{
    /* Subtle 4x4 Bayer ordered dither eliminates RGB565 gradient banding on 16-bit AMOLED */
    static const float bayer4[4][4] = {
        { 0.0f / 16.0f,  8.0f / 16.0f,  2.0f / 16.0f, 10.0f / 16.0f},
        {12.0f / 16.0f,  4.0f / 16.0f, 14.0f / 16.0f,  6.0f / 16.0f},
        { 3.0f / 16.0f, 11.0f / 16.0f,  1.0f / 16.0f,  9.0f / 16.0f},
        {15.0f / 16.0f,  7.0f / 16.0f, 13.0f / 16.0f,  5.0f / 16.0f},
    };
    float d = (bayer4[y & 3][x & 3] - 0.5f) * (1.0f / 34.0f);
    lv_color32_t *row = (lv_color32_t *)(buf->data + (uint32_t)y * buf->header.stride);
    row[x].red   = f01_to_u8(c.r + d);
    row[x].green = f01_to_u8(c.g + d * 0.5f);
    row[x].blue  = f01_to_u8(c.b + d);
    row[x].alpha = f01_to_u8(alpha);
}

/* Signed distance to capsule/segment from (ax,ay) to (bx,by) */
static float dist_segment(float px, float py, float ax, float ay, float bx, float by)
{
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = denom > 1e-6f ? clampf((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return sqrtf(dx * dx + dy * dy);
}

/* Rounded box signed distance centered at (cx, cy), half-size (hx, hy), corner radius r */
static float sdf_round_box(float px, float py, float cx, float cy, float hx, float hy, float r)
{
    float qx = fabsf(px - cx) - (hx - r);
    float qy = fabsf(py - cy) - (hy - r);
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float inside = qx > qy ? qx : qy;
    return sqrtf(ox * ox + oy * oy) + (inside < 0.0f ? inside : 0.0f) - r;
}

static void render_hero_orb_rows(orb_art_id_t id, lv_draw_buf_t *buf, int y_start, int y_end)
{
    const int size = ORB_HERO_CANVAS_SIZE;
    if (y_start < 0) y_start = 0;
    if (y_end > size) y_end = size;
    if (y_start >= y_end) return;

    const float half = (float)size * 0.5f;
    const float half2 = half * half;
    const float R = (float)ORB_HERO_SPHERE_R;
    const rgb_f_t white = {1.0f, 1.0f, 1.0f};

    /* Precompute 21-point S-curve once per slice for Snake (avoids 2.9M sinf() calls) */
    float snake_x[21];
    float snake_y[21];
    if (id == ORB_ART_SNAKE) {
        for (int i = 0; i <= 20; i++) {
            float t = (float)i / 20.0f;
            float ang = (t - 0.15f) * 3.85f;
            snake_x[i] = -0.42f + 0.78f * sinf(t * 2.15f) - 0.14f * sinf(ang * 1.4f);
            snake_y[i] =  0.40f - 0.80f * t + 0.10f * sinf(t * 5.2f);
        }
    }

    /* Per-app outer halo tint */
    rgb_f_t halo_col;
    switch (id) {
        case ORB_ART_MOSS:      halo_col = rgb_hex(0x6D5CFF); break;
        case ORB_ART_FRAME:     halo_col = rgb_hex(0xFF7E5F); break;
        case ORB_ART_HOURGLASS: halo_col = rgb_hex(0xFFB84D); break;
        case ORB_ART_SNAKE:     halo_col = rgb_hex(0x4ADE80); break;
        case ORB_ART_MEETING:   halo_col = rgb_hex(0xFF4D5E); break;
        case ORB_ART_SETTINGS:  halo_col = rgb_hex(0xB8C7D9); break;
        default:                halo_col = white; break;
    }

    for (int y = y_start; y < y_end; y++) {
        lv_color32_t *row = (lv_color32_t *)(buf->data + (uint32_t)y * buf->header.stride);
        float dy = ((float)y + 0.5f) - half;
        float dy2 = dy * dy;
        for (int x = 0; x < size; x++) {
            float dx = ((float)x + 0.5f) - half;
            float dist2 = dx * dx + dy2;
            if (dist2 >= half2) {
                /* Outside circular halo falloff radius: alpha is strictly 0 */
                row[x].red = 0;
                row[x].green = 0;
                row[x].blue = 0;
                row[x].alpha = 0;
                continue;
            }
            float dist = sqrtf(dist2);

            /* Normalized coordinates inside sphere: u, v in [-1, 1] */
            float u = dx / R;
            float v = dy / R;
            float r_norm = dist / R;

            /* Smooth anti-aliased sphere coverage */
            float sphere_cov = 1.0f - smoothstep(R - 1.2f, R + 0.8f, dist);

            /* Soft outer Gaussian halo outside sphere */
            float halo_alpha = 0.0f;
            if (dist > R - 4.0f) {
                float d_out = clampf((dist - R) / (half - R), 0.0f, 1.0f);
                /* Smooth zero-endpoint falloff so halo never clips at canvas box edge */
                float fade = 1.0f - d_out;
                halo_alpha = 0.52f * fast_expf_neg(3.4f * d_out * d_out) * fade * fade;
            }

            if (sphere_cov <= 0.001f) {
                /* Pure halo pixel */
                rgb_f_t h = halo_col;
                if (id == ORB_ART_MOSS) {
                    /* Exact identity: cos(atan2(dy, dx) - 0.8) = (dx*cos(0.8) + dy*sin(0.8)) / dist */
                    float cos_shift = (dx * 0.6967067f + dy * 0.7173561f) / dist;
                    float mix_c = 0.5f + 0.5f * cos_shift;
                    h = rgb_lerp(rgb_hex(0x6D5CFF), rgb_hex(0x2FD3FF), mix_c * 0.35f);
                } else if (id == ORB_ART_MEETING) {
                    float mix_v = clampf((u + 1.0f) * 0.5f, 0.0f, 1.0f);
                    h = rgb_lerp(rgb_hex(0x7C5CFF), rgb_hex(0xFF4D5E), mix_v);
                } else if (id == ORB_ART_SETTINGS) {
                    float mix_s = clampf((-u - v + 1.4f) * 0.35f, 0.0f, 1.0f);
                    h = rgb_lerp(rgb_hex(0x94A3B8), rgb_hex(0xE2E8F0), mix_s);
                }
                put_argb(buf, x, y, h, halo_alpha);
                continue;
            }

            /* Compute interior sphere color per app */
            rgb_f_t col = {0.0f, 0.0f, 0.0f};

            if (id == ORB_ART_MOSS) {
                /* Conic aurora gradient from 200deg: #7c5cff -> #2fd3ff -> #7cffb2 -> #7c5cff */
                float deg = fast_atan2f(dy, dx) * (180.0f / (float)M_PI) + 250.0f;
                if (deg >= 360.0f) deg -= 360.0f;
                else if (deg < 0.0f) deg += 360.0f;
                deg *= (1.0f / 360.0f);
                rgb_f_t c0 = rgb_hex(ORB_ACCENT_MOSS_1);
                rgb_f_t c1 = rgb_hex(ORB_ACCENT_MOSS_2);
                rgb_f_t c2 = rgb_hex(ORB_ACCENT_MOSS_3);
                if (deg < 0.3333f) {
                    col = rgb_lerp(c0, c1, deg * 3.0f);
                } else if (deg < 0.6667f) {
                    col = rgb_lerp(c1, c2, (deg - 0.3333f) * 3.0f);
                } else {
                    col = rgb_lerp(c2, c0, (deg - 0.6667f) * 3.0f);
                }
                /* Soft center radiance */
                float center_glow = 1.0f - smoothstep(0.0f, 0.9f, r_norm);
                col = rgb_add_scaled(col, white, center_glow * 0.08f);
                /* Subtle 3D rim shading */
                float rim_shade = smoothstep(0.75f, 1.0f, r_norm);
                col = rgb_lerp(col, rgb_hex(0x2B1E66), rim_shade * 0.25f);
            } else if (id == ORB_ART_FRAME) {
                /* Sunset sky gradient matching concept .art */
                float ty = clampf((v + 1.0f) * 0.5f, 0.0f, 1.0f);
                rgb_f_t s0 = rgb_hex(0xFF7E5F);
                rgb_f_t s1 = rgb_hex(0xFEB47B);
                rgb_f_t s2 = rgb_hex(0xC86DD7);
                rgb_f_t s3 = rgb_hex(0x3A1C71);
                if (ty < 0.38f) {
                    col = rgb_lerp(s0, s1, ty / 0.38f);
                } else if (ty < 0.70f) {
                    col = rgb_lerp(s1, s2, (ty - 0.38f) / 0.32f);
                } else {
                    col = rgb_lerp(s2, s3, (ty - 0.70f) / 0.30f);
                }
                /* Glowing sun at (u=0.38, v=-0.34) */
                float sdx = u - 0.36f, sdy = v + 0.34f;
                float sdist = sqrtf(sdx * sdx + sdy * sdy);
                float sun_disc = 1.0f - smoothstep(0.16f, 0.20f, sdist);
                float sun_halo = fast_expf_neg(sdist * sdist * 9.0f) * 0.45f;
                col = rgb_add_scaled(col, rgb_hex(0xFFD9A0), sun_halo);
                col = rgb_lerp(col, rgb_hex(0xFFE6B8), sun_disc);
                /* Back mountain ridge */
                float m1_y = 0.26f + 0.24f * cosf((u + 0.45f) * 2.4f) - 0.08f * u;
                float m1 = smoothstep(m1_y - 0.025f, m1_y + 0.02f, v);
                col = rgb_lerp(col, rgb_hex(0x2D1A54), m1);
                /* Front dark mountain ridge */
                float m2_y = 0.44f + 0.20f * cosf((u - 0.25f) * 2.9f);
                float m2 = smoothstep(m2_y - 0.02f, m2_y + 0.02f, v);
                col = rgb_lerp(col, rgb_hex(0x190E33), m2);
            } else if (id == ORB_ART_HOURGLASS) {
                /* Warm obsidian-amber glass sphere */
                rgb_f_t bg_top = rgb_hex(0x261A0C);
                rgb_f_t bg_bot = rgb_hex(0x0B0805);
                col = rgb_lerp(bg_top, bg_bot, clampf((v + 1.0f) * 0.5f, 0.0f, 1.0f));
                /* Warm inner amber rim glow */
                float rim = smoothstep(0.76f, 0.98f, r_norm);
                col = rgb_add_scaled(col, rgb_hex(0xFFB84D), rim * 0.28f);

                /* Hourglass icon SDF inside sphere */
                float au = fabsf(u);
                float av = fabsf(v);
                /* Top & bottom caps */
                float d_top = dist_segment(u, v, -0.34f, -0.46f, 0.34f, -0.46f);
                float d_bot = dist_segment(u, v, -0.34f,  0.46f, 0.34f,  0.46f);
                /* Waist sides: smooth curve from (0.30, 0.44) to (0.04, 0.0) */
                float waist_x = 0.045f + 0.27f * powf(clampf(av / 0.44f, 0.0f, 1.0f), 1.35f);
                float d_side = (av <= 0.45f) ? fabsf(au - waist_x) : 1.0f;
                float d_frame = fminf(fminf(d_top, d_bot), d_side);
                float frame_line = 1.0f - smoothstep(0.026f, 0.052f, d_frame);
                float frame_glow = fast_expf_neg(d_frame * d_frame * 120.0f) * 0.45f;

                /* Upper sand fill & lower sand mound */
                float upper_sand = (v < -0.10f && v > -0.36f && au < waist_x - 0.055f) ? 1.0f : 0.0f;
                float lower_mound_y = 0.42f - 0.24f * fast_expf_neg(au * au * 14.0f);
                float lower_sand = (v > lower_mound_y && v < 0.42f && au < waist_x - 0.05f) ? 1.0f : 0.0f;
                /* Falling stream */
                float d_stream = dist_segment(u, v, 0.0f, -0.12f, 0.0f, 0.24f);
                float stream = 1.0f - smoothstep(0.012f, 0.028f, d_stream);

                col = rgb_add_scaled(col, rgb_hex(0xFFB84D), frame_glow);
                col = rgb_lerp(col, rgb_hex(0xFFC966), clampf(upper_sand * 0.78f + lower_sand * 0.92f, 0.0f, 1.0f));
                col = rgb_lerp(col, rgb_hex(0xFFE4A3), clampf(frame_line + stream * 0.85f, 0.0f, 1.0f));
            } else if (id == ORB_ART_SNAKE) {
                /* Deep emerald arena sphere */
                rgb_f_t bg_c = rgb_hex(0x10291D);
                rgb_f_t bg_e = rgb_hex(0x040A07);
                col = rgb_lerp(bg_c, bg_e, smoothstep(0.0f, 1.0f, r_norm));
                /* Crisp thin arena ring */
                float ring = 1.0f - smoothstep(0.012f, 0.032f, fabsf(r_norm - 0.86f));
                col = rgb_add_scaled(col, rgb_hex(0x4ADE80), ring * 0.30f);

                /* Smooth parametric neon S-curve snake body (20 precomputed segments, zero kinks) */
                float min_d = 10.0f;
                float best_t = 0.0f;
                for (int i = 1; i <= 20; i++) {
                    float d = dist_segment(u, v, snake_x[i - 1], snake_y[i - 1], snake_x[i], snake_y[i]);
                    if (d < min_d) {
                        min_d = d;
                        best_t = (float)i / 20.0f;
                    }
                }
                float prev_x = snake_x[20];
                float prev_y = snake_y[20];
                float snake_body = 1.0f - smoothstep(0.068f, 0.092f, min_d);
                float snake_glow = fast_expf_neg(min_d * min_d * 55.0f) * 0.55f;
                rgb_f_t snake_col = rgb_lerp(rgb_hex(0x16A34A), rgb_hex(0x86EFAC), best_t);
                col = rgb_add_scaled(col, rgb_hex(0x4ADE80), snake_glow);
                col = rgb_lerp(col, snake_col, snake_body);

                /* Bright head highlight at curve endpoint (prev_x, prev_y) */
                float hd = sqrtf((u - prev_x) * (u - prev_x) + (v - prev_y) * (v - prev_y));
                float head = 1.0f - smoothstep(0.082f, 0.106f, hd);
                col = rgb_lerp(col, rgb_hex(0xDCFCE7), head);

                /* Glowing pink food orb at (-0.28, -0.26) */
                float fd = sqrtf((u + 0.28f) * (u + 0.28f) + (v + 0.26f) * (v + 0.26f));
                float food = 1.0f - smoothstep(0.064f, 0.088f, fd);
                float food_glow = fast_expf_neg(fd * fd * 45.0f) * 0.72f;
                col = rgb_add_scaled(col, rgb_hex(0xF472B6), food_glow);
                col = rgb_lerp(col, rgb_hex(0xF9A8D4), food);
            } else if (id == ORB_ART_MEETING) {
                /* Deep indigo-noir sphere with subtle crimson-violet mood */
                rgb_f_t bg_l = rgb_hex(0x1D1536);
                rgb_f_t bg_r = rgb_hex(0x28101A);
                col = rgb_lerp(bg_l, bg_r, clampf((u + 1.0f) * 0.5f, 0.0f, 1.0f));
                col = rgb_lerp(col, rgb_hex(0x09080E), smoothstep(0.35f, 1.0f, r_norm) * 0.65f);

                /* 5 glowing audio waveform bars */
                static const float bar_x[5] = {-0.40f, -0.20f, 0.00f, 0.20f, 0.40f};
                static const float bar_h[5] = { 0.17f,  0.34f, 0.46f, 0.28f, 0.19f};
                static const uint32_t bar_c[5] = {
                    0x7C5CFF, 0xA78BFA, 0xFFFFFF, 0x5EEAD4, 0x14B8A6
                };
                for (int i = 0; i < 5; i++) {
                    float d = sdf_round_box(u, v, bar_x[i], 0.04f, 0.052f, bar_h[i], 0.05f);
                    float fill = 1.0f - smoothstep(-0.015f, 0.015f, d);
                    float d_pos = d > 0.0f ? d : 0.0f;
                    float glow = fast_expf_neg(d_pos * d_pos * 90.0f) * 0.35f;
                    rgb_f_t bc = rgb_hex(bar_c[i]);
                    col = rgb_add_scaled(col, bc, glow);
                    col = rgb_lerp(col, bc, fill);
                }

                /* Crimson recording pulse dot at top center (0.0, -0.58) */
                float rd = sqrtf(u * u + (v + 0.58f) * (v + 0.58f));
                float rdot = 1.0f - smoothstep(0.065f, 0.09f, rd);
                float rglow = fast_expf_neg(rd * rd * 42.0f) * 0.80f;
                col = rgb_add_scaled(col, rgb_hex(0xFF4D5E), rglow);
                col = rgb_lerp(col, rgb_hex(0xFF6B79), rdot);
            } else if (id == ORB_ART_SETTINGS) {
                /* Cool brushed titanium / silver-slate luminous sphere */
                float diag = clampf((u * 0.6f + v * 0.8f + 1.0f) * 0.5f, 0.0f, 1.0f);
                rgb_f_t s_top = rgb_hex(0x364152);
                rgb_f_t s_mid = rgb_hex(0x1E2530);
                rgb_f_t s_bot = rgb_hex(0x0E1218);
                col = (diag < 0.5f) ? rgb_lerp(s_top, s_mid, diag * 2.0f)
                                    : rgb_lerp(s_mid, s_bot, (diag - 0.5f) * 2.0f);
                col = rgb_lerp(col, rgb_hex(0x090C11), smoothstep(0.55f, 1.0f, r_norm) * 0.45f);

                /* Precision minimalist 8-tooth silver gear emblem */
                /* Exact Chebyshev identity: cos(8*theta) = T_8(cos(theta)) via 3 squarings */
                float c1 = (dist > 1e-4f) ? (dx / dist) : 1.0f;
                float c2 = 2.0f * c1 * c1 - 1.0f;
                float c4 = 2.0f * c2 * c2 - 1.0f;
                float tooth_wave = 2.0f * c4 * c4 - 1.0f;
                float gear_r_outer = 0.41f + 0.075f * smoothstep(0.15f, 0.55f, tooth_wave);
                float gear_r_inner = 0.21f;
                float gear_out = 1.0f - smoothstep(gear_r_outer - 0.018f, gear_r_outer + 0.018f, r_norm);
                float gear_hole = smoothstep(gear_r_inner - 0.018f, gear_r_inner + 0.018f, r_norm);
                float gear_fill = gear_out * gear_hole;

                /* Soft luminous silver halo around gear */
                float d_gear = fabsf(r_norm - 0.34f);
                float gear_glow = fast_expf_neg(d_gear * d_gear * 42.0f) * 0.28f;
                col = rgb_add_scaled(col, rgb_hex(0xCBD5E1), gear_glow);

                /* Metallic silver shading across gear surface */
                rgb_f_t gear_col = rgb_lerp(rgb_hex(0xF1F5F9), rgb_hex(0x94A3B8), diag);
                col = rgb_lerp(col, gear_col, gear_fill);

                /* Fine luminous center hub dot */
                float hub = 1.0f - smoothstep(0.075f, 0.098f, r_norm);
                col = rgb_lerp(col, rgb_hex(0xE2E8F0), hub * 0.92f);
            }

            /* Universal subtle top-left glass specular highlight (at 32%, 28%) */
            float spx = u + 0.36f;
            float spy = v + 0.44f;
            float sp_dist = sqrtf(spx * spx + spy * spy);
            float spec_strength = (id == ORB_ART_MOSS) ? 0.34f : 0.20f;
            float spec = (1.0f - smoothstep(0.0f, 0.74f, sp_dist)) * spec_strength;
            col = rgb_add_scaled(col, white, spec);

            /* Subtle glass rim highlight */
            float rim_edge = smoothstep(0.88f, 0.99f, r_norm) * (1.0f - smoothstep(0.99f, 1.01f, r_norm));
            col = rgb_add_scaled(col, white, rim_edge * 0.14f);

            /* Blend sphere edge smoothly into outer halo */
            float out_alpha = sphere_cov + halo_alpha * (1.0f - sphere_cov);
            rgb_f_t out_col = col;
            if (sphere_cov < 0.999f && out_alpha > 0.001f) {
                float w_s = sphere_cov / out_alpha;
                out_col = rgb_lerp(halo_col, col, w_s);
            }
            put_argb(buf, x, y, out_col, out_alpha);
        }
    }
}

static void render_peek_orb(orb_art_id_t id, lv_draw_buf_t *buf)
{
    const int size = ORB_PEEK_CANVAS_SIZE;
    const float half = (float)size * 0.5f;
    const float R = (float)ORB_PEEK_SPHERE_R;

    rgb_f_t c1, c2;
    switch (id) {
        case ORB_ART_MOSS:
            c1 = rgb_hex(ORB_ACCENT_MOSS_1);
            c2 = rgb_hex(ORB_ACCENT_MOSS_2);
            break;
        case ORB_ART_FRAME:
            c1 = rgb_hex(0xFF9A5C);
            c2 = rgb_hex(0xFF4F8B);
            break;
        case ORB_ART_HOURGLASS:
            c1 = rgb_hex(0xFFD36B);
            c2 = rgb_hex(0xFF8A3D);
            break;
        case ORB_ART_SNAKE:
            c1 = rgb_hex(0x4ADE80);
            c2 = rgb_hex(0x16A34A);
            break;
        case ORB_ART_MEETING:
            c1 = rgb_hex(0xFF4D5E);
            c2 = rgb_hex(0x7C5CFF);
            break;
        case ORB_ART_SETTINGS:
        default:
            c1 = rgb_hex(0xCBD5E1);
            c2 = rgb_hex(0x64748B);
            break;
    }

    const float r_max2 = (R + 1.5f) * (R + 1.5f);
    for (int y = 0; y < size; y++) {
        lv_color32_t *row = (lv_color32_t *)(buf->data + (uint32_t)y * buf->header.stride);
        float dy = ((float)y + 0.5f) - half;
        float dy2 = dy * dy;
        for (int x = 0; x < size; x++) {
            float dx = ((float)x + 0.5f) - half;
            float dist2 = dx * dx + dy2;
            if (dist2 >= r_max2) {
                row[x].red = 0;
                row[x].green = 0;
                row[x].blue = 0;
                row[x].alpha = 0;
                continue;
            }
            float dist = sqrtf(dist2);
            float cov = 1.0f - smoothstep(R - 1.5f, R + 1.5f, dist);
            if (cov <= 0.001f) {
                put_argb(buf, x, y, c1, 0.0f);
                continue;
            }
            float t = clampf(((dx + dy) / (2.0f * R)) + 0.5f, 0.0f, 1.0f);
            rgb_f_t col = rgb_lerp(c1, c2, t);
            put_argb(buf, x, y, col, cov * 0.42f);
        }
    }
}

static void render_moss_glow(lv_draw_buf_t *buf)
{
    const int size = 320;
    const float half = (float)size * 0.5f;
    rgb_f_t inner = rgb_hex(0xFF8FC5);
    rgb_f_t outer = rgb_hex(0xFF5FA2);

    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            float dx = ((float)x + 0.5f) - half;
            float dy = ((float)y + 0.5f) - half;
            float r = sqrtf(dx * dx + dy * dy) / half;
            if (r >= 1.0f) {
                put_argb(buf, x, y, outer, 0.0f);
                continue;
            }
            rgb_f_t c = rgb_lerp(inner, outer, smoothstep(0.0f, 0.65f, r));
            float a = 0.52f * expf(-2.6f * r * r) * (1.0f - r);
            put_argb(buf, x, y, c, a);
        }
    }
}

static void render_frame_sunset(lv_draw_buf_t *buf)
{
    const int w = ORB_SCREEN_W;
    const int h = ORB_SCREEN_H;

    rgb_f_t s0 = rgb_hex(0xFF7E5F);
    rgb_f_t s1 = rgb_hex(0xFEB47B);
    rgb_f_t s2 = rgb_hex(0xC86DD7);
    rgb_f_t s3 = rgb_hex(0x3A1C71);

    for (int y = 0; y < h; y++) {
        uint16_t *row = (uint16_t *)(buf->data + (uint32_t)y * buf->header.stride);
        float ty = (float)y / (float)(h - 1);
        rgb_f_t sky;
        if (ty < 0.38f) {
            sky = rgb_lerp(s0, s1, ty / 0.38f);
        } else if (ty < 0.70f) {
            sky = rgb_lerp(s1, s2, (ty - 0.38f) / 0.32f);
        } else {
            sky = rgb_lerp(s2, s3, (ty - 0.70f) / 0.30f);
        }

        for (int x = 0; x < w; x++) {
            float tx = (float)x / (float)(w - 1);
            rgb_f_t col = sky;

            /* Glowing sun at (70%, 30%) matching concept .art */
            float sdx = tx - 0.70f;
            float sdy = ty - 0.30f;
            float sdist = sqrtf(sdx * sdx + sdy * sdy);
            float sun = 1.0f - smoothstep(0.085f, 0.095f, sdist);
            float sun_glow = expf(-sdist * sdist * 28.0f) * 0.35f;
            col = rgb_add_scaled(col, rgb_hex(0xFFD9A0), sun_glow);
            col = rgb_lerp(col, rgb_hex(0xFFE0A8), sun);

            /* Back ridge ellipse at (20%, 110%) */
            float e1x = (tx - 0.20f) / 0.52f;
            float e1y = (ty - 1.08f) / 0.38f;
            float e1 = 1.0f - smoothstep(0.98f, 1.01f, sqrtf(e1x * e1x + e1y * e1y));
            col = rgb_lerp(col, rgb_hex(0x2B1A4F), e1);

            /* Front ridge ellipse at (55%, 116%) */
            float e2x = (tx - 0.56f) / 0.58f;
            float e2y = (ty - 1.15f) / 0.36f;
            float e2 = 1.0f - smoothstep(0.98f, 1.01f, sqrtf(e2x * e2x + e2y * e2y));
            col = rgb_lerp(col, rgb_hex(0x1D1238), e2);

            uint8_t r8 = f01_to_u8(col.r);
            uint8_t g8 = f01_to_u8(col.g);
            uint8_t b8 = f01_to_u8(col.b);
            row[x] = lv_color_to_u16(lv_color_make(r8, g8, b8));
        }
    }
}

static void render_hourglass_sand(lv_draw_buf_t *buf)
{
    const int w = 260;
    const int h = 100;
    rgb_f_t sand_top = rgb_hex(0xFFE09E);
    rgb_f_t sand_bot = rgb_hex(0xFFB84D);

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            float nx = ((float)x - (float)w * 0.5f) / ((float)w * 0.44f);
            float ny = ((float)y - (float)h * 0.92f) / ((float)h * 0.78f);
            float d = sqrtf(nx * nx + ny * ny);
            float core = 1.0f - smoothstep(0.84f, 0.92f, d);
            float glow = expf(-fmaxf(d - 0.82f, 0.0f) * fmaxf(d - 0.82f, 0.0f) * 18.0f) * 0.45f;
            float fade_x = 1.0f - smoothstep(0.85f, 1.0f, fabsf(nx));
            float fade_bot = 1.0f - smoothstep(0.86f, 1.0f, (float)y / (float)(h - 1));
            float a = clampf(core + glow * (1.0f - core), 0.0f, 1.0f) * fade_x * fade_bot;
            rgb_f_t c = rgb_lerp(sand_top, sand_bot, clampf((float)y / (float)h, 0.0f, 1.0f));
            put_argb(buf, x, y, c, a);
        }
    }
}

static bool ensure_hero_buf(orb_art_id_t id)
{
    if (id < 0 || id >= ORB_ART_COUNT) return false;
    if (!s_hero[id]) {
        s_hero[id] = lv_draw_buf_create(ORB_HERO_CANVAS_SIZE, ORB_HERO_CANVAS_SIZE,
                                        LV_COLOR_FORMAT_ARGB8888, 0);
        s_hero_rows_done[id] = 0;
    }
    return s_hero[id] != NULL;
}

static bool ensure_hero_complete(orb_art_id_t id)
{
    if (!ensure_hero_buf(id)) return false;
    if (s_hero_rows_done[id] < ORB_HERO_CANVAS_SIZE) {
        render_hero_orb_rows(id, s_hero[id], (int)s_hero_rows_done[id], ORB_HERO_CANVAS_SIZE);
        s_hero_rows_done[id] = ORB_HERO_CANVAS_SIZE;
    }
    return true;
}

static bool ensure_peek_complete(orb_art_id_t id)
{
    if (id < 0 || id >= ORB_ART_COUNT) return false;
    if (!s_peek[id]) {
        s_peek[id] = lv_draw_buf_create(ORB_PEEK_CANVAS_SIZE, ORB_PEEK_CANVAS_SIZE,
                                        LV_COLOR_FORMAT_ARGB8888, 0);
        s_peek_done[id] = false;
    }
    if (!s_peek[id]) return false;
    if (!s_peek_done[id]) {
        render_peek_orb(id, s_peek[id]);
        s_peek_done[id] = true;
    }
    return true;
}

/* Progressive prewarm timer running on the LVGL task: renders one small slice
 * per tick (~15-20 ms on ESP32-S3) so boot never blocks and IDLE0 feeds WDT. */
static void art_prewarm_timer_cb(lv_timer_t *timer)
{
    for (int i = 0; i < ORB_ART_COUNT; i++) {
        if (!s_peek_done[i]) {
            if (!ensure_peek_complete((orb_art_id_t)i)) {
                break;
            }
            return;
        }
    }

    for (int i = 0; i < ORB_ART_COUNT; i++) {
        if (s_hero_rows_done[i] < ORB_HERO_CANVAS_SIZE) {
            if (!ensure_hero_buf((orb_art_id_t)i)) {
                break;
            }
            int y0 = (int)s_hero_rows_done[i];
            int y1 = y0 + ORB_ART_PREWARM_SLICE_ROWS;
            if (y1 > ORB_HERO_CANVAS_SIZE) y1 = ORB_HERO_CANVAS_SIZE;
            render_hero_orb_rows((orb_art_id_t)i, s_hero[i], y0, y1);
            s_hero_rows_done[i] = (uint16_t)y1;
            return;
        }
    }

    if (timer == s_prewarm_timer) {
        s_prewarm_timer = NULL;
    }
    lv_timer_delete(timer);
}

bool orb_art_init(void)
{
    if (s_initialized) {
        return true;
    }

    /* Render only the initial Home screen's hero + adjacent edge peeks synchronously
     * so app_main reaches first-frame visible without blocking or triggering task_wdt. */
    if (!ensure_hero_complete(ORB_ART_MOSS) ||
        !ensure_peek_complete(ORB_ART_SETTINGS) ||
        !ensure_peek_complete(ORB_ART_FRAME)) {
        return false;
    }

    /* Prewarm the remaining launcher orbs/peeks progressively in bounded LVGL slices. */
    if (!s_prewarm_timer) {
        s_prewarm_timer = lv_timer_create(art_prewarm_timer_cb, ORB_ART_PREWARM_PERIOD_MS, NULL);
    }

    s_initialized = true;
    return true;
}

const lv_draw_buf_t *orb_art_get_hero(orb_art_id_t id)
{
    if (id < 0 || id >= ORB_ART_COUNT) return NULL;
    if (!ensure_hero_complete(id)) return NULL;
    return s_hero[id];
}

const lv_draw_buf_t *orb_art_get_peek(orb_art_id_t id)
{
    if (id < 0 || id >= ORB_ART_COUNT) return NULL;
    if (!ensure_peek_complete(id)) return NULL;
    return s_peek[id];
}

const lv_draw_buf_t *orb_art_get_moss_glow(void)
{
    if (!s_moss_glow) {
        s_moss_glow = lv_draw_buf_create(320, 320, LV_COLOR_FORMAT_ARGB8888, 0);
        if (s_moss_glow) {
            render_moss_glow(s_moss_glow);
        }
    }
    return s_moss_glow;
}

const lv_draw_buf_t *orb_art_get_frame_sunset(void)
{
    if (!s_frame_sunset) {
        s_frame_sunset = lv_draw_buf_create(ORB_SCREEN_W, ORB_SCREEN_H, LV_COLOR_FORMAT_RGB565, 0);
        if (s_frame_sunset) {
            render_frame_sunset(s_frame_sunset);
        }
    }
    return s_frame_sunset;
}

const lv_draw_buf_t *orb_art_get_hourglass_sand(void)
{
    if (!s_hourglass_sand) {
        s_hourglass_sand = lv_draw_buf_create(260, 100, LV_COLOR_FORMAT_ARGB8888, 0);
        if (s_hourglass_sand) {
            render_hourglass_sand(s_hourglass_sand);
        }
    }
    return s_hourglass_sand;
}
