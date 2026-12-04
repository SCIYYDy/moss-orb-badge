#include "orb_sys_prov.h"
#include "apps/settings/orb_settings.h"
#include "orb_feedback.h"
#include "orb_platform_net.h"
#include "orb_theme.h"

#include "lvgl.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PROV_ACCENT_HEX  0x38BDF8
#define PROV_SUCCESS_HEX 0x34D399
#define PROV_WARN_HEX    0xFB7185

typedef struct {
    lv_obj_t   *root;
    lv_obj_t   *prov_group;
    lv_obj_t   *qr_card;
    lv_obj_t   *qr_obj;
    lv_obj_t   *qr_device_lbl;

    lv_obj_t   *conn_group;
    lv_obj_t   *conn_title_lbl;
    lv_obj_t   *conn_ssid_lbl;
    lv_obj_t   *conn_ip_lbl;
    lv_obj_t   *conn_meta_lbl;
    lv_obj_t   *conn_badge;
    lv_obj_t   *conn_check;
    lv_obj_t   *conn_arc;

    lv_timer_t *poll_timer;

    orb_net_wifi_state_t last_state;
    char                 last_qr[256];
    char                 last_ssid[33];
    char                 last_ip[16];
    bool                 last_has_key;

    /* Right-swipe dismiss tracking */
    bool    swiping;
    int32_t swipe_x0;
    int32_t swipe_y0;
} prov_ui_t;

static prov_ui_t s_p;

static void prov_touch_cb(lv_event_t *e)
{
    if (orb_settings_is_onboarding()) {
        /* During first-use onboarding without Wi-Fi, stay on BLE provisioning until connected */
        return;
    }
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    if (code == LV_EVENT_PRESSED) {
        s_p.swiping = true;
        s_p.swipe_x0 = pt.x;
        s_p.swipe_y0 = pt.y;
    } else if (code == LV_EVENT_PRESSING && s_p.swiping && s_p.root) {
        int32_t dx = pt.x - s_p.swipe_x0;
        int32_t dy = pt.y - s_p.swipe_y0;
        if (dx > 20 && dx * 10 >= abs(dy) * 14) {
            lv_obj_set_x(s_p.root, dx);
        }
    } else if ((code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) && s_p.swiping) {
        s_p.swiping = false;
        int32_t dx = pt.x - s_p.swipe_x0;
        if (dx >= ORB_GESTURE_BACK_EDGE_COMMIT) {
            orb_feedback(ORB_FB_TICK, NULL);
            orb_sys_prov_hide();
        } else if (s_p.root) {
            lv_obj_set_x(s_p.root, 0);
        }
    }
}

static void build_prov_group(lv_obj_t *parent)
{
    s_p.prov_group = lv_obj_create(parent);
    orb_theme_style_clean(s_p.prov_group);
    lv_obj_set_size(s_p.prov_group, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_remove_flag(s_p.prov_group, LV_OBJ_FLAG_CLICKABLE);

    /* Top compact BLE status pill */
    lv_obj_t *pill = lv_obj_create(s_p.prov_group);
    orb_theme_style_clean(pill);
    lv_obj_set_size(pill, 128, 34);
    lv_obj_set_pos(pill, (ORB_SCREEN_W - 128) / 2, 40);
    lv_obj_set_style_bg_color(pill, orb_color_hex(ORB_COLOR_SURFACE_HEX), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(pill, ORB_RADIUS_PILL, 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_border_color(pill, orb_color_hex(PROV_ACCENT_HEX), 0);
    lv_obj_set_style_border_opa(pill, LV_OPA_40, 0);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *dot = lv_obj_create(pill);
    orb_theme_style_clean(dot);
    lv_obj_set_size(dot, 8, 8);
    lv_obj_set_pos(dot, 16, 13);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, orb_color_hex(PROV_ACCENT_HEX), 0);
    lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);

    lv_obj_t *pill_lbl = lv_label_create(pill);
    lv_label_set_text(pill_lbl, "BLE 配网");
    lv_obj_set_style_text_font(pill_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(pill_lbl, orb_color_hex(PROV_ACCENT_HEX), 0);
    lv_obj_set_pos(pill_lbl, 32, 6);

    /* Centered luminous QR card (196x196 inside R_safe=215) */
    s_p.qr_card = lv_obj_create(s_p.prov_group);
    orb_theme_style_clean(s_p.qr_card);
    lv_obj_set_size(s_p.qr_card, 196, 196);
    lv_obj_set_pos(s_p.qr_card, (ORB_SCREEN_W - 196) / 2, 98);
    lv_obj_set_style_bg_color(s_p.qr_card, orb_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_p.qr_card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_p.qr_card, 20, 0);
    lv_obj_set_style_border_width(s_p.qr_card, 3, 0);
    lv_obj_set_style_border_color(s_p.qr_card, orb_color_hex(PROV_ACCENT_HEX), 0);
    lv_obj_set_style_border_opa(s_p.qr_card, LV_OPA_70, 0);
    lv_obj_remove_flag(s_p.qr_card, LV_OBJ_FLAG_CLICKABLE);

#if LV_USE_QRCODE
    s_p.qr_obj = lv_qrcode_create(s_p.qr_card);
    lv_qrcode_set_size(s_p.qr_obj, 164);
    lv_qrcode_set_dark_color(s_p.qr_obj, orb_color_hex(0x0A0A0E));
    lv_qrcode_set_light_color(s_p.qr_obj, orb_color_hex(0xFFFFFF));
    lv_obj_center(s_p.qr_obj);
#endif

    /* Caption: minimal single-line instruction */
    lv_obj_t *hint = lv_label_create(s_p.prov_group);
    lv_label_set_text(hint, "用 ESP BLE App 扫码配网");
    lv_obj_set_style_text_font(hint, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(hint, orb_color_hex(ORB_COLOR_TEXT_HEX), 0);
    lv_obj_set_width(hint, 360);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(hint, (ORB_SCREEN_W - 360) / 2, 318);

    /* Device name + PIN metadata */
    s_p.qr_device_lbl = lv_label_create(s_p.prov_group);
    lv_label_set_text(s_p.qr_device_lbl, "ORB_000000 · PIN orb2026");
    lv_obj_set_style_text_font(s_p.qr_device_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_p.qr_device_lbl, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    lv_obj_set_width(s_p.qr_device_lbl, 320);
    lv_obj_set_style_text_align(s_p.qr_device_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_p.qr_device_lbl, (ORB_SCREEN_W - 320) / 2, 354);
}

static void build_conn_group(lv_obj_t *parent)
{
    s_p.conn_group = lv_obj_create(parent);
    orb_theme_style_clean(s_p.conn_group);
    lv_obj_set_size(s_p.conn_group, ORB_SCREEN_W, ORB_SCREEN_H);
    lv_obj_remove_flag(s_p.conn_group, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_p.conn_group, LV_OBJ_FLAG_HIDDEN);

    /* Luminous circular status badge at top-center */
    s_p.conn_badge = lv_obj_create(s_p.conn_group);
    orb_theme_style_clean(s_p.conn_badge);
    lv_obj_set_size(s_p.conn_badge, 76, 76);
    lv_obj_set_pos(s_p.conn_badge, (ORB_SCREEN_W - 76) / 2, 62);
    lv_obj_set_style_radius(s_p.conn_badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_p.conn_badge, orb_color_hex(0x0B2420), 0);
    lv_obj_set_style_bg_opa(s_p.conn_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_p.conn_badge, 3, 0);
    lv_obj_set_style_border_color(s_p.conn_badge, orb_color_hex(PROV_SUCCESS_HEX), 0);
    lv_obj_remove_flag(s_p.conn_badge, LV_OBJ_FLAG_CLICKABLE);

    static const lv_point_precise_t check_pts[3] = {
        {20, 39}, {33, 51}, {55, 25}
    };
    s_p.conn_check = lv_line_create(s_p.conn_badge);
    lv_line_set_points(s_p.conn_check, check_pts, 3);
    lv_obj_set_style_line_width(s_p.conn_check, 4, 0);
    lv_obj_set_style_line_color(s_p.conn_check, orb_color_hex(PROV_SUCCESS_HEX), 0);
    lv_obj_set_style_line_rounded(s_p.conn_check, true, 0);

    /* Connecting arc indicator (shown in ORB_WIFI_CONNECTING instead of checkmark) */
    s_p.conn_arc = lv_arc_create(s_p.conn_badge);
    orb_theme_style_clean(s_p.conn_arc);
    lv_obj_set_size(s_p.conn_arc, 46, 46);
    lv_obj_center(s_p.conn_arc);
    lv_arc_set_bg_angles(s_p.conn_arc, 0, 360);
    lv_arc_set_angles(s_p.conn_arc, 240, 60);
    lv_obj_remove_style(s_p.conn_arc, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(s_p.conn_arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(s_p.conn_arc, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_color(s_p.conn_arc, orb_color_hex(0x1E293B), LV_PART_MAIN);
    lv_obj_set_style_arc_width(s_p.conn_arc, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(s_p.conn_arc, orb_color_hex(PROV_ACCENT_HEX), LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(s_p.conn_arc, true, LV_PART_INDICATOR);
    lv_obj_add_flag(s_p.conn_arc, LV_OBJ_FLAG_HIDDEN);

    /* Primary status title (all glyphs verified in orb_font_ui_36) */
    s_p.conn_title_lbl = lv_label_create(s_p.conn_group);
    lv_label_set_text(s_p.conn_title_lbl, "已连接");
    lv_obj_set_style_text_font(s_p.conn_title_lbl, ORB_FONT_TITLE, 0);
    lv_obj_set_style_text_color(s_p.conn_title_lbl, orb_color_hex(ORB_COLOR_TEXT_HEX), 0);
    lv_obj_set_width(s_p.conn_title_lbl, 300);
    lv_obj_set_style_text_align(s_p.conn_title_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_p.conn_title_lbl, (ORB_SCREEN_W - 300) / 2, 152);

    /* Dark elevated card for SSID + IP */
    lv_obj_t *card = lv_obj_create(s_p.conn_group);
    orb_theme_style_clean(card);
    lv_obj_set_size(card, 308, 114);
    lv_obj_set_pos(card, (ORB_SCREEN_W - 308) / 2, 214);
    lv_obj_set_style_bg_color(card, orb_color_hex(ORB_COLOR_SURFACE_HEX), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, ORB_RADIUS_CARD, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, orb_color_hex(ORB_COLOR_DIVIDER_HEX), 0);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_CLICKABLE);

    /* Row 1: Wi-Fi SSID */
    lv_obj_t *k1 = lv_label_create(card);
    lv_label_set_text(k1, "Wi-Fi");
    lv_obj_set_style_text_font(k1, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(k1, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    lv_obj_set_pos(k1, 20, 17);

    s_p.conn_ssid_lbl = lv_label_create(card);
    lv_label_set_text(s_p.conn_ssid_lbl, "--");
    lv_label_set_long_mode(s_p.conn_ssid_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_p.conn_ssid_lbl, 196);
    lv_obj_set_style_text_align(s_p.conn_ssid_lbl, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(s_p.conn_ssid_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_p.conn_ssid_lbl, orb_color_hex(ORB_COLOR_TEXT_HEX), 0);
    lv_obj_set_pos(s_p.conn_ssid_lbl, 92, 17);

    /* Hairline divider */
    lv_obj_t *div = lv_obj_create(card);
    orb_theme_style_clean(div);
    lv_obj_set_size(div, 268, 1);
    lv_obj_set_pos(div, 20, 56);
    lv_obj_set_style_bg_color(div, orb_color_hex(ORB_COLOR_DIVIDER_HEX), 0);
    lv_obj_set_style_bg_opa(div, LV_OPA_COVER, 0);

    /* Row 2: IP address */
    lv_obj_t *k2 = lv_label_create(card);
    lv_label_set_text(k2, "IP");
    lv_obj_set_style_text_font(k2, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(k2, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    lv_obj_set_pos(k2, 20, 72);

    s_p.conn_ip_lbl = lv_label_create(card);
    lv_label_set_text(s_p.conn_ip_lbl, "0.0.0.0");
    lv_obj_set_width(s_p.conn_ip_lbl, 210);
    lv_obj_set_style_text_align(s_p.conn_ip_lbl, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(s_p.conn_ip_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_p.conn_ip_lbl, orb_color_hex(PROV_ACCENT_HEX), 0);
    lv_obj_set_pos(s_p.conn_ip_lbl, 78, 72);

    /* Bottom metadata line (API key readiness + right-swipe hint) */
    s_p.conn_meta_lbl = lv_label_create(s_p.conn_group);
    lv_label_set_text(s_p.conn_meta_lbl, "API Key OK · 右滑返回");
    lv_obj_set_style_text_font(s_p.conn_meta_lbl, ORB_FONT_BODY, 0);
    lv_obj_set_style_text_color(s_p.conn_meta_lbl, orb_color_hex(ORB_COLOR_TEXT_MUT_HEX), 0);
    lv_obj_set_width(s_p.conn_meta_lbl, 300);
    lv_obj_set_style_text_align(s_p.conn_meta_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(s_p.conn_meta_lbl, (ORB_SCREEN_W - 300) / 2, 354);
}

void orb_sys_prov_refresh(void)
{
    if (!s_p.root) return;

    orb_net_status_t st;
    orb_net_prov_info_t pi;
    orb_net_get_status(&st);
    orb_net_get_prov_info(&pi);

    bool state_changed = (st.state != s_p.last_state);

    if (st.state == ORB_WIFI_CONNECTED) {
        lv_obj_add_flag(s_p.prov_group, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_p.conn_group, LV_OBJ_FLAG_HIDDEN);

        lv_label_set_text(s_p.conn_title_lbl, "已连接");
        lv_obj_set_style_bg_color(s_p.conn_badge, orb_color_hex(0x0B2420), 0);
        lv_obj_set_style_border_color(s_p.conn_badge, orb_color_hex(PROV_SUCCESS_HEX), 0);
        lv_obj_remove_flag(s_p.conn_check, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_p.conn_arc, LV_OBJ_FLAG_HIDDEN);

        if (strcmp(s_p.last_ssid, st.ssid) != 0 || state_changed) {
            lv_label_set_text(s_p.conn_ssid_lbl, st.ssid[0] ? st.ssid : "--");
            snprintf(s_p.last_ssid, sizeof(s_p.last_ssid), "%s", st.ssid);
        }
        if (strcmp(s_p.last_ip, st.ip) != 0 || state_changed) {
            lv_label_set_text(s_p.conn_ip_lbl, st.ip[0] ? st.ip : "--");
            snprintf(s_p.last_ip, sizeof(s_p.last_ip), "%s", st.ip);
        }
        if (st.has_api_key != s_p.last_has_key || state_changed) {
            lv_label_set_text(s_p.conn_meta_lbl,
                              st.has_api_key ? "API Key OK · 右滑返回" : "未配置 Key · 右滑返回");
            s_p.last_has_key = st.has_api_key;
        }
        if (state_changed && s_p.last_state != ORB_WIFI_CONNECTED) {
            orb_feedback(ORB_FB_SUCCESS, s_p.conn_badge);
        }
    } else if (st.state == ORB_WIFI_CONNECTING) {
        lv_obj_add_flag(s_p.prov_group, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_p.conn_group, LV_OBJ_FLAG_HIDDEN);

        lv_label_set_text(s_p.conn_title_lbl, "连接网络");
        lv_obj_set_style_bg_color(s_p.conn_badge, orb_color_hex(0x0C1C2A), 0);
        lv_obj_set_style_border_color(s_p.conn_badge, orb_color_hex(PROV_ACCENT_HEX), 0);
        lv_obj_add_flag(s_p.conn_check, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(s_p.conn_arc, LV_OBJ_FLAG_HIDDEN);
        lv_label_set_text(s_p.conn_ssid_lbl, st.ssid[0] ? st.ssid : "--");
        lv_label_set_text(s_p.conn_ip_lbl, "...");
        lv_label_set_text(s_p.conn_meta_lbl, "正在获取 IP");
    } else {
        /* PROVISIONING / DISCONNECTED / FAILED -> show BLE QR code */
        lv_obj_remove_flag(s_p.prov_group, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_p.conn_group, LV_OBJ_FLAG_HIDDEN);

        if (pi.qr_payload[0] && strcmp(s_p.last_qr, pi.qr_payload) != 0) {
#if LV_USE_QRCODE
            if (s_p.qr_obj) {
                lv_qrcode_update(s_p.qr_obj, pi.qr_payload, (uint32_t)strlen(pi.qr_payload));
            }
#endif
            snprintf(s_p.last_qr, sizeof(s_p.last_qr), "%s", pi.qr_payload);
            char dev_line[96];
            snprintf(dev_line, sizeof(dev_line), "%s · PIN %s",
                     pi.device_name[0] ? pi.device_name : "ORB",
                     pi.pop[0] ? pi.pop : "orb2026");
            lv_label_set_text(s_p.qr_device_lbl, dev_line);
        }
        if (state_changed && st.state == ORB_WIFI_FAILED) {
            orb_feedback(ORB_FB_WARN, s_p.qr_card);
        }
    }

    s_p.last_state = st.state;
}

static void prov_poll_timer_cb(lv_timer_t *t)
{
    (void)t;
    orb_sys_prov_refresh();
}

void orb_sys_prov_show(bool start_ble_prov)
{
    if (start_ble_prov) {
        orb_net_start_provisioning(false);
    }

    if (!s_p.root) {
        memset(&s_p, 0, sizeof(s_p));
        s_p.last_state = (orb_net_wifi_state_t)-1;

        lv_obj_t *top = lv_layer_top();
        lv_obj_remove_flag(top, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_scroll_to(top, 0, 0, LV_ANIM_OFF);

        s_p.root = lv_obj_create(top);
        orb_theme_style_screen(s_p.root);
        lv_obj_remove_flag(s_p.root, LV_OBJ_FLAG_SCROLL_CHAIN);
        lv_obj_add_flag(s_p.root, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(s_p.root, prov_touch_cb, LV_EVENT_ALL, NULL);

        build_prov_group(s_p.root);
        build_conn_group(s_p.root);

        s_p.poll_timer = lv_timer_create(prov_poll_timer_cb, 250, NULL);
    }

    orb_sys_prov_refresh();
}

void orb_sys_prov_hide(void)
{
    if (s_p.poll_timer) {
        lv_timer_delete(s_p.poll_timer);
        s_p.poll_timer = NULL;
    }
    if (s_p.root) {
        lv_obj_t *old = s_p.root;
        s_p.root = NULL;
        lv_obj_add_flag(old, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(old, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_delete_async(old);
    }
    memset(&s_p, 0, sizeof(s_p));
}

bool orb_sys_prov_is_visible(void)
{
    return s_p.root != NULL;
}
