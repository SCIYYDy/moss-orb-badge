#include "hg_sand.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define HG_CX          (HG_CANVAS_W * 0.5f)
#define HG_CY          (HG_CANVAS_H * 0.5f)
#define HG_CAP_TOP_Y   12.0f
#define HG_CAP_BOT_Y   (HG_CANVAS_H - 12.0f)
#define HG_BULB_HALF_H (HG_CY - HG_CAP_TOP_Y) /* 108.0f */
#define HG_NECK_ROW    (HG_GRID_H / 2)        /* 40 */

enum {
    CELL_EMPTY = 0,
    CELL_SAND_1 = 1,
    CELL_SAND_2 = 2,
    CELL_SAND_3 = 3,
    CELL_SAND_4 = 4,
    CELL_WALL = 255
};

static inline uint16_t rgb565_make(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((uint16_t)(r & 0xF8) << 8) |
                      ((uint16_t)(g & 0xFC) << 3) |
                      ((uint16_t)(b >> 3)));
}

static inline uint16_t rgb565_lerp(uint16_t a, uint16_t b, float t)
{
    if (t <= 0.0f) return a;
    if (t >= 1.0f) return b;
    int ar = (a >> 11) & 0x1F, ag = (a >> 5) & 0x3F, ab = a & 0x1F;
    int br = (b >> 11) & 0x1F, bg = (b >> 5) & 0x3F, bb = b & 0x1F;
    int r = ar + (int)lroundf((float)(br - ar) * t);
    int g = ag + (int)lroundf((float)(bg - ag) * t);
    int bl = ab + (int)lroundf((float)(bb - ab) * t);
    return (uint16_t)((r << 11) | (g << 5) | bl);
}

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float smoothstep_f(float e0, float e1, float x)
{
    float t = clampf((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static inline uint32_t xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x ? x : 0xA341316Cu;
    return *state;
}

/* Smooth blown-glass hourglass interior half-width at pixel y */
static float glass_half_width(float py)
{
    float dy = fabsf(py - HG_CY);
    float u = clampf(dy / HG_BULB_HALF_H, 0.0f, 1.0f);
    /* Pinch gracefully at waist (7.5px), swell to ~75px belly, seat at ~65px cap */
    return 7.5f + 68.0f * sinf(powf(u, 1.15f) * 2.12f);
}

static bool is_inside_glass(float px, float py)
{
    if (py < HG_CAP_TOP_Y + 2.0f || py > HG_CAP_BOT_Y - 2.0f) {
        return false;
    }
    float hw = glass_half_width(py) - 2.5f;
    return fabsf(px - HG_CX) <= hw;
}

static void render_background(hg_sand_sim_t *sim)
{
    const uint16_t sand_bg_inner = rgb565_make(16, 11, 5);
    const uint16_t cap_dark      = rgb565_make(120, 74, 24);
    const uint16_t cap_bright    = rgb565_make(255, 210, 130);
    const uint16_t rim_left      = rgb565_make(255, 216, 142);
    const uint16_t rim_right     = rgb565_make(210, 140, 52);
    const uint16_t aura_col      = rgb565_make(255, 175, 65);
    const uint16_t spec_col      = rgb565_make(255, 236, 195);

    for (int y = 0; y < HG_CANVAS_H; y++) {
        float py = (float)y + 0.5f;
        float hw = glass_half_width(py);
        bool in_y = (py >= HG_CAP_TOP_Y && py <= HG_CAP_BOT_Y);

        for (int x = 0; x < HG_CANVAS_W; x++) {
            float px = (float)x + 0.5f;
            float dx = px - HG_CX;
            float adx = fabsf(dx);
            uint16_t c = 0x0000;

            /* Endcaps at top and bottom */
            bool in_top_cap = (py >= 5.0f && py < HG_CAP_TOP_Y + 1.0f && adx <= 74.0f);
            bool in_bot_cap = (py > HG_CAP_BOT_Y - 1.0f && py <= HG_CANVAS_H - 5.0f && adx <= 74.0f);

            if (in_top_cap || in_bot_cap) {
                float lx = clampf((dx + 74.0f) / 148.0f, 0.0f, 1.0f);
                float edge_fade = 1.0f - smoothstep_f(70.5f, 74.0f, adx);
                float highlight = 1.0f - fabsf(lx - 0.28f) * 2.1f;
                highlight = clampf(highlight, 0.0f, 1.0f);
                uint16_t cap_c = rgb565_lerp(cap_dark, cap_bright, highlight * 0.72f);
                /* Bright bevel lip near glass */
                if ((in_top_cap && py >= HG_CAP_TOP_Y - 1.5f) ||
                    (in_bot_cap && py <= HG_CAP_BOT_Y + 1.5f)) {
                    cap_c = rgb565_lerp(cap_c, rim_left, 0.45f);
                }
                c = rgb565_lerp(0x0000, cap_c, edge_fade);
            } else if (in_y) {
                float d_in = adx - (hw - 2.5f);
                if (d_in < 0.0f) {
                    /* Interior smoked glass + subtle curved left specular reflection */
                    c = sand_bg_inner;
                    float spec_x = -hw * 0.68f;
                    float spec_d = fabsf(dx - spec_x);
                    if (spec_d < 7.0f && hw > 16.0f) {
                        float sp = expf(-spec_d * spec_d * 0.14f) * 0.14f;
                        c = rgb565_lerp(c, spec_col, sp);
                    }
                } else if (d_in <= 3.2f) {
                    /* Glowing glass wall */
                    float w = 1.0f - smoothstep_f(0.0f, 1.0f, fabsf(d_in - 1.4f) / 1.8f);
                    uint16_t rc = (dx < 0.0f) ? rim_left : rim_right;
                    c = rgb565_lerp(0x0000, rc, w * 0.92f);
                } else if (d_in < 15.0f) {
                    /* Subtle outer amber aura */
                    float a = expf(-(d_in - 3.0f) * (d_in - 3.0f) * 0.035f) * 0.22f;
                    c = rgb565_lerp(0x0000, aura_col, a);
                }
            }

            sim->bg_pixels[y * HG_CANVAS_W + x] = c;
        }
    }
}

static uint16_t sand_color_for_cell(uint8_t cell_val)
{
    switch (cell_val) {
        case CELL_SAND_1: return rgb565_make(255, 224, 152); /* #FFE098 */
        case CELL_SAND_2: return rgb565_make(255, 192, 88);  /* #FFC058 */
        case CELL_SAND_3: return rgb565_make(245, 168, 56);  /* #F5A838 */
        case CELL_SAND_4:
        default:          return rgb565_make(255, 148, 52);  /* #FF9434 */
    }
}

static void draw_cell_to_fb(hg_sand_sim_t *sim, int gx, int gy, uint8_t val)
{
    uint16_t *fb_base = (uint16_t *)sim->fb_buf->data;
    uint32_t stride_px = sim->fb_buf->header.stride / sizeof(uint16_t);
    int px0 = gx * HG_CELL_PX;
    int py0 = gy * HG_CELL_PX;

    if (val >= CELL_SAND_1 && val <= CELL_SAND_4) {
        uint16_t col = sand_color_for_cell(val);
        for (int dy = 0; dy < HG_CELL_PX; dy++) {
            uint16_t *row = fb_base + (uint32_t)(py0 + dy) * stride_px + px0;
            for (int dx = 0; dx < HG_CELL_PX; dx++) {
                row[dx] = col;
            }
        }
    } else {
        for (int dy = 0; dy < HG_CELL_PX; dy++) {
            int py = py0 + dy;
            uint16_t *row = fb_base + (uint32_t)py * stride_px + px0;
            const uint16_t *bg = &sim->bg_pixels[py * HG_CANVAS_W + px0];
            for (int dx = 0; dx < HG_CELL_PX; dx++) {
                row[dx] = bg[dx];
            }
        }
    }
}

static void sync_full_fb(hg_sand_sim_t *sim)
{
    uint16_t *fb_base = (uint16_t *)sim->fb_buf->data;
    uint32_t stride_px = sim->fb_buf->header.stride / sizeof(uint16_t);
    for (int y = 0; y < HG_CANVAS_H; y++) {
        memcpy(fb_base + (uint32_t)y * stride_px,
               &sim->bg_pixels[y * HG_CANVAS_W],
               HG_CANVAS_W * sizeof(uint16_t));
    }
    for (int gy = 0; gy < HG_GRID_H; gy++) {
        for (int gx = 0; gx < HG_GRID_W; gx++) {
            uint8_t v = sim->grid[gy * HG_GRID_W + gx];
            if (v >= CELL_SAND_1 && v <= CELL_SAND_4) {
                draw_cell_to_fb(sim, gx, gy, v);
            }
        }
    }
    memcpy(sim->prev_grid, sim->grid, sizeof(sim->grid));
    lv_draw_buf_flush_cache(sim->fb_buf, NULL);
}

static void fill_bulb_grains(hg_sand_sim_t *sim, bool in_top)
{
    for (int i = 0; i < HG_GRID_W * HG_GRID_H; i++) {
        sim->grid[i] = sim->wall_mask[i] ? CELL_WALL : CELL_EMPTY;
    }

    uint32_t placed = 0;
    if (in_top) {
        /* Pack grains starting just above the neck upward into top bulb */
        for (int gy = HG_NECK_ROW - 1; gy >= 2 && placed < HG_TOTAL_GRAINS; gy--) {
            for (int off = 0; off < HG_GRID_W / 2 && placed < HG_TOTAL_GRAINS; off++) {
                int cols[2] = { HG_GRID_W / 2 + off, HG_GRID_W / 2 - 1 - off };
                for (int c = 0; c < 2 && placed < HG_TOTAL_GRAINS; c++) {
                    int gx = cols[c];
                    if (gx < 0 || gx >= HG_GRID_W) continue;
                    int idx = gy * HG_GRID_W + gx;
                    if (sim->grid[idx] == CELL_EMPTY) {
                        sim->grid[idx] = (uint8_t)(CELL_SAND_1 + (xorshift32(&sim->rng_state) & 3u));
                        placed++;
                    }
                }
            }
        }
    } else {
        /* Pack grains starting just below the neck downward into bottom bulb */
        for (int gy = HG_NECK_ROW + 1; gy < HG_GRID_H - 2 && placed < HG_TOTAL_GRAINS; gy++) {
            for (int off = 0; off < HG_GRID_W / 2 && placed < HG_TOTAL_GRAINS; off++) {
                int cols[2] = { HG_GRID_W / 2 + off, HG_GRID_W / 2 - 1 - off };
                for (int c = 0; c < 2 && placed < HG_TOTAL_GRAINS; c++) {
                    int gx = cols[c];
                    if (gx < 0 || gx >= HG_GRID_W) continue;
                    int idx = gy * HG_GRID_W + gx;
                    if (sim->grid[idx] == CELL_EMPTY) {
                        sim->grid[idx] = (uint8_t)(CELL_SAND_1 + (xorshift32(&sim->rng_state) & 3u));
                        placed++;
                    }
                }
            }
        }
    }

    sim->total_grains = placed;
    memset(sim->trickle_active, 0, sizeof(sim->trickle_active));
}

bool hg_sand_init(hg_sand_sim_t *sim, bool start_in_top)
{
    if (!sim) return false;
    memset(sim, 0, sizeof(*sim));
    sim->rng_state = 0x5A17C0DEu;

    sim->fb_buf = lv_draw_buf_create(HG_CANVAS_W, HG_CANVAS_H, LV_COLOR_FORMAT_RGB565, 0);
    sim->bg_pixels = (uint16_t *)lv_malloc(HG_CANVAS_W * HG_CANVAS_H * sizeof(uint16_t));
    if (!sim->fb_buf || !sim->bg_pixels) {
        hg_sand_deinit(sim);
        return false;
    }

    render_background(sim);

    for (int gy = 0; gy < HG_GRID_H; gy++) {
        float cy = ((float)gy + 0.5f) * HG_CELL_PX;
        for (int gx = 0; gx < HG_GRID_W; gx++) {
            float cx = ((float)gx + 0.5f) * HG_CELL_PX;
            sim->wall_mask[gy * HG_GRID_W + gx] = is_inside_glass(cx, cy) ? 0 : 1;
        }
    }

    fill_bulb_grains(sim, start_in_top);
    sync_full_fb(sim);
    return true;
}

void hg_sand_deinit(hg_sand_sim_t *sim)
{
    if (!sim) return;
    if (sim->fb_buf) {
        lv_draw_buf_destroy(sim->fb_buf);
        sim->fb_buf = NULL;
    }
    if (sim->bg_pixels) {
        lv_free(sim->bg_pixels);
        sim->bg_pixels = NULL;
    }
}

void hg_sand_reset(hg_sand_sim_t *sim, bool start_in_top, lv_obj_t *img_obj)
{
    if (!sim || !sim->fb_buf) return;
    fill_bulb_grains(sim, start_in_top);
    sync_full_fb(sim);
    if (img_obj) {
        lv_obj_invalidate(img_obj);
    }
}

static inline bool is_sand(uint8_t v)
{
    return v >= CELL_SAND_1 && v <= CELL_SAND_4;
}

static bool try_move(hg_sand_sim_t *sim, int x0, int y0, int x1, int y1)
{
    if (x1 < 0 || x1 >= HG_GRID_W || y1 < 0 || y1 >= HG_GRID_H) return false;
    int i0 = y0 * HG_GRID_W + x0;
    int i1 = y1 * HG_GRID_W + x1;
    if (sim->grid[i1] != CELL_EMPTY) return false;
    sim->grid[i1] = sim->grid[i0];
    sim->grid[i0] = CELL_EMPTY;
    return true;
}

static void draw_trickle_dot(hg_sand_sim_t *sim, int px, int py, bool erase,
                             int band_x1[HG_NUM_BANDS], int band_x2[HG_NUM_BANDS],
                             int band_y1[HG_NUM_BANDS], int band_y2[HG_NUM_BANDS],
                             bool band_dirty[HG_NUM_BANDS])
{
    uint16_t *fb_base = (uint16_t *)sim->fb_buf->data;
    uint32_t stride_px = sim->fb_buf->header.stride / sizeof(uint16_t);
    uint16_t bright = rgb565_make(255, 232, 168);

    for (int dy = -1; dy <= 1; dy++) {
        int y = py + dy;
        if (y < 0 || y >= HG_CANVAS_H) continue;
        int gy = y / HG_CELL_PX;
        int band = gy / HG_BAND_ROWS;
        for (int dx = -1; dx <= 1; dx++) {
            int x = px + dx;
            if (x < 0 || x >= HG_CANVAS_W) continue;
            int gx = x / HG_CELL_PX;
            if (sim->wall_mask[gy * HG_GRID_W + gx]) continue;

            uint16_t *row = fb_base + (uint32_t)y * stride_px;
            if (erase) {
                uint8_t gv = sim->grid[gy * HG_GRID_W + gx];
                row[x] = is_sand(gv) ? sand_color_for_cell(gv)
                                     : sim->bg_pixels[y * HG_CANVAS_W + x];
            } else {
                if (dx * dx + dy * dy <= 1) {
                    row[x] = bright;
                }
            }

            if (!band_dirty[band]) {
                band_dirty[band] = true;
                band_x1[band] = band_x2[band] = x;
                band_y1[band] = band_y2[band] = y;
            } else {
                if (x < band_x1[band]) band_x1[band] = x;
                if (x > band_x2[band]) band_x2[band] = x;
                if (y < band_y1[band]) band_y1[band] = y;
                if (y > band_y2[band]) band_y2[band] = y;
            }
        }
    }
}

void hg_sand_step(hg_sand_sim_t *sim,
                  uint32_t dt_ms,
                  float gx,
                  float gy,
                  bool valve_open,
                  bool src_is_top,
                  float target_remain_frac,
                  lv_obj_t *img_obj)
{
    if (!sim || !sim->fb_buf) return;

    int band_x1[HG_NUM_BANDS], band_x2[HG_NUM_BANDS];
    int band_y1[HG_NUM_BANDS], band_y2[HG_NUM_BANDS];
    bool band_dirty[HG_NUM_BANDS] = {false};

    /* 1. Erase previous visual trickle dots before CA updates */
    for (int i = 0; i < 3; i++) {
        if (sim->trickle_active[i]) {
            draw_trickle_dot(sim,
                             (int)lroundf(sim->trickle_prev_x[i]),
                             (int)lroundf(sim->trickle_prev_y[i]),
                             true, band_x1, band_x2, band_y1, band_y2, band_dirty);
        }
    }

    /* 2. Count source bulb grains to regulate flow vs remaining timer */
    uint32_t src_count = 0;
    if (src_is_top) {
        for (int y = 0; y < HG_NECK_ROW; y++) {
            for (int x = 0; x < HG_GRID_W; x++) {
                if (is_sand(sim->grid[y * HG_GRID_W + x])) src_count++;
            }
        }
    } else {
        for (int y = HG_NECK_ROW + 1; y < HG_GRID_H; y++) {
            for (int x = 0; x < HG_GRID_W; x++) {
                if (is_sand(sim->grid[y * HG_GRID_W + x])) src_count++;
            }
        }
    }

    uint32_t want_src = (uint32_t)lroundf(clampf(target_remain_frac, 0.0f, 1.0f) *
                                          (float)sim->total_grains);
    int32_t neck_budget = 0;
    if (valve_open && src_count > want_src) {
        neck_budget = (int32_t)(src_count - want_src);
        if (neck_budget > 3) neck_budget = 3;
    }

    /* 3. Determine gravity scan direction */
    int dir_y = (gy >= 0.0f) ? 1 : -1;
    float abs_gx = fabsf(gx);
    float abs_gy = fabsf(gy);
    int tilt_sx = (gx > 0.0f) ? 1 : -1;
    bool tilted = (abs_gx > 0.22f);
    float diag_bias = clampf(abs_gx / (abs_gy > 0.35f ? abs_gy : 0.35f) * 0.72f, 0.0f, 0.90f);
    float slide_prob = clampf((abs_gx - 0.22f) * 0.65f, 0.0f, 0.55f);

    int y_start = (dir_y > 0) ? (HG_GRID_H - 2) : 1;
    int y_end   = (dir_y > 0) ? 0 : (HG_GRID_H - 1);

    /* Horizontal scan: sweep opposite lateral slide direction so piles shift smoothly */
    bool ltr = tilted ? (tilt_sx < 0) : ((sim->frame_idx & 1u) == 0);

    for (int y = y_start; (dir_y > 0) ? (y >= y_end) : (y <= y_end); y -= dir_y) {
        for (int xi = 0; xi < HG_GRID_W; xi++) {
            int x = ltr ? xi : (HG_GRID_W - 1 - xi);
            uint8_t cur = sim->grid[y * HG_GRID_W + x];
            if (!is_sand(cur)) continue;

            int ny = y + dir_y;
            /* Check if this step attempts to cross the hourglass waist */
            bool crossing_neck = ((src_is_top && dir_y > 0 && y < HG_NECK_ROW && ny >= HG_NECK_ROW) ||
                                  (!src_is_top && dir_y < 0 && y > HG_NECK_ROW && ny <= HG_NECK_ROW) ||
                                  (y == HG_NECK_ROW && !valve_open));
            if (y == HG_NECK_ROW - dir_y) {
                crossing_neck = true;
            }

            if (crossing_neck) {
                if (!valve_open || neck_budget <= 0) {
                    /* Even when neck is closed, allow lateral leveling inside source bulb */
                    if (tilted && (float)(xorshift32(&sim->rng_state) & 255u) / 255.0f < slide_prob) {
                        int above_y = y - dir_y;
                        bool surface = (above_y >= 0 && above_y < HG_GRID_H &&
                                        sim->grid[above_y * HG_GRID_W + x] == CELL_EMPTY);
                        if (surface) {
                            (void)try_move(sim, x, y, x + tilt_sx, y);
                        }
                    }
                    continue;
                }
            }

            bool moved = false;
            float r01 = (float)(xorshift32(&sim->rng_state) & 255u) / 255.0f;

            /* Prefer angled gravity stream when tilted */
            if (tilted && r01 < diag_bias) {
                moved = try_move(sim, x, y, x + tilt_sx, ny);
            }
            if (!moved) {
                moved = try_move(sim, x, y, x, ny);
            }
            if (!moved) {
                int first_dx = tilted ? tilt_sx : ((xorshift32(&sim->rng_state) & 1u) ? 1 : -1);
                if (!try_move(sim, x, y, x + first_dx, ny)) {
                    moved = try_move(sim, x, y, x - first_dx, ny);
                } else {
                    moved = true;
                }
            }
            if (!moved && tilted &&
                ((float)(xorshift32(&sim->rng_state) & 255u) / 255.0f < slide_prob)) {
                int above_y = y - dir_y;
                if (above_y >= 0 && above_y < HG_GRID_H &&
                    sim->grid[above_y * HG_GRID_W + x] == CELL_EMPTY) {
                    moved = try_move(sim, x, y, x + tilt_sx, y);
                }
            }
            /* Slide off shallow funnel glass walls toward the neck centerline */
            if (!moved && ny >= 0 && ny < HG_GRID_H &&
                sim->grid[ny * HG_GRID_W + x] == CELL_WALL &&
                !crossing_neck) {
                bool in_src_funnel = (src_is_top && dir_y > 0 && y < HG_NECK_ROW) ||
                                     (!src_is_top && dir_y < 0 && y > HG_NECK_ROW);
                if (in_src_funnel && x != HG_GRID_W / 2) {
                    int cx_dir = (x < HG_GRID_W / 2) ? 1 : -1;
                    moved = try_move(sim, x, y, x + cx_dir, y);
                }
            }

            if (moved && crossing_neck) {
                neck_budget--;
            }
        }
    }

    /* 4. Diff grid vs prev_grid and redraw only changed 3x3 cells */
    for (int gy_i = 0; gy_i < HG_GRID_H; gy_i++) {
        int band = gy_i / HG_BAND_ROWS;
        int row_off = gy_i * HG_GRID_W;
        for (int gx_i = 0; gx_i < HG_GRID_W; gx_i++) {
            uint8_t nv = sim->grid[row_off + gx_i];
            if (nv != sim->prev_grid[row_off + gx_i]) {
                sim->prev_grid[row_off + gx_i] = nv;
                draw_cell_to_fb(sim, gx_i, gy_i, nv);

                int px1 = gx_i * HG_CELL_PX;
                int py1 = gy_i * HG_CELL_PX;
                int px2 = px1 + HG_CELL_PX - 1;
                int py2 = py1 + HG_CELL_PX - 1;
                if (!band_dirty[band]) {
                    band_dirty[band] = true;
                    band_x1[band] = px1;
                    band_x2[band] = px2;
                    band_y1[band] = py1;
                    band_y2[band] = py2;
                } else {
                    if (px1 < band_x1[band]) band_x1[band] = px1;
                    if (px2 > band_x2[band]) band_x2[band] = px2;
                    if (py1 < band_y1[band]) band_y1[band] = py1;
                    if (py2 > band_y2[band]) band_y2[band] = py2;
                }
            }
        }
    }

    /* 5. Update continuous visual trickle stream through waist while running */
    float dt_s = (float)dt_ms * 0.001f;
    if (dt_s > 0.06f) dt_s = 0.06f;

    if (valve_open && src_count > 0) {
        sim->trickle_timer_ms += dt_ms;
        if (sim->trickle_timer_ms >= 140) {
            sim->trickle_timer_ms = 0;
            for (int i = 0; i < 3; i++) {
                if (!sim->trickle_active[i]) {
                    sim->trickle_active[i] = true;
                    sim->trickle_x[i] = HG_CX + (float)((int)(xorshift32(&sim->rng_state) % 5u) - 2);
                    sim->trickle_y[i] = (float)(HG_NECK_ROW * HG_CELL_PX);
                    break;
                }
            }
        }
    }

    float norm_len = hypotf(gx, (float)dir_y * (abs_gy > 0.35f ? abs_gy : 0.65f));
    float vx = (norm_len > 0.01f) ? (gx / norm_len) * 145.0f : 0.0f;
    float vy = (norm_len > 0.01f) ? ((float)dir_y * (abs_gy > 0.35f ? abs_gy : 0.65f) / norm_len) * 145.0f
                                  : (float)dir_y * 145.0f;

    for (int i = 0; i < 3; i++) {
        if (!sim->trickle_active[i]) continue;
        sim->trickle_x[i] += vx * dt_s;
        sim->trickle_y[i] += vy * dt_s;
        int ix = (int)lroundf(sim->trickle_x[i]);
        int iy = (int)lroundf(sim->trickle_y[i]);
        int cgx = ix / HG_CELL_PX;
        int cgy = iy / HG_CELL_PX;
        bool out_bounds = (cgx < 0 || cgx >= HG_GRID_W || cgy < 0 || cgy >= HG_GRID_H);
        bool hit_sand_or_wall = false;
        if (!out_bounds) {
            uint8_t cell = sim->grid[cgy * HG_GRID_W + cgx];
            if (cell == CELL_WALL) {
                hit_sand_or_wall = true;
            } else if (is_sand(cell) &&
                       ((dir_y > 0 && cgy > HG_NECK_ROW + 1) ||
                        (dir_y < 0 && cgy < HG_NECK_ROW - 1))) {
                hit_sand_or_wall = true;
            }
        }
        if (out_bounds || hit_sand_or_wall || !valve_open) {
            sim->trickle_active[i] = false;
        } else {
            sim->trickle_prev_x[i] = sim->trickle_x[i];
            sim->trickle_prev_y[i] = sim->trickle_y[i];
            draw_trickle_dot(sim, ix, iy, false,
                             band_x1, band_x2, band_y1, band_y2, band_dirty);
        }
    }

    /* 6. Flush & invalidate ONLY dirty sub-rectangles on img_obj */
    if (img_obj) {
        lv_area_t obj_coords;
        lv_obj_get_coords(img_obj, &obj_coords);
        for (int b = 0; b < HG_NUM_BANDS; b++) {
            if (!band_dirty[b]) continue;
            lv_area_t local_a = {
                .x1 = band_x1[b],
                .y1 = band_y1[b],
                .x2 = band_x2[b],
                .y2 = band_y2[b],
            };
            lv_draw_buf_flush_cache(sim->fb_buf, &local_a);

            lv_area_t scr_a = {
                .x1 = obj_coords.x1 + local_a.x1,
                .y1 = obj_coords.y1 + local_a.y1,
                .x2 = obj_coords.x1 + local_a.x2,
                .y2 = obj_coords.y1 + local_a.y2,
            };
            lv_obj_invalidate_area(img_obj, &scr_a);
        }
    }

    sim->frame_idx++;
}
