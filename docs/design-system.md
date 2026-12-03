# moss-orb-badge Design System & Interaction Specification

Target display: **1.75" Circular AMOLED, 466 × 466 px, RGB565, CO5300 (QSPI) + CST9217 capacitive touch**.

Design language reference: pure `#000000` OLED canvas (true pixel-off power saving & infinite contrast), one signature luminous accent per app, large light-weight numerals paired with crisp modern Chinese typography, circular-first composition, and a single universal navigation rule: **right-swipe to go back, PWR key to return Home**.

---

## 1. Circular Safe Area & Geometry

| Token | Value | Description |
|---|---|---|
| `ORB_SCREEN_W` / `ORB_SCREEN_H` | `466 × 466 px` | Physical panel resolution |
| `ORB_SCREEN_RADIUS` | `233 px` | Center `(233, 233)` |
| `ORB_SAFE_BEZEL_MARGIN` | `18 px` | Breathing gap inside circular glass edge |
| `ORB_SAFE_RADIUS` | `215 px` | Active safe circle (`R_safe`) |
| `ORB_SAFE_INSC_SQUARE` | `304 × 304 px` | Largest centered square inside `R_safe` (`215 × √2`) |

### Circular Layout Rules
- **Never clip text or controls against the bezel.** For any horizontal band at vertical coordinate `y`, query `orb_theme_safe_width_at_y(y) = 2 * sqrt(215² - (y - 233)²)`.
  - At `y = 233` (center): `430 px` usable width.
  - At `y = 312` (launcher title): `399 px` usable width.
  - At `y = 360` (launcher hint): `346 px` usable width.
  - At `y = 424` (pagination dots): `198 px` usable width (5 dots + gaps occupy `~110 px`).
- Full-bleed elements (such as Frame artwork or Hourglass rim progress arc) intentionally embrace the circular perimeter; text, pills, and interactive targets stay inside `R_safe`.

---

## 2. Color Tokens

### 2.1 OLED Base Palette
| Token | Hex | Usage |
|---|---|---|
| `ORB_COLOR_BG_HEX` | `#000000` | Pure black canvas (OLED pixels off) |
| `ORB_COLOR_SURFACE_HEX` | `#121216` | Subtle elevated dark surfaces |
| `ORB_COLOR_SURFACE2_HEX` | `#1C1C22` | Translucent cards / pills |
| `ORB_COLOR_TEXT_HEX` | `#FFFFFF` | Primary typography (100% opacity) |
| `ORB_COLOR_TEXT_SUB_HEX` | `#B8B8C4` | Secondary labels (~72% opacity) |
| `ORB_COLOR_TEXT_MUT_HEX` | `#7A7A88` | Hints, metadata (~45% opacity) |
| `ORB_COLOR_DIVIDER_HEX` | `#262630` | Hairline circular arena rings / dividers |

### 2.2 Per-App Signature Light Accents
Each of the 5 apps owns a distinct chromatic identity reflected in its Home luminous orb, outer Gaussian halo, adjacent edge-peek dots, and in-app ambient glow:

| Index | App | Primary | Secondary | Accent / Glow | Visual Motif |
|---|---|---|---|---|---|
| 0 | **MOSS** | `#7C5CFF` | `#2FD3FF` | `#7CFFB2` / `#FF8FC5` | Aurora conic glass orb + blinking eyes |
| 1 | **电子挂画** | `#FF7E5F` | `#FEB47B` | `#C86DD7` | Sunset horizon disc + dark mountain ridges |
| 2 | **电子沙漏** | `#FFB84D` | `#FFD58A` | `#FF8A3D` | Smoked glass amber hourglass + falling gold sand |
| 3 | **贪吃蛇** | `#4ADE80` | `#22C55E` | `#F472B6` (food) | Emerald obsidian arena + neon snake + pink apple |
| 4 | **会议纪要** | `#FF4D5E` | `#7C5CFF` | `#14B8A6` | Obsidian indigo waveform bars + crimson record dot |

---

## 3. Typography & Font Pipeline

### 3.1 Type Scale
| Token | Font Symbol | Size | BPP / Format | Usage |
|---|---|---|---|---|
| `ORB_FONT_DISPLAY` | `orb_font_display_76` | `76 px` | 4bpp RLE | Giant thin tabular numerals & English display (`17:42`) |
| `ORB_FONT_TITLE` | `orb_font_ui_36` | `36 px` | 4bpp RLE | Home carousel app titles, primary scores |
| `ORB_FONT_SUBTITLE` | `orb_font_ui_26` | `26 px` | 4bpp RLE | Secondary headers, recording clock (`23:08`) |
| `ORB_FONT_BODY` | `orb_font_ui_20` | `20 px` | 4bpp RLE | Hints, live captions, status pills, Chinese body text |

### 3.2 Font Sources & Licenses (Commercial-Friendly OFL)
All bundled fonts are open-source under the **SIL Open Font License 1.1 (OFL-1.1)**:
1. **Noto Sans SC** (`NotoSansSC-Regular.otf`, `NotoSansSC-Medium.otf`)
   - Upstream: `https://github.com/notofonts/noto-cjk` (`Sans/SubsetOTF/SC/`)
   - License: SIL Open Font License 1.1
   - Subsets:
     - `20 px`: All **3,755 GB2312 Level-1 common Simplified Chinese characters** + CJK punctuation + guaranteed UI glyphs (`3,783` CJK glyphs total).
     - `26 px` & `36 px`: Curated UI/headline subset (`295` CJK glyphs + full ASCII) to keep OTA Flash footprint lean.
2. **Outfit** (`Outfit-ExtraLight.ttf`, `Outfit-Regular.ttf`, `Outfit-SemiBold.ttf`)
   - Upstream: `https://github.com/Outfitio/Outfit-Fonts` (`fonts/ttf/`)
   - License: SIL Open Font License 1.1
   - Used for all ASCII Latin letters, digits, and symbols (`0x20–0x7E`), merged directly into `orb_font_ui_{20,26,36}` via `lv_font_conv` multi-font merge and standalone in `orb_font_display_76` (`ExtraLight`).

### 3.3 Regeneration
```sh
./tools/fonts/generate_fonts.sh
```
The generator uses `tools/fonts/build_charset.py` + `npx lv_font_conv` and writes `ui/fonts/orb_font_*.c` with LVGL RLE compression (`CONFIG_LV_USE_FONT_COMPRESSED=y`).

---

## 4. Spacing, Radii & Motion Tokens

### 4.1 Spacing & Radii
- Spacing scale: `XXS=4`, `XS=8`, `SM=12`, `MD=16`, `LG=24`, `XL=32` (px).
- Corner radii: `ORB_RADIUS_BADGE=12`, `ORB_RADIUS_CARD=24`, `ORB_RADIUS_PILL=LV_RADIUS_CIRCLE`.

### 4.2 Motion & Easing
Standard UI transitions stay crisp in the **200–350 ms** window:

| Token | Duration | Easing | Usage |
|---|---|---|---|
| `ORB_ANIM_FAST_MS` | `200 ms` | Spring (`orb_anim_path_spring`) | Cancelled drag snap-back |
| `ORB_ANIM_EXIT_MS` | `250 ms` | Ease-out cubic (`orb_anim_path_ease_out_cubic`) | App exit to Home (right-swipe or PWR) |
| `ORB_ANIM_ENTER_MS` | `280 ms` | Ease-out cubic | App entry fade + subtle rise |
| `ORB_ANIM_SNAP_MS` | `280 ms` | Ease-out cubic | Launcher carousel page settle |
| `ORB_ANIM_SPRING_MS` | `320 ms` | Damped spring (~4% overshoot) | Tactile settle animations |
| `ORB_ANIM_BREATHE_MS` | `3200 ms` | Sinusoidal | Idle Home hero orb gentle vertical float (`±3.5 px`) |

---

## 5. Home Screen (Launcher) Specification

- **One app per screen**: No list views, no icon grids.
- **Cyclic 5-app carousel**: `0: MOSS → 1: 电子挂画 → 2: 电子沙漏 → 3: 贪吃蛇 → 4: 会议纪要 → 0: MOSS`.
- **Composition (466 × 466)**:
  - **Hero luminous orb**: `192 px` diameter sphere inside a `264 × 264 px` pre-rendered halo canvas centered at `(233, 204)` (`44%` height). MOSS adds live blinking dark pill eyes (`20 × 32 px`) on top.
  - **Adjacent edge-peek dots**: `88 px` gradient spheres (`96 × 96` canvas, ~42% opacity) peeking from left (`x = -24`) and right (`x = 394`) edges at `y = 204`, reflecting the real previous/next app colors.
  - **Title**: Centered at `y = 312`, `36 px` pure white.
  - **Hint**: Centered at `y = 360`, `20 px` white at 45% opacity (`轻点进入 · 左右滑切换`).
  - **Pagination dots**: Centered at `y = 424`; inactive `10 × 10 px` (26% white), active `28 × 10 px` pill (100% white), dynamically interpolating width and opacity during drag.
- **Gestures on Home**:
  - Horizontal drag locks when `|dx| >= 16 px` and `|dx| >= 1.1 * |dy|`; active orb, incoming orb, titles, and pagination pill follow the finger smoothly (`stride = 340 px`).
  - Commit to neighbor on release when `|dx| >= 72 px` OR horizontal flick velocity `|vx| >= 450 px/s` (with `|dx| >= 24 px`). Otherwise spring back (`200 ms`).
  - Tap (`|dx|, |dy| < 18 px`, duration `<= 450 ms`, inside central `R = 195 px` disc) enters the active app.

---

## 6. Global Navigation Rules (Strict)

1. **No in-app back buttons**: None of the 5 apps may render a back arrow, close `×`, or home icon.
2. **Global Right-Swipe Back (in any app)**:
   - Tracked globally in `ui/orb_app.c` before child app widgets consume gestures.
   - **Left-edge start** (`start_x <= 72 px`): engages interactive drag at `dx >= 18 px` (`dx >= 1.2 * |dy|`); commits back to Home on release if `dx >= 105 px` or `vx >= 520 px/s`.
   - **Mid-screen start** (`start_x > 72 px`): engages interactive drag at `dx >= 56 px` (`dx >= 1.6 * |dy|`) so vertical/circular in-app gestures (e.g. Hourglass rim dial) never trigger falsely; commits back to Home if `dx >= 155 px` or `vx >= 520 px/s`.
   - While dragging, the active app slides smoothly rightward (`x = 0..466`), a subtle left-edge white pill glow indicates back progress, and Home fades in smoothly underneath.
3. **Universal PWR Key (`GPIO3` on device / `H` in simulator)**:
   - Short press from any app immediately calls `orb_ui_go_home(true)` (`250 ms` ease-out transition + `on_exit()` cleanup).

---

## 7. Tactile-Replacement Feedback (Sound + Micro-Motion)

Because the Waveshare ESP32-S3-Touch-AMOLED-1.75C has **no vibration motor**, physical haptic feedback is replaced by a coordinated pair of **brief restrained sound (10–40 ms)** and **subtle on-screen micro-motion (120–200 ms)**.

### 7.1 Unified UI API (`ui/orb_feedback.h`)
```c
void orb_feedback(orb_feedback_type_t type, lv_obj_t *target);
bool orb_feedback_is_muted(void);
void orb_feedback_set_muted(bool muted); // persisted in KV key "fb_mute"
```

| Level | Acoustic Cue (`assets/sfx/`) | Visual Micro-Motion on `target` | Restraint & Semantics |
|---|---|---|---|
| `ORB_FB_TICK` | `fb_tick.wav` (~22 ms soft glass/wood "da" click) | `140 ms` vertical micro-bounce (`translate_y: 0 -> -5px -> 0`) | Crisp detent on state commitment |
| `ORB_FB_SUCCESS` | `fb_success.wav` (~38 ms C6+G6 harmonic chime) | `180 ms` gentle lift pulse (`translate_y: 0 -> -8px -> 0`) | Completion / positive milestone |
| `ORB_FB_WARN` | `fb_warn.wav` (~38 ms warm low damped thud) | `160 ms` damped horizontal micro-shake (`translate_x: ±8px -> 0`) | Collision / alert / dizzy state |

### 7.2 Restraint & Mute Policy
- **State changes only**: Trigger feedback strictly when a meaningful state transition commits — **never** on raw touch-down, drag movement, or repeated idle ticks.
- **Global Mute Toggle**: Stored persistently in KV storage (`"fb_mute"` via `orb_platform_kv_get_i32` / `set_i32`; press `M` in simulator). When muted, audio is suppressed while the 120–200 ms visual micro-motion still renders.
- **Synthesized Audio Origin**: All WAV files under `assets/sfx/` (`fb_tick.wav`, `fb_success.wav`, `fb_warn.wav`, 22050 Hz 16-bit mono PCM) are **100% procedurally synthesized** by `tools/sfx/generate_sfx.py` (no third-party audio samples). The macOS simulator plays these exact WAVs via SDL2 Audio in interactive mode (`sim/src/sim_platform.c`).

### 7.3 Call Sites (P1 Wired + Planned Phase 2+)
- **Wired in P1**:
  - Home carousel page snap settle → `orb_feedback(ORB_FB_TICK, hero_orb)`
  - Home tap-to-enter app → `orb_feedback(ORB_FB_TICK, hero_orb)`
  - MOSS placeholder shake-dizzy / Hourglass placeholder flip-reset → `ORB_FB_WARN` / `ORB_FB_SUCCESS`
- **Planned for Phase 2+**:
  - **电子沙漏到时 (Hourglass timer complete)** → `ORB_FB_SUCCESS` (paired with rim glow pulse)
  - **贪吃蛇撞墙 (Snake wall/self collision)** → `ORB_FB_WARN` (micro-shake on arena)
  - **MOSS 开始听你说话 (MOSS Live starts listening)** → `ORB_FB_TICK` (subtle face bounce + click)
