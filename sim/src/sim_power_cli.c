#include "sim_power_cli.h"
#include "sim_platform.h"
#include "sim_live_cli.h"
#include "orb_power.h"
#include "orb_ui.h"
#include "lvgl.h"

#include <SDL.h>
#include <stdio.h>
#include <string.h>

static int  s_batt_cycle = 0;
static bool s_night_toggle = false;

static void sim_on_screen_off(bool due_to_facedown)
{
    sim_platform_set_screen_off(true);
    printf("[sim_power] screen OFF (facedown=%d, t=%ums)\n",
           (int)due_to_facedown, orb_platform_uptime_ms());
}

static void sim_on_screen_on(orb_power_activity_t wake_reason)
{
    sim_platform_set_screen_off(false);
    printf("[sim_power] screen ON (wake_reason=%d, t=%ums)\n",
           (int)wake_reason, orb_platform_uptime_ms());
}

static void sim_on_power_off(void)
{
    sim_platform_set_screen_off(true);
    printf("[sim_power] POWER OFF / DEEP SLEEP requested (t=%ums)\n",
           orb_platform_uptime_ms());
}

static const orb_power_platform_ops_t s_sim_power_ops = {
    .on_screen_off = sim_on_screen_off,
    .on_screen_on  = sim_on_screen_on,
    .on_power_off  = sim_on_power_off,
};

void sim_power_cli_init(void)
{
    s_batt_cycle = 0;
    s_night_toggle = false;
    orb_power_set_platform_ops(&s_sim_power_ops);
}

static void fast_forward_ms(uint32_t total_ms, sim_power_step_fn_t step_fn)
{
    /*
     * Advance virtual time in coarse chunks so simulating 60 s, 3 min, or 4 h
     * completes in milliseconds while still firing orb_power_tick() cleanly.
     */
    uint32_t remain = total_ms;
    while (remain > 0u) {
        uint32_t chunk;
        if (remain > 600000u)      chunk = 60000u;
        else if (remain > 30000u)  chunk = 5000u;
        else if (remain > 2000u)   chunk = 1000u;
        else                       chunk = remain;

        sim_platform_advance_ms(chunk);
        sim_live_lvgl_lock(UINT32_MAX);
        lv_timer_handler();
        sim_live_lvgl_unlock();
        remain -= chunk;
    }

    /* Render 2 normal 16 ms frames to ensure UI & Frame FX canvas settle visibly */
    if (step_fn) {
        step_fn(32u);
    }
}

bool sim_power_cli_handle_script(const char *cmd, const char *line, sim_power_step_fn_t step_fn)
{
    if (!cmd || !line) return false;

    if (strcmp(cmd, "fast_forward") == 0 || strcmp(cmd, "ff") == 0) {
        unsigned long ms = 0;
        if (sscanf(line, "%*s %lu", &ms) == 1) {
            fast_forward_ms((uint32_t)ms, step_fn);
        }
        return true;
    }

    if (strcmp(cmd, "power_battery") == 0) {
        int pct = 86, chg = 0, usb = 0;
        int n = sscanf(line, "%*s %d %d %d", &pct, &chg, &usb);
        if (n >= 1) {
            if (n < 3) usb = chg ? 1 : 0;
            sim_platform_set_battery(pct, chg != 0, usb != 0);
            sim_live_lvgl_lock(UINT32_MAX);
            orb_power_refresh_battery();
            lv_timer_handler();
            sim_live_lvgl_unlock();
            if (step_fn) step_fn(32u);
        }
        return true;
    }

    if (strcmp(cmd, "power_time") == 0) {
        int hh = 14, mm = 0, valid = 1;
        if (sscanf(line, "%*s %d %d %d", &hh, &mm, &valid) >= 2) {
            sim_platform_set_wall_time(hh, mm, valid != 0);
            /* Force power tick to re-evaluate nighttime cap immediately */
            fast_forward_ms(5100u, step_fn);
        }
        return true;
    }

    if (strcmp(cmd, "power_pickup") == 0) {
        sim_platform_trigger_pickup();
        if (step_fn) step_fn(140u);
        return true;
    }

    if (strcmp(cmd, "power_pwr_click") == 0) {
        /* Full hardware-accurate PWR click gesture: PRESS followed by SHORT_CLICK */
        sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_PRESS);
        if (step_fn) step_fn(64u);
        sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_SHORT_CLICK);
        if (step_fn) step_fn(32u);
        return true;
    }

    if (strcmp(cmd, "power_pwr_hold") == 0) {
        sim_platform_push_btn(ORB_BTN_PWR, ORB_BTN_EVT_LONG_PRESS);
        if (step_fn) step_fn(32u);
        return true;
    }

    if (strcmp(cmd, "power_set_bright") == 0) {
        int pct = 80;
        if (sscanf(line, "%*s %d", &pct) == 1) {
            if (pct < 0) pct = 0;
            if (pct > 255) pct = 255;
            sim_live_lvgl_lock(UINT32_MAX);
            orb_power_set_brightness((uint8_t)pct);
            lv_timer_handler();
            sim_live_lvgl_unlock();
            if (step_fn) step_fn(32u);
        }
        return true;
    }

    if (strcmp(cmd, "power_set_off_s") == 0) {
        unsigned long s = 60;
        if (sscanf(line, "%*s %lu", &s) == 1) {
            sim_live_lvgl_lock(UINT32_MAX);
            orb_power_set_screen_off_s((uint32_t)s);
            lv_timer_handler();
            sim_live_lvgl_unlock();
            if (step_fn) step_fn(32u);
        }
        return true;
    }

    if (strcmp(cmd, "power_status") == 0) {
        float fx = 0.0f, fy = 0.0f;
        int32_t ux = 0, uy = 0;
        orb_power_status_t st = { -1, false, false };
        int32_t kv_off = -1, kv_br = -1;
        orb_power_get_frame_shift(&fx, &fy);
        orb_power_get_ui_shift(&ux, &uy);
        orb_power_get_battery(&st);
        (void)orb_platform_kv_get_i32(ORB_POWER_KV_SCREEN_OFF_S, &kv_off);
        (void)orb_platform_kv_get_i32(ORB_POWER_KV_BRIGHTNESS, &kv_br);
        printf("[sim_power] state=%d epoch=%u active_app=%d user_bright=%u%% applied_bright=%u%% off_s=%u "
               "kv=(%d,%d) screen_off=%d idle=%ums holds=0x%x "
               "frame_shift=(%.2f,%.2f) ui_shift=(%d,%d) batt=%d%% chg=%d\n",
               (int)orb_power_get_state(),
               (unsigned)orb_power_get_state_epoch(),
               (int)orb_ui_active_app_index(),
               (unsigned)orb_power_get_brightness(),
               (unsigned)orb_power_get_applied_brightness(),
               (unsigned)orb_power_get_screen_off_s(),
               (int)kv_off, (int)kv_br,
               (int)sim_platform_is_screen_off(),
               (unsigned)orb_power_get_idle_ms(),
               (unsigned)orb_power_get_holds(),
               fx, fy, (int)ux, (int)uy, st.percent, (int)st.charging);
        return true;
    }

    return false;
}

bool sim_power_cli_handle_key(int sdl_sym)
{
    if (sdl_sym == SDLK_t) {
        uint32_t next = (sim_platform_get_time_scale() == 1u) ? 10u : 1u;
        sim_platform_set_time_scale(next);
        printf("[sim_power] Time scale: %ux\n", (unsigned)next);
        return true;
    }
    if (sdl_sym == SDLK_l) {
        s_batt_cycle = (s_batt_cycle + 1) % 3;
        if (s_batt_cycle == 0) {
            sim_platform_set_battery(86, false, true);
            printf("[sim_power] Battery: 86%% (normal)\n");
        } else if (s_batt_cycle == 1) {
            sim_platform_set_battery(12, false, false);
            printf("[sim_power] Battery: 12%% (LOW)\n");
        } else {
            sim_platform_set_battery(68, true, true);
            printf("[sim_power] Battery: 68%% (CHARGING)\n");
        }
        orb_power_refresh_battery();
        return true;
    }
    if (sdl_sym == SDLK_k) {
        s_night_toggle = !s_night_toggle;
        sim_platform_set_wall_time(s_night_toggle ? 23 : 14, 0, true);
        printf("[sim_power] Simulated SNTP time: %02d:00\n", s_night_toggle ? 23 : 14);
        return true;
    }
    if (sdl_sym == SDLK_u) {
        sim_platform_trigger_pickup();
        printf("[sim_power] Simulated IMU pick-up\n");
        return true;
    }
    return false;
}
