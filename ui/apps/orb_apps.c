#include "orb_apps.h"
#include "orb_app.h"

extern const orb_app_desc_t g_orb_app_moss;
extern const orb_app_desc_t g_orb_app_frame;
extern const orb_app_desc_t g_orb_app_hourglass;
extern const orb_app_desc_t g_orb_app_snake;
extern const orb_app_desc_t g_orb_app_meeting;
extern const orb_app_desc_t g_orb_app_settings;

void orb_apps_register_all(void)
{
    orb_app_register(&g_orb_app_moss);
    orb_app_register(&g_orb_app_frame);
    orb_app_register(&g_orb_app_hourglass);
    orb_app_register(&g_orb_app_snake);
    orb_app_register(&g_orb_app_meeting);
    orb_app_register(&g_orb_app_settings);
}
