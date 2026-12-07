#include "orb_moss_ticker.h"
#include "orb_theme.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * Left-edge 24 px fade design rationale (ESP32-S3 + LVGL 9.5.0):
 *  1. `firmware/sdkconfig.defaults` disables `LV_DRAW_SW_SUPPORT_RGB888`, so
 *     `lv_draw_rect` horizontal gradients (`LV_GRAD_DIR_HOR`, which blend via RGB888)
 *     cannot be used.
 *  2. Instead, we tile a 24x1 ARGB8888 `.rodata` gradient image (96 B Flash, 0 B RAM)
 *     over the 24x26 left strip using `LV_DRAW_SW_SUPPORT_ARGB8888=y` (already active).
 *  3. Cost is just 1 `lv_draw_label` + 1 624-pixel `lv_draw_image` per line (vs 15-20
 *     individual `lv_draw_letter` tasks), while providing smooth per-pixel fading across
 *     partially clipped 20 px CJK glyphs instead of coarse per-character alpha steps.
 *  4. Both subtitle left-fade zones sit strictly inside the pure #000000 OLED interior
 *     (outside MOSS glow r=160 and inside outer rim r>=213), so blending black with alpha
 *     `a(x)` is mathematically identical to true alpha masking at any text opacity.
 */

#define TICKER_ANCHOR_RATIO  0.85f
#define TICKER_EASE_TAU_MS   65.0f   /* ~150 ms -> 90%, ~200 ms -> 95%, ~250 ms -> 98% */
#define TICKER_SNAP_EPS_PX   0.35f

/* 24x1 ARGB8888 little-endian (B, G, R, A) black-to-transparent smoothstep mask.
 * x=0 is opaque black (A=255), x=23 is fully transparent (A=0). */
static const uint8_t s_left_fade_px[ORB_MOSS_TICKER_FADE_PX * 4U] = {
    0, 0, 0, 255,  0, 0, 0, 253,  0, 0, 0, 249,  0, 0, 0, 242,
    0, 0, 0, 232,  0, 0, 0, 220,  0, 0, 0, 206,  0, 0, 0, 190,
    0, 0, 0, 173,  0, 0, 0, 155,  0, 0, 0, 136,  0, 0, 0, 118,
    0, 0, 0,  99,  0, 0, 0,  82,  0, 0, 0,  66,  0, 0, 0,  51,
    0, 0, 0,  38,  0, 0, 0,  27,  0, 0, 0,  18,  0, 0, 0,  11,
    0, 0, 0,   6,  0, 0, 0,   2,  0, 0, 0,   1,  0, 0, 0,   0,
};

static const lv_image_dsc_t s_left_fade_img = {
    .header = {
        .magic  = LV_IMAGE_HEADER_MAGIC,
        .cf     = LV_COLOR_FORMAT_ARGB8888,
        .flags  = 0,
        .w      = ORB_MOSS_TICKER_FADE_PX,
        .h      = 1,
        .stride = ORB_MOSS_TICKER_FADE_PX * 4U,
    },
    .data_size = sizeof(s_left_fade_px),
    .data      = s_left_fade_px,
};

struct orb_moss_ticker {
    lv_obj_t        *obj;
    const lv_font_t *font;
    lv_color_t       color;
    int32_t          width;
    int32_t          height;
    uint8_t          opa;

    char             full_text[ORB_MOSS_TICKER_TEXT_CAP];
    size_t           full_bytes;
    size_t           full_chars;

    char             visible_text[ORB_MOSS_TICKER_TEXT_CAP];
    size_t           visible_bytes;
    size_t           visible_chars;
    size_t           max_visible_chars;
    int32_t          visible_width;

    float            cur_x;
    float            target_x;
    int32_t          drawn_x;
    uint8_t          drawn_fade_opa;
    bool             has_pos;
};

static size_t utf8_char_byte_len(unsigned char c0)
{
    if (c0 < 0x80U) return 1U;
    if ((c0 & 0xE0U) == 0xC0U) return 2U;
    if ((c0 & 0xF0U) == 0xE0U) return 3U;
    if ((c0 & 0xF8U) == 0xF0U) return 4U;
    return 1U;
}

static size_t utf8_count_and_prefix_bytes(const char *s, size_t max_chars,
                                          size_t *out_total_chars,
                                          size_t *out_visible_chars)
{
    size_t total = 0;
    size_t vis_chars = 0;
    size_t vis_bytes = 0;
    size_t i = 0;

    while (s[i] != '\0') {
        size_t step = utf8_char_byte_len((unsigned char)s[i]);
        /* Guard against truncated trailing sequence */
        size_t actual = 1U;
        while (actual < step && s[i + actual] != '\0' &&
               (((unsigned char)s[i + actual] & 0xC0U) == 0x80U)) {
            actual++;
        }
        i += actual;
        total++;
        if (total <= max_chars) {
            vis_chars = total;
            vis_bytes = i;
        }
    }

    if (out_total_chars)   *out_total_chars   = total;
    if (out_visible_chars) *out_visible_chars = vis_chars;
    return vis_bytes;
}

static uint8_t compute_left_fade_opa(float cur_x)
{
    if (cur_x >= -0.5f) {
        return 0;
    }
    float scrolled = -cur_x;
    if (scrolled >= (float)ORB_MOSS_TICKER_FADE_PX) {
        return 255;
    }
    return (uint8_t)lroundf((scrolled / (float)ORB_MOSS_TICKER_FADE_PX) * 255.0f);
}

static void rebuild_visible(orb_moss_ticker_t *t)
{
    if (!t) return;

    size_t prev_bytes = t->visible_bytes;
    int32_t prev_drawn_x = t->drawn_x;
    uint8_t prev_fade_opa = t->drawn_fade_opa;

    size_t vis_chars = 0;
    size_t vis_bytes = utf8_count_and_prefix_bytes(t->full_text, t->max_visible_chars,
                                                   &t->full_chars, &vis_chars);
    if (vis_bytes >= sizeof(t->visible_text)) {
        vis_bytes = sizeof(t->visible_text) - 1U;
    }

    bool text_changed = (vis_bytes != prev_bytes) ||
                        (vis_bytes > 0 && memcmp(t->visible_text, t->full_text, vis_bytes) != 0);

    if (text_changed) {
        if (vis_bytes > 0) {
            memcpy(t->visible_text, t->full_text, vis_bytes);
        }
        t->visible_text[vis_bytes] = '\0';
        t->visible_bytes = vis_bytes;
        t->visible_chars = vis_chars;
    } else {
        t->visible_chars = vis_chars;
    }

    if (t->visible_bytes == 0) {
        t->visible_width  = 0;
        t->target_x       = 0.0f;
        t->cur_x          = 0.0f;
        t->drawn_x        = 0;
        t->drawn_fade_opa = 0;
        t->has_pos        = false;
        if (prev_bytes > 0 && t->obj) {
            lv_obj_invalidate(t->obj);
        }
        return;
    }

    if (text_changed || !t->has_pos) {
        lv_point_t sz;
        lv_text_get_size(&sz, t->visible_text, t->font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
        t->visible_width = sz.x;
    }

    if (t->visible_width <= t->width) {
        t->target_x = (float)(t->width - t->visible_width) * 0.5f;
    } else {
        t->target_x = (float)t->width * TICKER_ANCHOR_RATIO - (float)t->visible_width;
    }

    /* Snap immediately on first visible appearance (from empty) so short lines appear
     * dead-center on frame 1 instead of sliding in from x=0. Keep easing active for all
     * subsequent growth and revision updates. */
    if (!t->has_pos) {
        t->cur_x   = t->target_x;
        t->has_pos = true;
    }

    t->drawn_x        = (int32_t)lroundf(t->cur_x);
    t->drawn_fade_opa = compute_left_fade_opa(t->cur_x);

    if (t->obj && t->opa > LV_OPA_MIN &&
        (text_changed || t->drawn_x != prev_drawn_x || t->drawn_fade_opa != prev_fade_opa)) {
        lv_obj_invalidate(t->obj);
    }
}

static void ticker_draw_cb(lv_event_t *e)
{
    orb_moss_ticker_t *t = (orb_moss_ticker_t *)lv_event_get_user_data(e);
    if (!t || !t->obj || t->opa <= LV_OPA_MIN || t->visible_bytes == 0) {
        return;
    }

    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t coords;
    lv_obj_get_coords(t->obj, &coords);

    int32_t box_h  = lv_area_get_height(&coords);
    int32_t line_h = lv_font_get_line_height(t->font);
    int32_t ofs_y  = (box_h > line_h) ? ((box_h - line_h) / 2) : 0;

    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    dsc.base.obj    = t->obj;
    dsc.text        = t->visible_text;
    dsc.text_length = (uint32_t)t->visible_bytes;
    dsc.text_size.x = t->visible_width + 8;
    dsc.text_size.y = box_h;
    dsc.font        = t->font;
    dsc.color       = t->color;
    dsc.opa         = t->opa;
    dsc.align       = LV_TEXT_ALIGN_LEFT;
    dsc.flag        = LV_TEXT_FLAG_EXPAND;
    dsc.ofs_x       = t->drawn_x;
    dsc.ofs_y       = ofs_y;
    lv_draw_label(layer, &dsc, &coords);

    if (t->drawn_fade_opa > LV_OPA_MIN) {
        lv_area_t fade_area = {
            .x1 = coords.x1,
            .y1 = coords.y1,
            .x2 = coords.x1 + ORB_MOSS_TICKER_FADE_PX - 1,
            .y2 = coords.y2,
        };
        if (fade_area.x2 > coords.x2) {
            fade_area.x2 = coords.x2;
        }
        lv_draw_image_dsc_t img_dsc;
        lv_draw_image_dsc_init(&img_dsc);
        img_dsc.src        = &s_left_fade_img;
        img_dsc.opa        = t->drawn_fade_opa;
        img_dsc.tile       = 1;
        img_dsc.image_area = fade_area;
        lv_draw_image(layer, &img_dsc, &fade_area);
    }
}

orb_moss_ticker_t *orb_moss_ticker_create(lv_obj_t *parent, int32_t y,
                                          int32_t width, uint32_t color_hex)
{
    if (!parent || width <= 0) return NULL;

    orb_moss_ticker_t *t = (orb_moss_ticker_t *)calloc(1, sizeof(*t));
    if (!t) return NULL;

    t->font              = ORB_FONT_BODY;
    t->color             = orb_color_hex(color_hex);
    t->width             = width;
    t->height            = ORB_MOSS_TICKER_HEIGHT_PX;
    t->opa               = 0;
    t->max_visible_chars = SIZE_MAX;

    t->obj = lv_obj_create(parent);
    if (!t->obj) {
        free(t);
        return NULL;
    }
    orb_theme_style_clean(t->obj);
    lv_obj_set_pos(t->obj, (ORB_SCREEN_W - width) / 2, y);
    lv_obj_set_size(t->obj, width, t->height);
    lv_obj_remove_flag(t->obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_remove_flag(t->obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(t->obj, ticker_draw_cb, LV_EVENT_DRAW_MAIN, t);

    return t;
}

void orb_moss_ticker_destroy(orb_moss_ticker_t *t)
{
    if (!t) return;
    if (t->obj && lv_obj_is_valid(t->obj)) {
        lv_obj_remove_event_cb_with_user_data(t->obj, ticker_draw_cb, t);
        lv_obj_delete(t->obj);
    }
    t->obj = NULL;
    free(t);
}

void orb_moss_ticker_set_text(orb_moss_ticker_t *t, const char *utf8_text)
{
    if (!t) return;
    if (!utf8_text || utf8_text[0] == '\0') {
        orb_moss_ticker_clear(t);
        return;
    }

    /* Copy whole UTF-8 codepoints while normalizing CR/LF to single spaces (strictly single-line) */
    size_t out = 0;
    size_t i = 0;
    while (utf8_text[i] != '\0') {
        size_t step = utf8_char_byte_len((unsigned char)utf8_text[i]);
        size_t actual = 1U;
        while (actual < step && utf8_text[i + actual] != '\0' &&
               (((unsigned char)utf8_text[i + actual] & 0xC0U) == 0x80U)) {
            actual++;
        }
        if (out + actual >= sizeof(t->full_text)) {
            break;
        }
        if (actual == 1U && (utf8_text[i] == '\r' || utf8_text[i] == '\n')) {
            t->full_text[out++] = ' ';
        } else {
            memcpy(t->full_text + out, utf8_text + i, actual);
            out += actual;
        }
        i += actual;
    }
    t->full_text[out] = '\0';
    t->full_bytes = out;

    rebuild_visible(t);
}

void orb_moss_ticker_set_visible_chars(orb_moss_ticker_t *t, size_t max_chars)
{
    if (!t) return;
    if (t->max_visible_chars == max_chars && t->has_pos) {
        return;
    }
    t->max_visible_chars = max_chars;
    rebuild_visible(t);
}

void orb_moss_ticker_clear(orb_moss_ticker_t *t)
{
    if (!t) return;
    bool had = (t->visible_bytes > 0);
    t->full_text[0]    = '\0';
    t->full_bytes      = 0;
    t->full_chars      = 0;
    t->visible_text[0] = '\0';
    t->visible_bytes   = 0;
    t->visible_chars   = 0;
    t->visible_width   = 0;
    t->cur_x           = 0.0f;
    t->target_x        = 0.0f;
    t->drawn_x         = 0;
    t->drawn_fade_opa  = 0;
    t->has_pos         = false;
    if (had && t->obj) {
        lv_obj_invalidate(t->obj);
    }
}

void orb_moss_ticker_set_opa(orb_moss_ticker_t *t, uint8_t opa)
{
    if (!t) return;
    if (t->opa == opa) return;
    t->opa = opa;
    if (t->obj && t->visible_bytes > 0) {
        lv_obj_invalidate(t->obj);
    }
}

void orb_moss_ticker_set_hidden(orb_moss_ticker_t *t, bool hidden)
{
    if (!t || !t->obj) return;
    if (hidden) {
        lv_obj_add_flag(t->obj, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(t->obj, LV_OBJ_FLAG_HIDDEN);
    }
}

void orb_moss_ticker_tick(orb_moss_ticker_t *t, uint32_t dt_ms)
{
    if (!t || !t->has_pos || t->visible_bytes == 0 || dt_ms == 0) {
        return;
    }

    float diff = t->target_x - t->cur_x;
    if (fabsf(diff) <= TICKER_SNAP_EPS_PX) {
        if (t->cur_x == t->target_x) {
            return;
        }
        t->cur_x = t->target_x;
    } else {
        float alpha = 1.0f - expf(-(float)dt_ms / TICKER_EASE_TAU_MS);
        t->cur_x += diff * alpha;
        if (fabsf(t->target_x - t->cur_x) <= TICKER_SNAP_EPS_PX) {
            t->cur_x = t->target_x;
        }
    }

    int32_t next_x     = (int32_t)lroundf(t->cur_x);
    uint8_t next_fade  = compute_left_fade_opa(t->cur_x);
    if (next_x != t->drawn_x || next_fade != t->drawn_fade_opa) {
        t->drawn_x        = next_x;
        t->drawn_fade_opa = next_fade;
        if (t->obj && t->opa > LV_OPA_MIN) {
            lv_obj_invalidate(t->obj);
        }
    }
}

size_t orb_moss_ticker_get_char_count(const orb_moss_ticker_t *t)
{
    return t ? t->full_chars : 0U;
}

size_t orb_moss_ticker_get_visible_chars(const orb_moss_ticker_t *t)
{
    return t ? t->visible_chars : 0U;
}

bool orb_moss_ticker_has_visible_text(const orb_moss_ticker_t *t)
{
    return (t && t->visible_bytes > 0);
}

int32_t orb_moss_ticker_get_drawn_x(const orb_moss_ticker_t *t)
{
    return t ? t->drawn_x : 0;
}

uint8_t orb_moss_ticker_get_fade_opa(const orb_moss_ticker_t *t)
{
    return t ? t->drawn_fade_opa : 0U;
}

uint8_t orb_moss_ticker_get_opa(const orb_moss_ticker_t *t)
{
    return t ? t->opa : 0U;
}

const char *orb_moss_ticker_get_visible_text(const orb_moss_ticker_t *t)
{
    return (t && t->visible_bytes > 0) ? t->visible_text : "";
}
