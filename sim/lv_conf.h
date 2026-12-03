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

/* Software renderer */
#define LV_USE_DRAW_SW            1
#define LV_DRAW_SW_SUPPORT_RGB565 1
#define LV_DRAW_SW_SUPPORT_ARGB8888 1
#define LV_DRAW_SW_SUPPORT_RGB565A8 1
#define LV_DRAW_SW_COMPLEX        1

/* Compressed RLE fonts (required for ui/fonts/orb_font_*.c) */
#define LV_USE_FONT_COMPRESSED    1
#define LV_FONT_MONTSERRAT_14     1
#define LV_FONT_DEFAULT           &lv_font_montserrat_14

/* Widgets used by ui/ */
#define LV_USE_ARC                1
#define LV_USE_IMAGE              1
#define LV_USE_LABEL              1
#define LV_USE_LINE               1
#define LV_USE_FLEX               1
#define LV_USE_CANVAS             1
#define LV_USE_TJPGD              1
#define LV_USE_QRCODE             1

/* Logging */
#define LV_USE_LOG                1
#define LV_LOG_LEVEL              LV_LOG_LEVEL_WARN
#define LV_LOG_PRINTF             1

/* Keep unused demos/themes disabled for fast builds */
#define LV_USE_THEME_DEFAULT      0
#define LV_USE_THEME_SIMPLE       0
#define LV_USE_DEMO_WIDGETS       0
#define LV_USE_DEMO_BENCHMARK     0

#endif /* LV_CONF_H */
