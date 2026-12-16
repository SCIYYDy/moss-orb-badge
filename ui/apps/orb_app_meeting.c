#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "meeting/orb_meeting.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MT_MAX_SEGS          16
#define MT_SEG_TEXT_CAP      320
#define MT_SEG_ID_CAP        24
#define MT_SPK_CAP           12
#define MT_TITLE_CAP         128
#define MT_BULLET_CAP        160
#define MT_URL_CAP           192
#define MT_TIME_CAP          32

#define MT_CAP_X             71
#define MT_CAP_Y             88
#define MT_CAP_W             324
#define MT_CAP_H             246
#define MT_CAP_ROW_GAP       10

#define MT_STOP_HOLD_MS      1000u
#define MT_RECONNECT_MAX_MS  30000u
#define MT_SPK_ANIM_MS       480u
#define MT_SPK_GLOW_MS       1200u

#define MT_KV_LAST_TITLE     "mtg_last_t"
#define MT_KV_LAST_TIME      "mtg_last_tm"
#define MT_KV_LAST_URL       "mtg_last_url"
#define MT_KV_LAST_B0        "mtg_last_b0"
#define MT_KV_LAST_B1        "mtg_last_b1"
#define MT_KV_LAST_B2        "mtg_last_b2"

typedef struct {
    bool      used;
    char      id[MT_SEG_ID_CAP];
    char      text[MT_SEG_TEXT_CAP];
    char      raw_spk[MT_SPK_CAP];
    char      disp_spk[MT_SPK_CAP];
    bool      is_final;

    lv_obj_t *row;
    lv_obj_t *badge;
    lv_obj_t *badge_lbl;
    lv_obj_t *text_lbl;

    int32_t   row_h;
    float     cur_y;
    int32_t   target_y;
    bool      pos_init;

    /* Smooth speaker color transition */
    uint32_t  from_bg;
    uint32_t  from_bd;
    uint32_t  from_fg;
    uint32_t  to_bg;
    uint32_t  to_bd;
    uint32_t  to_fg;
    uint32_t  cur_bg;
    uint32_t  cur_bd;
    uint32_t  cur_fg;
    uint32_t  spk_anim_elapsed;
    bool      spk_animating;
    uint32_t  spk_glow_remain;
} mt_seg_t;

typedef struct {
    bool   valid;
    char   title[MT_TITLE_CAP];
    char   time_str[MT_TIME_CAP];
    char   bullets[ORB_MEETING_MAX_BULLETS][MT_BULLET_CAP];
    size_t bullet_count;
    char   url[MT_URL_CAP];
} mt_summary_data_t;

typedef struct {
    bool                 active;
    orb_meeting_state_t  state;
    uint32_t             elapsed_ms;
    uint32_t             rec_ms;
    uint32_t             reconnect_ms;
    float                mic_level;
    float                mic_smooth;

    /* Page containers */
    lv_obj_t *root;
    lv_obj_t *page_idle;
    lv_obj_t *page_live;
    lv_obj_t *page_gen;
    lv_obj_t *page_summary;
    lv_obj_t *overlay_qr;

    /* Idle widgets */
    lv_obj_t *idle_glow;
    lv_obj_t *idle_ring;
    lv_obj_t *idle_rec_btn;
    lv_obj_t *idle_prev_card;
    lv_obj_t *idle_prev_time;
    lv_obj_t *idle_prev_title;

    /* Live / Reconnect / Error widgets */
    lv_obj_t *live_rec_wrap;
    lv_obj_t *live_rec_halo;
    lv_obj_t *live_rec_dot;
    lv_obj_t *live_timer_lbl;
    lv_obj_t *live_mic_bars[3];
    lv_obj_t *live_status_pill;
    lv_obj_t *live_status_dot;
    lv_obj_t *live_status_lbl;
    lv_obj_t *live_drop_pill;
    lv_obj_t *live_drop_dot;
    lv_obj_t *live_drop_lbl;
    uint32_t  dropped_frames;
    uint32_t  dropped_ms;
    lv_obj_t *live_cap_box;
    lv_obj_t *live_caret;

    lv_obj_t *stop_wrap;
    lv_obj_t *stop_arc;
    lv_obj_t *stop_btn;
    lv_obj_t *stop_hint;
    bool      stop_holding;
    bool      stop_triggered;
    uint32_t  stop_hold_ms;
    uint32_t  stop_hint_until_ms;

    lv_obj_t *err_wrap;
    lv_obj_t *err_hint_lbl;
    lv_obj_t *err_save_btn;
    lv_obj_t *err_save_lbl;
    char      err_msg[64];

    /* Generating widgets */
    lv_obj_t *gen_arc_pri;
    lv_obj_t *gen_arc_sec;
    lv_obj_t *gen_core;
    lv_obj_t *gen_count_lbl;
    float     gen_angle;

    /* Summary & QR zoom widgets */
    lv_obj_t *sum_title_lbl;
    lv_obj_t *sum_bullet_rows[ORB_MEETING_MAX_BULLETS];
    lv_obj_t *sum_bullet_lbls[ORB_MEETING_MAX_BULLETS];
    lv_obj_t *sum_qr_card;
    lv_obj_t *sum_qr;
    lv_obj_t *zoom_qr;
    bool      qr_zoomed;

    /* Summary right-swipe back-to-idle tracking */
    bool      sum_swiping;
    int32_t   sum_swipe_x0;
    int32_t   sum_swipe_y0;

    /* Live transcript segments */
    mt_seg_t  segs[MT_MAX_SEGS];
    size_t    seg_count;
    int32_t   last_sec_shown;
    int32_t   last_reconn_sec;
    bool      caret_visible;
    uint32_t  caret_blink_ms;
} mt_ctx_t;

typedef struct {
    uint32_t bg;
    uint32_t bd;
    uint32_t fg;
} spk_palette_t;

static const orb_meeting_backend_t *s_backend = NULL;
static mt_summary_data_t            s_last;
static mt_ctx_t                     s_mt;
static lv_draw_buf_t               *s_idle_glow_buf = NULL;

/* ---- Helpers ---- */

static inline float clampf_mt(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static uint32_t lerp_hex_color(uint32_t c0, uint32_t c1, float t)
{
    t = clampf_mt(t, 0.0f, 1.0f);
    uint32_t r0 = (c0 >> 16) & 0xFFu, g0 = (c0 >> 8) & 0xFFu, b0 = c0 & 0xFFu;
    uint32_t r1 = (c1 >> 16) & 0xFFu, g1 = (c1 >> 8) & 0xFFu, b1 = c1 & 0xFFu;
    uint32_t r = (uint32_t)lroundf((float)r0 + ((float)r1 - (float)r0) * t);
    uint32_t g = (uint32_t)lroundf((float)g0 + ((float)g1 - (float)g0) * t);
    uint32_t b = (uint32_t)lroundf((float)b0 + ((float)b1 - (float)b0) * t);
    return (r << 16) | (g << 8) | b;
}

static spk_palette_t get_speaker_palette(const char *spk)
{
    if (!spk || spk[0] == '\0') {
        return (spk_palette_t){ 0x3A3A48, 0x525264, 0x9CA3AF };
    }
    int num = 0;
    for (const char *p = spk; *p; p++) {
        if (*p >= '0' && *p <= '9') {
            num = num * 10 + (*p - '0');
        }
    }
    switch (num) {
        case 1:  return (spk_palette_t){ 0x7C5CFF, 0x9D85FF, 0xDDD6FE }; /* S1: Violet */
        case 2:  return (spk_palette_t){ 0x14B8A6, 0x2DD4BF, 0x99F6E4 }; /* S2: Teal */
        case 3:  return (spk_palette_t){ 0xF59E0B, 0xFBBF24, 0xFDE68A }; /* S3: Amber */
        default: return (spk_palette_t){ 0xEC4899, 0xF472B6, 0xFBCFE8 }; /* S4+: Pink */
    }
}

static void format_speaker_tag(const char *raw, char *out, size_t out_sz)
{
    if (!raw || raw[0] == '\0') {
        snprintf(out, out_sz, "··");
        return;
    }
    int num = 0;
    bool has_digit = false;
    for (const char *p = raw; *p; p++) {
        if (*p >= '0' && *p <= '9') {
            num = num * 10 + (*p - '0');
            has_digit = true;
        }
    }
    if (has_digit && num > 0) {
        snprintf(out, out_sz, "S%d", num);
    } else {
        snprintf(out, out_sz, "%.4s", raw);
    }
}

static void destroy_idle_glow_buf(void)
{
    if (s_mt.idle_glow) {
        lv_image_set_src(s_mt.idle_glow, NULL);
    }
    if (s_idle_glow_buf) {
        lv_draw_buf_destroy(s_idle_glow_buf);
        s_idle_glow_buf = NULL;
    }
}

static __attribute__((noinline)) void ensure_idle_glow_buf(void)
{
    if (s_idle_glow_buf) return;
    const int size = 196;
    const float half = (float)size * 0.5f;
    s_idle_glow_buf = lv_draw_buf_create(size, size, LV_COLOR_FORMAT_ARGB8888, 0);
    if (!s_idle_glow_buf) return;

    /* Precompute 1D radial LUT over r^2 in [0, 1] (256 bins) so we run 256 sqrtf/expf
     * calls instead of 38,416 per enter (~40x faster on ESP32-S3, ~3 ms vs ~131 ms). */
    typedef struct {
        float rf;
        float gf;
        float bf;
        uint8_t a;
    } glow_lut_t;
    glow_lut_t *lut = (glow_lut_t *)lv_malloc(256 * sizeof(glow_lut_t));
    if (!lut) {
        lv_draw_buf_destroy(s_idle_glow_buf);
        s_idle_glow_buf = NULL;
        return;
    }
    for (int i = 0; i < 256; i++) {
        float r2 = ((float)i + 0.5f) / 256.0f;
        float r  = sqrtf(r2);
        if (r >= 1.0f) {
            lut[i] = (glow_lut_t){0.0f, 0.0f, 0.0f, 0};
        } else {
            float mix = clampf_mt(r * 1.15f, 0.0f, 1.0f);
            lut[i].rf = 1.00f * (1.0f - mix) + 0.486f * mix;
            lut[i].gf = 0.302f * (1.0f - mix) + 0.361f * mix;
            lut[i].bf = 0.369f * (1.0f - mix) + 1.00f * mix;
            float a   = 0.54f * expf(-2.9f * r2) * (1.0f - r);
            lut[i].a  = (uint8_t)lroundf(clampf_mt(a, 0.0f, 1.0f) * 255.0f);
        }
    }

    static const float bayer4[4][4] = {
        { 0.0f / 16.0f,  8.0f / 16.0f,  2.0f / 16.0f, 10.0f / 16.0f},
        {12.0f / 16.0f,  4.0f / 16.0f, 14.0f / 16.0f,  6.0f / 16.0f},
        { 3.0f / 16.0f, 11.0f / 16.0f,  1.0f / 16.0f,  9.0f / 16.0f},
        {15.0f / 16.0f,  7.0f / 16.0f, 13.0f / 16.0f,  5.0f / 16.0f},
    };

    const float inv_half2 = 1.0f / (half * half);
    for (int y = 0; y < size; y++) {
        float dy = ((float)y + 0.5f) - half;
        float dy2 = dy * dy;
        lv_color32_t *row = (lv_color32_t *)(s_idle_glow_buf->data +
                                             (uint32_t)y * s_idle_glow_buf->header.stride);
        for (int x = 0; x < size; x++) {
            float dx = ((float)x + 0.5f) - half;
            float r2 = (dx * dx + dy2) * inv_half2;
            if (r2 >= 1.0f) {
                row[x] = (lv_color32_t){0, 0, 0, 0};
                continue;
            }
            int idx = (int)(r2 * 256.0f);
            if (idx < 0) idx = 0;
            if (idx > 255) idx = 255;
            const glow_lut_t *g = &lut[idx];
            float d = (bayer4[y & 3][x & 3] - 0.5f) * (1.0f / 36.0f);
            row[x].red   = (uint8_t)lroundf(clampf_mt(g->rf + d, 0.0f, 1.0f) * 255.0f);
            row[x].green = (uint8_t)lroundf(clampf_mt(g->gf + d * 0.5f, 0.0f, 1.0f) * 255.0f);
            row[x].blue  = (uint8_t)lroundf(clampf_mt(g->bf + d, 0.0f, 1.0f) * 255.0f);
            row[x].alpha = g->a;
        }
    }
    lv_free(lut);
}

static void load_last_meeting_from_kv(void)
{
    memset(&s_last, 0, sizeof(s_last));

    if (orb_platform_kv_get_str(MT_KV_LAST_TITLE, s_last.title, sizeof(s_last.title)) &&
        s_last.title[0] != '\0') {
        s_last.valid = true;
        if (!orb_platform_kv_get_str(MT_KV_LAST_TIME, s_last.time_str, sizeof(s_last.time_str))) {
            snprintf(s_last.time_str, sizeof(s_last.time_str), "刚刚");
        }
        orb_platform_kv_get_str(MT_KV_LAST_URL, s_last.url, sizeof(s_last.url));
        const char *bkeys[ORB_MEETING_MAX_BULLETS] = { MT_KV_LAST_B0, MT_KV_LAST_B1, MT_KV_LAST_B2 };
        for (size_t i = 0; i < ORB_MEETING_MAX_BULLETS; i++) {
            if (orb_platform_kv_get_str(bkeys[i], s_last.bullets[i], sizeof(s_last.bullets[i])) &&
                s_last.bullets[i][0] != '\0') {
                s_last.bullet_count++;
            }
        }
    }
}

static void save_last_meeting_to_kv(void)
{
    if (!s_last.valid) return;
    orb_platform_kv_set_str(MT_KV_LAST_TITLE, s_last.title);
    orb_platform_kv_set_str(MT_KV_LAST_TIME, s_last.time_str);
    orb_platform_kv_set_str(MT_KV_LAST_URL, s_last.url);
    const char *bkeys[ORB_MEETING_MAX_BULLETS] = { MT_KV_LAST_B0, MT_KV_LAST_B1, MT_KV_LAST_B2 };
    for (size_t i = 0; i < ORB_MEETING_MAX_BULLETS; i++) {
        orb_platform_kv_set_str(bkeys[i], i < s_last.bullet_count ? s_last.bullets[i] : "");
    }
}

static void format_wall_time_short(char *buf, size_t sz)
{
    orb_wall_time_t wt;
    if (orb_platform_wall_time(&wt) && wt.valid) {
        snprintf(buf, sz, "今天 %02d:%02d", wt.hour, wt.minute);
    } else {
        snprintf(buf, sz, "刚刚");
    }
}

/* ---- Caption Management ---- */

static void clear_live_segments(void)
{
    for (size_t i = 0; i < MT_MAX_SEGS; i++) {
        if (s_mt.segs[i].row) {
            lv_obj_delete(s_mt.segs[i].row);
        }
        memset(&s_mt.segs[i], 0, sizeof(mt_seg_t));
    }
    s_mt.seg_count = 0;
    if (s_mt.live_caret) {
        lv_obj_add_flag(s_mt.live_caret, LV_OBJ_FLAG_HIDDEN);
    }
}

static void apply_badge_colors(mt_seg_t *seg)
{
    if (!seg || !seg->badge || !seg->badge_lbl) return;
    lv_obj_set_style_bg_color(seg->badge, orb_color_hex(seg->cur_bg), 0);
    lv_obj_set_style_border_color(seg->badge, orb_color_hex(seg->cur_bd), 0);
    lv_obj_set_style_text_color(seg->badge_lbl, orb_color_hex(seg->cur_fg), 0);
    bool glow = (seg->spk_glow_remain > 0);
    lv_obj_set_style_border_width(seg->badge, glow ? 2 : 1, 0);
    lv_obj_set_style_border_opa(seg->badge, glow ? LV_OPA_COVER : 0x88, 0);
}

static void set_segment_speaker(mt_seg_t *seg, const char *speaker, bool allow_anim)
{
    const char *spk = (speaker && speaker[0] != '\0') ? speaker : "";
    bool was_known = (seg->raw_spk[0] != '\0');
    bool changed = (strcmp(seg->raw_spk, spk) != 0);

    snprintf(seg->raw_spk, sizeof(seg->raw_spk), "%s", spk);
    format_speaker_tag(spk, seg->disp_spk, sizeof(seg->disp_spk));
    lv_label_set_text(seg->badge_lbl, seg->disp_spk);

    spk_palette_t pal = get_speaker_palette(spk);
    if (changed && was_known && spk[0] != '\0' && allow_anim) {
        seg->from_bg = seg->cur_bg;
        seg->from_bd = seg->cur_bd;
        seg->from_fg = seg->cur_fg;
        seg->to_bg = pal.bg;
        seg->to_bd = pal.bd;
        seg->to_fg = pal.fg;
        seg->spk_anim_elapsed = 0;
        seg->spk_animating = true;
        seg->spk_glow_remain = MT_SPK_GLOW_MS;
        orb_feedback(ORB_FB_TICK, seg->badge);
    } else if (!seg->spk_animating || !was_known) {
        seg->from_bg = seg->to_bg = seg->cur_bg = pal.bg;
        seg->from_bd = seg->to_bd = seg->cur_bd = pal.bd;
        seg->from_fg = seg->to_fg = seg->cur_fg = pal.fg;
        seg->spk_animating = false;
    }
    apply_badge_colors(seg);
}

static mt_seg_t *find_seg_by_id(const char *segment_id)
{
    for (size_t i = 0; i < s_mt.seg_count; i++) {
        if (s_mt.segs[i].used && strcmp(s_mt.segs[i].id, segment_id) == 0) {
            return &s_mt.segs[i];
        }
    }
    return NULL;
}

static mt_seg_t *alloc_or_recycle_seg(const char *segment_id)
{
    mt_seg_t *existing = find_seg_by_id(segment_id);
    if (existing) return existing;

    if (s_mt.seg_count >= MT_MAX_SEGS) {
        if (s_mt.segs[0].row) {
            lv_obj_delete(s_mt.segs[0].row);
        }
        memmove(&s_mt.segs[0], &s_mt.segs[1], (MT_MAX_SEGS - 1) * sizeof(mt_seg_t));
        s_mt.seg_count = MT_MAX_SEGS - 1;
        memset(&s_mt.segs[s_mt.seg_count], 0, sizeof(mt_seg_t));
    }

    mt_seg_t *seg = &s_mt.segs[s_mt.seg_count++];
    memset(seg, 0, sizeof(*seg));
    seg->used = true;
    snprintf(seg->id, sizeof(seg->id), "%s", segment_id);

    seg->row = lv_obj_create(s_mt.live_cap_box);
    orb_theme_style_clean(seg->row);
    lv_obj_set_size(seg->row, MT_CAP_W, LV_SIZE_CONTENT);
    lv_obj_set_pos(seg->row, 0, MT_CAP_H);
    lv_obj_remove_flag(seg->row, LV_OBJ_FLAG_CLICKABLE);

    seg->badge = lv_obj_create(seg->row);
    orb_theme_style_clean(seg->badge);
    lv_obj_set_size(seg->badge, 40, 25);
    lv_obj_set_pos(seg->badge, 0, 1);
    lv_obj_set_style_radius(seg->badge, 9, 0);
    lv_obj_set_style_bg_opa(seg->badge, 0x58, 0);
    lv_obj_set_style_border_width(seg->badge, 1, 0);
    lv_obj_set_style_border_opa(seg->badge, 0x88, 0);
    lv_obj_remove_flag(seg->badge, LV_OBJ_FLAG_CLICKABLE);

    seg->badge_lbl = lv_label_create(seg->badge);
    lv_obj_set_style_text_font(seg->badge_lbl, ORB_FONT_BODY, 0);
    lv_obj_center(seg->badge_lbl);

    seg->text_lbl = lv_label_create(seg->row);
    lv_obj_set_pos(seg->text_lbl, 50, 0);
    lv_obj_set_width(seg->text_lbl, MT_CAP_W - 50);
    lv_label_set_long_mode(seg->text_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_font(seg->text_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(seg->text_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_line_space(seg->text_lbl, 3, 0);

    spk_palette_t pal = get_speaker_palette("");
    seg->from_bg = seg->to_bg = seg->cur_bg = pal.bg;
    seg->from_bd = seg->to_bd = seg->cur_bd = pal.bd;
    seg->from_fg = seg->to_fg = seg->cur_fg = pal.fg;
    format_speaker_tag("", seg->disp_spk, sizeof(seg->disp_spk));
    lv_label_set_text(seg->badge_lbl, seg->disp_spk);
    apply_badge_colors(seg);

    return seg;
}

static void update_row_opacity_and_pos(mt_seg_t *seg, bool is_latest)
{
    int32_t y = (int32_t)lroundf(seg->cur_y);
    lv_obj_set_y(seg->row, y);

    if (y + seg->row_h <= 2 || y >= MT_CAP_H) {
        lv_obj_add_flag(seg->row, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_remove_flag(seg->row, LV_OBJ_FLAG_HIDDEN);

    int32_t cy = y + seg->row_h / 2;
    lv_opa_t opa;
    if (cy < 110) {
        int32_t mapped = 36 + (cy * 176) / 110;
        if (mapped < 28) mapped = 28;
        if (mapped > 212) mapped = 212;
        opa = (lv_opa_t)mapped;
    } else if (is_latest) {
        opa = LV_OPA_COVER;
    } else {
        opa = 216;
    }
    lv_obj_set_style_opa(seg->row, opa, 0);
}

static void update_live_caret(void)
{
    if (!s_mt.live_caret || s_mt.seg_count == 0 ||
        s_mt.state != ORB_MEETING_STATE_RECORDING) {
        if (s_mt.live_caret) lv_obj_add_flag(s_mt.live_caret, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    mt_seg_t *latest = &s_mt.segs[s_mt.seg_count - 1];
    if (latest->is_final || !latest->row || lv_obj_has_flag(latest->row, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_add_flag(s_mt.live_caret, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    uint32_t char_cnt = lv_strlen(lv_label_get_text(latest->text_lbl));
    if (char_cnt == 0) {
        lv_obj_add_flag(s_mt.live_caret, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    /* Find UTF-8 character count for letter_pos */
    const char *txt = lv_label_get_text(latest->text_lbl);
    uint32_t ulen = 0;
    for (const char *p = txt; *p; p++) {
        if (((uint8_t)*p & 0xC0u) != 0x80u) ulen++;
    }
    lv_point_t pt = {0, 0};
    if (ulen > 0) {
        lv_label_get_letter_pos(latest->text_lbl, ulen, &pt);
    }
    int32_t cx = 50 + pt.x + 3;
    int32_t cy = (int32_t)lroundf(latest->cur_y) + pt.y + 3;
    if (cx > MT_CAP_W - 4) cx = MT_CAP_W - 4;
    lv_obj_set_pos(s_mt.live_caret, cx, cy);
    lv_obj_move_foreground(s_mt.live_caret);
    lv_obj_remove_flag(s_mt.live_caret, LV_OBJ_FLAG_HIDDEN);
}

static void relayout_captions(bool snap_new)
{
    if (!s_mt.active || !s_mt.live_cap_box || s_mt.seg_count == 0) return;

    lv_obj_update_layout(s_mt.live_cap_box);

    int32_t cursor_y = MT_CAP_H - 4;
    for (size_t idx = s_mt.seg_count; idx > 0; idx--) {
        mt_seg_t *seg = &s_mt.segs[idx - 1];
        int32_t h = lv_obj_get_height(seg->row);
        if (h < 28) h = 28;
        seg->row_h = h;
        seg->target_y = cursor_y - h;
        if (!seg->pos_init) {
            seg->pos_init = true;
            seg->cur_y = snap_new ? (float)seg->target_y : (float)(seg->target_y + 22);
        }
        cursor_y = seg->target_y - MT_CAP_ROW_GAP;
    }

    for (size_t i = 0; i < s_mt.seg_count; i++) {
        update_row_opacity_and_pos(&s_mt.segs[i], i + 1 == s_mt.seg_count);
    }
    update_live_caret();
}

/* ---- State & Page Switching ---- */

static void refresh_idle_prev_card(void)
{
    if (!s_mt.active || !s_mt.idle_prev_card) return;
    if (s_last.valid) {
        lv_obj_remove_flag(s_mt.idle_prev_card, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_mt.idle_prev_time, s_last.time_str);
        lv_label_set_text(s_mt.idle_prev_title, s_last.title);
    } else {
        lv_obj_add_flag(s_mt.idle_prev_card, LV_OBJ_FLAG_HIDDEN);
    }
}

static void refresh_summary_views(void)
{
    if (!s_mt.active) return;
    const char *title = s_last.valid ? s_last.title : "会议纪要";
    lv_label_set_text(s_mt.sum_title_lbl, title);

    for (size_t i = 0; i < ORB_MEETING_MAX_BULLETS; i++) {
        if (i < s_last.bullet_count && s_last.bullets[i][0] != '\0') {
            lv_obj_remove_flag(s_mt.sum_bullet_rows[i], LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_mt.sum_bullet_lbls[i], s_last.bullets[i]);
        } else {
            lv_obj_add_flag(s_mt.sum_bullet_rows[i], LV_OBJ_FLAG_HIDDEN);
        }
    }

    const char *url = (s_last.url[0] != '\0') ? s_last.url : "http://192.168.4.1/";
    if (s_mt.sum_qr) lv_qrcode_set_data(s_mt.sum_qr, url);
    if (s_mt.zoom_qr) lv_qrcode_set_data(s_mt.zoom_qr, url);
}

static void show_qr_zoom(bool zoomed)
{
    if (!s_mt.active || !s_mt.overlay_qr) return;
    s_mt.qr_zoomed = zoomed;
    if (zoomed) {
        lv_obj_remove_flag(s_mt.overlay_qr, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_mt.overlay_qr, LV_OBJ_FLAG_HIDDEN);
    }
}

static void update_drop_pill_visibility(void)
{
    if (!s_mt.active || !s_mt.live_drop_pill) return;
    bool hint_busy = s_mt.stop_holding ||
                     (s_mt.stop_hint_until_ms > 0 && s_mt.elapsed_ms < s_mt.stop_hint_until_ms);
    bool show = (s_mt.state == ORB_MEETING_STATE_RECORDING) &&
                (s_mt.dropped_frames > 0 || s_mt.dropped_ms > 0) &&
                !hint_busy;
    if (show) {
        lv_obj_remove_flag(s_mt.live_drop_pill, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_mt.live_drop_pill, LV_OBJ_FLAG_HIDDEN);
    }
}

static void apply_ui_state(orb_meeting_state_t next)
{
    if (!s_mt.active) return;
    orb_meeting_state_t prev = s_mt.state;
    s_mt.state = next;
    orb_app_set_back_gesture_enabled(next != ORB_MEETING_STATE_SUMMARY);
    bool keep_awake = (next == ORB_MEETING_STATE_RECORDING ||
                       next == ORB_MEETING_STATE_RECONNECTING ||
                       next == ORB_MEETING_STATE_GENERATING);
    orb_power_hold(ORB_POWER_HOLD_MEETING, keep_awake);

    lv_obj_add_flag(s_mt.page_idle, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_mt.page_live, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_mt.page_gen, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_mt.page_summary, LV_OBJ_FLAG_HIDDEN);
    show_qr_zoom(false);

    switch (next) {
        case ORB_MEETING_STATE_IDLE:
            refresh_idle_prev_card();
            lv_obj_remove_flag(s_mt.page_idle, LV_OBJ_FLAG_HIDDEN);
            break;

        case ORB_MEETING_STATE_RECORDING:
            if (prev == ORB_MEETING_STATE_IDLE || prev == ORB_MEETING_STATE_SUMMARY) {
                clear_live_segments();
                s_mt.rec_ms = 0;
                s_mt.last_sec_shown = -1;
                s_mt.dropped_frames = 0;
                s_mt.dropped_ms = 0;
            }
            s_mt.reconnect_ms = 0;
            s_mt.stop_holding = false;
            s_mt.stop_triggered = false;
            s_mt.stop_hold_ms = 0;
            lv_arc_set_value(s_mt.stop_arc, 0);
            lv_obj_add_flag(s_mt.stop_hint, LV_OBJ_FLAG_HIDDEN);

            lv_obj_remove_flag(s_mt.page_live, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_mt.live_rec_wrap, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_mt.live_status_pill, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_mt.stop_wrap, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_mt.err_wrap, LV_OBJ_FLAG_HIDDEN);
            update_drop_pill_visibility();
            update_live_caret();
            break;

        case ORB_MEETING_STATE_RECONNECTING:
            s_mt.reconnect_ms = 0;
            s_mt.last_reconn_sec = -1;
            lv_obj_remove_flag(s_mt.page_live, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_mt.live_rec_wrap, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_mt.live_status_pill, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(s_mt.live_status_pill, orb_color_hex(0x26180B), 0);
            lv_obj_set_style_border_color(s_mt.live_status_pill, orb_color_hex(0xF59E0B), 0);
            lv_obj_set_style_bg_color(s_mt.live_status_dot, orb_color_hex(0xF59E0B), 0);
            lv_obj_set_style_text_color(s_mt.live_status_lbl, orb_color_hex(0xFDE68A), 0);
            lv_label_set_text(s_mt.live_status_lbl, "重连中 00:00");

            lv_obj_remove_flag(s_mt.stop_wrap, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_mt.stop_hint, "已保留识别文字");
            lv_obj_set_style_text_color(s_mt.stop_hint, orb_color_hex(0xFCD34D), 0);
            lv_obj_remove_flag(s_mt.stop_hint, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_mt.err_wrap, LV_OBJ_FLAG_HIDDEN);
            update_drop_pill_visibility();
            update_live_caret();
            break;

        case ORB_MEETING_STATE_ERROR:
            lv_obj_remove_flag(s_mt.page_live, LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(s_mt.live_rec_wrap, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_mt.live_status_pill, LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_style_bg_color(s_mt.live_status_pill, orb_color_hex(0x2A1016), 0);
            lv_obj_set_style_border_color(s_mt.live_status_pill, orb_color_hex(0xFF4D5E), 0);
            lv_obj_set_style_bg_color(s_mt.live_status_dot, orb_color_hex(0xFF4D5E), 0);
            lv_obj_set_style_text_color(s_mt.live_status_lbl, orb_color_hex(0xFF9AA4), 0);
            lv_label_set_text(s_mt.live_status_lbl,
                              s_mt.err_msg[0] != '\0' ? s_mt.err_msg : "网络未恢复");

            lv_obj_add_flag(s_mt.stop_wrap, LV_OBJ_FLAG_HIDDEN);
            lv_obj_remove_flag(s_mt.err_wrap, LV_OBJ_FLAG_HIDDEN);
            if (s_mt.seg_count > 0) {
                char hbuf[48];
                snprintf(hbuf, sizeof(hbuf), "已保留 %u 段识别文字", (unsigned)s_mt.seg_count);
                lv_label_set_text(s_mt.err_hint_lbl, hbuf);
                if (s_mt.err_save_lbl) lv_label_set_text(s_mt.err_save_lbl, "保存已有内容");
            } else {
                const char *hint = "请检查网络后重试";
                if (strstr(s_mt.err_msg, "Key") != NULL) {
                    hint = "请先在设置中配置 Key";
                } else if (strstr(s_mt.err_msg, "Wi-Fi") != NULL) {
                    hint = "请先连接 Wi-Fi 后重试";
                }
                lv_label_set_text(s_mt.err_hint_lbl, hint);
                if (s_mt.err_save_lbl) lv_label_set_text(s_mt.err_save_lbl, "返回");
            }
            update_drop_pill_visibility();
            update_live_caret();
            break;

        case ORB_MEETING_STATE_GENERATING:
            s_mt.gen_angle = 0.0f;
            {
                char cbuf[48];
                snprintf(cbuf, sizeof(cbuf), "已收录 %u 段对话", (unsigned)s_mt.seg_count);
                lv_label_set_text(s_mt.gen_count_lbl, cbuf);
            }
            lv_obj_remove_flag(s_mt.page_gen, LV_OBJ_FLAG_HIDDEN);
            break;

        case ORB_MEETING_STATE_SUMMARY:
            refresh_summary_views();
            lv_obj_remove_flag(s_mt.page_summary, LV_OBJ_FLAG_HIDDEN);
            break;
    }
}

/* ---- Event Handlers ---- */

static void on_rec_btn_clicked(lv_event_t *e)
{
    (void)e;
    if (!s_mt.active || s_mt.state != ORB_MEETING_STATE_IDLE) return;
    /* Guard against accidental touch pass-through during the 240 ms enter fade-in */
    if (s_mt.root && lv_obj_get_style_opa(s_mt.root, 0) < 200) return;
    s_mt.err_msg[0] = '\0';
    orb_feedback(ORB_FB_TICK, s_mt.idle_rec_btn);
    const orb_meeting_backend_t *be = orb_meeting_get_backend();
    if (be && be->start) {
        be->start(be->ctx);
    }
}

static void on_prev_card_clicked(lv_event_t *e)
{
    (void)e;
    if (!s_mt.active || s_mt.state != ORB_MEETING_STATE_IDLE || !s_last.valid) return;
    if (s_mt.root && lv_obj_get_style_opa(s_mt.root, 0) < 200) return;
    orb_feedback(ORB_FB_TICK, s_mt.idle_prev_card);
    apply_ui_state(ORB_MEETING_STATE_SUMMARY);
}

static void on_stop_touch_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (!s_mt.active ||
        (s_mt.state != ORB_MEETING_STATE_RECORDING &&
         s_mt.state != ORB_MEETING_STATE_RECONNECTING)) {
        return;
    }

    if (code == LV_EVENT_PRESSED) {
        s_mt.stop_holding = true;
        s_mt.stop_triggered = false;
        s_mt.stop_hold_ms = 0;
        lv_label_set_text(s_mt.stop_hint, "长按停止");
        lv_obj_set_style_text_color(s_mt.stop_hint, orb_color_hex(0xFF8A95), 0);
        lv_obj_remove_flag(s_mt.stop_hint, LV_OBJ_FLAG_HIDDEN);
        update_drop_pill_visibility();
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (s_mt.stop_holding && !s_mt.stop_triggered) {
            s_mt.stop_holding = false;
            s_mt.stop_hold_ms = 0;
            lv_arc_set_value(s_mt.stop_arc, 0);
            lv_label_set_text(s_mt.stop_hint, "长按 1 秒停止");
            lv_obj_set_style_text_color(s_mt.stop_hint, orb_color_hex(0xB8B8C4), 0);
            lv_obj_remove_flag(s_mt.stop_hint, LV_OBJ_FLAG_HIDDEN);
            s_mt.stop_hint_until_ms = s_mt.elapsed_ms + 1500u;
            update_drop_pill_visibility();
        }
    }
}

static void on_save_partial_clicked(lv_event_t *e)
{
    (void)e;
    if (!s_mt.active || s_mt.state != ORB_MEETING_STATE_ERROR) return;

    if (s_mt.seg_count > 0) {
        memset(&s_last, 0, sizeof(s_last));
        s_last.valid = true;
        snprintf(s_last.title, sizeof(s_last.title), "未完成会议录音（已保存）");
        format_wall_time_short(s_last.time_str, sizeof(s_last.time_str));
        for (size_t i = 0; i < ORB_MEETING_MAX_BULLETS && i < s_mt.seg_count; i++) {
            size_t idx = s_mt.seg_count > ORB_MEETING_MAX_BULLETS
                             ? (s_mt.seg_count - ORB_MEETING_MAX_BULLETS + i)
                             : i;
            snprintf(s_last.bullets[s_last.bullet_count], sizeof(s_last.bullets[0]),
                     "%s", s_mt.segs[idx].text);
            s_last.bullet_count++;
        }
        snprintf(s_last.url, sizeof(s_last.url), "http://192.168.4.1/meetings/draft");
        save_last_meeting_to_kv();
        orb_feedback(ORB_FB_SUCCESS, s_mt.err_save_btn);
    } else {
        orb_feedback(ORB_FB_TICK, s_mt.err_save_btn);
    }

    const orb_meeting_backend_t *be = orb_meeting_get_backend();
    if (be && be->abort) {
        be->abort(be->ctx);
    } else if (be == &orb_meeting_fake_backend) {
        orb_meeting_fake_reset();
    }
    s_mt.err_msg[0] = '\0';
    apply_ui_state(ORB_MEETING_STATE_IDLE);
}

static void on_qr_card_clicked(lv_event_t *e)
{
    (void)e;
    if (!s_mt.active || s_mt.state != ORB_MEETING_STATE_SUMMARY || s_mt.qr_zoomed) return;
    orb_feedback(ORB_FB_TICK, s_mt.sum_qr_card);
    show_qr_zoom(true);
}

static void on_zoom_overlay_clicked(lv_event_t *e)
{
    (void)e;
    if (!s_mt.active || !s_mt.qr_zoomed) return;
    orb_feedback(ORB_FB_TICK, s_mt.sum_qr_card);
    show_qr_zoom(false);
}

static void on_summary_pointer_event(lv_event_t *e)
{
    if (!s_mt.active || s_mt.state != ORB_MEETING_STATE_SUMMARY || s_mt.qr_zoomed) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);
    lv_event_code_t code = lv_event_get_code(e);

    if (code == LV_EVENT_PRESSED) {
        s_mt.sum_swiping = true;
        s_mt.sum_swipe_x0 = pt.x;
        s_mt.sum_swipe_y0 = pt.y;
    } else if (code == LV_EVENT_RELEASED && s_mt.sum_swiping) {
        s_mt.sum_swiping = false;
        int32_t dx = pt.x - s_mt.sum_swipe_x0;
        int32_t dy = pt.y - s_mt.sum_swipe_y0;
        if (dx >= 28 && dx * 10 >= abs(dy) * 14) {
            orb_feedback(ORB_FB_TICK, NULL);
            apply_ui_state(ORB_MEETING_STATE_IDLE);
        }
    } else if (code == LV_EVENT_PRESS_LOST) {
        s_mt.sum_swiping = false;
    }
}

/* ---- Page Builders ---- */

static void build_idle_page(lv_obj_t *parent)
{
    s_mt.page_idle = lv_obj_create(parent);
    orb_theme_style_clean(s_mt.page_idle);
    lv_obj_set_size(s_mt.page_idle, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_remove_flag(s_mt.page_idle, LV_OBJ_FLAG_CLICKABLE);

    ensure_idle_glow_buf();
    if (s_idle_glow_buf) {
        s_mt.idle_glow = lv_image_create(s_mt.page_idle);
        lv_image_set_src(s_mt.idle_glow, s_idle_glow_buf);
        lv_obj_set_pos(s_mt.idle_glow, ORB_SCREEN_CX - 98, 178 - 98);
        lv_obj_remove_flag(s_mt.idle_glow, LV_OBJ_FLAG_CLICKABLE);
    }

    lv_obj_t *hdr = lv_label_create(s_mt.page_idle);
    lv_obj_set_width(hdr, 200);
    lv_obj_set_pos(hdr, (ORB_SCREEN_W - 200) / 2, 42);
    lv_obj_set_style_text_align(hdr, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(hdr, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(hdr, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);
    lv_label_set_text(hdr, "会议纪要");

    /* Outer breathing halo ring */
    s_mt.idle_ring = lv_obj_create(s_mt.page_idle);
    orb_theme_style_clean(s_mt.idle_ring);
    lv_obj_set_size(s_mt.idle_ring, 148, 148);
    lv_obj_set_pos(s_mt.idle_ring, ORB_SCREEN_CX - 74, 178 - 74);
    lv_obj_set_style_radius(s_mt.idle_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(s_mt.idle_ring, 2, 0);
    lv_obj_set_style_border_color(s_mt.idle_ring, orb_color_hex(ORB_ACCENT_MEETING_1), 0);
    lv_obj_set_style_border_opa(s_mt.idle_ring, 0x60, 0);
    lv_obj_remove_flag(s_mt.idle_ring, LV_OBJ_FLAG_CLICKABLE);

    /* Large circular record button */
    s_mt.idle_rec_btn = lv_obj_create(s_mt.page_idle);
    orb_theme_style_clean(s_mt.idle_rec_btn);
    lv_obj_set_size(s_mt.idle_rec_btn, 122, 122);
    lv_obj_set_pos(s_mt.idle_rec_btn, ORB_SCREEN_CX - 61, 178 - 61);
    lv_obj_set_style_radius(s_mt.idle_rec_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mt.idle_rec_btn, orb_color_hex(0xE12D43), 0);
    lv_obj_set_style_bg_opa(s_mt.idle_rec_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_mt.idle_rec_btn, orb_color_hex(0xB82038), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(s_mt.idle_rec_btn, 2, 0);
    lv_obj_set_style_border_color(s_mt.idle_rec_btn, orb_color_hex(0xFF8A95), 0);
    lv_obj_set_style_border_opa(s_mt.idle_rec_btn, 0x70, 0);
    lv_obj_add_flag(s_mt.idle_rec_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_mt.idle_rec_btn, on_rec_btn_clicked, LV_EVENT_CLICKED, NULL);

    /* Vector microphone glyph inside record button */
    lv_obj_t *mic_cap = lv_obj_create(s_mt.idle_rec_btn);
    orb_theme_style_clean(mic_cap);
    lv_obj_set_size(mic_cap, 18, 28);
    lv_obj_set_pos(mic_cap, 52, 33);
    lv_obj_set_style_radius(mic_cap, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(mic_cap, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(mic_cap, LV_OPA_COVER, 0);
    lv_obj_remove_flag(mic_cap, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *mic_arc = lv_arc_create(s_mt.idle_rec_btn);
    lv_obj_remove_style_all(mic_arc);
    lv_obj_set_size(mic_arc, 34, 34);
    lv_obj_set_pos(mic_arc, 44, 35);
    lv_arc_set_bg_angles(mic_arc, 0, 180);
    lv_arc_set_angles(mic_arc, 0, 180);
    lv_obj_set_style_arc_opa(mic_arc, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_color(mic_arc, orb_color_hex(0xFFFFFF), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(mic_arc, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(mic_arc, 3, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(mic_arc, true, LV_PART_INDICATOR);
    lv_obj_remove_flag(mic_arc, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *mic_stem = lv_obj_create(s_mt.idle_rec_btn);
    orb_theme_style_clean(mic_stem);
    lv_obj_set_size(mic_stem, 3, 9);
    lv_obj_set_pos(mic_stem, 60, 69);
    lv_obj_set_style_bg_color(mic_stem, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(mic_stem, LV_OPA_COVER, 0);
    lv_obj_remove_flag(mic_stem, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *mic_base = lv_obj_create(s_mt.idle_rec_btn);
    orb_theme_style_clean(mic_base);
    lv_obj_set_size(mic_base, 18, 3);
    lv_obj_set_pos(mic_base, 52, 78);
    lv_obj_set_style_radius(mic_base, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(mic_base, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(mic_base, LV_OPA_COVER, 0);
    lv_obj_remove_flag(mic_base, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *hint = lv_label_create(s_mt.page_idle);
    lv_obj_set_width(hint, 220);
    lv_obj_set_pos(hint, (ORB_SCREEN_W - 220) / 2, 256);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(hint, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(hint, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);
    lv_label_set_text(hint, "轻点开始录音");

    /* Previous meeting card (shown only if a previous meeting exists) */
    s_mt.idle_prev_card = lv_obj_create(s_mt.page_idle);
    orb_theme_style_clean(s_mt.idle_prev_card);
    lv_obj_set_size(s_mt.idle_prev_card, 298, 76);
    lv_obj_set_pos(s_mt.idle_prev_card, (ORB_SCREEN_W - 298) / 2, 296);
    lv_obj_set_style_radius(s_mt.idle_prev_card, 18, 0);
    lv_obj_set_style_bg_color(s_mt.idle_prev_card, orb_color_hex(ORB_COLOR_SURFACE_HEX), 0);
    lv_obj_set_style_bg_opa(s_mt.idle_prev_card, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_mt.idle_prev_card, orb_color_hex(ORB_COLOR_SURFACE2_HEX), LV_STATE_PRESSED);
    lv_obj_set_style_border_width(s_mt.idle_prev_card, 1, 0);
    lv_obj_set_style_border_color(s_mt.idle_prev_card, orb_color_hex(ORB_COLOR_DIVIDER_HEX), 0);
    lv_obj_add_flag(s_mt.idle_prev_card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_mt.idle_prev_card, on_prev_card_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *pdot = lv_obj_create(s_mt.idle_prev_card);
    orb_theme_style_clean(pdot);
    lv_obj_set_size(pdot, 8, 8);
    lv_obj_set_pos(pdot, 16, 18);
    lv_obj_set_style_radius(pdot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pdot, orb_color_hex(ORB_ACCENT_MEETING_2), 0);
    lv_obj_set_style_bg_opa(pdot, LV_OPA_COVER, 0);
    lv_obj_remove_flag(pdot, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *ptag = lv_label_create(s_mt.idle_prev_card);
    lv_obj_set_pos(ptag, 30, 11);
    lv_obj_set_style_text_font(ptag, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(ptag, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    lv_label_set_text(ptag, "上次纪要");

    s_mt.idle_prev_time = lv_label_create(s_mt.idle_prev_card);
    lv_obj_set_width(s_mt.idle_prev_time, 134);
    lv_obj_set_pos(s_mt.idle_prev_time, 148, 11);
    lv_obj_set_style_text_align(s_mt.idle_prev_time, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(s_mt.idle_prev_time, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_mt.idle_prev_time, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);

    s_mt.idle_prev_title = lv_label_create(s_mt.idle_prev_card);
    lv_obj_set_size(s_mt.idle_prev_title, 266, 26);
    lv_obj_set_pos(s_mt.idle_prev_title, 16, 40);
    lv_label_set_long_mode(s_mt.idle_prev_title, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(s_mt.idle_prev_title, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_mt.idle_prev_title, orb_color_hex(0xFFFFFF), 0);
}

static void build_live_page(lv_obj_t *parent)
{
    s_mt.page_live = lv_obj_create(parent);
    orb_theme_style_clean(s_mt.page_live);
    lv_obj_set_size(s_mt.page_live, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_remove_flag(s_mt.page_live, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_mt.page_live, LV_OBJ_FLAG_HIDDEN);

    /* Top recording dot + timer + mini mic bars */
    s_mt.live_rec_wrap = lv_obj_create(s_mt.page_live);
    orb_theme_style_clean(s_mt.live_rec_wrap);
    lv_obj_set_size(s_mt.live_rec_wrap, 200, 42);
    lv_obj_set_pos(s_mt.live_rec_wrap, (ORB_SCREEN_W - 200) / 2, 38);
    lv_obj_remove_flag(s_mt.live_rec_wrap, LV_OBJ_FLAG_CLICKABLE);

    s_mt.live_rec_halo = lv_obj_create(s_mt.live_rec_wrap);
    orb_theme_style_clean(s_mt.live_rec_halo);
    lv_obj_set_size(s_mt.live_rec_halo, 24, 24);
    lv_obj_set_pos(s_mt.live_rec_halo, 28, 9);
    lv_obj_set_style_radius(s_mt.live_rec_halo, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mt.live_rec_halo, orb_color_hex(ORB_ACCENT_MEETING_1), 0);
    lv_obj_set_style_bg_opa(s_mt.live_rec_halo, 0x45, 0);
    lv_obj_remove_flag(s_mt.live_rec_halo, LV_OBJ_FLAG_CLICKABLE);

    s_mt.live_rec_dot = lv_obj_create(s_mt.live_rec_wrap);
    orb_theme_style_clean(s_mt.live_rec_dot);
    lv_obj_set_size(s_mt.live_rec_dot, 12, 12);
    lv_obj_set_pos(s_mt.live_rec_dot, 34, 15);
    lv_obj_set_style_radius(s_mt.live_rec_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mt.live_rec_dot, orb_color_hex(ORB_ACCENT_MEETING_1), 0);
    lv_obj_set_style_bg_opa(s_mt.live_rec_dot, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_mt.live_rec_dot, LV_OBJ_FLAG_CLICKABLE);

    s_mt.live_timer_lbl = lv_label_create(s_mt.live_rec_wrap);
    lv_obj_set_pos(s_mt.live_timer_lbl, 60, 6);
    lv_obj_set_style_text_font(s_mt.live_timer_lbl, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(s_mt.live_timer_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_label_set_text(s_mt.live_timer_lbl, "00:00");

    static const uint32_t bar_cols[3] = {
        ORB_ACCENT_MEETING_1, ORB_ACCENT_MEETING_2, ORB_ACCENT_MEETING_3
    };
    for (int i = 0; i < 3; i++) {
        s_mt.live_mic_bars[i] = lv_obj_create(s_mt.live_rec_wrap);
        orb_theme_style_clean(s_mt.live_mic_bars[i]);
        lv_obj_set_size(s_mt.live_mic_bars[i], 3, 8);
        lv_obj_set_pos(s_mt.live_mic_bars[i], 148 + i * 7, 17);
        lv_obj_set_style_radius(s_mt.live_mic_bars[i], 2, 0);
        lv_obj_set_style_bg_color(s_mt.live_mic_bars[i], orb_color_hex(bar_cols[i]), 0);
        lv_obj_set_style_bg_opa(s_mt.live_mic_bars[i], 0xD0, 0);
        lv_obj_remove_flag(s_mt.live_mic_bars[i], LV_OBJ_FLAG_CLICKABLE);
    }

    /* Reconnect / Error status pill */
    s_mt.live_status_pill = lv_obj_create(s_mt.page_live);
    orb_theme_style_clean(s_mt.live_status_pill);
    lv_obj_set_size(s_mt.live_status_pill, 232, 36);
    lv_obj_set_pos(s_mt.live_status_pill, (ORB_SCREEN_W - 232) / 2, 40);
    lv_obj_set_style_radius(s_mt.live_status_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_mt.live_status_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_mt.live_status_pill, 1, 0);
    lv_obj_remove_flag(s_mt.live_status_pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_mt.live_status_pill, LV_OBJ_FLAG_HIDDEN);

    s_mt.live_status_dot = lv_obj_create(s_mt.live_status_pill);
    orb_theme_style_clean(s_mt.live_status_dot);
    lv_obj_set_size(s_mt.live_status_dot, 10, 10);
    lv_obj_set_pos(s_mt.live_status_dot, 16, 12);
    lv_obj_set_style_radius(s_mt.live_status_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_mt.live_status_dot, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_mt.live_status_dot, LV_OBJ_FLAG_CLICKABLE);

    s_mt.live_status_lbl = lv_label_create(s_mt.live_status_pill);
    lv_obj_set_width(s_mt.live_status_lbl, 184);
    lv_obj_set_pos(s_mt.live_status_lbl, 34, 6);
    lv_label_set_long_mode(s_mt.live_status_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_mt.live_status_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_mt.live_status_lbl, ORB_FONT_BODY, 0);

    /* Safe-area clipped captions viewport */
    s_mt.live_cap_box = lv_obj_create(s_mt.page_live);
    orb_theme_style_clean(s_mt.live_cap_box);
    lv_obj_set_size(s_mt.live_cap_box, MT_CAP_W, MT_CAP_H);
    lv_obj_set_pos(s_mt.live_cap_box, MT_CAP_X, MT_CAP_Y);
    lv_obj_remove_flag(s_mt.live_cap_box, LV_OBJ_FLAG_CLICKABLE);

    s_mt.live_caret = lv_obj_create(s_mt.live_cap_box);
    orb_theme_style_clean(s_mt.live_caret);
    lv_obj_set_size(s_mt.live_caret, 3, 18);
    lv_obj_set_style_radius(s_mt.live_caret, 2, 0);
    lv_obj_set_style_bg_color(s_mt.live_caret, orb_color_hex(0x2FD3FF), 0);
    lv_obj_set_style_bg_opa(s_mt.live_caret, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_mt.live_caret, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_mt.live_caret, LV_OBJ_FLAG_HIDDEN);

    /* Restrained audio-drop hint pill (shown only if local ring hits limit) */
    s_mt.live_drop_pill = lv_obj_create(s_mt.page_live);
    orb_theme_style_clean(s_mt.live_drop_pill);
    lv_obj_set_size(s_mt.live_drop_pill, 248, 28);
    lv_obj_set_pos(s_mt.live_drop_pill, (ORB_SCREEN_W - 248) / 2, 339);
    lv_obj_set_style_radius(s_mt.live_drop_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mt.live_drop_pill, orb_color_hex(0x1F150A), 0);
    lv_obj_set_style_bg_opa(s_mt.live_drop_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_mt.live_drop_pill, 1, 0);
    lv_obj_set_style_border_color(s_mt.live_drop_pill, orb_color_hex(0xF59E0B), 0);
    lv_obj_set_style_border_opa(s_mt.live_drop_pill, 0x90, 0);
    lv_obj_remove_flag(s_mt.live_drop_pill, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_mt.live_drop_pill, LV_OBJ_FLAG_HIDDEN);

    s_mt.live_drop_dot = lv_obj_create(s_mt.live_drop_pill);
    orb_theme_style_clean(s_mt.live_drop_dot);
    lv_obj_set_size(s_mt.live_drop_dot, 7, 7);
    lv_obj_set_pos(s_mt.live_drop_dot, 13, 10);
    lv_obj_set_style_radius(s_mt.live_drop_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mt.live_drop_dot, orb_color_hex(0xF59E0B), 0);
    lv_obj_set_style_bg_opa(s_mt.live_drop_dot, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_mt.live_drop_dot, LV_OBJ_FLAG_CLICKABLE);

    s_mt.live_drop_lbl = lv_label_create(s_mt.live_drop_pill);
    lv_obj_set_width(s_mt.live_drop_lbl, 214);
    lv_obj_set_pos(s_mt.live_drop_lbl, 24, 2);
    lv_obj_set_style_text_align(s_mt.live_drop_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_mt.live_drop_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_mt.live_drop_lbl, orb_color_hex(0xFDE68A), 0);
    lv_label_set_text(s_mt.live_drop_lbl, "录音遗漏 0.1 秒");

    /* Bottom single stop button with 1-second circular hold progress */
    s_mt.stop_wrap = lv_obj_create(s_mt.page_live);
    orb_theme_style_clean(s_mt.stop_wrap);
    lv_obj_set_size(s_mt.stop_wrap, 220, 102);
    lv_obj_set_pos(s_mt.stop_wrap, (ORB_SCREEN_W - 220) / 2, 346);
    lv_obj_remove_flag(s_mt.stop_wrap, LV_OBJ_FLAG_CLICKABLE);

    s_mt.stop_hint = lv_label_create(s_mt.stop_wrap);
    lv_obj_set_width(s_mt.stop_hint, 200);
    lv_obj_set_pos(s_mt.stop_hint, 10, 0);
    lv_obj_set_style_text_align(s_mt.stop_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_mt.stop_hint, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_mt.stop_hint, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);
    lv_obj_add_flag(s_mt.stop_hint, LV_OBJ_FLAG_HIDDEN);

    s_mt.stop_arc = lv_arc_create(s_mt.stop_wrap);
    lv_obj_remove_style_all(s_mt.stop_arc);
    lv_obj_set_size(s_mt.stop_arc, 68, 68);
    lv_obj_set_pos(s_mt.stop_arc, (220 - 68) / 2, 26);
    lv_arc_set_rotation(s_mt.stop_arc, 270);
    lv_arc_set_bg_angles(s_mt.stop_arc, 0, 360);
    lv_arc_set_range(s_mt.stop_arc, 0, MT_STOP_HOLD_MS);
    lv_arc_set_value(s_mt.stop_arc, 0);
    lv_obj_set_style_arc_color(s_mt.stop_arc, orb_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_mt.stop_arc, 0x48, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_mt.stop_arc, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_mt.stop_arc, orb_color_hex(ORB_ACCENT_MEETING_1), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_mt.stop_arc, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_mt.stop_arc, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_mt.stop_arc, true, LV_PART_INDICATOR);
    lv_obj_remove_flag(s_mt.stop_arc, LV_OBJ_FLAG_CLICKABLE);

    s_mt.stop_btn = lv_obj_create(s_mt.stop_wrap);
    orb_theme_style_clean(s_mt.stop_btn);
    lv_obj_set_size(s_mt.stop_btn, 52, 52);
    lv_obj_set_pos(s_mt.stop_btn, (220 - 52) / 2, 34);
    lv_obj_set_style_radius(s_mt.stop_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mt.stop_btn, orb_color_hex(0x181016), 0);
    lv_obj_set_style_bg_opa(s_mt.stop_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_mt.stop_btn, orb_color_hex(0x2A141C), LV_STATE_PRESSED);
    lv_obj_remove_flag(s_mt.stop_btn, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *stop_sq = lv_obj_create(s_mt.stop_btn);
    orb_theme_style_clean(stop_sq);
    lv_obj_set_size(stop_sq, 18, 18);
    lv_obj_set_style_radius(stop_sq, 4, 0);
    lv_obj_set_style_bg_color(stop_sq, orb_color_hex(ORB_ACCENT_MEETING_1), 0);
    lv_obj_set_style_bg_opa(stop_sq, LV_OPA_COVER, 0);
    lv_obj_center(stop_sq);
    lv_obj_remove_flag(stop_sq, LV_OBJ_FLAG_CLICKABLE);

    /* Generous 76x76 touch target around stop ring */
    lv_obj_t *stop_touch = lv_obj_create(s_mt.stop_wrap);
    orb_theme_style_clean(stop_touch);
    lv_obj_set_size(stop_touch, 76, 76);
    lv_obj_set_pos(stop_touch, (220 - 76) / 2, 22);
    lv_obj_set_style_radius(stop_touch, LV_RADIUS_CIRCLE, 0);
    lv_obj_add_flag(stop_touch, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(stop_touch, on_stop_touch_event, LV_EVENT_ALL, NULL);

    /* Error timeout save prompt (replaces stop button after >30s unrecovered) */
    s_mt.err_wrap = lv_obj_create(s_mt.page_live);
    orb_theme_style_clean(s_mt.err_wrap);
    lv_obj_set_size(s_mt.err_wrap, 250, 96);
    lv_obj_set_pos(s_mt.err_wrap, (ORB_SCREEN_W - 250) / 2, 344);
    lv_obj_remove_flag(s_mt.err_wrap, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_mt.err_wrap, LV_OBJ_FLAG_HIDDEN);

    s_mt.err_hint_lbl = lv_label_create(s_mt.err_wrap);
    lv_obj_set_width(s_mt.err_hint_lbl, 240);
    lv_obj_set_pos(s_mt.err_hint_lbl, 5, 0);
    lv_obj_set_style_text_align(s_mt.err_hint_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_mt.err_hint_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_mt.err_hint_lbl, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);

    s_mt.err_save_btn = lv_obj_create(s_mt.err_wrap);
    orb_theme_style_clean(s_mt.err_save_btn);
    lv_obj_set_size(s_mt.err_save_btn, 204, 48);
    lv_obj_set_pos(s_mt.err_save_btn, (250 - 204) / 2, 32);
    lv_obj_set_style_radius(s_mt.err_save_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mt.err_save_btn, orb_color_hex(ORB_ACCENT_MEETING_1), 0);
    lv_obj_set_style_bg_opa(s_mt.err_save_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_mt.err_save_btn, orb_color_hex(0xB82038), LV_STATE_PRESSED);
    lv_obj_add_flag(s_mt.err_save_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_mt.err_save_btn, on_save_partial_clicked, LV_EVENT_CLICKED, NULL);

    s_mt.err_save_lbl = lv_label_create(s_mt.err_save_btn);
    lv_obj_set_style_text_font(s_mt.err_save_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_mt.err_save_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_label_set_text(s_mt.err_save_lbl, "保存已有内容");
    lv_obj_center(s_mt.err_save_lbl);
}

static void build_gen_page(lv_obj_t *parent)
{
    s_mt.page_gen = lv_obj_create(parent);
    orb_theme_style_clean(s_mt.page_gen);
    lv_obj_set_size(s_mt.page_gen, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_remove_flag(s_mt.page_gen, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_mt.page_gen, LV_OBJ_FLAG_HIDDEN);

    s_mt.gen_arc_pri = lv_arc_create(s_mt.page_gen);
    lv_obj_remove_style_all(s_mt.gen_arc_pri);
    lv_obj_set_size(s_mt.gen_arc_pri, 128, 128);
    lv_obj_set_pos(s_mt.gen_arc_pri, ORB_SCREEN_CX - 64, 166 - 64);
    lv_arc_set_bg_angles(s_mt.gen_arc_pri, 0, 360);
    lv_arc_set_angles(s_mt.gen_arc_pri, 0, 115);
    lv_obj_set_style_arc_color(s_mt.gen_arc_pri, orb_color_hex(ORB_COLOR_DIVIDER_HEX), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(s_mt.gen_arc_pri, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_mt.gen_arc_pri, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_mt.gen_arc_pri, orb_color_hex(ORB_ACCENT_MEETING_2), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_mt.gen_arc_pri, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_mt.gen_arc_pri, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_mt.gen_arc_pri, true, LV_PART_INDICATOR);
    lv_obj_remove_flag(s_mt.gen_arc_pri, LV_OBJ_FLAG_CLICKABLE);

    s_mt.gen_arc_sec = lv_arc_create(s_mt.page_gen);
    lv_obj_remove_style_all(s_mt.gen_arc_sec);
    lv_obj_set_size(s_mt.gen_arc_sec, 92, 92);
    lv_obj_set_pos(s_mt.gen_arc_sec, ORB_SCREEN_CX - 46, 166 - 46);
    lv_arc_set_bg_angles(s_mt.gen_arc_sec, 0, 360);
    lv_arc_set_angles(s_mt.gen_arc_sec, 0, 80);
    lv_obj_set_style_arc_opa(s_mt.gen_arc_sec, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_mt.gen_arc_sec, orb_color_hex(ORB_ACCENT_MEETING_1), LV_PART_INDICATOR);
    lv_obj_set_style_arc_opa(s_mt.gen_arc_sec, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(s_mt.gen_arc_sec, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_mt.gen_arc_sec, true, LV_PART_INDICATOR);
    lv_obj_remove_flag(s_mt.gen_arc_sec, LV_OBJ_FLAG_CLICKABLE);

    s_mt.gen_core = lv_obj_create(s_mt.page_gen);
    orb_theme_style_clean(s_mt.gen_core);
    lv_obj_set_size(s_mt.gen_core, 22, 22);
    lv_obj_set_pos(s_mt.gen_core, ORB_SCREEN_CX - 11, 166 - 11);
    lv_obj_set_style_radius(s_mt.gen_core, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_mt.gen_core, orb_color_hex(ORB_ACCENT_MEETING_2), 0);
    lv_obj_set_style_bg_opa(s_mt.gen_core, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_mt.gen_core, 4, 0);
    lv_obj_set_style_border_color(s_mt.gen_core, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_opa(s_mt.gen_core, 0x90, 0);
    lv_obj_remove_flag(s_mt.gen_core, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *t1 = lv_label_create(s_mt.page_gen);
    lv_obj_set_width(t1, 240);
    lv_obj_set_pos(t1, (ORB_SCREEN_W - 240) / 2, 256);
    lv_obj_set_style_text_align(t1, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(t1, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(t1, orb_color_hex(0xFFFFFF), 0);
    lv_label_set_text(t1, "正在整理纪要");

    lv_obj_t *t2 = lv_label_create(s_mt.page_gen);
    lv_obj_set_width(t2, 240);
    lv_obj_set_pos(t2, (ORB_SCREEN_W - 240) / 2, 288);
    lv_obj_set_style_text_align(t2, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(t2, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(t2, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    lv_label_set_text(t2, "预计 20-30 秒");

    lv_obj_t *pill = lv_obj_create(s_mt.page_gen);
    orb_theme_style_clean(pill);
    lv_obj_set_size(pill, 200, 34);
    lv_obj_set_pos(pill, (ORB_SCREEN_W - 200) / 2, 334);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pill, orb_color_hex(ORB_COLOR_SURFACE_HEX), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_border_color(pill, orb_color_hex(ORB_COLOR_DIVIDER_HEX), 0);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_CLICKABLE);

    s_mt.gen_count_lbl = lv_label_create(pill);
    lv_obj_set_style_text_font(s_mt.gen_count_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_mt.gen_count_lbl, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);
    lv_label_set_text(s_mt.gen_count_lbl, "已收录 0 段对话");
    lv_obj_center(s_mt.gen_count_lbl);
}

static void build_summary_page(lv_obj_t *parent)
{
    s_mt.page_summary = lv_obj_create(parent);
    orb_theme_style_clean(s_mt.page_summary);
    lv_obj_set_size(s_mt.page_summary, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_add_flag(s_mt.page_summary, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_mt.page_summary, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_mt.page_summary, on_summary_pointer_event, LV_EVENT_ALL, NULL);

    lv_obj_t *tag_row = lv_obj_create(s_mt.page_summary);
    orb_theme_style_clean(tag_row);
    lv_obj_set_size(tag_row, 130, 26);
    lv_obj_set_pos(tag_row, (ORB_SCREEN_W - 130) / 2, 32);
    lv_obj_remove_flag(tag_row, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *tdot = lv_obj_create(tag_row);
    orb_theme_style_clean(tdot);
    lv_obj_set_size(tdot, 8, 8);
    lv_obj_set_pos(tdot, 12, 9);
    lv_obj_set_style_radius(tdot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(tdot, orb_color_hex(ORB_ACCENT_MEETING_3), 0);
    lv_obj_set_style_bg_opa(tdot, LV_OPA_COVER, 0);
    lv_obj_remove_flag(tdot, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *tlbl = lv_label_create(tag_row);
    lv_obj_set_pos(tlbl, 26, 2);
    lv_obj_set_style_text_font(tlbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(tlbl, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);
    lv_label_set_text(tlbl, "会议纪要");

    s_mt.sum_title_lbl = lv_label_create(s_mt.page_summary);
    lv_obj_set_width(s_mt.sum_title_lbl, 224);
    lv_obj_set_pos(s_mt.sum_title_lbl, (ORB_SCREEN_W - 224) / 2, 60);
    lv_label_set_long_mode(s_mt.sum_title_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_height(s_mt.sum_title_lbl, 52, 0);
    lv_obj_set_style_text_align(s_mt.sum_title_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_mt.sum_title_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_mt.sum_title_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_line_space(s_mt.sum_title_lbl, 2, 0);

    lv_obj_t *div = lv_obj_create(s_mt.page_summary);
    orb_theme_style_clean(div);
    lv_obj_set_size(div, 260, 1);
    lv_obj_set_pos(div, (ORB_SCREEN_W - 260) / 2, 116);
    lv_obj_set_style_bg_color(div, orb_color_hex(ORB_COLOR_DIVIDER_HEX), 0);
    lv_obj_set_style_bg_opa(div, LV_OPA_COVER, 0);
    lv_obj_remove_flag(div, LV_OBJ_FLAG_CLICKABLE);

    /* 3 summary bullets container */
    lv_obj_t *bcol = lv_obj_create(s_mt.page_summary);
    orb_theme_style_clean(bcol);
    lv_obj_set_size(bcol, 338, 162);
    lv_obj_set_pos(bcol, (ORB_SCREEN_W - 338) / 2, 124);
    lv_obj_set_flex_flow(bcol, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(bcol, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(bcol, 7, 0);
    lv_obj_remove_flag(bcol, LV_OBJ_FLAG_CLICKABLE);

    static const uint32_t dot_cols[ORB_MEETING_MAX_BULLETS] = {
        ORB_ACCENT_MEETING_1, ORB_ACCENT_MEETING_2, ORB_ACCENT_MEETING_3
    };
    for (size_t i = 0; i < ORB_MEETING_MAX_BULLETS; i++) {
        lv_obj_t *brow = lv_obj_create(bcol);
        orb_theme_style_clean(brow);
        lv_obj_set_size(brow, 338, LV_SIZE_CONTENT);
        lv_obj_remove_flag(brow, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *bdot = lv_obj_create(brow);
        orb_theme_style_clean(bdot);
        lv_obj_set_size(bdot, 7, 7);
        lv_obj_set_pos(bdot, 2, 8);
        lv_obj_set_style_radius(bdot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(bdot, orb_color_hex(dot_cols[i]), 0);
        lv_obj_set_style_bg_opa(bdot, LV_OPA_COVER, 0);
        lv_obj_remove_flag(bdot, LV_OBJ_FLAG_CLICKABLE);

        lv_obj_t *blbl = lv_label_create(brow);
        lv_obj_set_pos(blbl, 18, 0);
        lv_obj_set_width(blbl, 318);
        lv_label_set_long_mode(blbl, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_font(blbl, ORB_FONT_BODY, 0);
        lv_obj_set_style_text_color(blbl, orb_color_hex(0xEAEAF4), 0);
        lv_obj_set_style_text_line_space(blbl, 2, 0);

        s_mt.sum_bullet_rows[i] = brow;
        s_mt.sum_bullet_lbls[i] = blbl;
    }

    /* Compact QR code card (tap to zoom) */
    s_mt.sum_qr_card = lv_obj_create(s_mt.page_summary);
    orb_theme_style_clean(s_mt.sum_qr_card);
    lv_obj_set_size(s_mt.sum_qr_card, 106, 106);
    lv_obj_set_pos(s_mt.sum_qr_card, (ORB_SCREEN_W - 106) / 2, 294);
    lv_obj_set_style_radius(s_mt.sum_qr_card, 14, 0);
    lv_obj_set_style_bg_color(s_mt.sum_qr_card, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_mt.sum_qr_card, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_mt.sum_qr_card, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_mt.sum_qr_card, on_qr_card_clicked, LV_EVENT_CLICKED, NULL);

    s_mt.sum_qr = lv_qrcode_create(s_mt.sum_qr_card);
    lv_qrcode_set_size(s_mt.sum_qr, 90);
    lv_qrcode_set_dark_color(s_mt.sum_qr, orb_color_hex(0x000000));
    lv_qrcode_set_light_color(s_mt.sum_qr, orb_color_hex(0xFFFFFF));
    lv_qrcode_set_quiet_zone(s_mt.sum_qr, false);
    lv_obj_center(s_mt.sum_qr);
    lv_obj_remove_flag(s_mt.sum_qr, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *hint = lv_label_create(s_mt.page_summary);
    lv_obj_set_width(hint, 224);
    lv_obj_set_pos(hint, (ORB_SCREEN_W - 224) / 2, 408);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(hint, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(hint, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    lv_label_set_text(hint, "轻点放大 · 右滑返回");
}

static void build_qr_overlay(lv_obj_t *parent)
{
    s_mt.overlay_qr = lv_obj_create(parent);
    orb_theme_style_screen(s_mt.overlay_qr);
    lv_obj_add_flag(s_mt.overlay_qr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_mt.overlay_qr, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_event_cb(s_mt.overlay_qr, on_zoom_overlay_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *top = lv_label_create(s_mt.overlay_qr);
    lv_obj_set_width(top, 200);
    lv_obj_set_pos(top, (ORB_SCREEN_W - 200) / 2, 44);
    lv_obj_set_style_text_align(top, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(top, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(top, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);
    lv_label_set_text(top, "扫码查看纪要");

    lv_obj_t *card = lv_obj_create(s_mt.overlay_qr);
    orb_theme_style_clean(card);
    lv_obj_set_size(card, 272, 272);
    lv_obj_center(card);
    lv_obj_set_style_radius(card, 24, 0);
    lv_obj_set_style_bg_color(card, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);

    s_mt.zoom_qr = lv_qrcode_create(card);
    lv_qrcode_set_size(s_mt.zoom_qr, 232);
    lv_qrcode_set_dark_color(s_mt.zoom_qr, orb_color_hex(0x000000));
    lv_qrcode_set_light_color(s_mt.zoom_qr, orb_color_hex(0xFFFFFF));
    lv_qrcode_set_quiet_zone(s_mt.zoom_qr, false);
    lv_obj_center(s_mt.zoom_qr);
    lv_obj_remove_flag(s_mt.zoom_qr, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *bot = lv_label_create(s_mt.overlay_qr);
    lv_obj_set_width(bot, 200);
    lv_obj_set_pos(bot, (ORB_SCREEN_W - 200) / 2, 392);
    lv_obj_set_style_text_align(bot, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(bot, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(bot, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    lv_label_set_text(bot, "轻点返回");
}

/* ---- Backend Public API (ui/apps/meeting/orb_meeting.h) ---- */

void orb_meeting_set_backend(const orb_meeting_backend_t *backend)
{
    s_backend = backend;
}

const orb_meeting_backend_t *orb_meeting_get_backend(void)
{
    return s_backend ? s_backend : &orb_meeting_fake_backend;
}

void orb_meeting_push_state(orb_meeting_state_t state)
{
    if (!s_mt.active) return;
    apply_ui_state(state);
}

void orb_meeting_push_segment(const char *segment_id,
                              const char *text,
                              const char *speaker,
                              bool is_final,
                              float start_s,
                              float end_s)
{
    (void)start_s;
    (void)end_s;
    if (!s_mt.active || !segment_id || segment_id[0] == '\0') return;
    if (s_mt.state != ORB_MEETING_STATE_RECORDING &&
        s_mt.state != ORB_MEETING_STATE_RECONNECTING) {
        return;
    }

    mt_seg_t *seg = alloc_or_recycle_seg(segment_id);
    if (!seg) return;

    if (text) {
        snprintf(seg->text, sizeof(seg->text), "%s", text);
        lv_label_set_text(seg->text_lbl, seg->text);
    }
    seg->is_final = is_final;
    lv_obj_set_style_text_color(
        seg->text_lbl,
        orb_color_hex(is_final ? 0xEAEAF4 : 0xFFFFFF),
        0);

    if (speaker && speaker[0] != '\0') {
        set_segment_speaker(seg, speaker, true);
    }

    relayout_captions(false);
}

void orb_meeting_push_speaker_update(const char *segment_id, const char *speaker)
{
    if (!s_mt.active || !segment_id) return;
    mt_seg_t *seg = find_seg_by_id(segment_id);
    if (!seg) return;
    set_segment_speaker(seg, speaker, true);
}

void orb_meeting_push_summary(const char *title,
                              const char *const *bullets,
                              size_t bullet_count,
                              const char *url)
{
    memset(&s_last, 0, sizeof(s_last));
    s_last.valid = true;

    snprintf(s_last.title, sizeof(s_last.title), "%s",
             (title && title[0] != '\0') ? title : "会议纪要");
    format_wall_time_short(s_last.time_str, sizeof(s_last.time_str));

    size_t n = bullet_count > ORB_MEETING_MAX_BULLETS ? ORB_MEETING_MAX_BULLETS : bullet_count;
    for (size_t i = 0; i < n; i++) {
        if (bullets && bullets[i]) {
            snprintf(s_last.bullets[s_last.bullet_count], sizeof(s_last.bullets[0]),
                     "%s", bullets[i]);
            s_last.bullet_count++;
        }
    }
    snprintf(s_last.url, sizeof(s_last.url), "%s",
             (url && url[0] != '\0') ? url : "http://192.168.4.1/");
    save_last_meeting_to_kv();

    if (s_mt.active) {
        orb_feedback(ORB_FB_SUCCESS, NULL);
        apply_ui_state(ORB_MEETING_STATE_SUMMARY);
    }
}

void orb_meeting_push_error(const char *message, bool recoverable)
{
    if (!s_mt.active) return;
    snprintf(s_mt.err_msg, sizeof(s_mt.err_msg), "%s",
             (message && message[0] != '\0') ? message : "");
    orb_feedback(ORB_FB_WARN, s_mt.live_status_pill);
    apply_ui_state(recoverable ? ORB_MEETING_STATE_RECONNECTING : ORB_MEETING_STATE_ERROR);
}

void orb_meeting_push_mic_level(float level)
{
    if (!s_mt.active) return;
    s_mt.mic_level = clampf_mt(level, 0.0f, 1.0f);
}

void orb_meeting_push_audio_drop(uint32_t dropped_frames, uint32_t dropped_ms)
{
    if (!s_mt.active || !s_mt.live_drop_pill || !s_mt.live_drop_lbl) return;
    bool first_drop = (s_mt.dropped_frames == 0 && s_mt.dropped_ms == 0) &&
                      (dropped_frames > 0 || dropped_ms > 0);
    s_mt.dropped_frames = dropped_frames;
    s_mt.dropped_ms = dropped_ms;
    if (dropped_frames > 0 || dropped_ms > 0) {
        float sec = (float)dropped_ms * 0.001f;
        if (sec < 0.1f) sec = 0.1f;
        char dbuf[48];
        snprintf(dbuf, sizeof(dbuf), "录音遗漏 %.1f 秒", (double)sec);
        lv_label_set_text(s_mt.live_drop_lbl, dbuf);
    }
    update_drop_pill_visibility();
    if (first_drop && s_mt.state == ORB_MEETING_STATE_RECORDING) {
        orb_feedback(ORB_FB_WARN, s_mt.live_drop_pill);
    }
}

/* ---- orb_app_desc_t Lifecycle ---- */

static __attribute__((noinline)) void meeting_on_enter(lv_obj_t *parent)
{
    lv_memzero(&s_mt, sizeof(s_mt));
    destroy_idle_glow_buf();
    load_last_meeting_from_kv();

    s_mt.active = true;
    s_mt.root = parent;
    s_mt.last_sec_shown = -1;
    s_mt.last_reconn_sec = -1;
    s_mt.caret_visible = true;

    build_idle_page(parent);
    build_live_page(parent);
    build_gen_page(parent);
    build_summary_page(parent);
    build_qr_overlay(parent);

    apply_ui_state(ORB_MEETING_STATE_IDLE);
}

static __attribute__((noinline)) void meeting_on_exit(void)
{
    orb_meeting_state_t exit_state = s_mt.state;
    /* Disarm UI BEFORE notifying backend so synchronous push_state(GENERATING)
     * cannot re-acquire ORB_POWER_HOLD_MEETING or touch widgets being torn down. */
    s_mt.active = false;
    destroy_idle_glow_buf();

    const orb_meeting_backend_t *be = orb_meeting_get_backend();
    if (be == &orb_meeting_fake_backend) {
        orb_meeting_fake_reset();
    } else if (be && be->stop &&
               (exit_state == ORB_MEETING_STATE_RECORDING ||
                exit_state == ORB_MEETING_STATE_RECONNECTING)) {
        be->stop(be->ctx);
    } else if (be && be->abort && exit_state == ORB_MEETING_STATE_ERROR) {
        be->abort(be->ctx);
    }
    orb_power_hold(ORB_POWER_HOLD_MEETING, false);
    lv_memzero(&s_mt, sizeof(s_mt));
}

static void tick_idle(void)
{
    if (!s_mt.idle_ring) return;
    float p = (float)(s_mt.elapsed_ms % 2600u) / 2600.0f;
    float wave = 0.5f + 0.5f * sinf(p * 6.2831853f);
    lv_opa_t opa = (lv_opa_t)(52 + (int32_t)lroundf(wave * 78.0f));
    lv_obj_set_style_border_opa(s_mt.idle_ring, opa, 0);
}

static void tick_live(uint32_t dt_ms)
{
    if (s_mt.state == ORB_MEETING_STATE_RECORDING) {
        s_mt.rec_ms += dt_ms;
        int32_t sec = (int32_t)(s_mt.rec_ms / 1000u);
        if (sec != s_mt.last_sec_shown) {
            s_mt.last_sec_shown = sec;
            char tbuf[16];
            snprintf(tbuf, sizeof(tbuf), "%02d:%02d", (int)(sec / 60), (int)(sec % 60));
            lv_label_set_text(s_mt.live_timer_lbl, tbuf);
        }

        /* Pulsing red dot + mic-reactive halo & 3 mini bars */
        float phase = (float)(s_mt.elapsed_ms % 1400u) / 1400.0f;
        lv_opa_t dot_opa = (lv_opa_t)(120 + (int32_t)(135.0f * (0.5f + 0.5f * cosf(phase * 6.2831853f))));
        lv_obj_set_style_bg_opa(s_mt.live_rec_dot, dot_opa, 0);

        s_mt.mic_smooth = s_mt.mic_smooth * 0.65f + s_mt.mic_level * 0.35f;
        lv_opa_t halo_opa = (lv_opa_t)(28 + (int32_t)lroundf(s_mt.mic_smooth * 110.0f));
        lv_obj_set_style_bg_opa(s_mt.live_rec_halo, halo_opa, 0);

        for (int i = 0; i < 3; i++) {
            float m = clampf_mt(s_mt.mic_smooth * (0.75f + 0.35f * sinf((float)s_mt.elapsed_ms * 0.014f + (float)i * 1.4f)),
                                0.12f, 1.0f);
            int32_t bh = 5 + (int32_t)lroundf(m * 15.0f);
            lv_obj_set_height(s_mt.live_mic_bars[i], bh);
            lv_obj_set_y(s_mt.live_mic_bars[i], 21 - bh / 2);
        }
    } else if (s_mt.state == ORB_MEETING_STATE_RECONNECTING) {
        s_mt.reconnect_ms += dt_ms;
        const orb_meeting_backend_t *be = orb_meeting_get_backend();
        uint32_t ui_timeout_ms = (be == &orb_meeting_fake_backend)
                                     ? MT_RECONNECT_MAX_MS
                                     : (MT_RECONNECT_MAX_MS + 2000u);
        if (s_mt.reconnect_ms >= ui_timeout_ms) {
            if (be && be->abort && be != &orb_meeting_fake_backend) {
                be->abort(be->ctx);
            }
            snprintf(s_mt.err_msg, sizeof(s_mt.err_msg), "网络未恢复");
            orb_feedback(ORB_FB_WARN, s_mt.live_status_pill);
            apply_ui_state(ORB_MEETING_STATE_ERROR);
            return;
        }
        int32_t rsec = (int32_t)(s_mt.reconnect_ms / 1000u);
        if (rsec != s_mt.last_reconn_sec) {
            s_mt.last_reconn_sec = rsec;
            char rbuf[32];
            snprintf(rbuf, sizeof(rbuf), "重连中 %02d:%02d", (int)(rsec / 60), (int)(rsec % 60));
            lv_label_set_text(s_mt.live_status_lbl, rbuf);
        }
        float p = (float)(s_mt.elapsed_ms % 1000u) / 1000.0f;
        lv_opa_t opa = (lv_opa_t)(90 + (int32_t)(165.0f * (0.5f + 0.5f * cosf(p * 6.2831853f))));
        lv_obj_set_style_bg_opa(s_mt.live_status_dot, opa, 0);
    }

    /* Smooth scroll + speaker badge color transitions */
    bool any_pos_moved = false;
    for (size_t i = 0; i < s_mt.seg_count; i++) {
        mt_seg_t *seg = &s_mt.segs[i];
        float diff = (float)seg->target_y - seg->cur_y;
        if (fabsf(diff) > 0.5f) {
            seg->cur_y += diff * 0.28f;
            if (fabsf((float)seg->target_y - seg->cur_y) <= 0.6f) {
                seg->cur_y = (float)seg->target_y;
            }
            update_row_opacity_and_pos(seg, i + 1 == s_mt.seg_count);
            any_pos_moved = true;
        }

        if (seg->spk_animating || seg->spk_glow_remain > 0) {
            if (seg->spk_animating) {
                seg->spk_anim_elapsed += dt_ms;
                float t = (float)seg->spk_anim_elapsed / (float)MT_SPK_ANIM_MS;
                if (t >= 1.0f) {
                    t = 1.0f;
                    seg->spk_animating = false;
                }
                float eased = 1.0f - (1.0f - t) * (1.0f - t);
                seg->cur_bg = lerp_hex_color(seg->from_bg, seg->to_bg, eased);
                seg->cur_bd = lerp_hex_color(seg->from_bd, seg->to_bd, eased);
                seg->cur_fg = lerp_hex_color(seg->from_fg, seg->to_fg, eased);
            }
            if (seg->spk_glow_remain > 0) {
                seg->spk_glow_remain = (seg->spk_glow_remain > dt_ms)
                                           ? (seg->spk_glow_remain - dt_ms)
                                           : 0;
            }
            apply_badge_colors(seg);
        }
    }

    /* Pulse live caret opacity smoothly on active partial line */
    if (s_mt.live_caret && !lv_obj_has_flag(s_mt.live_caret, LV_OBJ_FLAG_HIDDEN)) {
        float cp = (float)(s_mt.elapsed_ms % 1000u) / 1000.0f;
        lv_opa_t copa = (lv_opa_t)(95 + (int32_t)(160.0f * (0.5f + 0.5f * cosf(cp * 6.2831853f))));
        lv_obj_set_style_bg_opa(s_mt.live_caret, copa, 0);
    }
    if (any_pos_moved) {
        update_live_caret();
    }

    /* Long-press 1s stop ring progress */
    if (s_mt.stop_holding && !s_mt.stop_triggered) {
        s_mt.stop_hold_ms += dt_ms;
        int32_t prog = (int32_t)s_mt.stop_hold_ms;
        if (prog > (int32_t)MT_STOP_HOLD_MS) prog = (int32_t)MT_STOP_HOLD_MS;
        lv_arc_set_value(s_mt.stop_arc, prog);

        if (s_mt.stop_hold_ms >= MT_STOP_HOLD_MS) {
            s_mt.stop_triggered = true;
            s_mt.stop_holding = false;
            orb_feedback(ORB_FB_SUCCESS, s_mt.stop_btn);
            const orb_meeting_backend_t *be = orb_meeting_get_backend();
            if (be && be->stop) {
                be->stop(be->ctx);
            }
        }
    } else if (s_mt.stop_hint_until_ms > 0 && s_mt.elapsed_ms >= s_mt.stop_hint_until_ms) {
        s_mt.stop_hint_until_ms = 0;
        if (s_mt.state == ORB_MEETING_STATE_RECORDING) {
            lv_obj_add_flag(s_mt.stop_hint, LV_OBJ_FLAG_HIDDEN);
            update_drop_pill_visibility();
        }
    }
}

static void tick_gen(uint32_t dt_ms)
{
    s_mt.gen_angle += (float)dt_ms * 0.24f;
    if (s_mt.gen_angle >= 360.0f) s_mt.gen_angle -= 360.0f;

    int32_t a1 = (int32_t)lroundf(s_mt.gen_angle) % 360;
    lv_arc_set_rotation(s_mt.gen_arc_pri, a1);

    int32_t a2 = (360 - ((int32_t)lroundf(s_mt.gen_angle * 1.4f) % 360)) % 360;
    lv_arc_set_rotation(s_mt.gen_arc_sec, a2);

    float p = (float)(s_mt.elapsed_ms % 1400u) / 1400.0f;
    lv_opa_t copa = (lv_opa_t)(130 + (int32_t)(125.0f * (0.5f + 0.5f * cosf(p * 6.2831853f))));
    lv_obj_set_style_bg_opa(s_mt.gen_core, copa, 0);
}

static void meeting_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    (void)imu;
    if (!s_mt.active) return;
    s_mt.elapsed_ms += dt_ms;

    switch (s_mt.state) {
        case ORB_MEETING_STATE_IDLE:
            tick_idle();
            break;
        case ORB_MEETING_STATE_RECORDING:
        case ORB_MEETING_STATE_RECONNECTING:
        case ORB_MEETING_STATE_ERROR:
            tick_live(dt_ms);
            break;
        case ORB_MEETING_STATE_GENERATING:
            tick_gen(dt_ms);
            break;
        case ORB_MEETING_STATE_SUMMARY:
            break;
    }
}

static void meeting_on_button(const orb_btn_event_t *evt)
{
    if (!s_mt.active || !evt) return;
    if (evt->id == ORB_BTN_BOOT && evt->type == ORB_BTN_EVT_SHORT_CLICK) {
        if (orb_meeting_get_backend() == &orb_meeting_fake_backend) {
            if (s_mt.state == ORB_MEETING_STATE_RECORDING) {
                orb_meeting_fake_trigger_disconnect(true);
            } else if (s_mt.state == ORB_MEETING_STATE_RECONNECTING) {
                orb_meeting_fake_recover();
            }
        }
    }
}

const orb_app_desc_t g_orb_app_meeting = {
    .id               = "meeting",
    .name             = "会议纪要",
    .hint             = "轻点进入 · 左右滑切换",
    .art_id           = ORB_ART_MEETING,
    .accent_primary   = ORB_ACCENT_MEETING_1,
    .accent_secondary = ORB_ACCENT_MEETING_2,
    .show_moss_eyes   = false,
    .on_enter         = meeting_on_enter,
    .on_exit          = meeting_on_exit,
    .on_tick          = meeting_on_tick,
    .on_button        = meeting_on_button,
};
