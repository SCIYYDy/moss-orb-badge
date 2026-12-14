#!/usr/bin/env python3
"""
Generate circular device-framed screenshots, horizontal hero banner, and GIFs
for README.md from headless orb_sim captures.

Requirements:
  - ./sim/build/orb_sim (built macOS simulator)
  - ffmpeg on PATH

Usage:
  python3 tools/readme/generate_readme_assets.py
"""

from __future__ import annotations

import argparse
import hashlib
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SIM = REPO_ROOT / "sim" / "build" / "orb_sim"
DEFAULT_SCRIPT = REPO_ROOT / "sim" / "scripts" / "readme_capture.txt"
DEFAULT_OUT = REPO_ROOT / "docs" / "readme"

# Geometry for 540x540 device-framed canvas around 466x466 OLED screen
CANVAS_SIZE = 540
SCREEN_SIZE = 466
OFFSET = (CANVAS_SIZE - SCREEN_SIZE) // 2  # 37
R_SCREEN = 230.5
R_BEZEL_IN = 231.5
R_BEZEL_OUT = 248.5
R_SHADOW_OUT = 268.0


def write_png_rgba(path: Path, width: int, height: int, rows: bytes) -> None:
    """Write an RGBA PNG file using only Python stdlib."""
    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    raw = bytearray()
    stride = width * 4
    for y in range(height):
        raw.append(0)  # filter type 0 (None)
        raw.extend(rows[y * stride : (y + 1) * stride])

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    idat = zlib.compress(bytes(raw), level=6)
    png_bytes = (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", idat)
        + chunk(b"IEND", b"")
    )
    path.write_bytes(png_bytes)


def clamp_u8(v: float) -> int:
    return 0 if v < 0 else (255 if v > 255 else int(round(v)))


def generate_device_overlays(tmp_dir: Path) -> tuple[Path, Path]:
    """Generate (screen_mask_466.png, bezel_shadow_540.png)."""
    # 1. 466x466 circular screen alpha mask (white RGB, circular alpha)
    mask_buf = bytearray(SCREEN_SIZE * SCREEN_SIZE * 4)
    sc = SCREEN_SIZE * 0.5
    for y in range(SCREEN_SIZE):
        dy = (y + 0.5) - sc
        row_off = y * SCREEN_SIZE * 4
        for x in range(SCREEN_SIZE):
            dx = (x + 0.5) - sc
            d = math.hypot(dx, dy)
            if d <= R_SCREEN - 0.5:
                a = 255
            elif d >= R_SCREEN + 1.0:
                a = 0
            else:
                a = clamp_u8(255.0 * (1.0 - (d - (R_SCREEN - 0.5)) / 1.5))
            idx = row_off + x * 4
            mask_buf[idx] = a
            mask_buf[idx + 1] = a
            mask_buf[idx + 2] = a
            mask_buf[idx + 3] = 255

    mask_path = tmp_dir / "screen_mask_466.png"
    write_png_rgba(mask_path, SCREEN_SIZE, SCREEN_SIZE, bytes(mask_buf))

    # 2. 540x540 dark anodized CNC ring + drop shadow overlay
    bezel_buf = bytearray(CANVAS_SIZE * CANVAS_SIZE * 4)
    cx = CANVAS_SIZE * 0.5
    cy = CANVAS_SIZE * 0.5
    lx, ly = -0.62, -0.78  # top-left studio light

    for y in range(CANVAS_SIZE):
        dy = (y + 0.5) - cy
        dy_sh = (y + 0.5) - (cy + 3.5)
        row_off = y * CANVAS_SIZE * 4
        for x in range(CANVAS_SIZE):
            dx = (x + 0.5) - cx
            d = math.hypot(dx, dy)
            d_sh = math.hypot(dx, dy_sh)

            r = g = b = a = 0
            if d <= R_SCREEN:
                a = 0
            elif d <= R_BEZEL_OUT:
                # Metallic bezel with directional highlight and inner/outer chamfers
                nx = dx / d
                ny = dy / d
                light = max(-1.0, min(1.0, nx * lx + ny * ly))
                spec = max(0.0, light) ** 1.8

                # Radial profile across bezel width
                t_ring = (d - R_SCREEN) / (R_BEZEL_OUT - R_SCREEN)
                if t_ring < 0.14:
                    # Inner dark glass chamfer
                    base = 14.0 + 12.0 * (t_ring / 0.14)
                elif t_ring > 0.88:
                    # Outer anodized chamfer highlight
                    base = 34.0 + 24.0 * spec
                else:
                    base = 24.0 + 28.0 * spec + 10.0 * light

                r = clamp_u8(base)
                g = clamp_u8(base + 1.0)
                b = clamp_u8(base + 6.0)

                if d < R_BEZEL_IN:
                    a = clamp_u8(255.0 * (d - R_SCREEN) / (R_BEZEL_IN - R_SCREEN))
                else:
                    a = 255
            elif d_sh < R_SHADOW_OUT:
                # Soft drop shadow outside the bezel
                t_sh = (d_sh - R_BEZEL_OUT) / (R_SHADOW_OUT - R_BEZEL_OUT)
                t_sh = max(0.0, min(1.0, t_sh))
                alpha_f = 150.0 * ((1.0 - t_sh) ** 2.3)
                # Blend outer bezel edge anti-aliasing
                if d < R_BEZEL_OUT + 1.2:
                    edge_t = (d - R_BEZEL_OUT) / 1.2
                    r = clamp_u8(26.0 * (1.0 - edge_t))
                    g = clamp_u8(27.0 * (1.0 - edge_t))
                    b = clamp_u8(32.0 * (1.0 - edge_t))
                    a = clamp_u8(255.0 * (1.0 - edge_t) + alpha_f * edge_t)
                else:
                    r = g = b = 0
                    a = clamp_u8(alpha_f)

            idx = row_off + x * 4
            bezel_buf[idx] = r
            bezel_buf[idx + 1] = g
            bezel_buf[idx + 2] = b
            bezel_buf[idx + 3] = a

    bezel_path = tmp_dir / "bezel_shadow_540.png"
    write_png_rgba(bezel_path, CANVAS_SIZE, CANVAS_SIZE, bytes(bezel_buf))
    return mask_path, bezel_path


def run_cmd(cmd: list[str], env: dict[str, str] | None = None) -> None:
    res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env)
    if res.returncode != 0:
        print(res.stdout, file=sys.stderr)
        raise RuntimeError(f"Command failed ({res.returncode}): {' '.join(cmd)}")


def frame_single_png(
    src_png: Path,
    dst_png: Path,
    mask_png: Path,
    bezel_png: Path,
    size: int = 360,
) -> None:
    """Apply circular device bezel + shadow to a 466x466 PNG and scale."""
    fc = (
        f"[0:v]format=rgba[v0];"
        f"[1:v]format=gray[m];"
        f"[v0][m]alphamerge[scr];"
        f"color=c=black@0.0:s={CANVAS_SIZE}x{CANVAS_SIZE}:d=1,format=rgba[bg];"
        f"[bg][scr]overlay={OFFSET}:{OFFSET}:format=auto[c1];"
        f"[c1][2:v]overlay=0:0:format=auto,"
        f"scale={size}:{size}:flags=lanczos[out]"
    )
    run_cmd([
        "ffmpeg", "-y", "-v", "error",
        "-i", str(src_png),
        "-i", str(mask_png),
        "-i", str(bezel_png),
        "-filter_complex", fc,
        "-map", "[out]",
        "-frames:v", "1",
        str(dst_png),
    ])


def build_hero_banner(framed_pngs: list[Path], dst_png: Path) -> None:
    """Arrange framed device PNGs horizontally with clean spacing."""
    tile = 260
    gap = 12
    pad = 8
    n = len(framed_pngs)
    w = pad * 2 + n * tile + (n - 1) * gap
    h = pad * 2 + tile

    inputs = []
    scale_parts = []
    overlay_parts = []
    for i, p in enumerate(framed_pngs):
        inputs.extend(["-i", str(p)])
        scale_parts.append(f"[{i}:v]scale={tile}:{tile}:flags=lanczos[t{i}];")

    prev = "[bg]"
    for i in range(n):
        x = pad + i * (tile + gap)
        nxt = "[out]" if i == n - 1 else f"[m{i}]"
        overlay_parts.append(f"{prev}[t{i}]overlay={x}:{pad}:format=auto{nxt};")
        prev = nxt

    fc = (
        "".join(scale_parts)
        + f"color=c=black@0.0:s={w}x{h}:d=1,format=rgba[bg];"
        + "".join(overlay_parts).rstrip(";")
    )
    run_cmd([
        "ffmpeg", "-y", "-v", "error",
        *inputs,
        "-filter_complex", fc,
        "-map", "[out]",
        "-frames:v", "1",
        str(dst_png),
    ])


def build_gif(
    frame_paths: list[Path],
    dst_gif: Path,
    mask_png: Path,
    bezel_png: Path,
    fps: int = 10,
    size: int = 320,
    bg_hex: str = "0x0D1117",
    max_colors: int = 128,
) -> None:
    """Composite device frame onto a sequence of PNGs and encode a compact GIF."""
    if not frame_paths:
        raise RuntimeError(f"No frames found for {dst_gif.name}")
    with tempfile.TemporaryDirectory() as seq_dir:
        seq = Path(seq_dir)
        for idx, src in enumerate(frame_paths):
            shutil.copy2(src, seq / f"f_{idx:03d}.png")

        fc = (
            f"[0:v]format=rgba[v0];"
            f"[1:v]format=gray,loop=loop=-1:size=1:start=0[m];"
            f"[v0][m]alphamerge=shortest=1[scr];"
            f"color=c={bg_hex}:s={CANVAS_SIZE}x{CANVAS_SIZE}:r={fps},format=rgba[bg];"
            f"[bg][scr]overlay={OFFSET}:{OFFSET}:shortest=1:format=auto[c1];"
            f"[2:v]format=rgba,loop=loop=-1:size=1:start=0[bz];"
            f"[c1][bz]overlay=0:0:shortest=1:format=auto,"
            f"scale={size}:{size}:flags=lanczos,"
            f"split[s0][s1];"
            f"[s0]palettegen=max_colors={max_colors}:stats_mode=diff[p];"
            f"[s1][p]paletteuse=dither=bayer:bayer_scale=3:diff_mode=rectangle[out]"
        )
        run_cmd([
            "ffmpeg", "-y", "-v", "error",
            "-framerate", str(fps),
            "-i", str(seq / "f_%03d.png"),
            "-i", str(mask_png),
            "-i", str(bezel_png),
            "-filter_complex", fc,
            "-map", "[out]",
            "-loop", "0",
            str(dst_gif),
        ])


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate README screenshots and GIFs.")
    parser.add_argument("--sim", type=Path, default=DEFAULT_SIM, help="Path to orb_sim binary")
    parser.add_argument("--script", type=Path, default=DEFAULT_SCRIPT, help="Path to capture script")
    parser.add_argument("--out", type=Path, default=DEFAULT_OUT, help="Output directory (docs/readme)")
    parser.add_argument("--raw-dir", type=Path, default=None, help="Reuse existing raw capture dir")
    args = parser.parse_args()

    if not shutil.which("ffmpeg"):
        print("Error: ffmpeg not found on PATH", file=sys.stderr)
        return 1

    args.out.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        raw_dir = args.raw_dir if args.raw_dir else tmp_path / "raw"
        if not args.raw_dir:
            if not args.sim.exists():
                print(f"Error: simulator binary not found at {args.sim}", file=sys.stderr)
                return 1
            empty_home = tmp_path / "empty_home"
            empty_home.mkdir(parents=True, exist_ok=True)
            sim_env = os.environ.copy()
            sim_env["ORB_DISABLE_HOST_SECRETS"] = "1"
            sim_env["HOME"] = str(empty_home)
            sim_env["ORB_SECRETS_PATH"] = str(empty_home / "nonexistent_secrets.env")
            sim_env.pop("MOSS_API_KEY", None)
            sim_env.setdefault("SDL_VIDEODRIVER", "dummy")
            sim_env.setdefault("SDL_AUDIODRIVER", "dummy")
            print(f"[1/4] Capturing screenshots via {args.sim} ...")
            run_cmd([
                str(args.sim), "--fake",
                "--script", str(args.script),
                "--out", str(raw_dir),
            ], env=sim_env)

        print("[2/4] Generating circular bezel + shadow overlays ...")
        mask_png, bezel_png = generate_device_overlays(tmp_path)

        print("[3/4] Framing static screenshots & building hero banner ...")
        static_map = {
            "static_home.png": "home_moss.png",
            "static_moss.png": "app_moss.png",
            "static_frame.png": "app_frame.png",
            "static_hourglass.png": "app_hourglass.png",
            "static_snake.png": "app_snake.png",
            "static_meeting_recording.png": "app_meeting_recording.png",
            "static_meeting_summary.png": "app_meeting_summary.png",
            "static_settings.png": "app_settings.png",
        }
        seen_shas: dict[str, str] = {}
        for raw_name, out_name in static_map.items():
            raw_p = raw_dir / raw_name
            sha = hashlib.sha256(raw_p.read_bytes()).hexdigest()
            if sha in seen_shas:
                print(f"ERROR: {raw_name} has identical SHA-256 to {seen_shas[sha]} ({sha})", file=sys.stderr)
                return 1
            seen_shas[sha] = raw_name
            frame_single_png(raw_p, args.out / out_name, mask_png, bezel_png, size=360)

        hero_inputs = [
            args.out / "home_moss.png",
            args.out / "app_moss.png",
            args.out / "app_frame.png",
            args.out / "app_hourglass.png",
            args.out / "app_snake.png",
            args.out / "app_meeting_recording.png",
            args.out / "app_settings.png",
        ]
        build_hero_banner(hero_inputs, args.out / "hero_banner.png")

        print("[4/4] Building animated GIFs ...")
        home_frames = sorted(raw_dir.glob("gif_home_*.png"))
        moss_frames = sorted(raw_dir.glob("gif_moss_*.png"))
        frame_frames = sorted(raw_dir.glob("gif_frame_*.png"))
        hourglass_frames = sorted(raw_dir.glob("gif_hourglass_*.png"))
        snake_frames = sorted(raw_dir.glob("gif_snake_*.png"))

        build_gif(home_frames, args.out / "home_swipe.gif", mask_png, bezel_png, fps=10, size=320, max_colors=128)
        build_gif(moss_frames, args.out / "moss_emotions.gif", mask_png, bezel_png, fps=9, size=320, max_colors=128)
        build_gif(frame_frames, args.out / "frame_motion.gif", mask_png, bezel_png, fps=10, size=320, max_colors=128)
        build_gif(hourglass_frames, args.out / "hourglass_flow.gif", mask_png, bezel_png, fps=10, size=320, max_colors=96)
        build_gif(snake_frames, args.out / "snake_nokia.gif", mask_png, bezel_png, fps=12, size=320, max_colors=64)

    # Report sizes and enforce limits
    total_bytes = 0
    for f in sorted(args.out.iterdir()):
        if f.is_file():
            sz = f.stat().st_size
            total_bytes += sz
            print(f"  {f.name:28s} {sz / 1024:7.1f} KB")
            if f.suffix == ".gif" and sz > 1_500_000:
                print(f"ERROR: {f.name} exceeds 1.5 MB limit ({sz} bytes)", file=sys.stderr)
                return 1
    print(f"Total docs/readme/ size: {total_bytes / (1024 * 1024):.2f} MB (limit: 6.00 MB)")
    if total_bytes > 6_000_000:
        print("ERROR: total size exceeds 6 MB limit", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
