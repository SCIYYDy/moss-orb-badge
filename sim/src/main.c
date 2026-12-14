#include "lvgl.h"
#include "orb_app.h"
#include "orb_feedback.h"
#include "orb_platform_net.h"
#include "orb_power.h"
#include "orb_theme.h"
#include "orb_ui.h"
#include "orb_platform_ota.h"
#include "apps/moss/orb_moss.h"
#include "apps/settings/orb_settings.h"
#include "sys/orb_sys_prov.h"
#include "sys/orb_sys_setup.h"
#include "sim_platform.h"
#include "sim_audio.h"
#include "sim_fonts.h"
#include "sim_png.h"
#include "sim_net_cli.h"
#include "sim_live_cli.h"
#include "sim_power_cli.h"

#include <SDL.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define SIM_W ORB_SCREEN_W
#define SIM_H ORB_SCREEN_H
#define SIM_STEP_MS 16

/* Shared RGB565 backing framebuffer representing the CO5300 OLED panel */
static uint16_t s_panel_fb[SIM_W * SIM_H];
static _Alignas(64) uint16_t s_draw_buf1[SIM_W * 80];
static _Alignas(64) uint16_t s_draw_buf2[SIM_W * 80];
static uint32_t s_argb_buf[SIM_W * SIM_H];
static bool     s_fb_dirty = true;

/* Simulated touch pointer state */
static int32_t s_ptr_x = SIM_W / 2;
static int32_t s_ptr_y = SIM_H / 2;
static bool    s_ptr_pressed = false;
static bool    s_headless_realtime = false;

static void disp_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    const uint16_t *src = (const uint16_t *)px_map;
    int32_t w = lv_area_get_width(area);
    for (int32_t y = area->y1; y <= area->y2; y++) {
        if (y < 0 || y >= SIM_H) {
            src += w;
            continue;
        }
        int32_t x1 = area->x1 < 0 ? 0 : area->x1;
        int32_t x2 = area->x2 >= SIM_W ? (SIM_W - 1) : area->x2;
        if (x2 >= x1) {
            memcpy(&s_panel_fb[y * SIM_W + x1],
                   src + (x1 - area->x1),
                   (size_t)(x2 - x1 + 1) * sizeof(uint16_t));
        }
        src += w;
    }
    s_fb_dirty = true;
    lv_display_flush_ready(disp);
}

static void pointer_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;
    data->point.x = s_ptr_x;
    data->point.y = s_ptr_y;
    data->state = s_ptr_pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void init_lvgl_common(bool live_mode, uint16_t web_port)
{
    memset(s_panel_fb, 0, sizeof(s_panel_fb));

    sim_live_lvgl_lock(UINT32_MAX);

    lv_init();
    lv_tick_set_cb(orb_platform_uptime_ms);

    lv_display_t *disp = lv_display_create(SIM_W, SIM_H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(disp, s_draw_buf1, s_draw_buf2, sizeof(s_draw_buf1),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, disp_flush_cb);

    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, pointer_read_cb);

    if (!sim_fonts_init()) {
        sim_live_lvgl_unlock();
        fprintf(stderr, "orb_sim: sim_fonts_init() failed\n");
        exit(1);
    }

    orb_ota_init();

    if (!orb_ui_init()) {
        sim_live_lvgl_unlock();
        fprintf(stderr, "orb_sim: orb_ui_init() failed\n");
        exit(1);
    }

    sim_power_cli_init();
    sim_live_init(live_mode, web_port);
    sim_live_lvgl_unlock();
}

/* ---- Headless Script Runner ---- */

static void mkdir_p(const char *path)
{
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void sleep_ms_monotonic(uint32_t ms)
{
    struct timespec req = {
        .tv_sec  = (time_t)(ms / 1000U),
        .tv_nsec = (long)((ms % 1000U) * 1000000UL),
    };
    nanosleep(&req, NULL);
}

static void headless_step_ms(uint32_t total_ms)
{
    uint32_t remain = total_ms;
    if (remain == 0) {
        sim_live_lvgl_lock(UINT32_MAX);
        lv_timer_handler();
        sim_live_lvgl_unlock();
        return;
    }
    while (remain > 0) {
        uint32_t step = remain > SIM_STEP_MS ? SIM_STEP_MS : remain;
        if (s_headless_realtime) {
            sleep_ms_monotonic(step);
        }
        sim_platform_advance_ms(step);
        sim_live_lvgl_lock(UINT32_MAX);
        lv_timer_handler();
        sim_live_lvgl_unlock();
        remain -= step;
    }
}

static bool has_only_whitespace(const char *s)
{
    while (s && *s) {
        if (!isspace((unsigned char)*s)) return false;
        s++;
    }
    return true;
}

static bool match_settings_page_name(const char *name, orb_settings_page_t *out)
{
    if (!name || !out) return false;
    if (strcmp(name, "list") == 0)       { *out = ORB_SETTINGS_PAGE_LIST; return true; }
    if (strcmp(name, "wifi") == 0)       { *out = ORB_SETTINGS_PAGE_WIFI; return true; }
    if (strcmp(name, "key") == 0)        { *out = ORB_SETTINGS_PAGE_API_KEY; return true; }
    if (strcmp(name, "key_qr") == 0)     { *out = ORB_SETTINGS_PAGE_API_KEY_QR; return true; }
    if (strcmp(name, "key_erase") == 0)  { *out = ORB_SETTINGS_PAGE_API_KEY_ERASE; return true; }
    if (strcmp(name, "timeout") == 0)    { *out = ORB_SETTINGS_PAGE_SCREEN_OFF; return true; }
    if (strcmp(name, "brightness") == 0) { *out = ORB_SETTINGS_PAGE_BRIGHTNESS; return true; }
    if (strcmp(name, "volume") == 0)     { *out = ORB_SETTINGS_PAGE_VOLUME; return true; }
    if (strcmp(name, "sound") == 0)      { *out = ORB_SETTINGS_PAGE_SOUND; return true; }
    if (strcmp(name, "imu_cal") == 0)    { *out = ORB_SETTINGS_PAGE_IMU_CAL; return true; }
    if (strcmp(name, "ota") == 0)        { *out = ORB_SETTINGS_PAGE_OTA; return true; }
    if (strcmp(name, "ota_online") == 0) { *out = ORB_SETTINGS_PAGE_OTA_ONLINE; return true; }
    if (strcmp(name, "ota_qr") == 0)     { *out = ORB_SETTINGS_PAGE_OTA_UPLOAD_QR; return true; }
    if (strcmp(name, "factory") == 0)    { *out = ORB_SETTINGS_PAGE_FACTORY_RESET; return true; }
    return false;
}

static const char *current_app_id(void)
{
    int32_t idx = orb_ui_active_app_index();
    if (idx < 0) return "home";
    const orb_app_desc_t *app = orb_app_get((uint32_t)idx);
    return (app && app->id) ? app->id : "unknown";
}

static bool check_script_assert_app(const char *expected, int line_no)
{
    const char *actual = current_app_id();
    if (strcmp(actual, expected) != 0) {
        fprintf(stderr, "orb_sim: line %d assert_app failed: expected '%s', got '%s'\n",
                line_no, expected, actual);
        return false;
    }
    return true;
}

static bool check_script_assert_state(const char *spec, int line_no)
{
    if (strcmp(spec, "awake") == 0) {
        if (orb_power_is_sleeping() || sim_platform_is_screen_off()) {
            fprintf(stderr, "orb_sim: line %d assert_state 'awake' failed (pwr=%d, screen_off=%d)\n",
                    line_no, (int)orb_power_get_state(), (int)sim_platform_is_screen_off());
            return false;
        }
        return true;
    }
    if (strcmp(spec, "sleep") == 0) {
        if (!orb_power_is_sleeping() || !sim_platform_is_screen_off()) {
            fprintf(stderr, "orb_sim: line %d assert_state 'sleep' failed (pwr=%d, screen_off=%d)\n",
                    line_no, (int)orb_power_get_state(), (int)sim_platform_is_screen_off());
            return false;
        }
        return true;
    }
    if (strcmp(spec, "dim") == 0) {
        if (orb_power_get_state() != ORB_POWER_STATE_DIM) {
            fprintf(stderr, "orb_sim: line %d assert_state 'dim' failed (pwr=%d)\n",
                    line_no, (int)orb_power_get_state());
            return false;
        }
        return true;
    }
    if (strcmp(spec, "active") == 0) {
        if (orb_power_get_state() != ORB_POWER_STATE_ACTIVE) {
            fprintf(stderr, "orb_sim: line %d assert_state 'active' failed (pwr=%d)\n",
                    line_no, (int)orb_power_get_state());
            return false;
        }
        return true;
    }
    if (strcmp(spec, "overlay") == 0) {
        if (!orb_sys_is_overlay_active()) {
            fprintf(stderr, "orb_sim: line %d assert_state 'overlay' failed\n", line_no);
            return false;
        }
        return true;
    }
    if (strcmp(spec, "no_overlay") == 0) {
        if (orb_sys_is_overlay_active()) {
            fprintf(stderr, "orb_sim: line %d assert_state 'no_overlay' failed\n", line_no);
            return false;
        }
        return true;
    }
    if (strcmp(spec, "prov") == 0) {
        if (!orb_sys_prov_is_visible()) {
            fprintf(stderr, "orb_sim: line %d assert_state 'prov' failed\n", line_no);
            return false;
        }
        return true;
    }
    if (strcmp(spec, "onboarding") == 0) {
        if (!orb_settings_is_onboarding()) {
            fprintf(stderr, "orb_sim: line %d assert_state 'onboarding' failed\n", line_no);
            return false;
        }
        return true;
    }
    if (strcmp(spec, "has_key") == 0) {
        if (!orb_net_has_api_key()) {
            fprintf(stderr, "orb_sim: line %d assert_state 'has_key' failed\n", line_no);
            return false;
        }
        return true;
    }
    if (strcmp(spec, "no_key") == 0) {
        if (orb_net_has_api_key()) {
            fprintf(stderr, "orb_sim: line %d assert_state 'no_key' failed\n", line_no);
            return false;
        }
        return true;
    }
    if (strcmp(spec, "non_black") == 0) {
        sim_live_lvgl_lock(UINT32_MAX);
        lv_refr_now(NULL);
        sim_live_lvgl_unlock();
        bool any_lit = false;
        for (size_t i = 0; i < (size_t)(SIM_W * SIM_H); i++) {
            if (s_panel_fb[i] != 0) {
                any_lit = true;
                break;
            }
        }
        if (!any_lit) {
            fprintf(stderr, "orb_sim: line %d assert_state 'non_black' failed (framebuffer is all black)\n",
                    line_no);
            return false;
        }
        return true;
    }
    if (strncmp(spec, "focus:", 6) == 0) {
        const char *want = spec + 6;
        if (orb_ui_active_app_index() >= 0) {
            fprintf(stderr, "orb_sim: line %d assert_state '%s' failed (not on home, active='%s')\n",
                    line_no, spec, current_app_id());
            return false;
        }
        const orb_app_desc_t *fapp = orb_app_get(orb_ui_focused_index());
        const char *actual = (fapp && fapp->id) ? fapp->id : "unknown";
        if (strcmp(actual, want) != 0) {
            fprintf(stderr, "orb_sim: line %d assert_state '%s' failed (focused='%s')\n",
                    line_no, spec, actual);
            return false;
        }
        return true;
    }
    if (strncmp(spec, "settings:", 9) == 0) {
        orb_settings_page_t want_pg;
        if (!match_settings_page_name(spec + 9, &want_pg)) {
            fprintf(stderr, "orb_sim: line %d unknown settings page '%s' in assert_state\n",
                    line_no, spec + 9);
            return false;
        }
        if (strcmp(current_app_id(), "settings") != 0) {
            fprintf(stderr, "orb_sim: line %d assert_state '%s' failed (active app='%s')\n",
                    line_no, spec, current_app_id());
            return false;
        }
        orb_settings_page_t cur_pg = orb_settings_current_page();
        if (cur_pg != want_pg) {
            fprintf(stderr, "orb_sim: line %d assert_state '%s' failed (actual page=%d)\n",
                    line_no, spec, (int)cur_pg);
            return false;
        }
        return true;
    }

    fprintf(stderr, "orb_sim: line %d unknown assert_state '%s'\n", line_no, spec);
    return false;
}

static orb_moss_subtitle_info_t s_sub_saved[2];
static bool                     s_sub_has_saved[2];

static bool check_script_assert_moss_sub(const char *args, int line_no)
{
    char line_name[16] = {0};
    int n = 0;
    if (sscanf(args, "%15s%n", line_name, &n) != 1) {
        fprintf(stderr, "orb_sim: line %d invalid args for 'assert_moss_sub'\n", line_no);
        return false;
    }

    bool is_bot = false;
    if (strcmp(line_name, "bot") == 0) {
        is_bot = true;
    } else if (strcmp(line_name, "user") == 0) {
        is_bot = false;
    } else {
        fprintf(stderr, "orb_sim: line %d assert_moss_sub expected 'user' or 'bot', got '%s'\n",
                line_no, line_name);
        return false;
    }

    sim_live_lvgl_lock(UINT32_MAX);
    lv_refr_now(NULL);
    orb_moss_subtitle_info_t info;
    bool ok_info = orb_moss_get_subtitle_info(is_bot, &info);
    sim_live_lvgl_unlock();

    if (!ok_info) {
        fprintf(stderr, "orb_sim: line %d assert_moss_sub '%s' failed (MOSS app not active)\n",
                line_no, line_name);
        return false;
    }

    int slot = is_bot ? 1 : 0;
    const char *cur = args + n;
    int checked = 0;
    while (*cur) {
        while (*cur && isspace((unsigned char)*cur)) cur++;
        if (*cur == '\0') break;
        char tok[192] = {0};
        int tn = 0;
        if (sscanf(cur, "%191s%n", tok, &tn) != 1) break;
        cur += tn;
        checked++;

        if (strcmp(tok, "save") == 0) {
            s_sub_saved[slot] = info;
            s_sub_has_saved[slot] = true;
        } else if (strcmp(tok, "x>0") == 0) {
            if (!(info.drawn_x > 0)) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s 'x>0' failed (drawn_x=%d)\n",
                        line_no, line_name, (int)info.drawn_x);
                return false;
            }
        } else if (strcmp(tok, "x<0") == 0) {
            if (!(info.drawn_x < 0)) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s 'x<0' failed (drawn_x=%d)\n",
                        line_no, line_name, (int)info.drawn_x);
                return false;
            }
        } else if (strcmp(tok, "x_lt_saved") == 0) {
            if (!s_sub_has_saved[slot] || !(info.drawn_x < s_sub_saved[slot].drawn_x)) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s 'x_lt_saved' failed (cur=%d, saved=%d)\n",
                        line_no, line_name, (int)info.drawn_x,
                        s_sub_has_saved[slot] ? (int)s_sub_saved[slot].drawn_x : 0);
                return false;
            }
        } else if (strcmp(tok, "fade=0") == 0) {
            if (info.fade_opa != 0) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s 'fade=0' failed (fade_opa=%u)\n",
                        line_no, line_name, (unsigned)info.fade_opa);
                return false;
            }
        } else if (strcmp(tok, "fade>0") == 0) {
            if (!(info.fade_opa > 0)) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s 'fade>0' failed (fade_opa=%u)\n",
                        line_no, line_name, (unsigned)info.fade_opa);
                return false;
            }
        } else if (strncmp(tok, "fade>=", 6) == 0) {
            unsigned want = (unsigned)strtoul(tok + 6, NULL, 10);
            if (info.fade_opa < want) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s '%s' failed (fade_opa=%u)\n",
                        line_no, line_name, tok, (unsigned)info.fade_opa);
                return false;
            }
        } else if (strcmp(tok, "opa>0") == 0) {
            if (!(info.opa > 0)) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s 'opa>0' failed (opa=%u)\n",
                        line_no, line_name, (unsigned)info.opa);
                return false;
            }
        } else if (strcmp(tok, "frozen=0") == 0) {
            if (info.frozen) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s 'frozen=0' failed\n",
                        line_no, line_name);
                return false;
            }
        } else if (strcmp(tok, "frozen=1") == 0) {
            if (!info.frozen) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s 'frozen=1' failed\n",
                        line_no, line_name);
                return false;
            }
        } else if (strcmp(tok, "vis_lt_total") == 0) {
            if (!(info.visible_chars < info.total_chars)) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s 'vis_lt_total' failed (vis=%zu, total=%zu)\n",
                        line_no, line_name, info.visible_chars, info.total_chars);
                return false;
            }
        } else if (strcmp(tok, "vis_gt_saved") == 0) {
            if (!s_sub_has_saved[slot] || !(info.visible_chars > s_sub_saved[slot].visible_chars)) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s 'vis_gt_saved' failed (cur=%zu, saved=%zu)\n",
                        line_no, line_name, info.visible_chars,
                        s_sub_has_saved[slot] ? s_sub_saved[slot].visible_chars : 0U);
                return false;
            }
        } else if (strcmp(tok, "eq_saved") == 0) {
            if (!s_sub_has_saved[slot] ||
                info.visible_chars != s_sub_saved[slot].visible_chars ||
                strcmp(info.visible_text, s_sub_saved[slot].visible_text) != 0) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s 'eq_saved' failed (cur=%zu:'%s', saved=%zu:'%s')\n",
                        line_no, line_name, info.visible_chars, info.visible_text,
                        s_sub_has_saved[slot] ? s_sub_saved[slot].visible_chars : 0U,
                        s_sub_has_saved[slot] ? s_sub_saved[slot].visible_text : "");
                return false;
            }
        } else if (strncmp(tok, "vis>=", 5) == 0) {
            size_t want = (size_t)strtoull(tok + 5, NULL, 10);
            if (info.visible_chars < want) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s '%s' failed (vis=%zu)\n",
                        line_no, line_name, tok, info.visible_chars);
                return false;
            }
        } else if (strncmp(tok, "vis<=", 5) == 0) {
            size_t want = (size_t)strtoull(tok + 5, NULL, 10);
            if (info.visible_chars > want) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s '%s' failed (vis=%zu)\n",
                        line_no, line_name, tok, info.visible_chars);
                return false;
            }
        } else if (strncmp(tok, "vis=", 4) == 0) {
            size_t want = (size_t)strtoull(tok + 4, NULL, 10);
            if (info.visible_chars != want) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s '%s' failed (vis=%zu)\n",
                        line_no, line_name, tok, info.visible_chars);
                return false;
            }
        } else if (strncmp(tok, "vis<", 4) == 0) {
            size_t want = (size_t)strtoull(tok + 4, NULL, 10);
            if (!(info.visible_chars < want)) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s '%s' failed (vis=%zu)\n",
                        line_no, line_name, tok, info.visible_chars);
                return false;
            }
        } else if (strncmp(tok, "total>=", 7) == 0) {
            size_t want = (size_t)strtoull(tok + 7, NULL, 10);
            if (info.total_chars < want) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s '%s' failed (total=%zu)\n",
                        line_no, line_name, tok, info.total_chars);
                return false;
            }
        } else if (strncmp(tok, "total=", 6) == 0) {
            size_t want = (size_t)strtoull(tok + 6, NULL, 10);
            if (info.total_chars != want) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s '%s' failed (total=%zu)\n",
                        line_no, line_name, tok, info.total_chars);
                return false;
            }
        } else if (strncmp(tok, "prefix=", 7) == 0) {
            const char *pfx = tok + 7;
            size_t plen = strlen(pfx);
            if (strncmp(info.visible_text, pfx, plen) != 0) {
                fprintf(stderr, "orb_sim: line %d assert_moss_sub %s '%s' failed (vis_text='%s')\n",
                        line_no, line_name, tok, info.visible_text);
                return false;
            }
        } else {
            fprintf(stderr, "orb_sim: line %d unknown assert_moss_sub check '%s'\n", line_no, tok);
            return false;
        }
    }

    if (checked == 0) {
        fprintf(stderr, "orb_sim: line %d assert_moss_sub requires at least one check\n", line_no);
        return false;
    }
    return true;
}

static bool check_script_assert_rect_non_black(const char *args, int line_no)
{
    int x = 0, y = 0, w = 0, h = 0, min_px = 1;
    int cnt = sscanf(args, "%d %d %d %d %d", &x, &y, &w, &h, &min_px);
    if (cnt < 4 || w <= 0 || h <= 0 || min_px < 1) {
        fprintf(stderr, "orb_sim: line %d invalid args for 'assert_rect_non_black'\n", line_no);
        return false;
    }
    sim_live_lvgl_lock(UINT32_MAX);
    lv_refr_now(NULL);
    sim_live_lvgl_unlock();

    int x0 = (x < 0) ? 0 : x;
    int y0 = (y < 0) ? 0 : y;
    int x1 = (x + w > SIM_W) ? SIM_W : (x + w);
    int y1 = (y + h > SIM_H) ? SIM_H : (y + h);
    int lit = 0;
    for (int py = y0; py < y1; py++) {
        for (int px = x0; px < x1; px++) {
            if (s_panel_fb[py * SIM_W + px] != 0) {
                lit++;
            }
        }
    }
    if (lit < min_px) {
        fprintf(stderr, "orb_sim: line %d assert_rect_non_black (%d,%d %dx%d) failed: lit=%d < %d\n",
                line_no, x, y, w, h, lit, min_px);
        return false;
    }
    return true;
}

static int rgb565_luma(uint16_t p)
{
    uint8_t r5 = (uint8_t)((p >> 11) & 0x1F);
    uint8_t g6 = (uint8_t)((p >> 5)  & 0x3F);
    uint8_t b5 = (uint8_t)( p        & 0x1F);
    uint8_t r = (uint8_t)((r5 << 3) | (r5 >> 2));
    uint8_t g = (uint8_t)((g6 << 2) | (g6 >> 4));
    uint8_t b = (uint8_t)((b5 << 3) | (b5 >> 2));
    return (int)((77U * (uint32_t)r + 150U * (uint32_t)g + 29U * (uint32_t)b) >> 8);
}

static bool check_script_assert_rect_left_fade(const char *args, int line_no)
{
    int x = 0, y = 0, h = 0, edge_w = 0, body_ofs = 0, body_w = 0;
    int min_edge_lit = 0, max_edge_luma = 0, min_body_luma = 0;
    int cnt = sscanf(args, "%d %d %d %d %d %d %d %d %d",
                     &x, &y, &h, &edge_w, &body_ofs, &body_w,
                     &min_edge_lit, &max_edge_luma, &min_body_luma);
    if (cnt != 9 || h <= 0 || edge_w < 4 || body_ofs < edge_w || body_w <= 0 ||
        min_edge_lit < 1 || max_edge_luma < 0 || min_body_luma < 1) {
        fprintf(stderr, "orb_sim: line %d invalid args for 'assert_rect_left_fade'\n", line_no);
        return false;
    }

    sim_live_lvgl_lock(UINT32_MAX);
    lv_refr_now(NULL);
    sim_live_lvgl_unlock();

    int y0 = (y < 0) ? 0 : y;
    int y1 = (y + h > SIM_H) ? SIM_H : (y + h);
    int ex0 = (x < 0) ? 0 : x;
    int ex1 = (x + edge_w > SIM_W) ? SIM_W : (x + edge_w);
    int tip1 = (x + 4 > ex1) ? ex1 : (x + 4);
    int bx0 = (x + body_ofs < 0) ? 0 : (x + body_ofs);
    int bx1 = (x + body_ofs + body_w > SIM_W) ? SIM_W : (x + body_ofs + body_w);

    int col0_max = 0, tip_max = 0, edge_max = 0, edge_lit = 0;
    int body_max = 0, body_lit = 0;

    for (int py = y0; py < y1; py++) {
        for (int px = ex0; px < ex1; px++) {
            int luma = rgb565_luma(s_panel_fb[py * SIM_W + px]);
            if (luma > 0) edge_lit++;
            if (luma > edge_max) edge_max = luma;
            if (px < tip1 && luma > tip_max) tip_max = luma;
            if (px == ex0 && luma > col0_max) col0_max = luma;
        }
        for (int px = bx0; px < bx1; px++) {
            int luma = rgb565_luma(s_panel_fb[py * SIM_W + px]);
            if (luma > 0) body_lit++;
            if (luma > body_max) body_max = luma;
        }
    }

    if (edge_lit < min_edge_lit || col0_max > 16 || tip_max > 24 ||
        edge_max > max_edge_luma || body_max < min_body_luma ||
        body_lit < 20 || edge_max * 2 >= body_max) {
        fprintf(stderr,
                "orb_sim: line %d assert_rect_left_fade (%d,%d h=%d) failed: "
                "col0_max=%d tip_max=%d edge_max=%d(<=%d) edge_lit=%d(>=%d) "
                "body_max=%d(>=%d) body_lit=%d\n",
                line_no, x, y, h, col0_max, tip_max, edge_max, max_edge_luma,
                edge_lit, min_edge_lit, body_max, min_body_luma, body_lit);
        return false;
    }
    return true;
}

static int run_headless_script(const char *script_path, const char *out_dir,
                               bool live_mode, uint16_t web_port)
{
    FILE *fp = fopen(script_path, "r");
    if (!fp) {
        fprintf(stderr, "orb_sim: cannot open script '%s': %s\n", script_path, strerror(errno));
        return 1;
    }

    memset(s_sub_saved, 0, sizeof(s_sub_saved));
    memset(s_sub_has_saved, 0, sizeof(s_sub_has_saved));
    mkdir_p(out_dir);
    s_headless_realtime = live_mode;
    sim_platform_init(true);
    init_lvgl_common(live_mode, web_port);

    /* Initial frame render */
    headless_step_ms(32);

    char line[512];
    int line_no = 0;
    int shots_saved = 0;

    while (fgets(line, sizeof(line), fp)) {
        line_no++;
        /* Trim leading whitespace */
        char *p = line;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p == '\0' || *p == '#') continue;

        char cmd[64] = {0};
        int cmd_end = 0;
        if (sscanf(p, "%63s%n", cmd, &cmd_end) != 1) continue;
        const char *args = p + cmd_end;

        if (strcmp(cmd, "wait") == 0) {
            int ms = 0, n = 0;
            if (sscanf(args, "%d%n", &ms, &n) != 1 || ms < 0 || !has_only_whitespace(args + n)) {
                fprintf(stderr, "orb_sim: line %d invalid args for 'wait'\n", line_no);
                fclose(fp);
                return 1;
            }
            headless_step_ms((uint32_t)ms);
        } else if (strcmp(cmd, "down") == 0) {
            int x = 0, y = 0, n = 0;
            if (sscanf(args, "%d %d%n", &x, &y, &n) != 2 || !has_only_whitespace(args + n)) {
                fprintf(stderr, "orb_sim: line %d invalid args for 'down'\n", line_no);
                fclose(fp);
                return 1;
            }
            s_ptr_x = x;
            s_ptr_y = y;
            s_ptr_pressed = true;
            headless_step_ms(SIM_STEP_MS);
        } else if (strcmp(cmd, "move") == 0) {
            int x = 0, y = 0, n = 0;
            if (sscanf(args, "%d %d%n", &x, &y, &n) != 2 || !has_only_whitespace(args + n)) {
                fprintf(stderr, "orb_sim: line %d invalid args for 'move'\n", line_no);
                fclose(fp);
                return 1;
            }
            s_ptr_x = x;
            s_ptr_y = y;
            headless_step_ms(SIM_STEP_MS);
        } else if (strcmp(cmd, "drag_to") == 0) {
            int x2 = 0, y2 = 0, dur = 100, n = 0;
            int cnt = sscanf(args, "%d %d %d%n", &x2, &y2, &dur, &n);
            if (cnt < 2 || dur < 0 || !has_only_whitespace(args + n)) {
                fprintf(stderr, "orb_sim: line %d invalid args for 'drag_to'\n", line_no);
                fclose(fp);
                return 1;
            }
            int x1 = s_ptr_x, y1 = s_ptr_y;
            int steps = dur / SIM_STEP_MS;
            if (steps < 1) steps = 1;
            for (int i = 1; i <= steps; i++) {
                float t = (float)i / (float)steps;
                s_ptr_x = x1 + (int32_t)lroundf((float)(x2 - x1) * t);
                s_ptr_y = y1 + (int32_t)lroundf((float)(y2 - y1) * t);
                headless_step_ms(SIM_STEP_MS);
            }
        } else if (strcmp(cmd, "up") == 0) {
            if (!has_only_whitespace(args)) {
                fprintf(stderr, "orb_sim: line %d unexpected args for 'up'\n", line_no);
                fclose(fp);
                return 1;
            }
            s_ptr_pressed = false;
            headless_step_ms(SIM_STEP_MS);
        } else if (strcmp(cmd, "tap") == 0) {
            int x = SIM_W / 2, y = SIM_H / 2, hold = 64, n = 0;
            int cnt = sscanf(args, "%d %d %d%n", &x, &y, &hold, &n);
            if (cnt < 2 || hold < 0 || !has_only_whitespace(args + n)) {
                fprintf(stderr, "orb_sim: line %d invalid args for 'tap'\n", line_no);
                fclose(fp);
                return 1;
            }
            s_ptr_x = x;
            s_ptr_y = y;
            s_ptr_pressed = true;
            headless_step_ms((uint32_t)(hold > 0 ? hold : SIM_STEP_MS));
            s_ptr_pressed = false;
            headless_step_ms(SIM_STEP_MS);
        } else if (strcmp(cmd, "key") == 0) {
            char k[32] = {0};
            int n = 0;
            if (sscanf(args, "%31s%n", k, &n) != 1 || !has_only_whitespace(args + n)) {
                fprintf(stderr, "orb_sim: line %d invalid args for 'key'\n", line_no);
                fclose(fp);
                return 1;
            }
            if (strcasecmp(k, "H") == 0 || strcasecmp(k, "PWR") == 0) {
                sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_SHORT_CLICK);
            } else if (strcasecmp(k, "PWR_LONG") == 0) {
                sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_LONG_PRESS);
            } else if (strcasecmp(k, "PWR_DOWN") == 0) {
                sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_PRESS);
            } else if (strcasecmp(k, "PWR_UP") == 0) {
                sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_RELEASE);
            } else if (strcasecmp(k, "B") == 0 || strcasecmp(k, "BOOT") == 0) {
                sim_platform_push_btn(ORB_BTN_BOOT, ORB_BTN_EVT_SHORT_CLICK);
            } else if (strcasecmp(k, "SPACE") == 0 || strcasecmp(k, "SHAKE") == 0) {
                sim_platform_trigger_shake();
            } else if (strcasecmp(k, "F") == 0 || strcasecmp(k, "FLIP") == 0) {
                sim_platform_trigger_flip();
            } else {
                fprintf(stderr, "orb_sim: line %d unknown key '%s'\n", line_no, k);
                fclose(fp);
                return 1;
            }
            headless_step_ms(SIM_STEP_MS);
        } else if (strcmp(cmd, "tilt") == 0) {
            float tx = 0.0f, ty = 0.0f;
            int n = 0;
            if (sscanf(args, "%f %f%n", &tx, &ty, &n) != 2 || !has_only_whitespace(args + n)) {
                fprintf(stderr, "orb_sim: line %d invalid args for 'tilt'\n", line_no);
                fclose(fp);
                return 1;
            }
            sim_platform_set_tilt(tx, ty);
            headless_step_ms(SIM_STEP_MS);
        } else if (strcmp(cmd, "shot") == 0) {
            char fname[256] = {0};
            int n = 0;
            if (sscanf(args, "%255s%n", fname, &n) != 1 || !has_only_whitespace(args + n)) {
                fprintf(stderr, "orb_sim: line %d invalid args for 'shot'\n", line_no);
                fclose(fp);
                return 1;
            }
            /* Ensure pending LVGL refr completes before snapshot */
            sim_live_lvgl_lock(UINT32_MAX);
            lv_refr_now(NULL);
            sim_live_lvgl_unlock();
            char full_path[768];
            snprintf(full_path, sizeof(full_path), "%s/%s", out_dir, fname);
            if (!sim_save_png_masked(full_path, s_panel_fb, SIM_W, SIM_H)) {
                fclose(fp);
                return 1;
            }
            shots_saved++;
            printf("[orb_sim] saved %s (t=%ums)\n", full_path, orb_platform_uptime_ms());
        } else if (strcmp(cmd, "assert_app") == 0) {
            char expected[64] = {0};
            int n = 0;
            if (sscanf(args, "%63s%n", expected, &n) != 1 || !has_only_whitespace(args + n)) {
                fprintf(stderr, "orb_sim: line %d invalid args for 'assert_app'\n", line_no);
                fclose(fp);
                return 1;
            }
            if (!check_script_assert_app(expected, line_no)) {
                fclose(fp);
                return 1;
            }
        } else if (strcmp(cmd, "assert_state") == 0) {
            const char *cur = args;
            int checked = 0;
            while (*cur) {
                while (*cur && isspace((unsigned char)*cur)) cur++;
                if (*cur == '\0') break;
                char tok[64] = {0};
                int n = 0;
                if (sscanf(cur, "%63s%n", tok, &n) != 1) break;
                cur += n;
                checked++;
                if (!check_script_assert_state(tok, line_no)) {
                    fclose(fp);
                    return 1;
                }
            }
            if (checked == 0) {
                fprintf(stderr, "orb_sim: line %d invalid args for 'assert_state'\n", line_no);
                fclose(fp);
                return 1;
            }
        } else if (strcmp(cmd, "assert_moss_sub") == 0) {
            if (!check_script_assert_moss_sub(args, line_no)) {
                fclose(fp);
                return 1;
            }
        } else if (strcmp(cmd, "assert_rect_non_black") == 0) {
            if (!check_script_assert_rect_non_black(args, line_no)) {
                fclose(fp);
                return 1;
            }
        } else if (strcmp(cmd, "assert_rect_left_fade") == 0) {
            if (!check_script_assert_rect_left_fade(args, line_no)) {
                fclose(fp);
                return 1;
            }
        } else if (sim_live_cli_handle_script(cmd, p, headless_step_ms)) {
            /* handled */
        } else if (sim_power_cli_handle_script(cmd, p, headless_step_ms)) {
            /* handled */
        } else if (sim_fonts_handle_script(cmd, p)) {
            sim_live_lvgl_lock(UINT32_MAX);
            lv_timer_handler();
            sim_live_lvgl_unlock();
            headless_step_ms(SIM_STEP_MS);
        } else if (sim_net_cli_handle_script(cmd, p)) {
            sim_live_lvgl_lock(UINT32_MAX);
            lv_timer_handler();
            sim_live_lvgl_unlock();
            headless_step_ms(SIM_STEP_MS);
        } else {
            fprintf(stderr, "orb_sim: line %d unknown command '%s'\n", line_no, cmd);
            fclose(fp);
            return 1;
        }
    }

    fclose(fp);
    printf("[orb_sim] script complete: %d screenshots written to %s\n", shots_saved, out_dir);
    return 0;
}

/* ---- Interactive SDL2 Mode ---- */

static int run_interactive_sdl(bool live_mode, uint16_t web_port)
{
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "orb_sim: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_Window *win = SDL_CreateWindow(
        live_mode ? "moss-orb-badge Simulator [LIVE] (466x466)"
                  : "moss-orb-badge Simulator [FAKE] (466x466)",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        SIM_W, SIM_H,
        SDL_WINDOW_SHOWN
    );
    if (!win) {
        fprintf(stderr, "orb_sim: SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }

    SDL_Renderer *ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) {
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    }
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
                                         SDL_TEXTUREACCESS_STREAMING, SIM_W, SIM_H);

    sim_platform_init(false);
    init_lvgl_common(live_mode, web_port);

    printf("moss-orb-badge macOS simulator ready (466x466).\n"
           "Controls:\n"
           "  Mouse drag/click : Touch screen\n"
           "  WASD / Arrows    : Tilt IMU\n"
           "  Space            : Shake IMU\n"
           "  F                : Flip IMU (face-up <-> face-down)\n"
           "  H                : PWR key (Home)\n"
           "  B                : BOOT key\n"
           "  M                : Toggle feedback mute\n"
           "  T                : Toggle 10x power/idle time scale\n"
           "  L                : Cycle battery (normal / 12%% low / charging)\n"
           "  K                : Toggle SNTP night time (23:00 / 14:00)\n"
           "  U                : Simulate IMU pick-up wake\n"
           "  P                : Save screenshot to sim_shot.png\n"
           "  Esc              : Quit\n");

    bool running = true;
    uint64_t last_ms = SDL_GetTicks64();

    while (running) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = false;
            } else if (ev.type == SDL_MOUSEBUTTONDOWN && ev.button.button == SDL_BUTTON_LEFT) {
                s_ptr_x = ev.button.x;
                s_ptr_y = ev.button.y;
                s_ptr_pressed = true;
            } else if (ev.type == SDL_MOUSEBUTTONUP && ev.button.button == SDL_BUTTON_LEFT) {
                s_ptr_x = ev.button.x;
                s_ptr_y = ev.button.y;
                s_ptr_pressed = false;
            } else if (ev.type == SDL_MOUSEMOTION) {
                s_ptr_x = ev.motion.x;
                s_ptr_y = ev.motion.y;
            } else if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
                switch (ev.key.keysym.sym) {
                    case SDLK_ESCAPE:
                        running = false;
                        break;
                    case SDLK_h:
                        sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_SHORT_CLICK);
                        break;
                    case SDLK_b:
                        sim_platform_push_btn(ORB_BTN_BOOT, ORB_BTN_EVT_SHORT_CLICK);
                        break;
                    case SDLK_SPACE:
                        sim_platform_trigger_shake();
                        break;
                    case SDLK_f:
                        sim_platform_trigger_flip();
                        break;
                    case SDLK_m:
                        orb_feedback_set_muted(!orb_feedback_is_muted());
                        printf("Feedback mute: %s\n", orb_feedback_is_muted() ? "ON" : "OFF");
                        break;
                    case SDLK_p:
                        sim_save_png_masked("sim_shot.png", s_panel_fb, SIM_W, SIM_H);
                        printf("Saved sim_shot.png\n");
                        break;
                    default:
                        sim_live_lvgl_lock(UINT32_MAX);
                        if (!sim_net_cli_handle_key((int)ev.key.keysym.sym)) {
                            (void)sim_power_cli_handle_key((int)ev.key.keysym.sym);
                        }
                        sim_live_lvgl_unlock();
                        break;
                }
            }
        }

        /* Continuous keyboard tilt polling (WASD or Arrow keys) */
        const Uint8 *ks = SDL_GetKeyboardState(NULL);
        float tx = 0.0f, ty = 0.0f;
        if (ks[SDL_SCANCODE_LEFT]  || ks[SDL_SCANCODE_A]) tx -= 0.75f;
        if (ks[SDL_SCANCODE_RIGHT] || ks[SDL_SCANCODE_D]) tx += 0.75f;
        if (ks[SDL_SCANCODE_UP]    || ks[SDL_SCANCODE_W]) ty -= 0.75f;
        if (ks[SDL_SCANCODE_DOWN]  || ks[SDL_SCANCODE_S]) ty += 0.75f;
        sim_platform_set_tilt(tx, ty);

        uint64_t now = SDL_GetTicks64();
        uint32_t dt = (uint32_t)(now - last_ms);
        last_ms = now;
        sim_platform_tick(dt);

        sim_live_lvgl_lock(UINT32_MAX);
        lv_timer_handler();
        sim_live_lvgl_unlock();

        if (s_fb_dirty || sim_platform_consume_display_dirty()) {
            s_fb_dirty = false;
            sim_apply_circle_mask_argb(s_panel_fb, s_argb_buf, SIM_W, SIM_H);
            SDL_UpdateTexture(tex, NULL, s_argb_buf, SIM_W * (int)sizeof(uint32_t));
            SDL_RenderClear(ren);
            SDL_RenderCopy(ren, tex, NULL, NULL);
            SDL_RenderPresent(ren);
        }

        SDL_Delay(5);
    }

    sim_live_shutdown();
    sim_fonts_shutdown();
    sim_platform_shutdown();
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}

static void print_usage(const char *argv0)
{
    printf("Usage:\n"
           "  %s [--fake|--live] [--no-aec] [--web-port <port>] [--mic-file <wav>] # Interactive 466x466 SDL2 window (default: live, macOS VPIO AEC)\n"
           "  %s --script <file> --out <dir> [--fake|--live] [--no-aec] [--web-port <port>] [--mic-file <wav>]\n"
           "                                                                       # Headless capture (default: fake; --live for real cloud)\n"
           "  %s --audio-selftest [--no-aec] [--audio-out <wav>] [--mic-file <wav>] # 3s record + WAV + playback test\n",
           argv0, argv0, argv0);
}

int main(int argc, char **argv)
{
    const char *script_path = NULL;
    const char *out_dir = "out";
    const char *mic_file = NULL;
    const char *audio_out_wav = NULL;
    bool run_audio_selftest = false;
    int  mode_override = 0; /* 0=auto, 1=live, -1=fake */
    uint16_t web_port = 8787;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--script") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing value for --script\n");
                return 2;
            }
            script_path = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing value for --out\n");
                return 2;
            }
            out_dir = argv[++i];
        } else if (strcmp(argv[i], "--mic-file") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing value for --mic-file\n");
                return 2;
            }
            mic_file = argv[++i];
        } else if (strcmp(argv[i], "--fake") == 0) {
            mode_override = -1;
        } else if (strcmp(argv[i], "--live") == 0) {
            mode_override = 1;
        } else if (strcmp(argv[i], "--no-aec") == 0) {
            sim_audio_set_aec_enabled(false);
        } else if (strcmp(argv[i], "--web-port") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing value for --web-port\n");
                return 2;
            }
            char *endp = NULL;
            long p = strtol(argv[++i], &endp, 10);
            if (!endp || *endp != '\0' || p < 0 || p > 65535) {
                fprintf(stderr, "Invalid --web-port: %s\n", argv[i]);
                return 2;
            }
            web_port = (uint16_t)p;
        } else if (strcmp(argv[i], "--audio-selftest") == 0) {
            run_audio_selftest = true;
        } else if (strcmp(argv[i], "--audio-out") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing value for --audio-out\n");
                return 2;
            }
            audio_out_wav = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (mic_file) {
        sim_audio_set_mic_file(mic_file);
        if (!sim_audio_get_mic_file()) {
            fprintf(stderr, "orb_sim: failed to load --mic-file '%s'\n", mic_file);
            return 1;
        }
    }

    if (run_audio_selftest) {
        sim_platform_init(false);
        bool ok = sim_audio_selftest_to_wav(audio_out_wav);
        sim_platform_shutdown();
        SDL_Quit();
        return ok ? 0 : 1;
    }

    if (script_path) {
        bool live_mode = (mode_override == 1);
        if (!live_mode) {
            setenv("ORB_DISABLE_HOST_SECRETS", "1", 1);
        }
        int rc = run_headless_script(script_path, out_dir, live_mode, web_port);
        sim_live_shutdown();
        sim_platform_shutdown();
        return rc;
    }

    bool live_mode = (mode_override != -1);
    if (!live_mode) {
        setenv("ORB_DISABLE_HOST_SECRETS", "1", 1);
    }
    return run_interactive_sdl(live_mode, web_port);
}
