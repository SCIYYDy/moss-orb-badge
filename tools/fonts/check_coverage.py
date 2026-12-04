#!/usr/bin/env python3
"""Verify character coverage of generated LVGL binary fonts against:
  1. All 6,763 GB2312 Simplified Chinese characters (L1 + L2)
  2. All real text in docs/probe-logs/ (MOSS Live, ASR, meeting transcript, summary)
  3. All C string literals in ui/
  4. Key colloquial/chat characters (嗯, 嘞, 呗, 鑫, 啰, 喔)

Parses the actual LVGL binary font ('head' + 'cmap' tables) in assets/fonts/*.bin
so the check validates the real compiled font artifacts, not just text lists.
"""

import glob
import os
import re
import struct
import sys


def parse_binfont_codepoints(bin_path: str) -> tuple[dict, set[int]]:
    """Parse LVGL binary font header and cmap tables; return (header_info, set of Unicode codepoints)."""
    with open(bin_path, "rb") as f:
        data = f.read()

    if len(data) < 48:
        raise ValueError(f"{bin_path}: file too small ({len(data)} B)")

    head_len, head_tag = struct.unpack_from("<I4s", data, 0)
    if head_tag != b"head":
        raise ValueError(f"{bin_path}: missing 'head' table (got {head_tag!r})")

    (
        version,
        tables_count,
        font_size,
        ascent,
        descent,
        typo_ascent,
        typo_descent,
        typo_line_gap,
        min_y,
        max_y,
        default_adv_w,
        kern_scale,
        index_to_loc_fmt,
        glyph_id_fmt,
        adv_w_fmt,
        bpp,
        xy_bits,
        wh_bits,
        adv_w_bits,
        compression_id,
        subpx_mode,
        _pad,
        underline_pos,
        underline_thick,
    ) = struct.unpack_from("<IHHHhHHhhhHHBBBBBBBBBBhH", data, 8)

    info = {
        "size_bytes": len(data),
        "font_size": font_size,
        "bpp": bpp,
        "compression_id": compression_id,
        "tables_count": tables_count,
        "index_to_loc_fmt": index_to_loc_fmt,
        "glyph_header_bits": adv_w_bits + 2 * xy_bits + 2 * wh_bits,
        "xy_bits": xy_bits,
        "wh_bits": wh_bits,
        "adv_w_bits": adv_w_bits,
    }

    cmap_start = head_len
    cmap_len, cmap_tag, cmap_count = struct.unpack_from("<I4sI", data, cmap_start)
    if cmap_tag != b"cmap":
        raise ValueError(f"{bin_path}: missing 'cmap' table (got {cmap_tag!r})")

    codepoints: set[int] = set()
    entry_ofs = cmap_start + 12
    for i in range(cmap_count):
        (
            data_offset,
            range_start,
            range_length,
            glyph_id_start,
            data_entries_count,
            format_type,
            _cpad,
        ) = struct.unpack_from("<IIHHHBB", data, entry_ofs + i * 16)

        sub_pos = cmap_start + data_offset
        if format_type == 2:  # FORMAT0_TINY
            for rcp in range(range_length):
                codepoints.add(range_start + rcp)
        elif format_type == 0:  # FORMAT0_FULL
            for rcp in range(data_entries_count):
                gid_ofs = data[sub_pos + rcp]
                if gid_ofs != 0 or rcp == 0:
                    codepoints.add(range_start + rcp)
        elif format_type in (1, 3):  # SPARSE_FULL (1) or SPARSE_TINY (3)
            for j in range(data_entries_count):
                rcp = struct.unpack_from("<H", data, sub_pos + j * 2)[0]
                codepoints.add(range_start + rcp)
        else:
            raise ValueError(f"{bin_path}: unknown cmap format_type {format_type}")

    info["glyph_count"] = len(codepoints)
    return info, codepoints


def collect_gb2312_hanzi() -> set[int]:
    cps: set[int] = set()
    for row in range(16, 88):
        b1 = 0xA0 + row
        for col in range(1, 95):
            if row == 55 and col >= 90:
                continue
            b2 = 0xA0 + col
            try:
                ch = bytes([b1, b2]).decode("gb2312")
                cps.add(ord(ch))
            except UnicodeDecodeError:
                pass
    return cps


def extract_text_chars(path: str) -> set[int]:
    with open(path, "r", encoding="utf-8", errors="ignore") as f:
        text = f.read()
    if path.endswith((".json", ".jsonl")):
        text = re.sub(r"\\u([0-9a-fA-F]{4})", lambda m: chr(int(m.group(1), 16)), text)
    return {ord(ch) for ch in text if not ch.isspace() and ord(ch) >= 0x20}


def extract_ui_literal_chars(ui_dir: str) -> set[int]:
    cps: set[int] = set()
    for root, _, files in os.walk(ui_dir):
        if "fonts" in root.split(os.sep):
            continue
        for fn in sorted(files):
            if not fn.endswith((".c", ".h")):
                continue
            # Emotion rule table matches emoji in model/user text; it is never rendered.
            if fn.startswith("orb_moss_emotion_rules"):
                continue
            with open(os.path.join(root, fn), "r", encoding="utf-8", errors="ignore") as f:
                src = f.read()
            for m in re.finditer(r'"((?:[^"\\]|\\.)*)"', src):
                for ch in m.group(1):
                    if not ch.isspace() and ord(ch) >= 0x20:
                        cps.add(ord(ch))
    return cps


def main() -> int:
    script_dir = os.path.dirname(os.path.abspath(__file__))
    repo_root = os.path.abspath(os.path.join(script_dir, "..", ".."))
    fonts_dir = os.path.join(repo_root, "assets", "fonts")

    font_names = [
        "orb_font_ui_20.bin",
        "orb_font_ui_26.bin",
        "orb_font_ui_36.bin",
        "orb_font_display_76.bin",
    ]

    total_bytes = 0
    font_cps: dict[str, set[int]] = {}
    print("=== Binary Font Summary ===")
    for name in font_names:
        path = os.path.join(fonts_dir, name)
        if not os.path.isfile(path):
            print(f"ERROR: missing font file {path}", file=sys.stderr)
            return 1
        info, cps = parse_binfont_codepoints(path)
        font_cps[name] = cps
        total_bytes += info["size_bytes"]
        print(
            f"  {name:24s}: {info['size_bytes']:9,d} B ({info['size_bytes']/1024:7.1f} KB) | "
            f"glyphs={info['glyph_count']:5d} | size={info['font_size']:2d}px | "
            f"bpp={info['bpp']} | comp={info['compression_id']} | hdr_bits={info['glyph_header_bits']}"
        )
    print(f"  {'TOTAL':24s}: {total_bytes:9,d} B ({total_bytes/1024:7.1f} KB = {total_bytes/(1024*1024):.3f} MiB)")

    cps20 = font_cps["orb_font_ui_20.bin"]
    cps26 = font_cps["orb_font_ui_26.bin"]
    cps36 = font_cps["orb_font_ui_36.bin"]

    failed = False
    print("\n=== Coverage Checks (orb_font_ui_20.bin) ===")

    # 1. Full GB2312 (6,763 hanzi)
    gb = collect_gb2312_hanzi()
    miss_gb = sorted(gb - cps20)
    print(f"  GB2312 hanzi ({len(gb)}): missing={len(miss_gb)}")
    if miss_gb:
        print(f"    MISSING GB2312: {''.join(chr(c) for c in miss_gb[:50])}")
        failed = True

    # 2. Key colloquial/chat chars
    key_chars = "嗯嘞呗鑫啰喔"
    miss_key = [ch for ch in key_chars if ord(ch) not in cps20]
    print(f"  Key chat chars ({key_chars}): missing={len(miss_key)}")
    if miss_key:
        print(f"    MISSING KEY: {''.join(miss_key)}")
        failed = True

    # 3. Real probe logs (Live, ASR, transcript, summary, etc.)
    probe_dir = os.path.join(repo_root, "docs", "probe-logs")
    probe_all: set[int] = set()
    for p in sorted(glob.glob(os.path.join(probe_dir, "*"))):
        if not os.path.isfile(p):
            continue
        cs = extract_text_chars(p)
        miss = sorted(cs - cps20)
        probe_all |= cs
        if miss:
            print(f"  [FAIL] {os.path.basename(p)}: missing={len(miss)} ({''.join(chr(c) for c in miss)})")
            failed = True
    miss_probe = sorted(probe_all - cps20)
    print(f"  docs/probe-logs/ ({len(probe_all)} unique chars): missing={len(miss_probe)}")

    # 4. ui/ string literals (checked against 20px, 26px, 36px)
    ui_cps = extract_ui_literal_chars(os.path.join(repo_root, "ui"))
    for label, target_cps in [("ui_20", cps20), ("ui_26", cps26), ("ui_36", cps36)]:
        miss_ui = sorted(ui_cps - target_cps)
        print(f"  ui/ literals ({len(ui_cps)} unique chars) in {label}: missing={len(miss_ui)}")
        if miss_ui:
            print(f"    MISSING in {label}: {''.join(chr(c) for c in miss_ui)}")
            failed = True

    if failed:
        print("\nCOVERAGE CHECK FAILED!", file=sys.stderr)
        return 1
    print("\nALL COVERAGE CHECKS PASSED (0 missing glyphs)!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
