#ifndef LV_CONF_H
#define LV_CONF_H

/* Match firmware RGB565 panel format so simulator reflects exact OLED quantization */
#define LV_COLOR_DEPTH            16

/* Standard C heap & string ops (matches firmware CONFIG_LV_USE_CLIB_*) */
#define LV_USE_STDLIB_MALLOC      LV_STDLIB_CLIB
#define LV_USE_STDLIB_STRING      LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF     LV_STDLIB_CLIB

#define LV_DEF_REFR_PERIOD        16
#define LV_DPI_DEF                266

#define LV_USE_OS                 LV_OS_NONE

/* Software renderer — aligned with firmware supported blend color formats */
#define LV_USE_DRAW_SW            1
#define LV_DRAW_SW_SUPPORT_RGB565 1
#define LV_DRAW_SW_SUPPORT_RGB565_SWAPPED 0
#define LV_DRAW_SW_SUPPORT_RGB565A8 1
#define LV_DRAW_SW_SUPPORT_RGB888 0
#define LV_DRAW_SW_SUPPORT_XRGB8888 0
#define LV_DRAW_SW_SUPPORT_ARGB8888 1
#define LV_DRAW_SW_SUPPORT_ARGB8888_PREMULTIPLIED 0
#define LV_DRAW_SW_SUPPORT_L8     0
#define LV_DRAW_SW_SUPPORT_AL88   0
#define LV_DRAW_SW_SUPPORT_A8     0
#define LV_DRAW_SW_SUPPORT_I1     1
#define LV_DRAW_SW_COMPLEX        1

/* Compressed RLE fonts (required for ui/fonts/orb_font_*.c) */
#define LV_USE_FONT_COMPRESSED    1
#define LV_FONT_MONTSERRAT_14     1
#define LV_FONT_DEFAULT           &lv_font_montserrat_14

/* Widgets & libraries used by ui/ (aligned with firmware/sdkconfig.defaults) */
#define LV_USE_ARC                1
#define LV_USE_CANVAS             1
#define LV_USE_FLEX               1
#define LV_USE_IMAGE              1
#define LV_USE_LABEL              1
#define LV_USE_LINE               1
#define LV_USE_QRCODE             1
#define LV_USE_TJPGD              1

/* Disable unused widgets, themes, vector engine & demos */
#define LV_USE_ANIMIMG            0
#define LV_USE_ARCLABEL           0
#define LV_USE_BAR                0
#define LV_USE_BUTTON             0
#define LV_USE_BUTTONMATRIX       0
#define LV_USE_CALENDAR           0
#define LV_USE_CHART              0
#define LV_USE_CHECKBOX           0
#define LV_USE_DROPDOWN           0
#define LV_USE_GRID               0
#define LV_USE_IMAGEBUTTON        0
#define LV_USE_KEYBOARD           0
#define LV_USE_LED                0
#define LV_USE_LIST               0
#define LV_USE_MENU               0
#define LV_USE_MSGBOX             0
#define LV_USE_OBSERVER           0
#define LV_USE_ROLLER             0
#define LV_USE_SCALE              0
#define LV_USE_SLIDER             0
#define LV_USE_SPAN               0
#define LV_USE_SPINBOX            0
#define LV_USE_SPINNER            0
#define LV_USE_SWITCH             0
#define LV_USE_TABLE              0
#define LV_USE_TABVIEW            0
#define LV_USE_TEXTAREA           0
#define LV_USE_TILEVIEW           0
#define LV_USE_WIN                0
#define LV_USE_THORVG_INTERNAL    0
#define LV_USE_THORVG_EXTERNAL    0
#define LV_USE_THEME_DEFAULT      0
#define LV_USE_THEME_SIMPLE       0
#define LV_USE_DEMO_WIDGETS       0
#define LV_USE_DEMO_BENCHMARK     0

/* Logging */
#define LV_USE_LOG                1
#define LV_LOG_LEVEL              LV_LOG_LEVEL_WARN
#define LV_LOG_PRINTF             1

#endif /* LV_CONF_H */
