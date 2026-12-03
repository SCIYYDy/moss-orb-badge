#!/usr/bin/env python3
"""Probe MOSS Image Generation (layout, 6 style presets, prompt_enhance, sizes, decode)."""

from __future__ import annotations

import io
import json
import statistics
import sys
import time
from pathlib import Path
from typing import Any
from urllib.parse import parse_qs, urlsplit

import requests
from PIL import Image, ImageDraw

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import API_BASE_URL, LOGS_DIR, PROBE_DIR, JsonlLogger, get_api_key

IMG_MODEL = "moss-image-sft-1.0"
RAW_IMG_DIR = PROBE_DIR / "images"
CIRC_IMG_DIR = LOGS_DIR / "imagegen"
MAX_IMAGES = 15

COMMON_NEG = (
    "text, watermark, signature, logo, frame, border, circular frame, round border, "
    "vignette border, white margin, blurry, low quality, bad anatomy, deformed hands"
)

# 1) Three layout-to-image specs (abs_centralized yxyx on 1024x1024: [-512, 512])
LAYOUT_CASES: list[dict[str, Any]] = [
    {
        "id": "layout_1_silk",
        "title": "国风仙女 + 飘逸红绸",
        "layout": {
            "summary": {
                "meta": ["illustration"],
                "canvas": "single",
                "caption": (
                    "High-saturation Chinese xianxia game splash art illustration, glowing teal misty "
                    "mountain backdrop, a celestial maiden on the left-center dancing with a bright "
                    "crimson silk ribbon fluttering across the right side. Rich lighting, no text, no border."
                ),
            },
            "items": [
                {
                    "label": "character",
                    "caption": "Graceful Chinese celestial maiden in flowing white and gold robes, centered slightly left.",
                    "bbox": [-260, -280, 320, 40],
                },
                {
                    "label": "flutter_silk",
                    "caption": "Long bright crimson silk ribbon streaming horizontally in the wind on the right.",
                    "bbox": [-240, 50, 140, 420],
                },
            ],
            "bbox_coord_space": "abs_centralized",
            "bbox_format": "yxyx",
        },
        "negative_prompt": COMMON_NEG,
    },
    {
        "id": "layout_2_hair",
        "title": "赛博少女 + 霓虹长发",
        "layout": {
            "summary": {
                "meta": ["illustration"],
                "canvas": "single",
                "caption": (
                    "High-saturation cyberpunk game character splash art, rainy neon night skyline, "
                    "a futuristic girl in the center-left with ultra-long glowing cyan hair streaming "
                    "into the right wind zone. Vibrant magenta and cyan rim lights, no text, no frame."
                ),
            },
            "items": [
                {
                    "label": "character",
                    "caption": "Cyberpunk girl in sleek dark holographic jacket, facing slightly right.",
                    "bbox": [-260, -240, 320, 100],
                },
                {
                    "label": "flutter_hair",
                    "caption": "Very long glowing neon-cyan hair strands streaming horizontally toward the right.",
                    "bbox": [-220, 110, 200, 430],
                },
            ],
            "bbox_coord_space": "abs_centralized",
            "bbox_format": "yxyx",
        },
        "negative_prompt": COMMON_NEG,
    },
    {
        "id": "layout_3_banner",
        "title": "奇幻骑士 + 金色战旗",
        "layout": {
            "summary": {
                "meta": ["illustration"],
                "canvas": "single",
                "caption": (
                    "High-saturation epic fantasy game splash art, dramatic sunset clouds, an armored "
                    "knight standing lower-left holding a tall lance with a large waving golden battle "
                    "banner fluttering in the upper-right rectangle. No text, no circular frame."
                ),
            },
            "items": [
                {
                    "label": "knight",
                    "caption": "Silver and sapphire armored fantasy knight standing heroically.",
                    "bbox": [-100, -260, 360, 60],
                },
                {
                    "label": "flutter_banner",
                    "caption": "Large ornate golden cloth battle banner fluttering in strong wind.",
                    "bbox": [-380, 20, -20, 400],
                },
            ],
            "bbox_coord_space": "abs_centralized",
            "bbox_format": "yxyx",
        },
        "negative_prompt": COMMON_NEG,
    },
]

# 2) Six high-saturation game-splash-quality style presets (NO specific game/IP names,
#    generic templates without assuming scarves/ribbons/banners)
PRESETS: dict[str, dict[str, Any]] = {
    "xianxia": {
        "name": "国风仙侠",
        "template": (
            "国风仙侠高端游戏皮肤原画质感，高饱和度色彩对比，{user_text}，"
            "主体人物或核心视觉元素严格居中构图，青金与朱砂流光光效，"
            "背景延展至四角边缘可被裁切，画面精致细腻、体积光与粒子感丰富，无圆形边框，无文字无水印。"
        ),
        "negative_prompt": COMMON_NEG + ", modern clothing, sci-fi, monochrome, dull colors",
        "fx": {
            "particle_type": "firefly_gold",
            "particle_color": "#FFD470",
            "particle_dir": "up_drift",
            "fog_density": 0.45,
            "wind_dir": "right",
            "wind_amplitude": 6.0,
            "wind_wavelength": 140.0,
            "wind_speed": 1.1,
            "wind_bottom_anchor": 0.85,
        },
    },
    "cyber": {
        "name": "赛博霓虹",
        "template": (
            "未来赛博朋克高端皮肤原画质感，超高饱和度品红与电光青霓虹光影，{user_text}，"
            "主体严格居中构图，雨夜霓虹全息质感与金属反光细节拉满，背景自然延展至画面边缘，"
            "无圆形外框，无任何文字、招牌字母或水印。"
        ),
        "negative_prompt": COMMON_NEG + ", ancient, pastoral, low contrast, washed out, readable text, neon letters",
        "fx": {
            "particle_type": "neon_rain_spark",
            "particle_color": "#00F5FF",
            "particle_dir": "down_left",
            "fog_density": 0.35,
            "wind_dir": "left",
            "wind_amplitude": 4.5,
            "wind_wavelength": 110.0,
            "wind_speed": 1.6,
            "wind_bottom_anchor": 0.90,
        },
    },
    "fairytale": {
        "name": "梦幻童话",
        "template": (
            "梦幻童话秘境高端奇幻原画质感，高饱和度糖果水晶色彩与暖金星辉，{user_text}，"
            "主体居中构图，繁花萤火、琉璃光斑与柔雾层次细腻，背景向四角自然淡出可裁切，"
            "无边框无画框，无文字无水印。"
        ),
        "negative_prompt": COMMON_NEG + ", horror, dark grim, gore, grayscale",
        "fx": {
            "particle_type": "stardust_petal",
            "particle_color": "#FFB7F0",
            "particle_dir": "spiral_up",
            "fog_density": 0.40,
            "wind_dir": "right",
            "wind_amplitude": 5.5,
            "wind_wavelength": 160.0,
            "wind_speed": 0.9,
            "wind_bottom_anchor": 0.80,
        },
    },
    "cosmos": {
        "name": "星空宇宙",
        "template": (
            "璀璨深空星云高端科幻原画质感，高饱和度钴蓝、极光紫与炽金星尘对比，{user_text}，"
            "主体居中构图，星环折射与深空微粒细节极致清晰，背景星海满铺至边缘无黑边，"
            "无圆形边框，无文字无水印。"
        ),
        "negative_prompt": COMMON_NEG + ", daytime sky, flat cartoon, muddy brown, white margin",
        "fx": {
            "particle_type": "starfield_warp",
            "particle_color": "#7CE8FF",
            "particle_dir": "radial_out",
            "fog_density": 0.30,
            "wind_dir": "none",
            "wind_amplitude": 3.5,
            "wind_wavelength": 200.0,
            "wind_speed": 0.6,
            "wind_bottom_anchor": 0.50,
        },
    },
    "dark_epic": {
        "name": "暗黑史诗",
        "template": (
            "暗黑奇幻史诗高端原画质感，高饱和度熔岩炽红、黑曜石与冷冽蓝焰强对比，{user_text}，"
            "主体严格居中构图，战甲雕纹、余烬火星与体积烟尘极其细腻，背景暗流延展至四角边缘，"
            "无圆形画框，无文字无水印。"
        ),
        "negative_prompt": COMMON_NEG + ", cute pastel, bright daytime, flat shading, chibi",
        "fx": {
            "particle_type": "ember_ash",
            "particle_color": "#FF5A1F",
            "particle_dir": "up_fast",
            "fog_density": 0.55,
            "wind_dir": "up_right",
            "wind_amplitude": 7.0,
            "wind_wavelength": 120.0,
            "wind_speed": 1.4,
            "wind_bottom_anchor": 0.92,
        },
    },
    "anime": {
        "name": "日系动漫",
        "template": (
            "剧场版级日系二次元高端立绘原画质感，高饱和度通透赛璐璐厚涂光影，{user_text}，"
            "人物或核心主体严格居中构图，逆光丁达尔光斑与氛围微粒层次丰富，"
            "画面铺满整个正方形画布，无圆形边框，无文字无水印。"
        ),
        "negative_prompt": COMMON_NEG + ", 3d realistic photo, western comic, muddy, extra limbs",
        "fx": {
            "particle_type": "sakura_petal",
            "particle_color": "#FF8FB8",
            "particle_dir": "diagonal_down_right",
            "fog_density": 0.20,
            "wind_dir": "right",
            "wind_amplitude": 5.0,
            "wind_wavelength": 150.0,
            "wind_speed": 1.0,
            "wind_bottom_anchor": 0.85,
        },
    },
}

PRESET_USER_INPUTS: dict[str, str] = {
    "xianxia": "月下竹林中白衣剑客独立吹奏玉笛，袖袍与发带轻扬",
    "cyber": "霓虹雨夜里机械少女站在全息天桥上，荧光披风与数据光流环绕",
    "fairytale": "荧光森林里提着星辰灯笼的小精灵与水晶独角兽相望",
    "cosmos": "身穿流光宇航服的旅者漂浮在绚丽银河旋涡与碎晶星环前",
    "dark_epic": "身披黑曜炎甲的龙骑士立于熔岩王座前，披风与火翼展开",
    "anime": "黄昏天台樱吹雪下微笑回眸的少女，长发与丝带随晚风飘起",
}


def circular_crop_jpeg(img: Image.Image, out_path: Path, size: int = 466, quality: int = 88) -> int:
    """Resize square image to 466x466, apply 4x AA circular mask on black background, save JPEG."""
    if img.width != img.height:
        side = min(img.width, img.height)
        left = (img.width - side) // 2
        top = (img.height - side) // 2
        img = img.crop((left, top, left + side, top + side))
    resized = img.convert("RGB").resize((size, size), Image.Resampling.LANCZOS)

    # 4x supersampled anti-aliased circular mask
    ss = size * 4
    mask_hi = Image.new("L", (ss, ss), 0)
    draw = ImageDraw.Draw(mask_hi)
    draw.ellipse((0, 0, ss - 1, ss - 1), fill=255)
    mask = mask_hi.resize((size, size), Image.Resampling.LANCZOS)

    bg = Image.new("RGB", (size, size), (0, 0, 0))
    bg.paste(resized, (0, 0), mask)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    bg.save(out_path, format="JPEG", quality=quality, optimize=True)
    return out_path.stat().st_size


def draw_layout_boxes(img: Image.Image, items: list[dict[str, Any]]) -> Image.Image:
    """Draw abs_centralized yxyx bounding boxes onto a copy of the image."""
    annotated = img.convert("RGB").copy()
    draw = ImageDraw.Draw(annotated)
    w, h = annotated.size
    cx, cy = w / 2.0, h / 2.0
    colors = ["#00FF66", "#FF3355", "#00E5FF"]
    for idx, item in enumerate(items):
        y1, x1, y2, x2 = item["bbox"]
        px1, py1, px2, py2 = x1 + cx, y1 + cy, x2 + cx, y2 + cy
        col = colors[idx % len(colors)]
        draw.rectangle([px1, py1, px2, py2], outline=col, width=6)
        label = item.get("label", f"item_{idx}")
        draw.rectangle([px1, max(0, py1 - 28), min(w, px1 + 190), py1], fill=col)
        draw.text((px1 + 6, max(0, py1 - 22)), f"{label} {item['bbox']}", fill="#000000")
    return annotated


def measure_pil_decode_ms(png_bytes: bytes, runs: int = 5) -> float:
    times: list[float] = []
    for _ in range(runs):
        t0 = time.monotonic()
        im = Image.open(io.BytesIO(png_bytes))
        im.load()
        times.append((time.monotonic() - t0) * 1000.0)
    return round(statistics.median(times), 2)


def generate_and_download(
    session: requests.Session,
    key: str,
    tag: str,
    prompt: str,
    negative_prompt: str,
    size: str,
    prompt_enhance: bool,
    seed: int | None,
    logger: JsonlLogger,
    generated_counter: list[int],
) -> tuple[dict[str, Any], Image.Image]:
    if generated_counter[0] >= MAX_IMAGES:
        raise RuntimeError(f"Budget guard triggered: already generated {MAX_IMAGES} images")

    payload: dict[str, Any] = {
        "model": IMG_MODEL,
        "prompt": prompt,
        "negative_prompt": negative_prompt,
        "prompt_enhance": prompt_enhance,
        "size": size,
        "n": 1,
        "response_format": "url",
        "output_watermark": {"enabled": False},
    }
    if seed is not None:
        payload["seed"] = seed

    t0 = time.monotonic()
    r = session.post(
        f"{API_BASE_URL}/v1/images/generations",
        headers={"Authorization": f"Bearer {key}", "Content-Type": "application/json"},
        json=payload,
        timeout=(15, 300),
    )
    api_ms = round((time.monotonic() - t0) * 1000.0, 1)
    if r.status_code != 200:
        logger.log("image_api_error", tag=tag, status=r.status_code, body=r.text, size=size)
        raise RuntimeError(f"[{tag}] HTTP {r.status_code}: {r.text}")

    generated_counter[0] += 1
    data = r.json()
    img_url = data["data"][0]["url"]

    t_dl0 = time.monotonic()
    dl = session.get(img_url, timeout=(15, 120))
    dl_ms = round((time.monotonic() - t_dl0) * 1000.0, 1)
    dl.raise_for_status()
    png_bytes = dl.content

    decode_ms = measure_pil_decode_ms(png_bytes, runs=5)
    im = Image.open(io.BytesIO(png_bytes))
    im.load()

    RAW_IMG_DIR.mkdir(parents=True, exist_ok=True)
    raw_path = RAW_IMG_DIR / f"{tag}.png"
    raw_path.write_bytes(png_bytes)

    parsed_url = urlsplit(img_url)
    url_qs = {k: v[0] if len(v) == 1 else v for k, v in parse_qs(parsed_url.query).items()}
    dl_headers = {
        k: dl.headers[k]
        for k in ("Content-Type", "Content-Length", "Cache-Control", "Expires", "ETag", "Last-Modified", "Date")
        if k in dl.headers
    }

    rec = {
        "tag": tag,
        "size_requested": size,
        "actual_size": f"{im.width}x{im.height}",
        "mode": im.mode,
        "prompt_enhance": prompt_enhance,
        "seed": seed,
        "api_ms": api_ms,
        "download_ms": dl_ms,
        "png_bytes": len(png_bytes),
        "pil_decode_ms": decode_ms,
        "usage": data.get("usage"),
        "created": data.get("created"),
        "url_host": parsed_url.netloc,
        "url_query_keys": list(url_qs.keys()),
        "url_query_sample": {k: v for k, v in url_qs.items() if k.lower() in ("expires", "x-oss-expires", "x-amz-expires", "x-oss-date", "x-amz-date")},
        "dl_headers": dl_headers,
    }
    logger.log("image_generated", record=rec)
    print(
        f"[{generated_counter[0]:02d}/{MAX_IMAGES}] {tag}: {rec['actual_size']} "
        f"api={api_ms}ms dl={dl_ms}ms png={len(png_bytes)/1024:.1f}KB decode={decode_ms}ms",
        flush=True,
    )
    return rec, im


def main() -> int:
    include_layout = "--include-layout" in sys.argv
    key = get_api_key()
    RAW_IMG_DIR.mkdir(parents=True, exist_ok=True)
    CIRC_IMG_DIR.mkdir(parents=True, exist_ok=True)
    log_path = LOGS_DIR / "image_probe.jsonl"
    session = requests.Session()
    counter = [0]
    results: list[dict[str, Any]] = []

    with JsonlLogger(log_path, secrets=[key]) as logger:
        # 1) Optional layout probes (disabled by default after switching to full-image wind + touch stroke)
        if include_layout:
            for lc in LAYOUT_CASES:
                tag = lc["id"]
                rec, im = generate_and_download(
                    session,
                    key,
                    tag=tag,
                    prompt=json.dumps(lc["layout"], ensure_ascii=False),
                    negative_prompt=lc["negative_prompt"],
                    size="1024x1024",
                    prompt_enhance=False,
                    seed=42026,
                    logger=logger,
                    generated_counter=counter,
                )
                boxed = draw_layout_boxes(im, lc["layout"]["items"])
                boxed.save(RAW_IMG_DIR / f"{tag}_boxed.png")
                jpg_path = CIRC_IMG_DIR / f"{tag}_466.jpg"
                rec["jpeg_466_bytes"] = circular_crop_jpeg(boxed, jpg_path, size=466, quality=88)
                rec["jpeg_466_path"] = f"docs/probe-logs/imagegen/{jpg_path.name}"
                results.append(rec)

        # 2) Six presets with prompt_enhance=False (6 images)
        for pid, pinfo in PRESETS.items():
            tag = f"preset_{pid}_no_enh"
            prompt = pinfo["template"].format(user_text=PRESET_USER_INPUTS[pid])
            seed = 42026 if pid in ("xianxia", "cyber") else None
            rec, im = generate_and_download(
                session,
                key,
                tag=tag,
                prompt=prompt,
                negative_prompt=pinfo["negative_prompt"],
                size="1024x1024",
                prompt_enhance=False,
                seed=seed,
                logger=logger,
                generated_counter=counter,
            )
            jpg_path = CIRC_IMG_DIR / f"{tag}_466.jpg"
            rec["jpeg_466_bytes"] = circular_crop_jpeg(im, jpg_path, size=466, quality=88)
            rec["jpeg_466_path"] = f"docs/probe-logs/imagegen/{jpg_path.name}"
            results.append(rec)

        # 3) prompt_enhance=True comparison on 2 presets (2 images)
        for pid in ("xianxia", "cyber"):
            pinfo = PRESETS[pid]
            tag = f"preset_{pid}_enh"
            prompt = pinfo["template"].format(user_text=PRESET_USER_INPUTS[pid])
            rec, im = generate_and_download(
                session,
                key,
                tag=tag,
                prompt=prompt,
                negative_prompt=pinfo["negative_prompt"],
                size="1024x1024",
                prompt_enhance=True,
                seed=42026,
                logger=logger,
                generated_counter=counter,
            )
            jpg_path = CIRC_IMG_DIR / f"{tag}_466.jpg"
            rec["jpeg_466_bytes"] = circular_crop_jpeg(im, jpg_path, size=466, quality=88)
            rec["jpeg_466_path"] = f"docs/probe-logs/imagegen/{jpg_path.name}"
            results.append(rec)

        # 4) Size comparison: 512x512 and 480x480 (2 images -> total 13 <= 15)
        for pid, sz in (("xianxia", "512x512"), ("cyber", "480x480")):
            pinfo = PRESETS[pid]
            tag = f"size_{pid}_{sz}"
            prompt = pinfo["template"].format(user_text=PRESET_USER_INPUTS[pid])
            rec, im = generate_and_download(
                session,
                key,
                tag=tag,
                prompt=prompt,
                negative_prompt=pinfo["negative_prompt"],
                size=sz,
                prompt_enhance=False,
                seed=42026,
                logger=logger,
                generated_counter=counter,
            )
            jpg_path = CIRC_IMG_DIR / f"{tag}_466.jpg"
            rec["jpeg_466_bytes"] = circular_crop_jpeg(im, jpg_path, size=466, quality=88)
            rec["jpeg_466_path"] = f"docs/probe-logs/imagegen/{jpg_path.name}"
            results.append(rec)

        total_jpg_bytes = sum(r["jpeg_466_bytes"] for r in results)
        summary = {
            "images_generated": counter[0],
            "total_jpeg_466_bytes": total_jpg_bytes,
            "total_jpeg_466_mb": round(total_jpg_bytes / (1024 * 1024), 3),
            "results": results,
        }
        (LOGS_DIR / "image_probe_summary.json").write_text(
            json.dumps(summary, ensure_ascii=False, indent=2),
            encoding="utf-8",
        )
        print(json.dumps({
            "images_generated": counter[0],
            "total_jpeg_466_bytes": total_jpg_bytes,
            "summary_path": "docs/probe-logs/image_probe_summary.json",
        }, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
