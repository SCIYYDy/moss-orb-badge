#include "snake_engine.h"
#include <math.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Pure monochrome Nokia AMOLED palette (RGB565, zero color noise) */
#define SNAKE_COL_BG        0x0000u /* #000000 pure AMOLED black */
#define SNAKE_COL_GRID_DOT  0x2124u /* #262626 ultra-subtle sparse matrix dot */
#define SNAKE_COL_TICK      0x4A49u /* #484848 subtle cardinal registration ticks */
#define SNAKE_COL_RING      0xEF5Du /* #ECECE8 crisp stepped pixel circular border */
#define SNAKE_COL_TAIL_TIP  0xBDF7u /* #BCBCBC tapered pixel tail tip */
#define SNAKE_COL_TAIL_MID  0xDEDBu /* #DCDCD8 tapered second tail segment */
#define SNAKE_COL_BODY      0xF79Eu /* #F4F4F0 Nokia bright pixel white body */
#define SNAKE_COL_SPINE_DOT 0x2124u /* #262626 subtle retro dorsal pixel breathing mark */
#define SNAKE_COL_HEAD      0xFFFFu /* #FFFFFF pure peak white head */
#define SNAKE_COL_EYE       0x0000u /* #000000 directional pixel eyes & open mouth */
#define SNAKE_COL_FOOD      0xFFFFu /* #FFFFFF classic Nokia 3310 4-petal cross bean */
#define SNAKE_COL_FOOD_CTR  0x528Au /* #505050 gentle 2 Hz center pixel pulse */

#define SNAKE_HEAD_VRAD     3 /* 7x7 vpx (14x14 px) chamfered head */
#define SNAKE_BODY_VRAD     2 /* 5x5 vpx (10x10 px) chamfered body */
#define SNAKE_FOOD_VMIN_OFF 3 /* 6x6 vpx (12x12 px) 4-petal cross: [gx-3 .. gx+2] */
#define SNAKE_FOOD_VMAX_OFF 2

typedef struct {
    int16_t vx1;
    int16_t vy1;
    int16_t vx2;
    int16_t vy2;
} snake_vrect_t;

static inline float clampf(float v, float lo, float hi)
{
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

float snake_wrap_pi(float a)
{
    const float two_pi = 2.0f * (float)M_PI;
    while (a >  (float)M_PI) a -= two_pi;
    while (a < -(float)M_PI) a += two_pi;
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

static inline int16_t snap_to_vgrid(float pos)
{
    int g = (int)floorf(pos * 0.5f);
    if (g < 0) g = 0;
    if (g >= SNAKE_GRID_N) g = SNAKE_GRID_N - 1;
    return (int16_t)g;
}

static inline int16_t clamp_vcoord(int v)
{
    if (v < 0) return 0;
    if (v >= SNAKE_GRID_N) return (int16_t)(SNAKE_GRID_N - 1);
    return (int16_t)v;
}

static inline snake_vrect_t vrect_around_pt(int gx, int gy, int rad)
{
    snake_vrect_t r = {
        clamp_vcoord(gx - rad),
        clamp_vcoord(gy - rad),
        clamp_vcoord(gx + rad),
        clamp_vcoord(gy + rad),
    };
    return r;
}

/* Fill a clipped virtual-pixel rectangle [vx1..vx2, vy1..vy2] (each vpx = 2x2 phys px). */
static inline void fill_vrect_clipped(uint16_t *fb, uint32_t stride_px,
                                      int vx1, int vy1, int vx2, int vy2,
                                      int clip_vx1, int clip_vy1,
                                      int clip_vx2, int clip_vy2,
                                      uint16_t color)
{
    if (vx1 < clip_vx1) vx1 = clip_vx1;
    if (vy1 < clip_vy1) vy1 = clip_vy1;
    if (vx2 > clip_vx2) vx2 = clip_vx2;
    if (vy2 > clip_vy2) vy2 = clip_vy2;
    if (vx1 > vx2 || vy1 > vy2) return;

    int px1 = vx1 * SNAKE_PX;
    int px2 = vx2 * SNAKE_PX + (SNAKE_PX - 1);
    int py1 = vy1 * SNAKE_PX;
    int py2 = vy2 * SNAKE_PX + (SNAKE_PX - 1);

    for (int py = py1; py <= py2; py++) {
        uint16_t *row = fb + (uint32_t)py * stride_px;
        for (int px = px1; px <= px2; px++) {
            row[px] = color;
        }
    }
}

/* Draw a single clipped 2x2 virtual pixel block. */
static inline void put_vpx_clipped(uint16_t *fb, uint32_t stride_px,
                                   int gx, int gy,
                                   int clip_vx1, int clip_vy1,
                                   int clip_vx2, int clip_vy2,
                                   uint16_t color)
{
    if (gx < clip_vx1 || gx > clip_vx2 || gy < clip_vy1 || gy > clip_vy2) return;
    int px = gx * SNAKE_PX;
    int py = gy * SNAKE_PX;
    uint16_t *row0 = fb + (uint32_t)py * stride_px + px;
    uint16_t *row1 = row0 + stride_px;
    row0[0] = color;
    row0[1] = color;
    row1[0] = color;
    row1[1] = color;
}

/* Draw deterministic procedural monochrome background inside virtual rect [vx1..vx2, vy1..vy2].
 * Zero bg_pixels buffer, zero floating-point ops; 100% bit-exact between full & partial renders. */
static void draw_bg_vrect(uint16_t *fb, uint32_t stride_px,
                          int vx1, int vy1, int vx2, int vy2)
{
    int px1 = vx1 * SNAKE_PX;
    int px2 = vx2 * SNAKE_PX + (SNAKE_PX - 1);
    int py1 = vy1 * SNAKE_PX;
    int py2 = vy2 * SNAKE_PX + (SNAKE_PX - 1);
    size_t row_bytes = (size_t)(px2 - px1 + 1) * sizeof(uint16_t);

    /* 1. Fast AMOLED black clear */
    if (vx1 == 0 && vy1 == 0 && vx2 == SNAKE_GRID_N - 1 && vy2 == SNAKE_GRID_N - 1 &&
        stride_px == SNAKE_ARENA_SIZE) {
        memset(fb, 0, (size_t)SNAKE_ARENA_SIZE * (size_t)SNAKE_ARENA_SIZE * sizeof(uint16_t));
    } else {
        for (int py = py1; py <= py2; py++) {
            memset(fb + (uint32_t)py * stride_px + px1, 0, row_bytes);
        }
    }

    /* 2. Sparse retro pixel matrix reference dots every 12 vpx (24 px), inside R <= 88 vpx */
    /* Aligned symmetrically around center (SNAKE_GCX=101, SNAKE_GCY=101): 101 % 12 == 5 */
    int gx_start = vx1 + ((5 - (vx1 % 12) + 12) % 12);
    int gy_start = vy1 + ((5 - (vy1 % 12) + 12) % 12);
    for (int gy = gy_start; gy <= vy2; gy += 12) {
        int dy = gy - SNAKE_GCY;
        int dy2 = dy * dy;
        if (dy2 > 88 * 88) continue;
        for (int gx = gx_start; gx <= vx2; gx += 12) {
            int dx = gx - SNAKE_GCX;
            if (dx * dx + dy2 <= 88 * 88) {
                int px = gx * SNAKE_PX;
                int py = gy * SNAKE_PX;
                uint16_t *r0 = fb + (uint32_t)py * stride_px + px;
                uint16_t *r1 = r0 + stride_px;
                r0[0] = SNAKE_COL_GRID_DOT;
                r0[1] = SNAKE_COL_GRID_DOT;
                r1[0] = SNAKE_COL_GRID_DOT;
                r1[1] = SNAKE_COL_GRID_DOT;
            }
        }
    }

    /* 3. Subtle 4-pole cardinal pixel registration ticks (N / S / W / E) inside the ring */
    fill_vrect_clipped(fb, stride_px, SNAKE_GCX, 5, SNAKE_GCX, 6,
                       vx1, vy1, vx2, vy2, SNAKE_COL_TICK);
    fill_vrect_clipped(fb, stride_px, SNAKE_GCX, SNAKE_GRID_N - 7, SNAKE_GCX, SNAKE_GRID_N - 6,
                       vx1, vy1, vx2, vy2, SNAKE_COL_TICK);
    fill_vrect_clipped(fb, stride_px, 5, SNAKE_GCY, 6, SNAKE_GCY,
                       vx1, vy1, vx2, vy2, SNAKE_COL_TICK);
    fill_vrect_clipped(fb, stride_px, SNAKE_GRID_N - 7, SNAKE_GCY, SNAKE_GRID_N - 6, SNAKE_GCY,
                       vx1, vy1, vx2, vy2, SNAKE_COL_TICK);
}

/* Enforce circular portal boundary on [vx1..vx2, vy1..vy2]:
 * draws the stepped white circular pixel ring on top and clips any wrapping snake
 * pixels strictly inside the inner ring (zero pixel escape, zero ring damage). */
static void apply_circular_portal_mask(uint16_t *fb, uint32_t stride_px,
                                       int vx1, int vy1, int vx2, int vy2)
{
    int adx1 = (vx1 >= SNAKE_GCX) ? (vx1 - SNAKE_GCX) : (SNAKE_GCX - vx1);
    int adx2 = (vx2 >= SNAKE_GCX) ? (vx2 - SNAKE_GCX) : (SNAKE_GCX - vx2);
    int ady1 = (vy1 >= SNAKE_GCY) ? (vy1 - SNAKE_GCY) : (SNAKE_GCY - vy1);
    int ady2 = (vy2 >= SNAKE_GCY) ? (vy2 - SNAKE_GCY) : (SNAKE_GCY - vy2);
    int max_dx = (adx1 > adx2) ? adx1 : adx2;
    int max_dy = (ady1 > ady2) ? ady1 : ady2;

    if (max_dx * max_dx + max_dy * max_dy < SNAKE_RING_R_IN_SQ) {
        /* Strictly inside circular arena -> 0 iterations on ~95% of frames */
        return;
    }

    for (int gy = vy1; gy <= vy2; gy++) {
        int dy = gy - SNAKE_GCY;
        int dy2 = dy * dy;
        int py = gy * SNAKE_PX;
        uint16_t *row0 = fb + (uint32_t)py * stride_px;
        uint16_t *row1 = row0 + stride_px;
        for (int gx = vx1; gx <= vx2; gx++) {
            int dx = gx - SNAKE_GCX;
            int d2 = dx * dx + dy2;
            if (d2 >= SNAKE_RING_R_IN_SQ) {
                uint16_t col = (d2 <= SNAKE_RING_R_OUT_SQ) ? SNAKE_COL_RING : SNAKE_COL_BG;
                int px = gx * SNAKE_PX;
                row0[px]     = col;
                row0[px + 1] = col;
                row1[px]     = col;
                row1[px + 1] = col;
            }
        }
    }
}

/* Pure-integer composite of background + food + AABB-culled snake stamps inside [vx1..vx2, vy1..vy2]. */
static void render_vrect_to(const snake_engine_t *eng,
                            uint16_t *fb,
                            uint32_t stride_px,
                            int vx1, int vy1, int vx2, int vy2)
{
    if (vx1 < 0) vx1 = 0;
    if (vy1 < 0) vy1 = 0;
    if (vx2 >= SNAKE_GRID_N) vx2 = SNAKE_GRID_N - 1;
    if (vy2 >= SNAKE_GRID_N) vy2 = SNAKE_GRID_N - 1;
    if (vx1 > vx2 || vy1 > vy2) return;

    /* 1. Background (black + sparse dot matrix + cardinal ticks + circular pixel ring) */
    draw_bg_vrect(fb, stride_px, vx1, vy1, vx2, vy2);

    /* 2. Classic Nokia 3310 4-petal cross pixel food (6x6 vpx = 12x12 px) */
    if (eng->has_food) {
        int fgx = eng->food_gx;
        int fgy = eng->food_gy;
        if (fgx + SNAKE_FOOD_VMAX_OFF >= vx1 && fgx - SNAKE_FOOD_VMIN_OFF <= vx2 &&
            fgy + SNAKE_FOOD_VMAX_OFF >= vy1 && fgy - SNAKE_FOOD_VMIN_OFF <= vy2) {
            /* Top, Bottom, Left, Right 2x2 vpx (4x4 px) petals */
            fill_vrect_clipped(fb, stride_px, fgx - 1, fgy - 3, fgx,     fgy - 2,
                               vx1, vy1, vx2, vy2, SNAKE_COL_FOOD);
            fill_vrect_clipped(fb, stride_px, fgx - 1, fgy + 1, fgx,     fgy + 2,
                               vx1, vy1, vx2, vy2, SNAKE_COL_FOOD);
            fill_vrect_clipped(fb, stride_px, fgx - 3, fgy - 1, fgx - 2, fgy,
                               vx1, vy1, vx2, vy2, SNAKE_COL_FOOD);
            fill_vrect_clipped(fb, stride_px, fgx + 1, fgy - 1, fgx + 2, fgy,
                               vx1, vy1, vx2, vy2, SNAKE_COL_FOOD);
            if (eng->food_blink_on) {
                fill_vrect_clipped(fb, stride_px, fgx - 1, fgy - 1, fgx, fgy,
                                   vx1, vy1, vx2, vy2, SNAKE_COL_FOOD_CTR);
            }
        }
    }

    /* 3. Pass A: AABB-culled snake body silhouettes (tail-to-head, zero stack arrays) */
    uint16_t cnt = eng->count;
    uint16_t tail = eng->tail_idx;
    for (uint16_t i = 0; i < cnt; i++) {
        const snake_node_t *nd = &eng->nodes[(tail + i) & SNAKE_NODE_MASK];
        int gx = nd->gx;
        int gy = nd->gy;

        if (i == 0u) {
            /* Tapered tail tip: crisp 3x3 vpx pixel diamond */
            if (gx + 1 < vx1 || gx - 1 > vx2 || gy + 1 < vy1 || gy - 1 > vy2) continue;
            fill_vrect_clipped(fb, stride_px, gx - 1, gy,     gx + 1, gy,
                               vx1, vy1, vx2, vy2, SNAKE_COL_TAIL_TIP);
            fill_vrect_clipped(fb, stride_px, gx,     gy - 1, gx,     gy + 1,
                               vx1, vy1, vx2, vy2, SNAKE_COL_TAIL_TIP);
        } else if (i == 1u) {
            /* Second tapered tail node: 3x3 vpx solid pixel block */
            if (gx + 1 < vx1 || gx - 1 > vx2 || gy + 1 < vy1 || gy - 1 > vy2) continue;
            fill_vrect_clipped(fb, stride_px, gx - 1, gy - 1, gx + 1, gy + 1,
                               vx1, vy1, vx2, vy2, SNAKE_COL_TAIL_MID);
        } else {
            /* Standard Nokia pixel body: 5x5 vpx (10x10 px) chamfered octagon */
            if (gx + SNAKE_BODY_VRAD < vx1 || gx - SNAKE_BODY_VRAD > vx2 ||
                gy + SNAKE_BODY_VRAD < vy1 || gy - SNAKE_BODY_VRAD > vy2) {
                continue;
            }
            fill_vrect_clipped(fb, stride_px, gx - 2, gy - 1, gx + 2, gy + 1,
                               vx1, vy1, vx2, vy2, SNAKE_COL_BODY);
            fill_vrect_clipped(fb, stride_px, gx - 1, gy - 2, gx + 1, gy + 2,
                               vx1, vy1, vx2, vy2, SNAKE_COL_BODY);
        }
    }

    /* 4. Pass B: Subtle flicker-free retro dorsal pixel breathing dots (bound to immutable seq) */
    for (uint16_t i = 2u; i < cnt; i++) {
        const snake_node_t *nd = &eng->nodes[(tail + i) & SNAKE_NODE_MASK];
        if ((nd->seq % 3u) != 0u) continue;
        int gx = nd->gx;
        int gy = nd->gy;
        if (gx < vx1 || gx > vx2 || gy < vy1 || gy > vy2) continue;
        put_vpx_clipped(fb, stride_px, gx, gy, vx1, vy1, vx2, vy2, SNAKE_COL_SPINE_DOT);
    }

    /* 5. Pass C: Live 360-degree directional Nokia pixel head (7x7 vpx = 14x14 px) */
    int hx = eng->head_gx;
    int hy = eng->head_gy;
    if (hx + SNAKE_HEAD_VRAD >= vx1 && hx - SNAKE_HEAD_VRAD <= vx2 &&
        hy + SNAKE_HEAD_VRAD >= vy1 && hy - SNAKE_HEAD_VRAD <= vy2) {
        fill_vrect_clipped(fb, stride_px, hx - 3, hy - 2, hx + 3, hy + 2,
                           vx1, vy1, vx2, vy2, SNAKE_COL_HEAD);
        fill_vrect_clipped(fb, stride_px, hx - 2, hy - 3, hx + 2, hy + 3,
                           vx1, vy1, vx2, vy2, SNAKE_COL_HEAD);
        /* Rotating 2x2 pixel eyes */
        put_vpx_clipped(fb, stride_px, hx + eng->eye1_dx, hy + eng->eye1_dy,
                        vx1, vy1, vx2, vy2, SNAKE_COL_EYE);
        put_vpx_clipped(fb, stride_px, hx + eng->eye2_dx, hy + eng->eye2_dy,
                        vx1, vy1, vx2, vy2, SNAKE_COL_EYE);
        /* Classic retro open mouth notch when approaching food */
        if (eng->mouth_open) {
            put_vpx_clipped(fb, stride_px, hx + eng->mouth_dx, hy + eng->mouth_dy,
                            vx1, vy1, vx2, vy2, SNAKE_COL_EYE);
        }
    }

    /* 6. Enforce circular portal mask: snake stamps clipped strictly inside the white pixel ring */
    apply_circular_portal_mask(fb, stride_px, vx1, vy1, vx2, vy2);
}

static void update_head_features(snake_engine_t *eng)
{
    float fwd_x  = cosf(eng->heading_rad);
    float fwd_y  = sinf(eng->heading_rad);
    float side_x = -fwd_y;
    float side_y =  fwd_x;

    /* Eye radius <= sqrt(1.35^2 + 1.65^2) = 2.13 vpx -> always strictly inside 7x7 head,
     * and eye separation 3.30 vpx -> always distinct at every 360-degree angle. */
    eng->eye1_dx = (int8_t)lroundf(fwd_x * 1.35f + side_x * 1.65f);
    eng->eye1_dy = (int8_t)lroundf(fwd_y * 1.35f + side_y * 1.65f);
    eng->eye2_dx = (int8_t)lroundf(fwd_x * 1.35f - side_x * 1.65f);
    eng->eye2_dy = (int8_t)lroundf(fwd_y * 1.35f - side_y * 1.65f);

    eng->mouth_open = false;
    eng->mouth_dx = 0;
    eng->mouth_dy = 0;
    if (eng->has_food) {
        float to_fx = eng->food_x - eng->head_x;
        float to_fy = eng->food_y - eng->head_y;
        float d2 = to_fx * to_fx + to_fy * to_fy;
        if (d2 <= 46.0f * 46.0f && d2 > 1.0f) {
            /* cos(angle) > 0.5 <=> dot > 0 && dot^2 > 0.25 * d2 (zero sqrtf) */
            float dot = fwd_x * to_fx + fwd_y * to_fy;
            if (dot > 0.0f && dot * dot > 0.25f * d2) {
                eng->mouth_open = true;
                eng->mouth_dx = (int8_t)lroundf(fwd_x * 2.75f);
                eng->mouth_dy = (int8_t)lroundf(fwd_y * 2.75f);
            }
        }
    }
}

static void spawn_food_pos(snake_engine_t *eng)
{
    const float max_r = SNAKE_PLAY_R - 22.0f;
    float best_x = SNAKE_ARENA_CX - 64.0f;
    float best_y = SNAKE_ARENA_CY - 48.0f;
    float best_min_d2 = -1.0f;

    for (int attempt = 0; attempt < 32; attempt++) {
        float a = rand_f01(&eng->rng_state) * 2.0f * (float)M_PI;
        float r = sqrtf(0.10f + 0.90f * rand_f01(&eng->rng_state)) * max_r;
        float fx = SNAKE_ARENA_CX + cosf(a) * r;
        float fy = SNAKE_ARENA_CY + sinf(a) * r;

        /* Avoid top SCORE / BEST HUD arc band inside the circle */
        if (fy < 96.0f && fabsf(fx - SNAKE_ARENA_CX) < 86.0f) {
            continue;
        }

        /* Snap candidate to virtual pixel grid center before clearance check */
        int16_t cgx = snap_to_vgrid(fx);
        int16_t cgy = snap_to_vgrid(fy);
        fx = (float)(cgx * SNAKE_PX);
        fy = (float)(cgy * SNAKE_PX);

        float rx = fx - SNAKE_ARENA_CX;
        float ry = fy - SNAKE_ARENA_CY;
        if (rx * rx + ry * ry > max_r * max_r) {
            continue;
        }

        float min_d2 = 1e12f;
        float hdx = fx - eng->head_x;
        float hdy = fy - eng->head_y;
        float hd2 = hdx * hdx + hdy * hdy;
        if (hd2 < min_d2) min_d2 = hd2;

        uint16_t cnt = eng->count;
        uint16_t tail = eng->tail_idx;
        for (uint16_t i = 0; i < cnt; i++) {
            const snake_node_t *nd = &eng->nodes[(tail + i) & SNAKE_NODE_MASK];
            float dx = fx - nd->x;
            float dy = fy - nd->y;
            float d2 = dx * dx + dy * dy;
            if (d2 < min_d2) min_d2 = d2;
        }
        if (min_d2 > best_min_d2) {
            best_min_d2 = min_d2;
            best_x = fx;
            best_y = fy;
        }
        if (min_d2 >= 44.0f * 44.0f) {
            break;
        }
    }

    eng->food_gx = snap_to_vgrid(best_x);
    eng->food_gy = snap_to_vgrid(best_y);
    eng->food_x  = (float)(eng->food_gx * SNAKE_PX);
    eng->food_y  = (float)(eng->food_gy * SNAKE_PX);
    eng->has_food = true;
}

static void emit_dirty_vrect(snake_engine_t *eng, lv_obj_t *img_obj, snake_vrect_t vr)
{
    if (!eng || !eng->fb_buf) return;
    if (vr.vx1 < 0) vr.vx1 = 0;
    if (vr.vy1 < 0) vr.vy1 = 0;
    if (vr.vx2 >= SNAKE_GRID_N) vr.vx2 = SNAKE_GRID_N - 1;
    if (vr.vy2 >= SNAKE_GRID_N) vr.vy2 = SNAKE_GRID_N - 1;
    if (vr.vx1 > vr.vx2 || vr.vy1 > vr.vy2) return;

    uint16_t *fb = (uint16_t *)eng->fb_buf->data;
    uint32_t stride_px = eng->fb_buf->header.stride / sizeof(uint16_t);
    render_vrect_to(eng, fb, stride_px, vr.vx1, vr.vy1, vr.vx2, vr.vy2);

    /* Exact CO5300 2-px alignment: x1, y1 even; x2, y2 odd */
    int16_t x1 = (int16_t)(vr.vx1 * SNAKE_PX);
    int16_t y1 = (int16_t)(vr.vy1 * SNAKE_PX);
    int16_t x2 = (int16_t)(vr.vx2 * SNAKE_PX + (SNAKE_PX - 1));
    int16_t y2 = (int16_t)(vr.vy2 * SNAKE_PX + (SNAKE_PX - 1));

    lv_area_t local_a = { .x1 = x1, .y1 = y1, .x2 = x2, .y2 = y2 };
    lv_draw_buf_flush_cache(eng->fb_buf, &local_a);

    if (eng->last_dirty_count < SNAKE_MAX_DIRTY_RECTS) {
        snake_rect_t *r = &eng->last_dirty[eng->last_dirty_count++];
        r->x1 = x1;
        r->y1 = y1;
        r->x2 = x2;
        r->y2 = y2;
    }
    eng->last_dirty_pixels += (uint32_t)(x2 - x1 + 1) * (uint32_t)(y2 - y1 + 1);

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

static void push_or_merge_vrect(snake_vrect_t *list, uint8_t *cnt, snake_vrect_t vr)
{
    vr.vx1 = clamp_vcoord(vr.vx1);
    vr.vy1 = clamp_vcoord(vr.vy1);
    vr.vx2 = clamp_vcoord(vr.vx2);
    vr.vy2 = clamp_vcoord(vr.vy2);
    if (vr.vx1 > vr.vx2 || vr.vy1 > vr.vy2) return;

    /* Coalesce overlapping or touching rects so pixels are never rendered/flushed twice */
    bool merged = true;
    while (merged) {
        merged = false;
        for (uint8_t i = 0; i < *cnt; i++) {
            snake_vrect_t *e = &list[i];
            if (vr.vx1 <= e->vx2 + 1 && e->vx1 <= vr.vx2 + 1 &&
                vr.vy1 <= e->vy2 + 1 && e->vy1 <= vr.vy2 + 1) {
                if (e->vx1 < vr.vx1) vr.vx1 = e->vx1;
                if (e->vy1 < vr.vy1) vr.vy1 = e->vy1;
                if (e->vx2 > vr.vx2) vr.vx2 = e->vx2;
                if (e->vy2 > vr.vy2) vr.vy2 = e->vy2;
                (*cnt)--;
                list[i] = list[*cnt];
                merged = true;
                break;
            }
        }
    }

    if (*cnt < SNAKE_MAX_DIRTY_RECTS) {
        list[(*cnt)++] = vr;
    }
}

void snake_engine_render_full_to(const snake_engine_t *eng,
                                 uint16_t *dst_fb,
                                 uint32_t stride_px)
{
    if (!eng || !dst_fb || stride_px < SNAKE_ARENA_SIZE) return;
    render_vrect_to(eng, dst_fb, stride_px, 0, 0, SNAKE_GRID_N - 1, SNAKE_GRID_N - 1);
}

bool snake_engine_init(snake_engine_t *eng)
{
    if (!eng) return false;
    memset(eng, 0, sizeof(*eng));
    eng->rng_state = 0x5EED1234u;

    /* Single compact RGB565 buffer (~322 KB PSRAM); strictly zero bg_pixels allocation */
    eng->fb_buf = lv_draw_buf_create(SNAKE_ARENA_SIZE, SNAKE_ARENA_SIZE, LV_COLOR_FORMAT_RGB565, 0);
    if (!eng->fb_buf) {
        return false;
    }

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
}

void snake_engine_reset(snake_engine_t *eng, lv_obj_t *img_obj)
{
    if (!eng || !eng->fb_buf) return;

    eng->score = 0;
    eng->foods_eaten = 0;
    eng->speed_px_s = SNAKE_BASE_SPEED;
    eng->heading_rad = -0.78f; /* Up-right opening posture */
    eng->tail_idx = 0u;
    eng->count = SNAKE_INIT_NODES;
    eng->target_nodes = SNAKE_INIT_NODES;
    eng->next_seq = 0u;
    eng->food_blink_on = false;
    eng->food_blink_accum_ms = 0u;
    eng->last_dirty_count = 0u;
    eng->last_dirty_pixels = 0u;
    eng->last_wrapped = false;

    /* Graceful open-curve initial snake posture below center */
    float start_hx = SNAKE_ARENA_CX + 18.0f;
    float start_hy = SNAKE_ARENA_CY + 24.0f;
    for (uint16_t i = 0; i < eng->count; i++) {
        float back = (float)(eng->count - 1u - i);
        float a = eng->heading_rad + 0.045f * back;
        float nx = start_hx - cosf(a) * back * SNAKE_SEG_DS;
        float ny = start_hy - sinf(a) * back * SNAKE_SEG_DS;
        eng->nodes[i].x = nx;
        eng->nodes[i].y = ny;
        eng->nodes[i].gx = snap_to_vgrid(nx);
        eng->nodes[i].gy = snap_to_vgrid(ny);
        eng->nodes[i].seq = eng->next_seq++;
        eng->nodes[i].reserved = 0u;
    }
    eng->head_x  = eng->nodes[eng->count - 1u].x;
    eng->head_y  = eng->nodes[eng->count - 1u].y;
    eng->head_gx = eng->nodes[eng->count - 1u].gx;
    eng->head_gy = eng->nodes[eng->count - 1u].gy;

    /* Classic opening pixel food in upper-left quadrant */
    eng->food_gx = snap_to_vgrid(SNAKE_ARENA_CX - 66.0f);
    eng->food_gy = snap_to_vgrid(SNAKE_ARENA_CY - 48.0f);
    eng->food_x  = (float)(eng->food_gx * SNAKE_PX);
    eng->food_y  = (float)(eng->food_gy * SNAKE_PX);
    eng->has_food = true;

    update_head_features(eng);

    /* Full render occurs ONLY once on init / reset (never during gameplay) */
    uint16_t *fb = (uint16_t *)eng->fb_buf->data;
    uint32_t stride_px = eng->fb_buf->header.stride / sizeof(uint16_t);
    render_vrect_to(eng, fb, stride_px, 0, 0, SNAKE_GRID_N - 1, SNAKE_GRID_N - 1);
    lv_draw_buf_flush_cache(eng->fb_buf, NULL);
    if (img_obj) {
        lv_obj_invalidate(img_obj);
    }
}

snake_step_event_t snake_engine_step(snake_engine_t *eng,
                                     uint32_t dt_ms,
                                     const snake_steer_t *steer,
                                     bool moving,
                                     lv_obj_t *img_obj)
{
    if (!eng || !eng->fb_buf || eng->count == 0u) return SNAKE_EVT_NONE;

    eng->last_dirty_count = 0u;
    eng->last_dirty_pixels = 0u;
    eng->last_wrapped = false;

    if (!moving) {
        /* Idle states (READY / PAUSED / OVER): strictly 0 work, 0 dirty rects */
        return SNAKE_EVT_NONE;
    }

    float dt_s = (float)dt_ms * 0.001f;
    if (dt_s <= 0.0f) return SNAKE_EVT_NONE;
    if (dt_s > 0.05f) dt_s = 0.05f;

    /* Save previous visual coordinates & features for minimal dirty-rect tracking */
    int16_t old_hgx = eng->head_gx;
    int16_t old_hgy = eng->head_gy;
    int8_t  old_e1x = eng->eye1_dx, old_e1y = eng->eye1_dy;
    int8_t  old_e2x = eng->eye2_dx, old_e2y = eng->eye2_dy;
    bool    old_mouth = eng->mouth_open;
    int8_t  old_mx = eng->mouth_dx, old_my = eng->mouth_dy;
    int16_t old_fgx = eng->food_gx;
    int16_t old_fgy = eng->food_gy;

    /* Collect individual local dirty rects (automatically coalesced only when overlapping,
     * so antipodal portal wraps emit two tiny local boxes instead of a cross-screen bbox). */
    snake_vrect_t rects[SNAKE_MAX_DIRTY_RECTS];
    uint8_t rect_cnt = 0u;

    /* 1. Continuous 360-degree steering (touch target angle or continuous gyro tilt) */
    if (steer) {
        if (steer->use_angle) {
            float diff = snake_wrap_pi(steer->target_rad - eng->heading_rad);
            float rate = (steer->turn_rate_rad > 0.0f) ? steer->turn_rate_rad : SNAKE_TOUCH_TURN_RATE;
            float max_step = rate * dt_s;
            if (diff >  max_step) diff =  max_step;
            if (diff < -max_step) diff = -max_step;
            eng->heading_rad = snake_wrap_pi(eng->heading_rad + diff);
        } else {
            float tx = steer->tilt_x;
            float ty = steer->tilt_y;
            float mag2 = tx * tx + ty * ty;
            if (mag2 > SNAKE_TILT_DEADZONE * SNAKE_TILT_DEADZONE) {
                float mag = sqrtf(mag2);
                float target_ang = atan2f(ty, tx);
                float diff = snake_wrap_pi(target_ang - eng->heading_rad);
                float rate_scale = clampf((mag - SNAKE_TILT_DEADZONE) / 0.45f, 0.35f, 1.0f);
                float base_rate = (steer->turn_rate_rad > 0.0f) ? steer->turn_rate_rad : SNAKE_MAX_TURN_RATE;
                float max_step = base_rate * rate_scale * dt_s;
                if (diff >  max_step) diff =  max_step;
                if (diff < -max_step) diff = -max_step;
                eng->heading_rad = snake_wrap_pi(eng->heading_rad + diff);
            }
        }
    }

    /* 2. Advance live continuous head */
    float step_dist = eng->speed_px_s * dt_s;
    eng->head_x += cosf(eng->heading_rad) * step_dist;
    eng->head_y += sinf(eng->heading_rad) * step_dist;

    snake_step_event_t evt = SNAKE_EVT_MOVED;

    /* 3. Circular antipodal wrap-around: crossing R_play NEVER kills the snake; it keeps
     *    heading_rad unchanged and emerges inward from the opposite point on the circle. */
    float rx = eng->head_x - SNAKE_ARENA_CX;
    float ry = eng->head_y - SNAKE_ARENA_CY;
    float r2 = rx * rx + ry * ry;
    bool wrapped = false;
    float exit_x = 0.0f;
    float exit_y = 0.0f;
    if (r2 > SNAKE_PLAY_R * SNAKE_PLAY_R) {
        float dist = sqrtf(r2);
        float ux = rx / dist;
        float uy = ry / dist;
        float ov = clampf(dist - SNAKE_PLAY_R, 0.5f, 4.0f);
        exit_x = SNAKE_ARENA_CX + ux * SNAKE_PLAY_R;
        exit_y = SNAKE_ARENA_CY + uy * SNAKE_PLAY_R;
        eng->head_x = SNAKE_ARENA_CX - ux * (SNAKE_PLAY_R - ov);
        eng->head_y = SNAKE_ARENA_CY - uy * (SNAKE_PLAY_R - ov);
        wrapped = true;
        eng->last_wrapped = true;
    }

    /* 4. Drop equal-arc-length frozen body nodes & pop excess tail nodes (O(1) ring buffer) */
    bool tail_popped = false;
    bool node_pushed = false;

    if (wrapped) {
        /* Drop a flush exit node right at the portal rim if anchor hasn't reached it yet */
        uint16_t pre_anchor = (uint16_t)((eng->tail_idx + eng->count - 1u) & SNAKE_NODE_MASK);
        float edx = exit_x - eng->nodes[pre_anchor].x;
        float edy = exit_y - eng->nodes[pre_anchor].y;
        if (edx * edx + edy * edy >= 4.0f) {
            if (eng->count >= SNAKE_MAX_NODES) {
                const snake_node_t *old_t = &eng->nodes[eng->tail_idx];
                push_or_merge_vrect(rects, &rect_cnt, vrect_around_pt(old_t->gx, old_t->gy, SNAKE_BODY_VRAD));
                eng->tail_idx = (uint16_t)((eng->tail_idx + 1u) & SNAKE_NODE_MASK);
                eng->count--;
                tail_popped = true;
            }
            uint16_t ex_idx = (uint16_t)((eng->tail_idx + eng->count) & SNAKE_NODE_MASK);
            eng->nodes[ex_idx].x = exit_x;
            eng->nodes[ex_idx].y = exit_y;
            eng->nodes[ex_idx].gx = snap_to_vgrid(exit_x);
            eng->nodes[ex_idx].gy = snap_to_vgrid(exit_y);
            eng->nodes[ex_idx].seq = eng->next_seq++;
            eng->nodes[ex_idx].reserved = 0u;
            eng->count++;
            node_pushed = true;
            push_or_merge_vrect(rects, &rect_cnt,
                                vrect_around_pt(eng->nodes[ex_idx].gx, eng->nodes[ex_idx].gy, SNAKE_BODY_VRAD));
        }

        /* Never interpolate bridge nodes across the circular portal discontinuity! */
        if (eng->count >= SNAKE_MAX_NODES) {
            const snake_node_t *old_t = &eng->nodes[eng->tail_idx];
            push_or_merge_vrect(rects, &rect_cnt, vrect_around_pt(old_t->gx, old_t->gy, SNAKE_BODY_VRAD));
            eng->tail_idx = (uint16_t)((eng->tail_idx + 1u) & SNAKE_NODE_MASK);
            eng->count--;
            tail_popped = true;
        }
        uint16_t push_idx = (uint16_t)((eng->tail_idx + eng->count) & SNAKE_NODE_MASK);
        eng->nodes[push_idx].x = eng->head_x;
        eng->nodes[push_idx].y = eng->head_y;
        eng->nodes[push_idx].gx = snap_to_vgrid(eng->head_x);
        eng->nodes[push_idx].gy = snap_to_vgrid(eng->head_y);
        eng->nodes[push_idx].seq = eng->next_seq++;
        eng->nodes[push_idx].reserved = 0u;
        eng->count++;
        node_pushed = true;
        push_or_merge_vrect(rects, &rect_cnt,
                            vrect_around_pt(eng->nodes[push_idx].gx, eng->nodes[push_idx].gy, SNAKE_BODY_VRAD));

        while (eng->count > eng->target_nodes) {
            const snake_node_t *old_t = &eng->nodes[eng->tail_idx];
            push_or_merge_vrect(rects, &rect_cnt, vrect_around_pt(old_t->gx, old_t->gy, SNAKE_BODY_VRAD));
            eng->tail_idx = (uint16_t)((eng->tail_idx + 1u) & SNAKE_NODE_MASK);
            eng->count--;
            tail_popped = true;
        }
    } else {
        const float ds2 = SNAKE_SEG_DS * SNAKE_SEG_DS;
        const float jump_guard2 = (SNAKE_PLAY_R * 0.5f) * (SNAKE_PLAY_R * 0.5f);
        int guard = 0;
        while (guard < 8) {
            uint16_t anchor_idx = (uint16_t)((eng->tail_idx + eng->count - 1u) & SNAKE_NODE_MASK);
            float ax = eng->nodes[anchor_idx].x;
            float ay = eng->nodes[anchor_idx].y;
            float dx = eng->head_x - ax;
            float dy = eng->head_y - ay;
            float d2 = dx * dx + dy * dy;
            if (d2 < ds2) break;

            float nx, ny;
            if (d2 > jump_guard2) {
                /* Safety guard: never bridge across a wrap jump */
                nx = eng->head_x;
                ny = eng->head_y;
                guard = 8;
            } else {
                float inv_d = SNAKE_SEG_DS / sqrtf(d2);
                nx = ax + dx * inv_d;
                ny = ay + dy * inv_d;
            }

            if (eng->count >= SNAKE_MAX_NODES) {
                const snake_node_t *old_t = &eng->nodes[eng->tail_idx];
                push_or_merge_vrect(rects, &rect_cnt, vrect_around_pt(old_t->gx, old_t->gy, SNAKE_BODY_VRAD));
                eng->tail_idx = (uint16_t)((eng->tail_idx + 1u) & SNAKE_NODE_MASK);
                eng->count--;
                tail_popped = true;
            }

            uint16_t push_idx = (uint16_t)((eng->tail_idx + eng->count) & SNAKE_NODE_MASK);
            eng->nodes[push_idx].x = nx;
            eng->nodes[push_idx].y = ny;
            eng->nodes[push_idx].gx = snap_to_vgrid(nx);
            eng->nodes[push_idx].gy = snap_to_vgrid(ny);
            eng->nodes[push_idx].seq = eng->next_seq++;
            eng->nodes[push_idx].reserved = 0u;
            eng->count++;
            node_pushed = true;

            push_or_merge_vrect(rects, &rect_cnt,
                                vrect_around_pt(eng->nodes[push_idx].gx, eng->nodes[push_idx].gy, SNAKE_BODY_VRAD));

            while (eng->count > eng->target_nodes) {
                const snake_node_t *old_t = &eng->nodes[eng->tail_idx];
                push_or_merge_vrect(rects, &rect_cnt, vrect_around_pt(old_t->gx, old_t->gy, SNAKE_BODY_VRAD));
                eng->tail_idx = (uint16_t)((eng->tail_idx + 1u) & SNAKE_NODE_MASK);
                eng->count--;
                tail_popped = true;
            }
            guard++;
        }
    }

    if (tail_popped) {
        /* Re-render newly tapered tail tip (idx=0) and second tail node (idx=1) individually so
         * a tail portal wrap emits two tiny local boxes (exit + entry), never a cross-screen bbox. */
        if (eng->count > 0u) {
            const snake_node_t *t0 = &eng->nodes[eng->tail_idx];
            push_or_merge_vrect(rects, &rect_cnt, vrect_around_pt(t0->gx, t0->gy, SNAKE_BODY_VRAD));
        }
        if (eng->count > 1u) {
            const snake_node_t *t1 = &eng->nodes[(eng->tail_idx + 1u) & SNAKE_NODE_MASK];
            push_or_merge_vrect(rects, &rect_cnt, vrect_around_pt(t1->gx, t1->gy, SNAKE_BODY_VRAD));
        }
    }

    /* 5. Sole Game Over condition: self-collision (skip recent ~32 px neck for safe sharp turns) */
    if (eng->count > SNAKE_NECK_SKIP) {
        uint16_t limit = (uint16_t)(eng->count - SNAKE_NECK_SKIP);
        const float self_r2 = SNAKE_SELF_HIT_R * SNAKE_SELF_HIT_R;
        uint16_t tail = eng->tail_idx;
        for (uint16_t i = 0; i < limit; i++) {
            const snake_node_t *nd = &eng->nodes[(tail + i) & SNAKE_NODE_MASK];
            float dx = eng->head_x - nd->x;
            float dy = eng->head_y - nd->y;
            if (dx * dx + dy * dy < self_r2) {
                evt = SNAKE_EVT_CRASHED;
                break;
            }
        }
    }

    /* 6. Food eat check, smooth growth & gentle speed progression */
    bool food_moved = false;
    if (evt != SNAKE_EVT_CRASHED && eng->has_food) {
        float dx = eng->head_x - eng->food_x;
        float dy = eng->head_y - eng->food_y;
        if (dx * dx + dy * dy <= SNAKE_FOOD_HIT_R * SNAKE_FOOD_HIT_R) {
            evt = SNAKE_EVT_ATE_FOOD;
            eng->score += 10;
            eng->foods_eaten++;
            if (eng->target_nodes + SNAKE_GROW_NODES <= SNAKE_MAX_NODES) {
                eng->target_nodes = (uint16_t)(eng->target_nodes + SNAKE_GROW_NODES);
            } else {
                eng->target_nodes = SNAKE_MAX_NODES;
            }
            eng->speed_px_s = SNAKE_BASE_SPEED + (float)eng->foods_eaten * SNAKE_SPEED_INC;
            if (eng->speed_px_s > SNAKE_MAX_SPEED) {
                eng->speed_px_s = SNAKE_MAX_SPEED;
            }
            eng->food_blink_on = false;
            eng->food_blink_accum_ms = 0u;
            food_moved = true;
            spawn_food_pos(eng);
        }
    }

    /* 7. Low-frequency 2 Hz food center-pixel pulse (single tiny 12x12 px dirty rect) */
    bool food_blinked = false;
    if (eng->has_food && evt != SNAKE_EVT_CRASHED && !food_moved) {
        eng->food_blink_accum_ms += dt_ms;
        if (eng->food_blink_accum_ms >= SNAKE_FOOD_BLINK_MS) {
            eng->food_blink_accum_ms -= SNAKE_FOOD_BLINK_MS;
            if (eng->food_blink_accum_ms >= SNAKE_FOOD_BLINK_MS) {
                eng->food_blink_accum_ms = 0u;
            }
            eng->food_blink_on = !eng->food_blink_on;
            food_blinked = true;
        }
    }

    /* 8. Update integer virtual-grid head & rotating eye/mouth features */
    eng->head_gx = snap_to_vgrid(eng->head_x);
    eng->head_gy = snap_to_vgrid(eng->head_y);
    update_head_features(eng);

    bool head_visual_changed = node_pushed || wrapped ||
        (eng->head_gx != old_hgx) || (eng->head_gy != old_hgy) ||
        (eng->eye1_dx != old_e1x) || (eng->eye1_dy != old_e1y) ||
        (eng->eye2_dx != old_e2x) || (eng->eye2_dy != old_e2y) ||
        (eng->mouth_open != old_mouth) ||
        (eng->mouth_dx != old_mx) || (eng->mouth_dy != old_my);

    if (head_visual_changed) {
        /* Push old head and new head separately -> overlapping normally, split across portal wrap */
        push_or_merge_vrect(rects, &rect_cnt, vrect_around_pt(old_hgx, old_hgy, SNAKE_HEAD_VRAD));
        push_or_merge_vrect(rects, &rect_cnt, vrect_around_pt(eng->head_gx, eng->head_gy, SNAKE_HEAD_VRAD));
    }

    if (food_moved) {
        snake_vrect_t old_fv = {
            (int16_t)(old_fgx - SNAKE_FOOD_VMIN_OFF),
            (int16_t)(old_fgy - SNAKE_FOOD_VMIN_OFF),
            (int16_t)(old_fgx + SNAKE_FOOD_VMAX_OFF),
            (int16_t)(old_fgy + SNAKE_FOOD_VMAX_OFF),
        };
        push_or_merge_vrect(rects, &rect_cnt, old_fv);
    }
    if ((food_moved || food_blinked) && eng->has_food) {
        snake_vrect_t new_fv = {
            (int16_t)(eng->food_gx - SNAKE_FOOD_VMIN_OFF),
            (int16_t)(eng->food_gy - SNAKE_FOOD_VMIN_OFF),
            (int16_t)(eng->food_gx + SNAKE_FOOD_VMAX_OFF),
            (int16_t)(eng->food_gy + SNAKE_FOOD_VMAX_OFF),
        };
        push_or_merge_vrect(rects, &rect_cnt, new_fv);
    }

    for (uint8_t i = 0; i < rect_cnt; i++) {
        emit_dirty_vrect(eng, img_obj, rects[i]);
    }

    return evt;
}

snake_node_t snake_engine_node(const snake_engine_t *eng, uint16_t index_from_tail)
{
    snake_node_t empty;
    memset(&empty, 0, sizeof(empty));
    if (!eng || index_from_tail >= eng->count) return empty;
    return eng->nodes[(eng->tail_idx + index_from_tail) & SNAKE_NODE_MASK];
}
