#pragma once

#include "lvgl.h"
#include "fonts/orb_fonts.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file orb_theme.h
 * @brief Design tokens for moss-orb-badge (466x466 circular AMOLED).
 */

/* ---- Display Geometry & Circular Safe Area ---- */
#define ORB_SCREEN_W           466
#define ORB_SCREEN_H           466
#define ORB_SCREEN_RADIUS      233
#define ORB_SCREEN_CX          233
#define ORB_SCREEN_CY          233

#define ORB_SAFE_BEZEL_MARGIN  18  /**< Inner breathing margin from circular glass edge */
#define ORB_SAFE_RADIUS        (ORB_SCREEN_RADIUS - ORB_SAFE_BEZEL_MARGIN) /* 215 px */
#define ORB_SAFE_INSC_SQUARE   304 /**< Largest axis-aligned square inside R=215 (215*sqrt(2)) */

/* ---- Spacing Scale (px on 466x466) ---- */
#define ORB_SPACE_XXS          4
#define ORB_SPACE_XS           8
#define ORB_SPACE_SM           12
#define ORB_SPACE_MD           16
#define ORB_SPACE_LG           24
#define ORB_SPACE_XL           32

/* ---- Radii ---- */
#define ORB_RADIUS_PILL        LV_RADIUS_CIRCLE
#define ORB_RADIUS_CARD        24
#define ORB_RADIUS_BADGE       12

/* ---- Core OLED Palette (Pure Black Canvas) ---- */
#define ORB_COLOR_BG_HEX       0x000000
#define ORB_COLOR_SURFACE_HEX  0x121216
#define ORB_COLOR_SURFACE2_HEX 0x1C1C22
#define ORB_COLOR_TEXT_HEX     0xFFFFFF
#define ORB_COLOR_TEXT_SUB_HEX 0xB8B8C4
#define ORB_COLOR_TEXT_MUT_HEX 0x7A7A88
#define ORB_COLOR_DIVIDER_HEX  0x262630

/* ---- Per-App Signature Light Accents ---- */
/* 1. MOSS Live — Aurora Violet / Cyan / Mint */
#define ORB_ACCENT_MOSS_1      0x7C5CFF
#define ORB_ACCENT_MOSS_2      0x2FD3FF
#define ORB_ACCENT_MOSS_3      0x7CFFB2
#define ORB_ACCENT_MOSS_PINK   0xFF8FC5

/* 2. Electronic Frame — Sunset Coral / Peach / Plum */
#define ORB_ACCENT_FRAME_1     0xFF7E5F
#define ORB_ACCENT_FRAME_2     0xFEB47B
#define ORB_ACCENT_FRAME_3     0xC86DD7

/* 3. Electronic Hourglass — Warm Amber / Gold */
#define ORB_ACCENT_HOURGLASS_1 0xFFB84D
#define ORB_ACCENT_HOURGLASS_2 0xFFD58A
#define ORB_ACCENT_HOURGLASS_3 0xFF8A3D

/* 4. Motion Snake — Neon Emerald / Berry Food */
#define ORB_ACCENT_SNAKE_1     0x4ADE80
#define ORB_ACCENT_SNAKE_2     0x22C55E
#define ORB_ACCENT_SNAKE_FOOD  0xF472B6

/* 5. Meeting Notes — Crimson Record / Violet / Teal Speakers */
#define ORB_ACCENT_MEETING_1   0xFF4D5E
#define ORB_ACCENT_MEETING_2   0x7C5CFF
#define ORB_ACCENT_MEETING_3   0x14B8A6

/* ---- Motion Durations (ms) ---- */
#define ORB_ANIM_FAST_MS       200
#define ORB_ANIM_STANDARD_MS   280
#define ORB_ANIM_ENTER_MS      280
#define ORB_ANIM_EXIT_MS       250
#define ORB_ANIM_SNAP_MS       280
#define ORB_ANIM_SPRING_MS     320
#define ORB_ANIM_BREATHE_MS    3200

/* ---- Global Gesture Thresholds (px on 466x466) ---- */
#define ORB_GESTURE_DRAG_LOCK_PX        16
#define ORB_GESTURE_CAROUSEL_SNAP_PX    72
#define ORB_GESTURE_CAROUSEL_FLICK_PX_S 450
#define ORB_GESTURE_TAP_SLOP_PX         18
#define ORB_GESTURE_TAP_MAX_MS          450

#define ORB_GESTURE_BACK_EDGE_X         72   /**< Left-edge zone width for easy right-swipe back */
#define ORB_GESTURE_BACK_EDGE_ENGAGE    18   /**< dx to engage interactive back drag from edge */
#define ORB_GESTURE_BACK_MID_ENGAGE     56   /**< dx to engage interactive back drag from mid-screen */
#define ORB_GESTURE_BACK_EDGE_COMMIT    105  /**< dx commit threshold when started in left edge */
#define ORB_GESTURE_BACK_MID_COMMIT     155  /**< dx commit threshold when started anywhere */
#define ORB_GESTURE_BACK_FLICK_PX_S     520  /**< Rightward release velocity commit threshold */

/* ---- Typography Aliases ---- */
#define ORB_FONT_BODY          (&orb_font_ui_20)
#define ORB_FONT_SUBTITLE      (&orb_font_ui_26)
#define ORB_FONT_TITLE         (&orb_font_ui_36)
#define ORB_FONT_DISPLAY       (&orb_font_display_76)

/* ---- Helpers ---- */
static inline lv_color_t orb_color_hex(uint32_t hex) {
    return lv_color_hex(hex);
}

/**
 * Compute maximum safe horizontal chord width at a given vertical coordinate y
 * inside the circular safe area (R = ORB_SAFE_RADIUS).
 */
int32_t orb_theme_safe_width_at_y(int32_t y);

/** Apply standard clean pure-black screen base style (no border, padding, scrollbar). */
void orb_theme_style_screen(lv_obj_t *obj);

/** Apply transparent container reset (zero padding/border/bg, non-scrollable). */
void orb_theme_style_clean(lv_obj_t *obj);

/** Standard ease-out cubic path callback for LVGL animations (smooth deceleration). */
int32_t orb_anim_path_ease_out_cubic(const lv_anim_t *a);

/** Subtle spring overshoot path callback for tactile snap-back/carousel settle. */
int32_t orb_anim_path_spring(const lv_anim_t *a);

#ifdef __cplusplus
}
#endif
