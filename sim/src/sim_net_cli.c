#include "sim_net_cli.h"
#include "sim_net.h"
#include "sys/orb_sys_prov.h"

#include <SDL.h>
#include <stdio.h>
#include <string.h>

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
    if (strcmp(cmd, "net_hide") == 0) {
        orb_sys_prov_hide();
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
