#!/usr/bin/env python3
"""Pack assets/fonts/*.bin into a zero-copy mmap binary image (ORBA v1) for the ESP32-S3 'assets' partition.

Format (all little-endian):
  Header (20 bytes):
    0..3   : magic = b"ORBA" (0x4142524F)
    4..7   : version = 1
    8..11  : file_count = N
    12..15 : total_size (bytes)
    16..19 : crc32 (IEEE CRC32 of bytes [20 .. total_size))
  Entry table (N * 40 bytes, starting at offset 20):
    0..31  : name (UTF-8/ASCII NUL-padded filename, max 31 chars)
    32..35 : offset (16-byte aligned from start of pack)
    36..39 : size (exact file byte length)
  Payloads:
    Each file aligned to 16-byte boundary (zero-padded).
"""

import argparse
import json
import os
import struct
import sys
import zlib

ORBA_MAGIC = b"ORBA"
ORBA_VERSION = 1
ORBA_META_ENTRY_NAME = "orb_assets_meta.json"
ALIGN = 16


def align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def parse_partition_size(csv_path: str, label: str) -> int:
    with open(csv_path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            parts = [p.strip() for p in line.split(",")]
            if len(parts) >= 5 and parts[0] == label:
                sz = parts[4]
                if sz.lower().endswith("k"):
                    return int(sz[:-1], 0) * 1024
                if sz.lower().endswith("m"):
                    return int(sz[:-1], 0) * 1024 * 1024
                return int(sz, 0)
    raise ValueError(f"Partition '{label}' not found in {csv_path}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Pack LVGL binary fonts into ORBA v1 assets partition image")
    ap.add_argument("--in-dir", required=True, help="Directory containing orb_font_*.bin files")
    ap.add_argument("--out", required=True, help="Output assets.bin image path")
    ap.add_argument("--partitions-csv", help="Optional partitions.csv to validate partition size")
    ap.add_argument("--partition-label", default="assets", help="Partition name in partitions.csv")
    ap.add_argument("--max-size", type=lambda x: int(x, 0), default=0, help="Explicit max size in bytes")
    ap.add_argument("--resource-version", type=int, default=1, help="Logical assets resource version (>=1, stored in orb_assets_meta.json)")
    args = ap.parse_args()

    if args.resource_version < 1:
        print(f"ERROR: --resource-version must be >= 1 (got {args.resource_version})", file=sys.stderr)
        return 1

    required_files = [
        "orb_font_ui_20.bin",
        "orb_font_ui_26.bin",
        "orb_font_ui_36.bin",
        "orb_font_display_76.bin",
    ]

    blobs: list[tuple[str, bytes]] = []
    for name in required_files:
        p = os.path.join(args.in_dir, name)
        if not os.path.isfile(p):
            print(f"ERROR: missing required font binary: {p}", file=sys.stderr)
            return 1
        with open(p, "rb") as f:
            blobs.append((name, f.read()))

    meta_bytes = json.dumps(
        {
            "format_version": ORBA_VERSION,
            "resource_version": args.resource_version,
        },
        separators=(",", ":"),
    ).encode("utf-8")
    blobs.append((ORBA_META_ENTRY_NAME, meta_bytes))

    header_size = 20
    table_size = len(blobs) * 40
    cur_ofs = align_up(header_size + table_size, ALIGN)

    entries = bytearray()
    payload = bytearray()
    payload.extend(b"\x00" * (cur_ofs - (header_size + table_size)))

    for name, data in blobs:
        name_b = name.encode("ascii")
        if len(name_b) >= 32:
            print(f"ERROR: asset name too long: {name}", file=sys.stderr)
            return 1
        entries.extend(struct.pack("<32sII", name_b.ljust(32, b"\x00"), cur_ofs, len(data)))
        payload.extend(data)
        aligned_end = align_up(cur_ofs + len(data), ALIGN)
        if aligned_end > cur_ofs + len(data):
            payload.extend(b"\x00" * (aligned_end - (cur_ofs + len(data))))
        cur_ofs = aligned_end

    body = bytes(entries) + bytes(payload)
    total_size = header_size + len(body)
    crc = zlib.crc32(body) & 0xFFFFFFFF
    header = struct.pack("<4sIIII", ORBA_MAGIC, ORBA_VERSION, len(blobs), total_size, crc)
    image = header + body

    max_size = args.max_size
    if not max_size and args.partitions_csv:
        max_size = parse_partition_size(args.partitions_csv, args.partition_label)

    if max_size > 0 and total_size > max_size:
        print(
            f"ERROR: assets image ({total_size:,d} B) exceeds partition '{args.partition_label}' ({max_size:,d} B)!",
            file=sys.stderr,
        )
        return 1

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "wb") as f:
        f.write(image)

    if max_size > 0:
        free_b = max_size - total_size
        free_pct = 100.0 * free_b / max_size
        print(
            f"[pack_assets] wrote {args.out}: {total_size:,d} B (0x{total_size:x}) / "
            f"{max_size:,d} B (0x{max_size:x}) — {free_b:,d} B ({free_pct:.1f}%) free, "
            f"format_version={ORBA_VERSION}, resource_version={args.resource_version}, crc32=0x{crc:08x}"
        )
    else:
        print(
            f"[pack_assets] wrote {args.out}: {total_size:,d} B (0x{total_size:x}), "
            f"format_version={ORBA_VERSION}, resource_version={args.resource_version}, crc32=0x{crc:08x}"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
