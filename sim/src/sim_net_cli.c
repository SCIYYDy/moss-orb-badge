#include "sim_net_cli.h"
#include "sim_net.h"
#include "apps/settings/orb_settings.h"
#include "orb_platform_net.h"
#include "orb_platform_ota.h"
#include "orb_power.h"
#include "sys/orb_sys_prov.h"
#include "sys/orb_sys_setup.h"

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool parse_settings_page(const char *name, orb_settings_page_t *out)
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

bool sim_net_cli_handle_script(const char *cmd, const char *line)
{
    if (!cmd || !line) return false;

    if (strcmp(cmd, "net_prov") == 0) {
        sim_net_set_mock_state(ORB_WIFI_PROVISIONING, "", "");
        orb_sys_prov_show(true);
        return true;
    }
    if (strcmp(cmd, "net_connecting") == 0) {
        char ssid[64] = "MyHotspot";
        (void)sscanf(line, "%*s %63s", ssid);
        sim_net_set_mock_state(ORB_WIFI_CONNECTING, ssid, "");
        orb_sys_prov_show(false);
        return true;
    }
    if (strcmp(cmd, "net_connected") == 0) {
        char ssid[64] = "OrbStudio-5G";
        char ip[32] = "192.168.1.42";
        (void)sscanf(line, "%*s %63s %31s", ssid, ip);
        sim_net_set_mock_state(ORB_WIFI_CONNECTED, ssid, ip);
        orb_sys_prov_show(false);
        return true;
    }
    if (strcmp(cmd, "net_mock") == 0) {
        /* Set mock Wi-Fi state WITHOUT popping orb_sys_prov overlay */
        char state_s[32] = "connected";
        char ssid[64] = "OrbStudio-5G";
        char ip[32] = "192.168.1.42";
        int n = sscanf(line, "%*s %31s %63s %31s", state_s, ssid, ip);
        orb_net_wifi_state_t st = ORB_WIFI_CONNECTED;
        if (strcmp(state_s, "disconnected") == 0) {
            st = ORB_WIFI_DISCONNECTED;
            if (n < 2) ssid[0] = '\0';
            if (n < 3) ip[0] = '\0';
        } else if (strcmp(state_s, "connecting") == 0) {
            st = ORB_WIFI_CONNECTING;
            if (n < 3) ip[0] = '\0';
        }
        sim_net_set_mock_state(st, ssid, ip);
        return true;
    }
    if (strcmp(cmd, "net_hide") == 0) {
        orb_sys_prov_hide();
        return true;
    }

    /* Setup / Settings / Onboarding / OTA headless test commands */
    if (strcmp(cmd, "setup_url") == 0) {
        char url[192] = "";
        (void)sscanf(line, "%*s %191s", url);
        orb_sys_set_setup_url(url);
        return true;
    }
    if (strcmp(cmd, "set_key") == 0) {
        char key[240] = "sk-moss-demo-key-9f2a";
        (void)sscanf(line, "%*s %239s", key);
        (void)orb_net_set_api_key(key);
        return true;
    }
    if (strcmp(cmd, "clear_key") == 0) {
        (void)orb_net_clear_api_key();
        return true;
    }
    if (strcmp(cmd, "clear_wifi") == 0) {
        (void)orb_net_clear_wifi();
        return true;
    }
    if (strcmp(cmd, "setup_ok") == 0) {
        char masked[32] = "****9f2a";
        (void)sscanf(line, "%*s %31s", masked);
        orb_sys_setup_notify_key_saved(masked);
        return true;
    }
    if (strcmp(cmd, "setup_fail") == 0) {
        char reason[128] = "API Key 无效 (HTTP 401)";
        const char *sp = strchr(line, ' ');
        if (sp && sp[1] != '\0') {
            snprintf(reason, sizeof(reason), "%s", sp + 1);
            size_t len = strlen(reason);
            while (len > 0 && (reason[len - 1] == '\n' || reason[len - 1] == '\r')) {
                reason[--len] = '\0';
            }
        }
        orb_sys_setup_notify_key_failed(reason);
        return true;
    }
    if (strcmp(cmd, "boot_eval") == 0) {
        orb_sys_boot_evaluate();
        return true;
    }
    if (strcmp(cmd, "settings_page") == 0) {
        char name[32] = "list";
        (void)sscanf(line, "%*s %31s", name);
        orb_settings_page_t pg;
        if (parse_settings_page(name, &pg)) {
            orb_settings_open_page(pg);
        }
        return true;
    }
    if (strcmp(cmd, "settings_scroll") == 0) {
        int y = 0;
        (void)sscanf(line, "%*s %d", &y);
        orb_settings_scroll_list_to((int32_t)y);
        return true;
    }
    if (strcmp(cmd, "power_set") == 0) {
        int sec = 60, bright = 80;
        if (sscanf(line, "%*s %d %d", &sec, &bright) >= 1) {
            orb_power_set_screen_off_s((uint32_t)sec);
            orb_power_set_brightness((uint8_t)bright);
        }
        return true;
    }
    if (strcmp(cmd, "ota_progress") == 0) {
        int pct = 42;
        char ver[32] = "v0.3.0";
        (void)sscanf(line, "%*s %d %31s", &pct, ver);
        orb_ota_status_t st;
        orb_ota_get_status(&st);
        st.state = (pct >= 100) ? ORB_OTA_STATE_READY_REBOOT : ORB_OTA_STATE_FLASHING;
        st.target = ORB_OTA_TARGET_APP;
        st.progress_pct = (uint8_t)(pct < 0 ? 0 : (pct > 100 ? 100 : pct));
        snprintf(st.target_version, sizeof(st.target_version), "%s", ver);
        snprintf(st.stage, sizeof(st.stage), "%s",
                 pct >= 100 ? "完成 · 请重启" : "正在写入固件");
        orb_sys_setup_show_ota(&st);
        return true;
    }
    if (strcmp(cmd, "ota_error") == 0) {
        orb_ota_status_t st;
        orb_ota_get_status(&st);
        st.state = ORB_OTA_STATE_ERROR;
        st.target = ORB_OTA_TARGET_APP;
        st.progress_pct = 0;
        snprintf(st.stage, sizeof(st.stage), "校验失败");
        snprintf(st.error, sizeof(st.error), "SHA256 校验失败");
        orb_sys_setup_show_ota(&st);
        return true;
    }
    if (strcmp(cmd, "sys_hide") == 0) {
        orb_sys_setup_hide(true);
        return true;
    }
    return false;
}

bool sim_net_cli_handle_key(int sdl_sym)
{
    if (sdl_sym == SDLK_n) {
        if (orb_sys_prov_is_visible()) {
            orb_sys_prov_hide();
        } else {
            orb_sys_prov_show(false);
        }
        return true;
    }
    return false;
}
