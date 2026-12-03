#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 20px Regular: Outfit Regular (ASCII) + Noto Sans SC Regular (GB2312 L1, 3783 glyphs) */
LV_FONT_DECLARE(orb_font_ui_20);

/** 26px Medium/SemiBold: Outfit SemiBold (ASCII) + Noto Sans SC Medium (UI subset) */
LV_FONT_DECLARE(orb_font_ui_26);

/** 36px Medium/SemiBold: Outfit SemiBold (ASCII) + Noto Sans SC Medium (UI subset) */
LV_FONT_DECLARE(orb_font_ui_36);

/** 76px ExtraLight: Outfit ExtraLight (ASCII & tabular numerals for large thin display) */
LV_FONT_DECLARE(orb_font_display_76);

#ifdef __cplusplus
}
#endif
