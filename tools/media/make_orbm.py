#!/usr/bin/env python3
"""
Convert any static image (PNG/JPEG/WebP/BMP) or animated GIF into moss-orb-badge
ORBM v1 format (512x512 baseline 4:2:0 JPEG frames + JSON metadata + IEEE CRC32).

Usage:
  uv run --with pillow tools/media/make_orbm.py input.jpg -o sim/data/media/current.orbm
  uv run --with pillow tools/media/make_orbm.py anim.gif -o anim.orbm --fps 15
  uv run --with pillow tools/media/make_orbm.py --inspect sim/data/media/current.orbm

Specification: docs/media-format.md
"""

from __future__ import annotations

import argparse
import datetime as dt
import io
import json
import struct
import sys
import zlib
from pathlib import Path
from typing import Any

ORBM_MAGIC = b"ORBM"
ORBM_VERSION = 1
ORBM_SIZE = 512
ORBM_MAX_FRAMES = 1800
ORBM_MAX_FRAME_BYTES = 256 * 1024

DEMO_STROKES = [
    [[218, 109], [245, 118], [273, 127], [296, 121], [318, 114],
     [341, 108], [364, 105], [387, 106], [410, 109], [432, 119], [452, 134]],
    [[237, 137], [265, 152], [292, 170], [320, 190], [346, 209],
     [372, 213], [400, 214], [437, 214]],
]


def default_meta(
    source: str = "upload",
    title: str = "",
    preset: str | None = None,
    demo_strokes: bool = False,
    fx_override: dict[str, Any] | None = None,
) -> dict[str, Any]:
    fx: dict[str, Any] = {
        "enabled": True,
        "wind": {
            "on": False,
            "mode": "field",
            "amp": 4.0,
            "wavelength": 150.0,
            "speed": 0.8,
            "anchor": 0.6,
        },
        "ribbons": {
            "on": True,
            "alg": "v5",
            "feather": 1.5,
            "amp": 8.0,
            "radius": 12.0,
            "wavelength": 200.0,
            "speed": 0.5,
            "strokes": DEMO_STROKES if demo_strokes else [],
        },
        "sheen": {
            "on": True,
            "style": "holo",
            "strength": 0.26,
            "width": 0.45,
            "gyro": True,
            "auto": True,
        },
        "fog": {
            "on": True,
            "density": 0.5,
            "color": "#fff6ec",
        },
        "particles": {
            "on": True,
            "type": "dust",
            "color": "#ffd68c",
            "count": 40,
            "dir": "up",
        },
        "parallax": {
            "on": True,
            "depth": 1.0,
        },
    }
    if fx_override:
        for k, v in fx_override.items():
            if isinstance(v, dict) and isinstance(fx.get(k), dict):
                fx[k].update(v)
            else:
                fx[k] = v

    meta: dict[str, Any] = {
        "source": source,
        "preset": preset,
        "created": dt.datetime.now().astimezone().isoformat(timespec="seconds"),
        "fx": fx,
    }
    if title:
        meta["title"] = title
    return meta


def center_crop_resize_512(img: Any, sat_boost: bool = False) -> Any:
    from PIL import Image, ImageEnhance

    rgb = img.convert("RGB")
    w, h = rgb.size
    if w != h:
        side = min(w, h)
        left = (w - side) // 2
        top = (h - side) // 2
        rgb = rgb.crop((left, top, left + side, top + side))
    if rgb.size != (ORBM_SIZE, ORBM_SIZE):
        rgb = rgb.resize((ORBM_SIZE, ORBM_SIZE), Image.Resampling.LANCZOS)
    if sat_boost:
        rgb = ImageEnhance.Color(rgb).enhance(1.35)
        rgb = ImageEnhance.Contrast(rgb).enhance(1.06)
    return rgb


def encode_baseline_jpeg(img_512: Any, quality: int = 88) -> bytes:
    """Encode 512x512 RGB image as baseline 4:2:0 JPEG <= 256 KB."""
    q = max(20, min(95, quality))
    while q >= 20:
        buf = io.BytesIO()
        img_512.save(
            buf,
            format="JPEG",
            quality=q,
            progressive=False,
            subsampling="4:2:0",
            optimize=True,
        )
        data = buf.getvalue()
        if len(data) <= ORBM_MAX_FRAME_BYTES:
            return data
        q -= 6
    raise RuntimeError("Failed to compress 512x512 JPEG under 256 KB limit")


def pack_orbm(frames: list[bytes], fps: float, meta: dict[str, Any]) -> bytes:
    n = len(frames)
    if n < 1 or n > ORBM_MAX_FRAMES:
        raise ValueError(f"frame_count {n} out of range 1..{ORBM_MAX_FRAMES}")
    fps_x100 = 0 if n == 1 else max(100, min(3000, int(round(fps * 100))))

    meta_bytes = json.dumps(meta, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
    header = struct.pack(
        "<4sHHHHHHI",
        ORBM_MAGIC,
        ORBM_VERSION,
        n,
        ORBM_SIZE,
        ORBM_SIZE,
        fps_x100,
        0,
        len(meta_bytes),
    )
    assert len(header) == 20

    cur_off = 20 + len(meta_bytes) + 8 * n
    index_chunks: list[bytes] = []
    for fdata in frames:
        if len(fdata) == 0 or len(fdata) > ORBM_MAX_FRAME_BYTES:
            raise ValueError(f"Frame size {len(fdata)} out of bounds")
        index_chunks.append(struct.pack("<II", cur_off, len(fdata)))
        cur_off += len(fdata)

    body = b"".join([header, meta_bytes, *index_chunks, *frames])
    crc = zlib.crc32(body) & 0xFFFFFFFF
    return body + struct.pack("<I", crc)


def inspect_orbm(path: Path) -> int:
    raw = path.read_bytes()
    if len(raw) < 24:
        print(f"ERROR: file too small ({len(raw)} bytes)", file=sys.stderr)
        return 1
    magic, ver, n, w, h, fps_x100, rsv, mlen = struct.unpack_from("<4sHHHHHHI", raw, 0)
    calc_crc = zlib.crc32(raw[:-4]) & 0xFFFFFFFF
    file_crc, = struct.unpack_from("<I", raw, len(raw) - 4)
    crc_ok = (calc_crc == file_crc)
    meta_str = raw[20 : 20 + mlen].decode("utf-8", errors="replace")
    print(f"File: {path} ({len(raw)} bytes)")
    print(f"  magic={magic!r} version={ver} frames={n} size={w}x{h} fps={fps_x100/100:.2f} reserved={rsv}")
    print(f"  crc32=0x{file_crc:08x} (computed=0x{calc_crc:08x}) -> {'OK' if crc_ok else 'MISMATCH'}")
    idx_off = 20 + mlen
    sizes = []
    for i in range(n):
        off, sz = struct.unpack_from("<II", raw, idx_off + i * 8)
        sizes.append(sz)
    if sizes:
        print(f"  frame_sizes: min={min(sizes)}B max={max(sizes)}B total={sum(sizes)}B")
    print(f"  meta ({mlen}B): {meta_str}")
    return 0 if (magic == ORBM_MAGIC and ver == ORBM_VERSION and crc_ok) else 1


def convert_input(args: argparse.Namespace) -> int:
    try:
        from PIL import Image, ImageSequence
    except ImportError:
        print(
            "Pillow (PIL) is required. Run via: uv run --with pillow tools/media/make_orbm.py ...",
            file=sys.stderr,
        )
        return 2

    in_path = Path(args.input)
    out_path = Path(args.output)
    if not in_path.exists():
        print(f"ERROR: input not found: {in_path}", file=sys.stderr)
        return 1

    fx_override = json.loads(args.fx_json) if args.fx_json else None
    meta = default_meta(
        source=args.source,
        title=args.title or "",
        preset=args.preset,
        demo_strokes=args.demo_strokes,
        fx_override=fx_override,
    )

    frames_jpg: list[bytes] = []
    fps = 0.0

    with Image.open(in_path) as im:
        is_anim = getattr(im, "is_animated", False) and getattr(im, "n_frames", 1) > 1
        if is_anim:
            durations_ms: list[int] = []
            max_frames = min(args.max_frames, ORBM_MAX_FRAMES)
            for idx, frame in enumerate(ImageSequence.Iterator(im)):
                if idx >= max_frames:
                    break
                dur = int(frame.info.get("duration", 100) or 100)
                durations_ms.append(max(33, dur))
                f512 = center_crop_resize_512(frame, sat_boost=args.sat_boost)
                frames_jpg.append(encode_baseline_jpeg(f512, quality=args.quality))
            if args.fps is not None:
                fps = args.fps
            else:
                avg_ms = sum(durations_ms) / max(1, len(durations_ms))
                fps = max(1.0, min(30.0, 1000.0 / avg_ms))
        else:
            f512 = center_crop_resize_512(im, sat_boost=args.sat_boost)
            frames_jpg.append(encode_baseline_jpeg(f512, quality=args.quality))
            fps = 0.0

    blob = pack_orbm(frames_jpg, fps=fps, meta=meta)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(blob)
    print(
        f"Wrote {out_path}: {len(blob)} bytes, {len(frames_jpg)} frame(s), "
        f"fps={fps:.2f}, crc32=0x{struct.unpack_from('<I', blob, len(blob)-4)[0]:08x}"
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Convert image/GIF to ORBM v1 file.")
    ap.add_argument("input", nargs="?", help="Input image or animated GIF path")
    ap.add_argument("-o", "--output", help="Output .orbm file path")
    ap.add_argument("--inspect", metavar="ORBM", help="Inspect & verify an existing .orbm file")
    ap.add_argument("--fps", type=float, default=None, help="Override animation FPS (1..30)")
    ap.add_argument("--max-frames", type=int, default=180, help="Max frames for GIF (<=1800)")
    ap.add_argument("--quality", type=int, default=88, help="JPEG quality (20..95)")
    ap.add_argument("--source", default="upload", choices=["upload", "generate"])
    ap.add_argument("--preset", default=None)
    ap.add_argument("--title", default="")
    ap.add_argument("--fx-json", default=None, help="JSON dict merged into metadata.fx")
    ap.add_argument("--demo-strokes", action="store_true", help="Include v4 demo ribbon strokes")
    ap.add_argument("--sat-boost", action="store_true", help="Apply v4 saturate(1.35)+contrast(1.06)")
    args = ap.parse_args()

    if args.inspect:
        return inspect_orbm(Path(args.inspect))
    if not args.input or not args.output:
        ap.error("Provide input and -o/--output, or --inspect <file>")
    return convert_input(args)


if __name__ == "__main__":
    raise SystemExit(main())
