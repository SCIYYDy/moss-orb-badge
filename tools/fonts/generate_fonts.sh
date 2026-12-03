#!/usr/bin/env bash
# Generate LVGL 9 binary font files (.bin) from OFL-licensed Noto Sans SC + Outfit fonts.
#
# Fonts & Licenses:
#   - Noto Sans SC (SIL Open Font License 1.1)
#     Source: https://github.com/notofonts/noto-cjk (Sans/SubsetOTF/SC/)
#   - Outfit (SIL Open Font License 1.1)
#     Source: https://github.com/Outfitio/Outfit-Fonts (fonts/ttf/)
#
# Output:
#   assets/fonts/orb_font_{ui_20,ui_26,ui_36,display_76}.bin
#   Packed into the ESP32-S3 'assets' Flash partition at build time and read directly
#   by both firmware (zero-copy esp_partition_mmap) and macOS simulator.
#
# Requirements:
#   - python3
#   - node / npx (invokes lv_font_conv@1.5.x)
#
# Usage:
#   ./tools/fonts/generate_fonts.sh [FONT_CACHE_DIR]

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
OUT_DIR="${REPO_ROOT}/assets/fonts"
CACHE_DIR="${1:-${SCRIPT_DIR}/.cache}"

mkdir -p "${OUT_DIR}" "${CACHE_DIR}"

download_if_missing() {
    local url="$1"
    local dst="$2"
    if [[ ! -f "${dst}" ]]; then
        echo "Downloading $(basename "${dst}")..."
        curl -fL --retry 3 "${url}" -o "${dst}"
    fi
}

download_if_missing \
    "https://github.com/notofonts/noto-cjk/raw/main/Sans/SubsetOTF/SC/NotoSansSC-Regular.otf" \
    "${CACHE_DIR}/NotoSansSC-Regular.otf"
download_if_missing \
    "https://github.com/notofonts/noto-cjk/raw/main/Sans/SubsetOTF/SC/NotoSansSC-Medium.otf" \
    "${CACHE_DIR}/NotoSansSC-Medium.otf"
download_if_missing \
    "https://github.com/Outfitio/Outfit-Fonts/raw/main/fonts/ttf/Outfit-ExtraLight.ttf" \
    "${CACHE_DIR}/Outfit-ExtraLight.ttf"
download_if_missing \
    "https://github.com/Outfitio/Outfit-Fonts/raw/main/fonts/ttf/Outfit-Regular.ttf" \
    "${CACHE_DIR}/Outfit-Regular.ttf"
download_if_missing \
    "https://github.com/Outfitio/Outfit-Fonts/raw/main/fonts/ttf/Outfit-SemiBold.ttf" \
    "${CACHE_DIR}/Outfit-SemiBold.ttf"

python3 "${SCRIPT_DIR}/build_charset.py" "${SCRIPT_DIR}"

CJK_COMMON="$(cat "${SCRIPT_DIR}/charset_cjk_common.txt")"
CJK_TITLE="$(cat "${SCRIPT_DIR}/charset_cjk_title.txt")"

LV_FONT_CONV=(npx --yes lv_font_conv)

echo "Generating orb_font_ui_20.bin (20px, Outfit Regular + Noto Sans SC Regular, 4bpp RLE compressed)..."
"${LV_FONT_CONV[@]}" \
    --bpp 4 --size 20 --format bin \
    --font "${CACHE_DIR}/Outfit-Regular.ttf" -r 0x20-0x7E \
    --font "${CACHE_DIR}/NotoSansSC-Regular.otf" --symbols "${CJK_COMMON}" \
    -o "${OUT_DIR}/orb_font_ui_20.bin"

echo "Generating orb_font_ui_26.bin (26px, Outfit SemiBold + Noto Sans SC Medium, 4bpp RLE compressed)..."
"${LV_FONT_CONV[@]}" \
    --bpp 4 --size 26 --format bin \
    --font "${CACHE_DIR}/Outfit-SemiBold.ttf" -r 0x20-0x7E \
    --font "${CACHE_DIR}/NotoSansSC-Medium.otf" --symbols "${CJK_TITLE}" \
    -o "${OUT_DIR}/orb_font_ui_26.bin"

echo "Generating orb_font_ui_36.bin (36px, Outfit SemiBold + Noto Sans SC Medium, 4bpp RLE compressed)..."
"${LV_FONT_CONV[@]}" \
    --bpp 4 --size 36 --format bin \
    --font "${CACHE_DIR}/Outfit-SemiBold.ttf" -r 0x20-0x7E \
    --font "${CACHE_DIR}/NotoSansSC-Medium.otf" --symbols "${CJK_TITLE}" \
    -o "${OUT_DIR}/orb_font_ui_36.bin"

echo "Generating orb_font_display_76.bin (76px, Outfit ExtraLight, ASCII/digits, 4bpp RLE compressed)..."
"${LV_FONT_CONV[@]}" \
    --bpp 4 --size 76 --format bin \
    --font "${CACHE_DIR}/Outfit-ExtraLight.ttf" -r 0x20-0x7E \
    -o "${OUT_DIR}/orb_font_display_76.bin"

echo "Done! Generated LVGL binary font files:"
ls -lh "${OUT_DIR}"/orb_font_*.bin
python3 "${SCRIPT_DIR}/check_coverage.py"
