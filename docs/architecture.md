# moss-orb-badge Software & Hardware Architecture

Repository: `https://github.com/SCIYYDy/moss-orb-badge`

## 1. Layered Architecture

`moss-orb-badge` enforces a strict boundary between **platform-independent LVGL 9 UI code (`ui/`)** and **platform backends (`firmware/` vs `sim/`)**. Both targets compile the exact same `ui/` sources via CMake with zero file duplication and identical LVGL `9.5.0` rendering semantics.

```mermaid
flowchart TD
    Apps["ui/apps/ (6 Apps: MOSS, Frame, Hourglass, Snake, Meeting, Settings)"] --> Framework["ui/orb_app.c (Lifecycle, Global Back Gesture, IMU Filter)"]
    Launcher["ui/orb_launcher.c (Circular 6-App Home Carousel)"] --> Framework
    Theme["ui/orb_theme.c + ui/orb_orb_art.c + ui/fonts/"] --> Launcher
    Theme --> Apps
    Framework --> Contract["ui/orb_platform.h (Platform Abstraction Contract)"]
    Contract --> HAL["firmware/components/orb_hal/ (ESP-IDF 5.5.5 + Waveshare BSP 3.0.0)"]
    Contract --> SimPlat["sim/src/sim_platform.c (macOS SDL2 + Headless PNG Runner)"]
```

---

## 2. Repository Structure

```text
moss-orb-badge/
├── ui/                          # Platform-independent LVGL 9.5.0 C code (shared)
│   ├── CMakeLists.txt           # Dual-mode: ESP-IDF component OR standard CMake static lib
│   ├── orb_ui.h                 # Public UI bootstrap & navigation entry points
│   ├── orb_platform.h           # Hardware/OS abstraction contract (IMU, keys, audio, time, KV)
│   ├── orb_theme.h / .c         # Design tokens, safe-area math, easing paths
│   ├── orb_feedback.h / .c      # Unified sound + micro-motion tactile-replacement feedback + KV mute
│   ├── orb_orb_art.h / .c       # Boot-time procedural bitmap cache (orbs, halos, glows)
│   ├── orb_launcher.h / .c      # Circular Home carousel with follow-finger swipe
│   ├── orb_app.h / .c           # App registry, on_enter/on_exit/on_tick, global back swipe
│   ├── apps/                    # 6 applications (MOSS, Frame, Hourglass, Snake, Meeting, Settings)
│   │   ├── orb_apps.h / .c
│   │   ├── orb_app_moss.c
│   │   ├── orb_app_frame.c
│   │   ├── orb_app_hourglass.c
│   │   ├── orb_app_snake.c
│   │   ├── orb_app_meeting.c
│   │   └── orb_app_settings.c
│   └── fonts/                   # Zero-copy LVGL binary font loader + OFL licenses
│       ├── orb_fonts.h / .c     # Direct mmap reader for lv_font_conv --format bin + ORBA v1 pack
│       └── licenses/            # SIL OFL 1.1 licenses (Noto Sans SC + Outfit)
├── assets/
│   ├── fonts/                   # Generated 4bpp RLE LVGL binary fonts (~1.34 MiB total)
│   │   └── orb_font_{ui_20,ui_26,ui_36,display_76}.bin
│   └── sfx/                     # Procedurally synthesized 22050Hz mono tactile SFX WAVs
│       ├── fb_tick.wav
│       ├── fb_success.wav
│       └── fb_warn.wav
├── firmware/                    # ESP-IDF v5.5.5 project (target: esp32s3)
│   ├── CMakeLists.txt           # Includes ../ui via EXTRA_COMPONENT_DIRS (no copying)
│   ├── partitions.csv           # 16MB flash layout (OTA dual-slot + assets + media)
│   ├── sdkconfig.defaults       # Octal PSRAM, 16MB QIO Flash, LVGL 9.5.0, 240MHz
│   ├── dependencies.lock        # Pinned Waveshare BSP 3.0.0, QMI8658 2.0.2, LVGL 9.5.0
│   ├── main/
│   │   ├── CMakeLists.txt
│   │   ├── idf_component.yml
│   │   └── main.c
│   └── components/orb_hal/      # Board HAL implementing orb_platform.h
│       ├── include/orb_hal.h
│       ├── orb_hal_display.c    # BSP CO5300 + CST9217 + esp_lv_adapter
│       ├── orb_hal_imu.c        # QMI8658 over shared BSP I2C1 (addr 0x6B, INT1=GPIO21)
│       ├── orb_hal_power.c      # AXP2101 over shared BSP I2C1 (addr 0x34)
│       ├── orb_hal_buttons.c    # PWR (GPIO3 active-high) & BOOT (GPIO0 active-low)
│       ├── orb_hal_audio.c      # BSP ES8311 speaker (PA=GPIO46) & ES7210 mic
│       └── orb_hal_platform.c   # Bridges orb_hal_* + NVS + esp_timer to ui/orb_platform.h
├── sim/                         # macOS SDL2 simulator + headless PNG capture tool
│   ├── CMakeLists.txt           # Reuses firmware LVGL 9.5.0 or fetches v9.5.0 + ../ui
│   ├── lv_conf.h                # Matches firmware RGB565 + compressed font settings
│   ├── scripts/p1_capture.txt   # Deterministic script for P1 acceptance screenshots
│   └── src/
│       ├── main.c               # 466x466 SDL2 window + --script/--out headless runner
│       ├── sim_platform.h / .c  # Simulated IMU, keys, SDL2 WAV audio, virtual clock, KV
│       └── sim_png.h / .c       # Anti-aliased circular AMOLED bezel mask + libpng export
├── tools/
│   ├── fonts/                   # Reproducible OFL binary font pipeline
│   │   ├── build_charset.py
│   │   ├── generate_fonts.sh
│   │   ├── check_coverage.py
│   │   ├── pack_assets.py
│   │   ├── charset_cjk_common.txt
│   │   └── charset_cjk_title.txt
│   └── sfx/
│       └── generate_sfx.py      # Procedural tactile WAV generator -> assets/sfx/
└── docs/
    ├── architecture.md
    ├── design-system.md
    └── screenshots/p1/          # Verified P1 simulator screenshots
```

---

## 3. Target Hardware Mapping (ESP32-S3-Touch-AMOLED-1.75C)

Verified against `waveshare/esp32_s3_touch_amoled_1_75c` v3.0.0 (`include/bsp/esp32_s3_touch_amoled_1_75c.h`) and Waveshare's official `01_AXP2101` / `04_Immersive_block` ESP-IDF examples:

| Subsystem | Chip / Interface | Pins / Address | Source / Notes |
|---|---|---|---|
| MCU | ESP32-S3R8 | 240 MHz dual-core, 8MB Octal PSRAM, 16MB Flash (planned) | Official spec conflicts 16/32MB; planned for 16MB |
| Display | CO5300 466×466 AMOLED (QSPI, RGB565) | CS=12, PCLK=38, D0..D3=4..7, RST=1, gap X=6 | BSP 3.0.0 (`bsp_display_start`) |
| Touch | CST9217 (I2C1) | SCL=14, SDA=15, RST=2, INT=11 | BSP 3.0.0 (`bsp_touch_new`) |
| IMU | QMI8658 6-axis (I2C1) | Addr `0x6B` (`QMI8658_ADDRESS_HIGH`), INT1=GPIO21 | `04_Immersive_block` + schematic |
| PMIC | AXP2101 (I2C1) | Addr `0x34`, Chip ID `0x4A` | `01_AXP2101/main/axp2101_registers.h` |
| Speaker | ES8311 DAC + PA (I2S1 + I2C1) | MCLK=16, SCLK=9, LCLK=45, DOUT=8, PA=GPIO46 | BSP 3.0.0 (`bsp_audio_codec_speaker_init`) |
| Microphones | ES7210 Dual-Mic + MIC3 AEC Ref (I2S1 + I2C1) | DSIN=10 (shared I2S1 + I2C1) | BSP 3.0.0 (`bsp_audio_codec_microphone_init`) |
| Buttons | PWR & BOOT | PWR=GPIO3 (active-high, **TBD on hardware**), BOOT=GPIO0 (active-low) | Spec + `04_Immersive_block` |
| Storage / RTC | None | No microSD slot, no external RTC | Wall clock relies on SNTP sync |

---

## 4. Performance & Memory Architecture (30 FPS Target)

### 4.1 LVGL Draw Buffer Placement: PSRAM vs Internal SRAM
We place LVGL's double partial draw buffers in **8MB Octal PSRAM (80 MHz)**, matching Waveshare BSP 3.0.0 (`esp_lv_adapter`: `buffer_height = 50`, `use_psram = true`, `require_double_buffer = true` → `466 × 50 × 2 = 46.6 KB × 2 ≈ 93 KB`).

**Rationale & Trade-offs:**
- **Internal SRAM preservation**: ESP32-S3 has ~512 KB total internal SRAM (~300 KB usable after ROM/IDF/FreeRTOS). Keeping ~93–180 KB of LVGL draw buffers out of internal SRAM reserves fast DMA-capable SRAM for Wi-Fi/BLE stacks, TLS sockets, I2S AEC audio DMA buffers, and system stacks (`CONFIG_LV_ATTRIBUTE_FAST_MEM_USE_IRAM=n`, `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=2048`, `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=49152`; see `docs/memory-budget.md`).
- **Sufficient throughput for 30+ fps**: Octal 80 MHz PSRAM combined with 64 KB D-Cache (64 B cache line) and asynchronous QSPI SPI DMA (`CONFIG_BSP_LCD_TRANS_QUEUE_DEPTH=10`) transfers a 46.6 KB strip in `< 2.5 ms` at 40–80 MHz QSPI. Partial invalidation ensures typical frames redraw only 1–3 strips.
- **Fallback option**: If profiling on real hardware shows full-screen swipe frames dipping below 30 fps due to PSRAM contention during simultaneous Wi-Fi + audio streaming, `orb_hal_display.c` can switch to `bsp_display_start_with_config()` with smaller 24-line internal SRAM strips (~45 KB total) without touching `ui/`.

### 4.2 Pre-Rendered Bitmap Caching (`ui/orb_orb_art.c`)
- Full-screen per-frame blur, multi-stop gradients, and shadow rendering are avoided completely.
- At startup, `orb_art_init()` procedurally renders the 6 hero orbs (`264×264` ARGB8888), 6 edge-peek spheres (`96×96` ARGB8888), MOSS ambient glow (`320×320` ARGB8888), Frame sunset artwork (`466×466` RGB565), and Hourglass sand mound (`260×100` ARGB8888) **once** into LVGL draw buffers allocated from PSRAM (~2.7 MB of 8 MB PSRAM, **0 KB Flash**).
- Idle animations only mutate small bounding boxes (hero orb vertical float, 20×32 eye height, 5 small wave bars, 4 tiny 6×6 sand grains).

---

## 5. 16MB Flash Partition Table (`firmware/partitions.csv`)

| Partition | Type / SubType | Offset | Size | Purpose |
|---|---|---|---|---|
| `nvs` | `data / nvs` | `0x009000` | `24 KB` | KV config (`orb` namespace), Wi-Fi creds |
| `otadata` | `data / ota` | `0x00F000` | `8 KB` | Active OTA slot selector |
| `phy_init` | `data / phy` | `0x011000` | `4 KB` | RF calibration data |
| `ota_0` | `app / ota_0` | `0x020000` | `3.5 MB` (`0x380000`) | Primary firmware image slot |
| `ota_1` | `app / ota_1` | `0x3A0000` | `3.5 MB` (`0x380000`) | Secondary OTA firmware image slot |
| `assets` | `data / spiffs` | `0x720000` | `2.0 MB` (`0x200000`) | Zero-copy `ORBA` v1 binary font pack (`1,408,128 B` / `1.343 MiB`, `32.9%` free); `esp_partition_mmap` at boot, flashed via `idf.py flash` |
| `media` | `data / fat` | `0x920000` | `6.5 MB` (`0x680000`) | Electronic Frame single media file |

Total allocated: `15.625 MB` (`0xFA0000`), leaving `384 KB` headroom within `16 MB` (`0x1000000`).

---

## 6. Build & Run Commands

### 6.1 ESP-IDF Firmware (ESP32-S3)
```sh
source ~/esp/esp-idf/export.sh
cd firmware
idf.py set-target esp32s3
idf.py build
idf.py size
```

### 6.2 macOS SDL2 Simulator
```sh
# Configure & build (reuses firmware/managed_components/lvgl__lvgl if present, else fetches v9.5.0)
cmake -G Ninja -B sim/build sim
cmake --build sim/build -j

# Interactive 466x466 window (Mouse=touch, WASD/Arrows=tilt, Space=shake, F=flip, H=PWR home, M=mute)
./sim/build/orb_sim

# Headless deterministic PNG capture
./sim/build/orb_sim --script sim/scripts/p1_capture.txt --out docs/screenshots/p1
```

### 6.3 Regenerate OFL Binary Fonts & Synthesized SFX
```sh
./tools/fonts/generate_fonts.sh      # Writes assets/fonts/orb_font_*.bin & runs check_coverage.py
python3 tools/fonts/check_coverage.py # Verifies 0 missing glyphs across GB2312, probe-logs & ui/
python3 tools/sfx/generate_sfx.py
```
On ESP32-S3 builds, `firmware/main/CMakeLists.txt` runs `tools/fonts/pack_assets.py` to build `firmware/build/assets.bin` (`ORBA` v1 with IEEE CRC32) and registers it with `esptool_py_flash_to_partition(flash "assets" ...)` so `idf.py flash` writes `assets.bin` to `0x720000` automatically. The macOS simulator reads the exact same `assets/fonts/orb_font_*.bin` files directly via `sim/src/sim_fonts.c`.

---

## 7. Hardware Bring-Up TODOs (Requires Physical Board)

1. **Flash capacity**: Confirm whether delivered board ships with 16MB or 32MB flash (currently planned conservatively at 16MB).
2. **PWR key (`GPIO3`)**: Verify active-high level, pull-down behavior, and interaction with AXP2101 long-press hardware power-off (`orb_hal_buttons.c`).
3. **QMI8658 axis orientation**: Verify screen-aligned sign/swap mapping (`+X` right, `+Y` down, `+Z` face-up `+1.0g`) in `orb_hal_imu.c`.
4. **CST9217 touch orientation**: Verify BSP 3.0.0 default `mirror_x=1, mirror_y=1` matches physical mounting (`orb_hal_display.c`).
5. **AXP2101 rails & fuel gauge**: Verify LDO voltages, charging current limits, and battery ADC enable register (`0x30`) in `orb_hal_power.c`.
6. **ES7210 multi-channel audio & async tone playback**: Reconfigure I2S1 from BSP default 22050 Hz mono to 16 kHz TDM for dual-mic + MIC3 speaker AEC reference, and move tone synthesis in `orb_hal_audio.c` off the LVGL thread onto a dedicated audio task.
7. **On-device FPS & PSRAM profiling**: Measure real frame times during carousel swipe and right-swipe back at 240 MHz.
