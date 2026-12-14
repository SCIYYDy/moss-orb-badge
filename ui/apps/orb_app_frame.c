#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_orb_art.h"
#include "orb_platform.h"
#include "orb_platform_fs.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "media/orb_media.h"
#include "apps/frame/orb_frame.h"
#include "apps/frame/orb_frame_jpeg.h"
#include "apps/frame/orb_frame_player.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * State Machine & Context
 * ============================================================================ */

typedef enum {
    FRAME_STATE_VIEW = 0,     /**< Pure artwork (static or multi-frame ORBM), zero visible controls */
    FRAME_STATE_INFO,         /**< 3.5s circular HUD overlay: Voice Generate + Upload QR */
    FRAME_STATE_QR,           /**< Upload QR code (or placeholder if URL empty) */
    FRAME_STATE_RECORDING,    /**< Mic halo + real-time volume (hold-release or tap-to-stop) */
    FRAME_STATE_RECOGNIZING,  /**< Waiting briefly for ASR transcript after release/tap */
    FRAME_STATE_PRESET,       /**< Recognized text + swipe 6 presets + Generate button */
    FRAME_STATE_GENERATING,   /**< ~10s waiting orbital ring animation */
    FRAME_STATE_PREVIEW,      /**< Preview generated 512^2 JPEG + Keep / right-swipe discard */
} frame_state_t;

typedef struct {
    bool active;
    frame_state_t state;
    uint32_t elapsed_ms;
    uint32_t info_hide_ms;
    uint32_t error_hide_ms;

    /* Zero-copy 512x512 RGB565 artwork pipeline */
    orb_frame_player_t *player;
    lv_image_dsc_t      art_dsc;
    const uint16_t     *bound_src;
    bool                art_bound;
    bool                pos_inited;
    int32_t             crop_x;
    int32_t             crop_y;

    /* Preview state (held separately so right-swipe cleanly restores previous art) */
    uint16_t           *preview_512;
    uint8_t            *preview_jpeg;
    size_t              preview_jpeg_len;
    orb_media_meta_t    preview_meta;

    /* Touch tracking on canvas */
    bool     touch_down;
    bool     touch_moved;
    bool     long_press_fired;
    bool     rec_tap_mode;
    int32_t  down_x, down_y;
    uint32_t down_ms;

    /* Voice-to-image flow state */
    float    mic_level;
    float    mic_smooth;
    char     asr_text[ORB_MEDIA_STR_TITLE_MAX];
    int      preset_idx;
    uint8_t  gen_pct;
    char     gen_stage[64];
    float    gen_spin_deg;

    /* Preset swipe tracking */
    bool     preset_dragging;
    int32_t  preset_down_x;
    int32_t  preset_down_y;

    /* Preview discard swipe tracking */
    bool     preview_dragging;
    int32_t  preview_down_x;
    int32_t  preview_down_y;

    /* Upload URL pushed by backend */
    char     upload_url[192];

    /* LVGL Widgets */
    lv_obj_t *root;
    lv_obj_t *art_img;

    /* Info overlay (2 symmetric circular glass buttons + crisp bottom labels) */
    lv_obj_t *info_layer;
    lv_obj_t *btn_voice;
    lv_obj_t *btn_qr;

    /* QR overlay */
    lv_obj_t *qr_layer;
    lv_obj_t *qr_card;
    lv_obj_t *qr_widget;
    lv_obj_t *qr_placeholder;
    lv_obj_t *qr_title;
    lv_obj_t *qr_url_lbl;

    /* Recording overlay */
    lv_obj_t *rec_layer;
    lv_obj_t *rec_halo_outer;
    lv_obj_t *rec_arc;
    lv_obj_t *rec_core;
    lv_obj_t *rec_bars[5];
    lv_obj_t *rec_lbl;

    /* Preset picker overlay */
    lv_obj_t *preset_layer;
    lv_obj_t *preset_quote_lbl;
    lv_obj_t *preset_orb;
    lv_obj_t *preset_orb_inner;
    lv_obj_t *preset_name_lbl;
    lv_obj_t *preset_sub_lbl;
    lv_obj_t *preset_dots[ORB_FRAME_PRESET_COUNT];
    lv_obj_t *preset_gen_btn;

    /* Generating overlay */
    lv_obj_t *gen_layer;
    lv_obj_t *gen_arc_bg;
    lv_obj_t *gen_arc;
    lv_obj_t *gen_pct_lbl;
    lv_obj_t *gen_stage_lbl;
    lv_obj_t *gen_quote_lbl;

    /* Preview overlay */
    lv_obj_t *preview_layer;
    lv_obj_t *preview_keep_btn;

    /* Transient error toast */
    lv_obj_t *err_pill;
    lv_obj_t *err_lbl;
} frame_ctx_t;

static frame_ctx_t s_f;
static const orb_frame_backend_t *s_backend = NULL;
static char s_persisted_upload_url[192] = "";

static const orb_frame_backend_t *get_backend(void)
{
    return s_backend ? s_backend : orb_frame_fake_backend_get();
}

/* ============================================================================
 * Helpers & Zero-Copy Artwork Sync
 * ============================================================================ */

static void set_obj_visible(lv_obj_t *obj, bool vis)
{
    if (!obj) return;
    if (vis) lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else     lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

static void sync_art_display(bool force_invalidate)
{
    if (!s_f.art_img) return;

    const uint16_t *src = (s_f.state == FRAME_STATE_PREVIEW && s_f.preview_512)
                        ? s_f.preview_512
                        : (s_f.player ? orb_frame_player_get_frame(s_f.player) : NULL);
    if (!src) {
        const void *fb_art = orb_art_get_frame_sunset();
        if (s_f.art_bound || lv_image_get_src(s_f.art_img) != fb_art) {
            lv_image_set_src(s_f.art_img, fb_art);
            lv_obj_set_pos(s_f.art_img, 0, 0);
            s_f.art_bound = false;
            s_f.bound_src = NULL;
            s_f.pos_inited = false;
        }
        return;
    }

    float shift_x = 0.0f, shift_y = 0.0f;
    orb_power_get_frame_shift(&shift_x, &shift_y);
    const int32_t max_off = (int32_t)(ORBM_CANVAS_W - ORB_SCREEN_W);
    const int32_t margin  = max_off / 2; /* 23 px center crop margin */
    int32_t bx = margin + (int32_t)lroundf(shift_x);
    int32_t by = margin + (int32_t)lroundf(shift_y);
    if (bx < 0) bx = 0;
    else if (bx > max_off) bx = max_off;
    if (by < 0) by = 0;
    else if (by > max_off) by = max_off;

    bool src_changed = (!s_f.art_bound || s_f.bound_src != src);
    if (src_changed) {
        s_f.art_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
        s_f.art_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
        s_f.art_dsc.header.w      = ORBM_CANVAS_W;
        s_f.art_dsc.header.h      = ORBM_CANVAS_H;
        s_f.art_dsc.header.stride = ORBM_CANVAS_W * (uint32_t)sizeof(uint16_t);
        s_f.art_dsc.data_size     = (uint32_t)(ORBM_CANVAS_W * ORBM_CANVAS_H * sizeof(uint16_t));
        s_f.art_dsc.data          = (const uint8_t *)src;
        s_f.bound_src             = src;
        if (!s_f.art_bound) {
            lv_image_set_src(s_f.art_img, &s_f.art_dsc);
            s_f.art_bound = true;
        }
    }

    bool pos_changed = (!s_f.pos_inited || bx != s_f.crop_x || by != s_f.crop_y);
    if (pos_changed) {
        s_f.crop_x     = bx;
        s_f.crop_y     = by;
        s_f.pos_inited = true;
        lv_obj_set_pos(s_f.art_img, -bx, -by);
    }

    if (force_invalidate || (src_changed && !pos_changed)) {
        lv_obj_invalidate(s_f.art_img);
    }
}

static void refresh_qr_ui(void)
{
    if (!s_f.qr_layer) return;
    bool has_url = (s_f.upload_url[0] != '\0');
    set_obj_visible(s_f.qr_card, has_url);
    set_obj_visible(s_f.qr_placeholder, !has_url);

    if (has_url) {
#if LV_USE_QRCODE
        if (s_f.qr_widget) {
            lv_qrcode_update(s_f.qr_widget, s_f.upload_url, (uint32_t)strlen(s_f.upload_url));
        }
#endif
        lv_label_set_text(s_f.qr_title, "扫码上传新挂画");
        lv_label_set_text(s_f.qr_url_lbl, s_f.upload_url);
    } else {
        lv_label_set_text(s_f.qr_title, "等待上传地址");
        lv_label_set_text(s_f.qr_url_lbl, "连网后自动生成二维码");
    }
}

static void refresh_preset_ui(void)
{
    if (!s_f.preset_layer) return;
    const orb_frame_preset_info_t *p = orb_frame_preset_get(s_f.preset_idx);

    if (s_f.asr_text[0]) {
        char qbuf[ORB_MEDIA_STR_TITLE_MAX + 8];
        snprintf(qbuf, sizeof(qbuf), "“%s”", s_f.asr_text);
        lv_label_set_text(s_f.preset_quote_lbl, qbuf);
    } else {
        lv_label_set_text(s_f.preset_quote_lbl, "“说一句话生成专属挂画”");
    }

    lv_obj_set_style_bg_color(s_f.preset_orb, orb_color_hex(p->color_a), 0);
    lv_obj_set_style_bg_grad_color(s_f.preset_orb, orb_color_hex(p->color_b), 0);
    lv_obj_set_style_border_color(s_f.preset_orb, orb_color_hex(p->color_b), 0);
    lv_obj_set_style_bg_color(s_f.preset_orb_inner, orb_color_hex(p->color_b), 0);

    lv_label_set_text(s_f.preset_name_lbl, p->name);
    lv_label_set_text(s_f.preset_sub_lbl, p->subtitle);

    for (int i = 0; i < ORB_FRAME_PRESET_COUNT; i++) {
        bool sel = (i == s_f.preset_idx);
        lv_obj_set_size(s_f.preset_dots[i], sel ? 24 : 8, 8);
        lv_obj_set_style_bg_color(s_f.preset_dots[i],
                                  orb_color_hex(sel ? p->color_a : 0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(s_f.preset_dots[i], sel ? LV_OPA_COVER : 0x45, 0);
    }
}

static void refresh_gen_ui(void)
{
    if (!s_f.gen_layer) return;
    const orb_frame_preset_info_t *p = orb_frame_preset_get(s_f.preset_idx);
    lv_obj_set_style_arc_color(s_f.gen_arc, orb_color_hex(p->color_a), LV_PART_INDICATOR);

    char pbuf[16];
    snprintf(pbuf, sizeof(pbuf), "%u%%", (unsigned)s_f.gen_pct);
    lv_label_set_text(s_f.gen_pct_lbl, pbuf);
    lv_label_set_text(s_f.gen_stage_lbl,
                      s_f.gen_stage[0] ? s_f.gen_stage : "正在绘制画面...");
    lv_label_set_text(s_f.gen_quote_lbl, p->name);
}

static void free_preview_buffers(void)
{
    if (s_f.preview_512) {
        if (s_f.bound_src == s_f.preview_512 && s_f.art_img) {
            lv_image_set_src(s_f.art_img, NULL);
            s_f.art_bound = false;
            s_f.bound_src = NULL;
        }
        orb_frame_psram_free(s_f.preview_512);
        s_f.preview_512 = NULL;
    }
    if (s_f.preview_jpeg) {
        orb_frame_psram_free(s_f.preview_jpeg);
        s_f.preview_jpeg = NULL;
        s_f.preview_jpeg_len = 0;
    }
}

static void enter_state(frame_state_t st)
{
    s_f.state = st;
    if (st != FRAME_STATE_RECORDING) {
        s_f.rec_tap_mode = false;
    }
    orb_app_set_back_gesture_enabled(st != FRAME_STATE_PREVIEW);

    set_obj_visible(s_f.info_layer,    st == FRAME_STATE_INFO);
    set_obj_visible(s_f.qr_layer,      st == FRAME_STATE_QR);
    set_obj_visible(s_f.rec_layer,     st == FRAME_STATE_RECORDING || st == FRAME_STATE_RECOGNIZING);
    set_obj_visible(s_f.preset_layer,  st == FRAME_STATE_PRESET);
    set_obj_visible(s_f.gen_layer,     st == FRAME_STATE_GENERATING);
    set_obj_visible(s_f.preview_layer, st == FRAME_STATE_PREVIEW);

    if (st == FRAME_STATE_INFO) {
        s_f.info_hide_ms = s_f.elapsed_ms + 3500u;
    } else if (st == FRAME_STATE_QR) {
        refresh_qr_ui();
    } else if (st == FRAME_STATE_RECORDING) {
        lv_label_set_text(s_f.rec_lbl,
                          s_f.rec_tap_mode ? "正在收音 · 轻点完成" : "正在收音 · 松手识别");
    } else if (st == FRAME_STATE_RECOGNIZING) {
        lv_label_set_text(s_f.rec_lbl, "识别语音中...");
    } else if (st == FRAME_STATE_PRESET) {
        refresh_preset_ui();
    } else if (st == FRAME_STATE_GENERATING) {
        refresh_gen_ui();
    }

    if (st == FRAME_STATE_VIEW || st == FRAME_STATE_PREVIEW) {
        sync_art_display(false);
    }
}

static void show_error_toast(const char *msg)
{
    if (!s_f.err_pill || !s_f.err_lbl) return;
    lv_label_set_text(s_f.err_lbl, (msg && msg[0]) ? msg : "操作失败");
    set_obj_visible(s_f.err_pill, true);
    s_f.error_hide_ms = s_f.elapsed_ms + 3500u;
    orb_feedback(ORB_FB_WARN, s_f.err_pill);
}

static void start_voice_recording(bool tap_mode)
{
    free_preview_buffers();
    s_f.rec_tap_mode = tap_mode;
    s_f.mic_level    = 0.25f;
    s_f.mic_smooth   = 0.25f;
    enter_state(FRAME_STATE_RECORDING);
    orb_feedback(ORB_FB_TICK, s_f.rec_core);
    const orb_frame_backend_t *be = get_backend();
    if (be && be->start_record) {
        be->start_record(be->user_data);
    }
}

/* ============================================================================
 * Event Callbacks
 * ============================================================================ */

static void art_touch_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    /* ---- Viewing & Recording Hold/Tap ---- */
    if (s_f.state == FRAME_STATE_VIEW || s_f.state == FRAME_STATE_RECORDING) {
        if (code == LV_EVENT_PRESSED) {
            s_f.touch_down = true;
            s_f.touch_moved = false;
            s_f.long_press_fired = false;
            s_f.down_x = pt.x;
            s_f.down_y = pt.y;
            s_f.down_ms = s_f.elapsed_ms;
        } else if (code == LV_EVENT_PRESSING && s_f.touch_down) {
            int32_t dx = pt.x - s_f.down_x;
            int32_t dy = pt.y - s_f.down_y;
            if (dx * dx + dy * dy > 22 * 22) {
                s_f.touch_moved = true;
            }
            if (!s_f.long_press_fired && !s_f.touch_moved &&
                s_f.state == FRAME_STATE_VIEW &&
                (s_f.elapsed_ms - s_f.down_ms) >= 480u) {
                s_f.long_press_fired = true;
                start_voice_recording(false);
            }
        } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
            if (!s_f.touch_down) return;
            s_f.touch_down = false;
            if (s_f.state == FRAME_STATE_RECORDING) {
                /* In tap-mode (opened from HUD button), ignore press-lost/drags; finish on clean tap */
                if (!s_f.rec_tap_mode || (code == LV_EVENT_RELEASED && !s_f.touch_moved)) {
                    enter_state(FRAME_STATE_RECOGNIZING);
                    orb_feedback(ORB_FB_TICK, s_f.rec_core);
                    const orb_frame_backend_t *be = get_backend();
                    if (be && be->stop_record) be->stop_record(be->user_data);
                }
            } else if (!s_f.touch_moved && !s_f.long_press_fired &&
                       (s_f.elapsed_ms - s_f.down_ms) < 480u &&
                       code == LV_EVENT_RELEASED) {
                enter_state(FRAME_STATE_INFO);
                orb_feedback(ORB_FB_TICK, s_f.btn_voice);
            }
        }
    }
}

static void info_backdrop_click_cb(lv_event_t *e)
{
    if (lv_event_get_target_obj(e) == s_f.info_layer) {
        enter_state(FRAME_STATE_VIEW);
    }
}

static void btn_voice_click_cb(lv_event_t *e)
{
    (void)e;
    s_f.touch_down = false;
    s_f.touch_moved = false;
    s_f.long_press_fired = false;
    start_voice_recording(true);
}

static void btn_qr_click_cb(lv_event_t *e)
{
    (void)e;
    orb_feedback(ORB_FB_TICK, s_f.btn_qr);
    enter_state(FRAME_STATE_QR);
}

static void qr_dismiss_cb(lv_event_t *e)
{
    (void)e;
    enter_state(FRAME_STATE_VIEW);
}

static void preset_step(int delta)
{
    s_f.preset_idx = (s_f.preset_idx + delta + ORB_FRAME_PRESET_COUNT) % ORB_FRAME_PRESET_COUNT;
    refresh_preset_ui();
    orb_feedback(ORB_FB_TICK, s_f.preset_orb);
}

static void preset_touch_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (code == LV_EVENT_PRESSED) {
        s_f.preset_dragging = true;
        s_f.preset_down_x = pt.x;
        s_f.preset_down_y = pt.y;
    } else if (code == LV_EVENT_RELEASED && s_f.preset_dragging) {
        s_f.preset_dragging = false;
        int32_t dx = pt.x - s_f.preset_down_x;
        int32_t dy = pt.y - s_f.preset_down_y;
        if (abs(dx) >= 32 && abs(dx) > abs(dy)) {
            preset_step(dx < 0 ? 1 : -1);
        } else if (abs(dx) < 16 && abs(dy) < 16) {
            /* Subtle edge taps also cycle presets cleanly */
            if (pt.x < 105 && pt.y > 140 && pt.y < 320) preset_step(-1);
            else if (pt.x > 360 && pt.y > 140 && pt.y < 320) preset_step(1);
        }
    } else if (code == LV_EVENT_PRESS_LOST) {
        s_f.preset_dragging = false;
    }
}

static void preset_generate_cb(lv_event_t *e)
{
    (void)e;
    free_preview_buffers();
    const orb_frame_preset_info_t *p = orb_frame_preset_get(s_f.preset_idx);
    s_f.gen_pct = 0;
    snprintf(s_f.gen_stage, sizeof(s_f.gen_stage), "启动生图...");
    s_f.gen_spin_deg = 0.0f;
    orb_feedback(ORB_FB_TICK, s_f.preset_gen_btn);
    enter_state(FRAME_STATE_GENERATING);

    const orb_frame_backend_t *be = get_backend();
    if (be && be->generate) {
        be->generate(s_f.asr_text, p->id, be->user_data);
    }
}

static void preview_keep_cb(lv_event_t *e)
{
    (void)e;
    if (!s_f.preview_jpeg || s_f.preview_jpeg_len == 0) {
        enter_state(FRAME_STATE_VIEW);
        return;
    }

    orb_media_err_t err = orb_media_save_current_single(&s_f.preview_meta,
                                                        s_f.preview_jpeg,
                                                        s_f.preview_jpeg_len);
    if (err == ORB_MEDIA_OK) {
        if (s_f.player) {
            (void)orb_frame_player_load_orbm(s_f.player, ORB_MEDIA_CURRENT_PATH);
        }
        orb_feedback(ORB_FB_SUCCESS, s_f.preview_keep_btn);
    } else {
        /* Keep in-memory image active even if FS write failed */
        if (s_f.player) {
            (void)orb_frame_player_load_jpeg_mem(s_f.player, s_f.preview_jpeg, s_f.preview_jpeg_len);
        }
        show_error_toast("写入存储失败");
    }

    free_preview_buffers();
    enter_state(FRAME_STATE_VIEW);
    sync_art_display(true);
}

static void preview_touch_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (code == LV_EVENT_PRESSED) {
        s_f.preview_dragging = true;
        s_f.preview_down_x = pt.x;
        s_f.preview_down_y = pt.y;
    } else if (code == LV_EVENT_RELEASED && s_f.preview_dragging) {
        s_f.preview_dragging = false;
        int32_t dx = pt.x - s_f.preview_down_x;
        int32_t dy = pt.y - s_f.preview_down_y;
        /* Right swipe discards preview and restores previous artwork */
        if (dx >= 32 && dx * 10 > abs(dy) * 12) {
            free_preview_buffers();
            orb_feedback(ORB_FB_TICK, NULL);
            enter_state(FRAME_STATE_VIEW);
            sync_art_display(true);
        }
    } else if (code == LV_EVENT_PRESS_LOST) {
        s_f.preview_dragging = false;
    }
}

/* ============================================================================
 * UI Builders (Circular-First, Pure Black + Sunset Coral Accent)
 * ============================================================================ */

static lv_obj_t *make_circle_btn(lv_obj_t *parent, int32_t size, int32_t cx, int32_t cy,
                                 uint32_t bg_hex, uint32_t border_hex, lv_event_cb_t cb)
{
    lv_obj_t *btn = lv_obj_create(parent);
    orb_theme_style_clean(btn);
    lv_obj_set_size(btn, size, size);
    lv_obj_set_pos(btn, cx - size / 2, cy - size / 2);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(btn, orb_color_hex(bg_hex), 0);
    lv_obj_set_style_bg_opa(btn, 0xE0, 0);
    lv_obj_set_style_border_width(btn, 2, 0);
    lv_obj_set_style_border_color(btn, orb_color_hex(border_hex), 0);
    lv_obj_set_style_border_opa(btn, 0xD8, 0);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);
    return btn;
}

static void draw_btn_voice_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target_obj(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    int32_t cx = (a.x1 + a.x2) / 2;
    int32_t cy = (a.y1 + a.y2) / 2;

    /* Minimalist capsule microphone matching the recording overlay */
    lv_draw_rect_dsc_t rect;
    lv_draw_rect_dsc_init(&rect);
    rect.bg_color = orb_color_hex(0xFFFFFF);
    rect.bg_opa = LV_OPA_COVER;
    rect.radius = LV_RADIUS_CIRCLE;
    lv_area_t cap = { cx - 6, cy - 16, cx + 6, cy + 2 };
    lv_draw_rect(layer, &rect, &cap);

    /* U-shaped pickup cup in warm sunset gold */
    lv_draw_arc_dsc_t arc;
    lv_draw_arc_dsc_init(&arc);
    arc.color = orb_color_hex(ORB_ACCENT_FRAME_2);
    arc.width = 3;
    arc.radius = 12;
    arc.rounded = 1;
    arc.opa = LV_OPA_COVER;
    arc.center.x = cx;
    arc.center.y = cy - 2;
    arc.start_angle = 15;
    arc.end_angle = 165;
    lv_draw_arc(layer, &arc);

    /* Stem + base */
    lv_draw_line_dsc_t ln;
    lv_draw_line_dsc_init(&ln);
    ln.color = orb_color_hex(ORB_ACCENT_FRAME_2);
    ln.width = 3;
    ln.round_start = 1;
    ln.round_end = 1;
    ln.p1.x = cx;     ln.p1.y = cy + 10;
    ln.p2.x = cx;     ln.p2.y = cy + 16;
    lv_draw_line(layer, &ln);

    ln.p1.x = cx - 7; ln.p1.y = cy + 16;
    ln.p2.x = cx + 7; ln.p2.y = cy + 16;
    lv_draw_line(layer, &ln);
}

static void draw_btn_qr_cb(lv_event_t *e)
{
    lv_obj_t *obj = lv_event_get_target_obj(e);
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    int32_t cx = (a.x1 + a.x2) / 2;
    int32_t cy = (a.y1 + a.y2) / 2;

    /* 3 crisp hollow finder squares + coral bottom-right accent */
    lv_draw_rect_dsc_t box;
    lv_draw_rect_dsc_init(&box);
    box.bg_opa = LV_OPA_TRANSP;
    box.border_color = orb_color_hex(0xFFFFFF);
    box.border_width = 2;
    box.border_opa = LV_OPA_COVER;
    box.radius = 3;

    const int32_t s = 11;
    const int32_t g = 3;
    lv_area_t tl = { cx - g - s, cy - g - s, cx - g, cy - g };
    lv_area_t tr = { cx + g,     cy - g - s, cx + g + s, cy - g };
    lv_area_t bl = { cx - g - s, cy + g,     cx - g, cy + g + s };
    lv_draw_rect(layer, &box, &tl);
    lv_draw_rect(layer, &box, &tr);
    lv_draw_rect(layer, &box, &bl);

    /* Center dots inside finder squares */
    lv_draw_rect_dsc_t dot;
    lv_draw_rect_dsc_init(&dot);
    dot.bg_color = orb_color_hex(0xFFFFFF);
    dot.bg_opa = LV_OPA_COVER;
    dot.radius = 1;
    lv_area_t c1 = { tl.x1 + 4, tl.y1 + 4, tl.x2 - 4, tl.y2 - 4 };
    lv_area_t c2 = { tr.x1 + 4, tr.y1 + 4, tr.x2 - 4, tr.y2 - 4 };
    lv_area_t c3 = { bl.x1 + 4, bl.y1 + 4, bl.x2 - 4, bl.y2 - 4 };
    lv_draw_rect(layer, &dot, &c1);
    lv_draw_rect(layer, &dot, &c2);
    lv_draw_rect(layer, &dot, &c3);

    /* Bottom-right data modules (accented in coral) */
    dot.radius = 2;
    dot.bg_color = orb_color_hex(ORB_ACCENT_FRAME_1);
    lv_area_t br1 = { cx + g + 1, cy + g + 1, cx + g + 5, cy + g + 5 };
    lv_area_t br2 = { cx + g + 7, cy + g + 7, cx + g + 11, cy + g + 11 };
    lv_draw_rect(layer, &dot, &br1);
    lv_draw_rect(layer, &dot, &br2);
    dot.bg_color = orb_color_hex(0xFFFFFF);
    lv_area_t br3 = { cx + g + 7, cy + g + 1, cx + g + 11, cy + g + 5 };
    lv_draw_rect(layer, &dot, &br3);
}

static lv_obj_t *make_info_caption(lv_obj_t *parent, int32_t cx, int32_t cy, const char *text)
{
    lv_obj_t *pill = lv_obj_create(parent);
    orb_theme_style_clean(pill);
    lv_obj_set_size(pill, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(pill, 12, 0);
    lv_obj_set_style_pad_ver(pill, 3, 0);
    lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(pill, orb_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(pill, 0x8C, 0);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *lbl = lv_label_create(pill);
    lv_obj_set_style_text_font(lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(lbl, orb_color_hex(0xFFFFFF), 0);
    lv_label_set_text(lbl, text);

    lv_obj_align(pill, LV_ALIGN_TOP_MID, cx - ORB_SCREEN_W / 2, cy);
    return lbl;
}

static void build_info_overlay(lv_obj_t *parent)
{
    s_f.info_layer = lv_obj_create(parent);
    orb_theme_style_clean(s_f.info_layer);
    lv_obj_set_size(s_f.info_layer, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_set_style_bg_color(s_f.info_layer, orb_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_f.info_layer, 0x58, 0);
    lv_obj_add_flag(s_f.info_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_f.info_layer, info_backdrop_click_cb, LV_EVENT_CLICKED, NULL);

    /* Two balanced circular glass buttons centered horizontally inside the lower circular chord */
    const int32_t btn_cy = 312;
    const int32_t left_cx  = 162;
    const int32_t right_cx = 304;

    /* 1. Voice-to-Image AI Generation (Left) */
    s_f.btn_voice = make_circle_btn(s_f.info_layer, 78, left_cx, btn_cy,
                                    0x261512, ORB_ACCENT_FRAME_1, btn_voice_click_cb);
    lv_obj_add_event_cb(s_f.btn_voice, draw_btn_voice_cb, LV_EVENT_DRAW_MAIN_END, NULL);
    (void)make_info_caption(s_f.info_layer, left_cx, btn_cy + 48, "语音生图");

    /* 2. LAN Upload QR Code (Right) */
    s_f.btn_qr = make_circle_btn(s_f.info_layer, 78, right_cx, btn_cy,
                                 0x16161E, 0x7A7A90, btn_qr_click_cb);
    lv_obj_add_event_cb(s_f.btn_qr, draw_btn_qr_cb, LV_EVENT_DRAW_MAIN_END, NULL);
    (void)make_info_caption(s_f.info_layer, right_cx, btn_cy + 48, "扫码传图");

    lv_obj_add_flag(s_f.info_layer, LV_OBJ_FLAG_HIDDEN);
}

static void build_qr_overlay(lv_obj_t *parent)
{
    s_f.qr_layer = lv_obj_create(parent);
    orb_theme_style_clean(s_f.qr_layer);
    lv_obj_set_size(s_f.qr_layer, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_set_style_bg_color(s_f.qr_layer, orb_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_f.qr_layer, 0xD8, 0);
    lv_obj_add_flag(s_f.qr_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_f.qr_layer, qr_dismiss_cb, LV_EVENT_CLICKED, NULL);

    /* Real QR card */
    s_f.qr_card = lv_obj_create(s_f.qr_layer);
    orb_theme_style_clean(s_f.qr_card);
    lv_obj_set_size(s_f.qr_card, 212, 212);
    lv_obj_set_style_radius(s_f.qr_card, 22, 0);
    lv_obj_set_style_bg_color(s_f.qr_card, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_f.qr_card, LV_OPA_COVER, 0);
    lv_obj_align(s_f.qr_card, LV_ALIGN_CENTER, 0, -24);
    lv_obj_remove_flag(s_f.qr_card, LV_OBJ_FLAG_CLICKABLE);

#if LV_USE_QRCODE
    s_f.qr_widget = lv_qrcode_create(s_f.qr_card);
    lv_qrcode_set_size(s_f.qr_widget, 184);
    lv_qrcode_set_dark_color(s_f.qr_widget, orb_color_hex(0x000000));
    lv_qrcode_set_light_color(s_f.qr_widget, orb_color_hex(0xFFFFFF));
    lv_obj_center(s_f.qr_widget);
#endif

    /* Placeholder card when no upload URL has been pushed yet */
    s_f.qr_placeholder = lv_obj_create(s_f.qr_layer);
    orb_theme_style_clean(s_f.qr_placeholder);
    lv_obj_set_size(s_f.qr_placeholder, 188, 188);
    lv_obj_set_style_radius(s_f.qr_placeholder, 24, 0);
    lv_obj_set_style_bg_color(s_f.qr_placeholder, orb_color_hex(ORB_COLOR_SURFACE_HEX), 0);
    lv_obj_set_style_bg_opa(s_f.qr_placeholder, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_f.qr_placeholder, 2, 0);
    lv_obj_set_style_border_color(s_f.qr_placeholder, orb_color_hex(ORB_ACCENT_FRAME_1), 0);
    lv_obj_set_style_border_opa(s_f.qr_placeholder, 0x88, 0);
    lv_obj_align(s_f.qr_placeholder, LV_ALIGN_CENTER, 0, -24);
    lv_obj_remove_flag(s_f.qr_placeholder, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *ph_txt = lv_label_create(s_f.qr_placeholder);
    lv_obj_set_style_text_font(ph_txt, ORB_FONT_TITLE, 0);
    lv_obj_set_style_text_color(ph_txt, orb_color_hex(ORB_ACCENT_FRAME_2), 0);
    lv_label_set_text(ph_txt, "QR");
    lv_obj_center(ph_txt);

    s_f.qr_title = lv_label_create(s_f.qr_layer);
    lv_obj_set_style_text_font(s_f.qr_title, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_f.qr_title, orb_color_hex(0xFFFFFF), 0);
    lv_obj_align(s_f.qr_title, LV_ALIGN_CENTER, 0, 108);

    s_f.qr_url_lbl = lv_label_create(s_f.qr_layer);
    lv_obj_set_style_text_font(s_f.qr_url_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_f.qr_url_lbl, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    lv_obj_set_width(s_f.qr_url_lbl, 290);
    lv_label_set_long_mode(s_f.qr_url_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_f.qr_url_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_f.qr_url_lbl, LV_ALIGN_CENTER, 0, 140);

    lv_obj_add_flag(s_f.qr_layer, LV_OBJ_FLAG_HIDDEN);
}

static void build_recording_overlay(lv_obj_t *parent)
{
    s_f.rec_layer = lv_obj_create(parent);
    orb_theme_style_clean(s_f.rec_layer);
    lv_obj_set_size(s_f.rec_layer, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_set_style_bg_color(s_f.rec_layer, orb_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_f.rec_layer, 0xCC, 0);
    lv_obj_remove_flag(s_f.rec_layer, LV_OBJ_FLAG_CLICKABLE);

    /* Expanding coral halo reacting to mic volume */
    s_f.rec_halo_outer = lv_obj_create(s_f.rec_layer);
    orb_theme_style_clean(s_f.rec_halo_outer);
    lv_obj_set_size(s_f.rec_halo_outer, 180, 180);
    lv_obj_set_style_radius(s_f.rec_halo_outer, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_f.rec_halo_outer, orb_color_hex(ORB_ACCENT_FRAME_1), 0);
    lv_obj_set_style_bg_opa(s_f.rec_halo_outer, 0x38, 0);
    lv_obj_set_style_border_width(s_f.rec_halo_outer, 2, 0);
    lv_obj_set_style_border_color(s_f.rec_halo_outer, orb_color_hex(ORB_ACCENT_FRAME_2), 0);
    lv_obj_set_style_border_opa(s_f.rec_halo_outer, 0x80, 0);
    lv_obj_align(s_f.rec_halo_outer, LV_ALIGN_CENTER, 0, -24);
    lv_obj_remove_flag(s_f.rec_halo_outer, LV_OBJ_FLAG_CLICKABLE);

    /* Volume progress arc */
    s_f.rec_arc = lv_arc_create(s_f.rec_layer);
    orb_theme_style_clean(s_f.rec_arc);
    lv_obj_set_size(s_f.rec_arc, 152, 152);
    lv_obj_align(s_f.rec_arc, LV_ALIGN_CENTER, 0, -24);
    lv_arc_set_rotation(s_f.rec_arc, 270);
    lv_arc_set_bg_angles(s_f.rec_arc, 0, 360);
    lv_arc_set_range(s_f.rec_arc, 0, 100);
    lv_arc_set_value(s_f.rec_arc, 45);
    lv_obj_remove_style(s_f.rec_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_f.rec_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_f.rec_arc, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_f.rec_arc, orb_color_hex(0x2A2226), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_f.rec_arc, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_f.rec_arc, orb_color_hex(ORB_ACCENT_FRAME_2), LV_PART_INDICATOR);

    /* Luminous coral mic core */
    s_f.rec_core = lv_obj_create(s_f.rec_layer);
    orb_theme_style_clean(s_f.rec_core);
    lv_obj_set_size(s_f.rec_core, 104, 104);
    lv_obj_set_style_radius(s_f.rec_core, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_f.rec_core, orb_color_hex(ORB_ACCENT_FRAME_1), 0);
    lv_obj_set_style_bg_grad_color(s_f.rec_core, orb_color_hex(ORB_ACCENT_FRAME_3), 0);
    lv_obj_set_style_bg_grad_dir(s_f.rec_core, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(s_f.rec_core, LV_OPA_COVER, 0);
    lv_obj_align(s_f.rec_core, LV_ALIGN_CENTER, 0, -24);
    lv_obj_remove_flag(s_f.rec_core, LV_OBJ_FLAG_CLICKABLE);

    /* Minimalist vector microphone glyph inside core */
    lv_obj_t *mic_cap = lv_obj_create(s_f.rec_core);
    orb_theme_style_clean(mic_cap);
    lv_obj_set_size(mic_cap, 20, 32);
    lv_obj_set_style_radius(mic_cap, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(mic_cap, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(mic_cap, LV_OPA_COVER, 0);
    lv_obj_align(mic_cap, LV_ALIGN_CENTER, 0, -8);
    lv_obj_remove_flag(mic_cap, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *mic_cup = lv_arc_create(s_f.rec_core);
    orb_theme_style_clean(mic_cup);
    lv_obj_set_size(mic_cup, 36, 36);
    lv_obj_align(mic_cup, LV_ALIGN_CENTER, 0, -2);
    lv_arc_set_bg_angles(mic_cup, 15, 165);
    lv_arc_set_angles(mic_cup, 15, 165);
    lv_obj_remove_style(mic_cup, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(mic_cup, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(mic_cup, 3, LV_PART_MAIN);
    lv_obj_set_style_arc_color(mic_cup, orb_color_hex(0xFFFFFF), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(mic_cup, 0, LV_PART_INDICATOR);

    lv_obj_t *mic_stem = lv_obj_create(s_f.rec_core);
    orb_theme_style_clean(mic_stem);
    lv_obj_set_size(mic_stem, 3, 12);
    lv_obj_set_style_bg_color(mic_stem, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(mic_stem, LV_OPA_COVER, 0);
    lv_obj_align(mic_stem, LV_ALIGN_CENTER, 0, 20);
    lv_obj_remove_flag(mic_stem, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *mic_base = lv_obj_create(s_f.rec_core);
    orb_theme_style_clean(mic_base);
    lv_obj_set_size(mic_base, 20, 3);
    lv_obj_set_style_radius(mic_base, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(mic_base, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(mic_base, LV_OPA_COVER, 0);
    lv_obj_align(mic_base, LV_ALIGN_CENTER, 0, 26);
    lv_obj_remove_flag(mic_base, LV_OBJ_FLAG_CLICKABLE);

    /* 5 dynamic symmetric volume pill bars */
    for (int i = 0; i < 5; i++) {
        s_f.rec_bars[i] = lv_obj_create(s_f.rec_layer);
        orb_theme_style_clean(s_f.rec_bars[i]);
        lv_obj_set_size(s_f.rec_bars[i], 6, 16);
        lv_obj_set_style_radius(s_f.rec_bars[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_f.rec_bars[i],
                                  orb_color_hex(i == 2 ? 0xFFFFFF : ORB_ACCENT_FRAME_2), 0);
        lv_obj_set_style_bg_opa(s_f.rec_bars[i], LV_OPA_COVER, 0);
        lv_obj_align(s_f.rec_bars[i], LV_ALIGN_CENTER, (i - 2) * 16, 92);
        lv_obj_remove_flag(s_f.rec_bars[i], LV_OBJ_FLAG_CLICKABLE);
    }

    s_f.rec_lbl = lv_label_create(s_f.rec_layer);
    lv_obj_set_style_text_font(s_f.rec_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_f.rec_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_opa(s_f.rec_lbl, 0xE8, 0);
    lv_label_set_text(s_f.rec_lbl, "正在收音 · 松手识别");
    lv_obj_align(s_f.rec_lbl, LV_ALIGN_CENTER, 0, 140);

    lv_obj_add_flag(s_f.rec_layer, LV_OBJ_FLAG_HIDDEN);
}

static void build_preset_overlay(lv_obj_t *parent)
{
    s_f.preset_layer = lv_obj_create(parent);
    orb_theme_style_clean(s_f.preset_layer);
    lv_obj_set_size(s_f.preset_layer, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_set_style_bg_color(s_f.preset_layer, orb_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_f.preset_layer, 0xE8, 0);
    lv_obj_add_flag(s_f.preset_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_f.preset_layer, preset_touch_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_f.preset_layer, preset_touch_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_f.preset_layer, preset_touch_cb, LV_EVENT_PRESS_LOST, NULL);

    /* Top recognized speech quote card (safely inside circular top chord) */
    lv_obj_t *qcard = lv_obj_create(s_f.preset_layer);
    orb_theme_style_clean(qcard);
    lv_obj_set_size(qcard, 276, 68);
    lv_obj_set_style_radius(qcard, 18, 0);
    lv_obj_set_style_bg_color(qcard, orb_color_hex(ORB_COLOR_SURFACE_HEX), 0);
    lv_obj_set_style_bg_opa(qcard, 0xE0, 0);
    lv_obj_set_style_border_width(qcard, 1, 0);
    lv_obj_set_style_border_color(qcard, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_opa(qcard, 0x24, 0);
    lv_obj_set_style_pad_hor(qcard, 14, 0);
    lv_obj_set_style_pad_ver(qcard, 8, 0);
    lv_obj_align(qcard, LV_ALIGN_TOP_MID, 0, 52);
    lv_obj_remove_flag(qcard, LV_OBJ_FLAG_CLICKABLE);

    s_f.preset_quote_lbl = lv_label_create(qcard);
    lv_obj_set_style_text_font(s_f.preset_quote_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_f.preset_quote_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_width(s_f.preset_quote_lbl, 246);
    lv_obj_set_height(s_f.preset_quote_lbl, 52);
    lv_label_set_long_mode(s_f.preset_quote_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_f.preset_quote_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(s_f.preset_quote_lbl);

    /* Center luminous preset style emblem */
    s_f.preset_orb = lv_obj_create(s_f.preset_layer);
    orb_theme_style_clean(s_f.preset_orb);
    lv_obj_set_size(s_f.preset_orb, 108, 108);
    lv_obj_set_style_radius(s_f.preset_orb, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_f.preset_orb, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_grad_dir(s_f.preset_orb, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_border_width(s_f.preset_orb, 3, 0);
    lv_obj_set_style_border_opa(s_f.preset_orb, 0xAA, 0);
    lv_obj_align(s_f.preset_orb, LV_ALIGN_CENTER, 0, -24);
    lv_obj_remove_flag(s_f.preset_orb, LV_OBJ_FLAG_CLICKABLE);

    s_f.preset_orb_inner = lv_obj_create(s_f.preset_orb);
    orb_theme_style_clean(s_f.preset_orb_inner);
    lv_obj_set_size(s_f.preset_orb_inner, 44, 44);
    lv_obj_set_style_radius(s_f.preset_orb_inner, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_f.preset_orb_inner, 0x66, 0);
    lv_obj_align(s_f.preset_orb_inner, LV_ALIGN_TOP_LEFT, 16, 14);
    lv_obj_remove_flag(s_f.preset_orb_inner, LV_OBJ_FLAG_CLICKABLE);

    /* Left/right subtle swipe cues */
    lv_obj_t *chev_l = lv_label_create(s_f.preset_layer);
    lv_obj_set_style_text_font(chev_l, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(chev_l, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_opa(chev_l, 0x55, 0);
    lv_label_set_text(chev_l, "<");
    lv_obj_align(chev_l, LV_ALIGN_LEFT_MID, 54, -24);

    lv_obj_t *chev_r = lv_label_create(s_f.preset_layer);
    lv_obj_set_style_text_font(chev_r, ORB_FONT_SUBTITLE, 0);
    lv_obj_set_style_text_color(chev_r, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_opa(chev_r, 0x55, 0);
    lv_label_set_text(chev_r, ">");
    lv_obj_align(chev_r, LV_ALIGN_RIGHT_MID, -54, -24);

    /* Preset title + subtitle */
    s_f.preset_name_lbl = lv_label_create(s_f.preset_layer);
    lv_obj_set_style_text_font(s_f.preset_name_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_f.preset_name_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_align(s_f.preset_name_lbl, LV_ALIGN_CENTER, 0, 48);

    s_f.preset_sub_lbl = lv_label_create(s_f.preset_layer);
    lv_obj_set_style_text_font(s_f.preset_sub_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_f.preset_sub_lbl, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);
    lv_obj_align(s_f.preset_sub_lbl, LV_ALIGN_CENTER, 0, 76);

    /* 6 Pagination dots */
    lv_obj_t *dot_row = lv_obj_create(s_f.preset_layer);
    orb_theme_style_clean(dot_row);
    lv_obj_set_size(dot_row, LV_SIZE_CONTENT, 12);
    lv_obj_set_layout(dot_row, LV_LAYOUT_FLEX);
    lv_obj_set_flex_flow(dot_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(dot_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(dot_row, 8, 0);
    lv_obj_align(dot_row, LV_ALIGN_CENTER, 0, 108);
    lv_obj_remove_flag(dot_row, LV_OBJ_FLAG_CLICKABLE);

    for (int i = 0; i < ORB_FRAME_PRESET_COUNT; i++) {
        s_f.preset_dots[i] = lv_obj_create(dot_row);
        orb_theme_style_clean(s_f.preset_dots[i]);
        lv_obj_set_size(s_f.preset_dots[i], 8, 8);
        lv_obj_set_style_radius(s_f.preset_dots[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(s_f.preset_dots[i], orb_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(s_f.preset_dots[i], 0x45, 0);
    }

    /* Bottom primary Generate pill: horizontal coral->pink gradient rendered via a
     * tiny 168x1 native RGB565 tiled bg_image (avoids LV_GRAD_DIR_HOR which relies
     * on disabled LV_DRAW_SW_SUPPORT_RGB888 in LVGL 9.5). */
    static uint16_t s_gen_btn_grad_row[168];
    static lv_image_dsc_t s_gen_btn_grad_dsc;
    if (s_gen_btn_grad_dsc.header.w == 0) {
        const int r0 = (ORB_ACCENT_FRAME_1 >> 16) & 0xFF;
        const int g0 = (ORB_ACCENT_FRAME_1 >> 8)  & 0xFF;
        const int b0 = (ORB_ACCENT_FRAME_1)       & 0xFF;
        const int r1 = 0xFF, g1 = 0x5E, b1 = 0x7E;
        for (int x = 0; x < 168; x++) {
            uint8_t r = (uint8_t)(r0 + ((r1 - r0) * x + 83) / 167);
            uint8_t g = (uint8_t)(g0 + ((g1 - g0) * x + 83) / 167);
            uint8_t b = (uint8_t)(b0 + ((b1 - b0) * x + 83) / 167);
            s_gen_btn_grad_row[x] = lv_color_to_u16(lv_color_make(r, g, b));
        }
        s_gen_btn_grad_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
        s_gen_btn_grad_dsc.header.cf     = LV_COLOR_FORMAT_RGB565;
        s_gen_btn_grad_dsc.header.w      = 168;
        s_gen_btn_grad_dsc.header.h      = 1;
        s_gen_btn_grad_dsc.header.stride = 168 * sizeof(uint16_t);
        s_gen_btn_grad_dsc.data_size     = sizeof(s_gen_btn_grad_row);
        s_gen_btn_grad_dsc.data          = (const uint8_t *)s_gen_btn_grad_row;
    }

    s_f.preset_gen_btn = lv_obj_create(s_f.preset_layer);
    orb_theme_style_clean(s_f.preset_gen_btn);
    lv_obj_set_size(s_f.preset_gen_btn, 168, 48);
    lv_obj_set_style_radius(s_f.preset_gen_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_clip_corner(s_f.preset_gen_btn, true, 0);
    lv_obj_set_style_bg_color(s_f.preset_gen_btn, orb_color_hex(ORB_ACCENT_FRAME_1), 0);
    lv_obj_set_style_bg_opa(s_f.preset_gen_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_image_src(s_f.preset_gen_btn, &s_gen_btn_grad_dsc, 0);
    lv_obj_set_style_bg_image_tiled(s_f.preset_gen_btn, true, 0);
    lv_obj_set_style_bg_image_opa(s_f.preset_gen_btn, LV_OPA_COVER, 0);
    lv_obj_align(s_f.preset_gen_btn, LV_ALIGN_BOTTOM_MID, 0, -44);
    lv_obj_add_flag(s_f.preset_gen_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_f.preset_gen_btn, preset_generate_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *glbl = lv_label_create(s_f.preset_gen_btn);
    lv_obj_set_style_text_font(glbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(glbl, orb_color_hex(0xFFFFFF), 0);
    lv_label_set_text(glbl, "轻点生成");
    lv_obj_center(glbl);

    lv_obj_add_flag(s_f.preset_layer, LV_OBJ_FLAG_HIDDEN);
}

static void build_generating_overlay(lv_obj_t *parent)
{
    s_f.gen_layer = lv_obj_create(parent);
    orb_theme_style_clean(s_f.gen_layer);
    lv_obj_set_size(s_f.gen_layer, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_set_style_bg_color(s_f.gen_layer, orb_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(s_f.gen_layer, 0xF0, 0);
    lv_obj_remove_flag(s_f.gen_layer, LV_OBJ_FLAG_CLICKABLE);

    /* Outer subtle progress ring */
    s_f.gen_arc_bg = lv_arc_create(s_f.gen_layer);
    orb_theme_style_clean(s_f.gen_arc_bg);
    lv_obj_set_size(s_f.gen_arc_bg, 224, 224);
    lv_obj_align(s_f.gen_arc_bg, LV_ALIGN_CENTER, 0, -18);
    lv_arc_set_rotation(s_f.gen_arc_bg, 270);
    lv_arc_set_bg_angles(s_f.gen_arc_bg, 0, 360);
    lv_arc_set_range(s_f.gen_arc_bg, 0, 100);
    lv_arc_set_value(s_f.gen_arc_bg, 0);
    lv_obj_remove_style(s_f.gen_arc_bg, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_width(s_f.gen_arc_bg, 6, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_f.gen_arc_bg, orb_color_hex(0x1C1C24), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_f.gen_arc_bg, 6, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_f.gen_arc_bg, orb_color_hex(ORB_ACCENT_FRAME_1), LV_PART_INDICATOR);

    /* Inner spinning orbital comet arc */
    s_f.gen_arc = lv_arc_create(s_f.gen_layer);
    orb_theme_style_clean(s_f.gen_arc);
    lv_obj_set_size(s_f.gen_arc, 196, 196);
    lv_obj_align(s_f.gen_arc, LV_ALIGN_CENTER, 0, -18);
    lv_arc_set_bg_angles(s_f.gen_arc, 0, 360);
    lv_arc_set_angles(s_f.gen_arc, 0, 95);
    lv_obj_remove_style(s_f.gen_arc, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_opa(s_f.gen_arc, 0, LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_f.gen_arc, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_f.gen_arc, orb_color_hex(ORB_ACCENT_FRAME_2), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_f.gen_arc, true, LV_PART_INDICATOR);

    /* Thin large display percentage numeral */
    s_f.gen_pct_lbl = lv_label_create(s_f.gen_layer);
    lv_obj_set_style_text_font(s_f.gen_pct_lbl, ORB_FONT_DISPLAY, 0);
    lv_obj_set_style_text_color(s_f.gen_pct_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_label_set_text(s_f.gen_pct_lbl, "0%");
    lv_obj_align(s_f.gen_pct_lbl, LV_ALIGN_CENTER, 0, -22);

    s_f.gen_quote_lbl = lv_label_create(s_f.gen_layer);
    lv_obj_set_style_text_font(s_f.gen_quote_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_f.gen_quote_lbl, orb_color_hex(ORB_ACCENT_FRAME_2), 0);
    lv_obj_align(s_f.gen_quote_lbl, LV_ALIGN_CENTER, 0, 36);

    s_f.gen_stage_lbl = lv_label_create(s_f.gen_layer);
    lv_obj_set_style_text_font(s_f.gen_stage_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_f.gen_stage_lbl, orb_color_hex(ORB_COLOR_TEXT_SUB_HEX), 0);
    lv_obj_align(s_f.gen_stage_lbl, LV_ALIGN_CENTER, 0, 126);

    lv_obj_add_flag(s_f.gen_layer, LV_OBJ_FLAG_HIDDEN);
}

static void build_preview_overlay(lv_obj_t *parent)
{
    s_f.preview_layer = lv_obj_create(parent);
    orb_theme_style_clean(s_f.preview_layer);
    lv_obj_set_size(s_f.preview_layer, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_add_flag(s_f.preview_layer, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_f.preview_layer, preview_touch_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_f.preview_layer, preview_touch_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_f.preview_layer, preview_touch_cb, LV_EVENT_PRESS_LOST, NULL);

    /* Minimal floating Keep button + subtle discard hint */
    s_f.preview_keep_btn = lv_obj_create(s_f.preview_layer);
    orb_theme_style_clean(s_f.preview_keep_btn);
    lv_obj_set_size(s_f.preview_keep_btn, 148, 48);
    lv_obj_set_style_radius(s_f.preview_keep_btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_f.preview_keep_btn, orb_color_hex(ORB_ACCENT_FRAME_1), 0);
    lv_obj_set_style_bg_opa(s_f.preview_keep_btn, 0xF0, 0);
    lv_obj_set_style_border_width(s_f.preview_keep_btn, 1, 0);
    lv_obj_set_style_border_color(s_f.preview_keep_btn, orb_color_hex(ORB_ACCENT_FRAME_2), 0);
    lv_obj_align(s_f.preview_keep_btn, LV_ALIGN_BOTTOM_MID, 0, -68);
    lv_obj_add_flag(s_f.preview_keep_btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_f.preview_keep_btn, preview_keep_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *klbl = lv_label_create(s_f.preview_keep_btn);
    lv_obj_set_style_text_font(klbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(klbl, orb_color_hex(0xFFFFFF), 0);
    lv_label_set_text(klbl, "保留挂画");
    lv_obj_center(klbl);

    lv_obj_t *hint_bg = lv_obj_create(s_f.preview_layer);
    orb_theme_style_clean(hint_bg);
    lv_obj_set_size(hint_bg, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(hint_bg, 14, 0);
    lv_obj_set_style_pad_ver(hint_bg, 4, 0);
    lv_obj_set_style_radius(hint_bg, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(hint_bg, orb_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(hint_bg, 0x99, 0);
    lv_obj_align(hint_bg, LV_ALIGN_BOTTOM_MID, 0, -28);
    lv_obj_remove_flag(hint_bg, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *hint = lv_label_create(hint_bg);
    lv_obj_set_style_text_font(hint, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(hint, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_opa(hint, 0xE0, 0);
    lv_label_set_text(hint, "右滑放弃");

    lv_obj_add_flag(s_f.preview_layer, LV_OBJ_FLAG_HIDDEN);
}

static void build_error_toast(lv_obj_t *parent)
{
    s_f.err_pill = lv_obj_create(parent);
    orb_theme_style_clean(s_f.err_pill);
    lv_obj_set_size(s_f.err_pill, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(s_f.err_pill, 256, 0);
    lv_obj_set_style_pad_hor(s_f.err_pill, 18, 0);
    lv_obj_set_style_pad_ver(s_f.err_pill, 10, 0);
    lv_obj_set_style_radius(s_f.err_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_f.err_pill, orb_color_hex(0x3A141A), 0);
    lv_obj_set_style_bg_opa(s_f.err_pill, 0xEE, 0);
    lv_obj_set_style_border_width(s_f.err_pill, 1, 0);
    lv_obj_set_style_border_color(s_f.err_pill, orb_color_hex(0xFF4D5E), 0);
    lv_obj_align(s_f.err_pill, LV_ALIGN_TOP_MID, 0, 42);
    lv_obj_remove_flag(s_f.err_pill, LV_OBJ_FLAG_CLICKABLE);

    s_f.err_lbl = lv_label_create(s_f.err_pill);
    lv_obj_set_style_text_font(s_f.err_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_f.err_lbl, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_max_width(s_f.err_lbl, 220, 0);
    lv_label_set_long_mode(s_f.err_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_align(s_f.err_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_add_flag(s_f.err_pill, LV_OBJ_FLAG_HIDDEN);
}

/* ============================================================================
 * Public Backend & Push API (ui/apps/frame/orb_frame.h)
 * ============================================================================ */

void orb_frame_set_backend(const orb_frame_backend_t *backend)
{
    s_backend = backend;
}

void orb_frame_push_mic_level(float level)
{
    if (!s_f.active) return;
    if (level < 0.0f) level = 0.0f;
    if (level > 1.0f) level = 1.0f;
    s_f.mic_level = level;
}

void orb_frame_push_asr_text(const char *text)
{
    if (!s_f.active) return;
    if (s_f.state != FRAME_STATE_RECOGNIZING && s_f.state != FRAME_STATE_RECORDING) return;
    snprintf(s_f.asr_text, sizeof(s_f.asr_text), "%s", (text && text[0]) ? text : "");
    s_f.preset_idx = 0;
    enter_state(FRAME_STATE_PRESET);
    orb_feedback(ORB_FB_SUCCESS, s_f.preset_orb);
}

void orb_frame_push_gen_progress(uint8_t percent, const char *stage)
{
    if (!s_f.active || s_f.state != FRAME_STATE_GENERATING) return;
    if (percent > 100u) percent = 100u;
    s_f.gen_pct = percent;
    if (stage && stage[0]) {
        snprintf(s_f.gen_stage, sizeof(s_f.gen_stage), "%s", stage);
    }
    lv_arc_set_value(s_f.gen_arc_bg, percent);
    refresh_gen_ui();
}

void orb_frame_push_gen_result(const uint8_t *jpeg_data, size_t jpeg_size)
{
    if (!s_f.active || !jpeg_data || jpeg_size == 0) return;

    free_preview_buffers();
    s_f.preview_512 = (uint16_t *)orb_frame_psram_malloc(512u * 512u * sizeof(uint16_t));
    s_f.preview_jpeg = (uint8_t *)orb_frame_psram_malloc(jpeg_size);
    if (!s_f.preview_512 || !s_f.preview_jpeg) {
        free_preview_buffers();
        show_error_toast("内存不足，无法预览");
        enter_state(FRAME_STATE_VIEW);
        return;
    }

    if (!orb_frame_jpeg_decode_512(jpeg_data, jpeg_size, s_f.preview_512)) {
        free_preview_buffers();
        show_error_toast("图片解码失败");
        enter_state(FRAME_STATE_VIEW);
        return;
    }

    memcpy(s_f.preview_jpeg, jpeg_data, jpeg_size);
    s_f.preview_jpeg_len = jpeg_size;

    const orb_frame_preset_info_t *p = orb_frame_preset_get(s_f.preset_idx);
    orb_media_meta_defaults(&s_f.preview_meta);
    s_f.preview_meta.fx.enabled = false;
    snprintf(s_f.preview_meta.source, sizeof(s_f.preview_meta.source), "generate");
    snprintf(s_f.preview_meta.title, sizeof(s_f.preview_meta.title), "%s", s_f.asr_text);
    snprintf(s_f.preview_meta.preset, sizeof(s_f.preview_meta.preset), "%s", p->id);

    enter_state(FRAME_STATE_PREVIEW);
    sync_art_display(true);
    orb_feedback(ORB_FB_SUCCESS, s_f.preview_keep_btn);
}

void orb_frame_push_error(const char *error_msg)
{
    if (!s_f.active) return;
    show_error_toast(error_msg);
    if (s_f.state == FRAME_STATE_RECORDING ||
        s_f.state == FRAME_STATE_RECOGNIZING ||
        s_f.state == FRAME_STATE_GENERATING) {
        enter_state(FRAME_STATE_VIEW);
    }
}

void orb_frame_push_upload_url(const char *url)
{
    snprintf(s_persisted_upload_url, sizeof(s_persisted_upload_url), "%s", url ? url : "");
    if (!s_f.active) return;
    snprintf(s_f.upload_url, sizeof(s_f.upload_url), "%s", s_persisted_upload_url);
    if (s_f.state == FRAME_STATE_QR) {
        refresh_qr_ui();
    }
}

void orb_frame_reload_media(void)
{
    if (!s_f.active || !s_f.player) return;
    if (!orb_frame_player_load_orbm(s_f.player, ORB_MEDIA_CURRENT_PATH)) {
        orb_frame_player_load_fallback(s_f.player);
    }
    if (s_f.state == FRAME_STATE_VIEW || s_f.state == FRAME_STATE_INFO) {
        sync_art_display(true);
    }
}

/* ============================================================================
 * App Lifecycle (orb_app_desc_t)
 * ============================================================================ */

static void frame_on_enter(lv_obj_t *parent)
{
    memset(&s_f, 0, sizeof(s_f));
    s_f.active = true;
    s_f.root = parent;
    snprintf(s_f.upload_url, sizeof(s_f.upload_url), "%s", s_persisted_upload_url);

    orb_platform_fs_init();

    s_f.player = orb_frame_player_create();
    if (s_f.player) {
        if (!orb_frame_player_load_orbm(s_f.player, ORB_MEDIA_CURRENT_PATH)) {
            orb_frame_player_load_fallback(s_f.player);
        }
    }

    /* Full-bleed zero-copy 512x512 artwork cropped to 466x466 by parent container */
    s_f.art_img = lv_image_create(parent);
    lv_obj_set_pos(s_f.art_img, 0, 0);
    lv_obj_add_flag(s_f.art_img, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_f.art_img, art_touch_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_f.art_img, art_touch_cb, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_f.art_img, art_touch_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_f.art_img, art_touch_cb, LV_EVENT_PRESS_LOST, NULL);

    build_info_overlay(parent);
    build_qr_overlay(parent);
    build_recording_overlay(parent);
    build_preset_overlay(parent);
    build_generating_overlay(parent);
    build_preview_overlay(parent);
    build_error_toast(parent);

    /* Display artwork immediately (pure view: zero controls visible) */
    orb_power_hold(ORB_POWER_HOLD_FRAME, true);
    enter_state(FRAME_STATE_VIEW);
    sync_art_display(true);
}

static void frame_on_exit(void)
{
    orb_power_hold(ORB_POWER_HOLD_FRAME, false);
    const orb_frame_backend_t *be = get_backend();
    if (be && be->cancel) {
        be->cancel(be->user_data);
    }

    if (s_f.art_img) {
        lv_image_set_src(s_f.art_img, NULL);
    }
    free_preview_buffers();
    if (s_f.player) {
        orb_frame_player_destroy(s_f.player);
        s_f.player = NULL;
    }
    memset(&s_f, 0, sizeof(s_f));
}

static void frame_on_tick(uint32_t dt_ms, const orb_imu_state_t *imu)
{
    (void)imu;
    if (!s_f.active) return;
    s_f.elapsed_ms += dt_ms;

    /* Auto-hide 3.5s info overlay */
    if (s_f.state == FRAME_STATE_INFO && s_f.elapsed_ms >= s_f.info_hide_ms) {
        enter_state(FRAME_STATE_VIEW);
    }
    /* Auto-hide transient error toast */
    if (s_f.error_hide_ms > 0 && s_f.elapsed_ms >= s_f.error_hide_ms) {
        s_f.error_hide_ms = 0;
        set_obj_visible(s_f.err_pill, false);
    }

    /* Check stationary long-press directly in tick so headless scripts trigger reliably */
    if (s_f.touch_down && !s_f.touch_moved && !s_f.long_press_fired &&
        s_f.state == FRAME_STATE_VIEW &&
        (s_f.elapsed_ms - s_f.down_ms) >= 480u) {
        s_f.long_press_fired = true;
        start_voice_recording(false);
    }

    /* Animate Recording mic halo & volume bars */
    if (s_f.state == FRAME_STATE_RECORDING || s_f.state == FRAME_STATE_RECOGNIZING) {
        float target = (s_f.state == FRAME_STATE_RECORDING)
                     ? s_f.mic_level
                     : (0.20f + 0.12f * sinf((float)s_f.elapsed_ms * 0.01f));
        s_f.mic_smooth += (target - s_f.mic_smooth) * 0.28f;
        int32_t halo_sz = 148 + (int32_t)(s_f.mic_smooth * 76.0f);
        lv_obj_set_size(s_f.rec_halo_outer, halo_sz, halo_sz);
        lv_obj_set_style_bg_opa(s_f.rec_halo_outer,
                                (lv_opa_t)(0x24 + (int)(s_f.mic_smooth * 64.0f)), 0);
        lv_arc_set_value(s_f.rec_arc, (int32_t)(12.0f + s_f.mic_smooth * 88.0f));

        static const float weights[5] = { 0.45f, 0.78f, 1.0f, 0.78f, 0.45f };
        for (int i = 0; i < 5; i++) {
            float wave = 0.75f + 0.25f * sinf((float)s_f.elapsed_ms * 0.012f + (float)i * 1.1f);
            int32_t bh = 10 + (int32_t)(s_f.mic_smooth * weights[i] * wave * 34.0f);
            lv_obj_set_size(s_f.rec_bars[i], 6, bh);
        }
    }

    /* Animate Generating orbital ring */
    if (s_f.state == FRAME_STATE_GENERATING) {
        s_f.gen_spin_deg = fmodf(s_f.gen_spin_deg + (float)dt_ms * 0.24f, 360.0f);
        lv_arc_set_rotation(s_f.gen_arc, (int32_t)s_f.gen_spin_deg);
    }

    /* Advance multi-frame ORBM playback & burn-in shift (zero work on static artwork) */
    bool frame_changed = false;
    if (s_f.player && s_f.state != FRAME_STATE_PREVIEW) {
        frame_changed = orb_frame_player_tick(s_f.player, dt_ms);
    }

    bool art_visible = (s_f.state == FRAME_STATE_VIEW ||
                        s_f.state == FRAME_STATE_INFO ||
                        s_f.state == FRAME_STATE_PREVIEW);
    if (art_visible) {
        sync_art_display(frame_changed);
    }
}

const orb_app_desc_t g_orb_app_frame = {
    .id               = "frame",
    .name             = "电子挂画",
    .hint             = "轻点进入 · 左右滑切换",
    .art_id           = ORB_ART_FRAME,
    .accent_primary   = ORB_ACCENT_FRAME_1,
    .accent_secondary = ORB_ACCENT_FRAME_2,
    .show_moss_eyes   = false,
    .on_enter         = frame_on_enter,
    .on_exit          = frame_on_exit,
    .on_tick          = frame_on_tick,
    .on_button        = NULL,
};

