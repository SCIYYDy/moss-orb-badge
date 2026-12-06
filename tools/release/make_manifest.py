#!/usr/bin/env python3
"""Generate (or verify) an OTA manifest.json for moss-orb-badge GitHub Releases.

Does NOT publish any GitHub Release; it inspects the compiled firmware binary
(`orb_badge.bin`, validating ESP32-S3 header + `esp_app_desc_t`) and optional
packed font image (`assets.bin`, validating ORBA v1 header + IEEE CRC32), computes
exact SHA-256 digests, and writes a manifest matching `ui/orb_platform_ota.h`.

Example:
    python3 tools/release/make_manifest.py \\
        --app firmware/build/orb_badge.bin \\
        --assets firmware/build/assets.bin \\
        --out firmware/build/manifest.json \\
        --notes "First-use /setup & OTA support"
"""

from __future__ import annotations

import argparse
import datetime as dt
import hashlib
import json
import os
import struct
import subprocess
import sys
import zlib
from pathlib import Path

DEFAULT_BASE_URL = "https://github.com/SCIYYDy/moss-orb-badge/releases/latest/download"
ESP_IMAGE_MAGIC = 0xE9
ESP32S3_CHIP_ID = 0x0009
ESP_APP_DESC_MAGIC = 0xABCD5432
EXPECTED_PROJECT_NAME = "orb_badge"
ORBA_MAGIC = b"ORBA"
ORBA_FORMAT_VERSION = 1
ORBA_META_ENTRY_NAME = "orb_assets_meta.json"
DEFAULT_OTA_PROTOCOL_VERSION = 2
REQUIRED_FONTS = (
    "orb_font_ui_20.bin",
    "orb_font_ui_26.bin",
    "orb_font_ui_36.bin",
    "orb_font_display_76.bin",
)


def sha256_file(path: Path) -> tuple[int, str]:
    h = hashlib.sha256()
    size = 0
    with path.open("rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
            size += len(chunk)
    return size, h.hexdigest()


def inspect_app_bin(path: Path) -> dict:
    data = path.read_bytes()
    if len(data) < 288:
        raise ValueError(f"{path}: too small ({len(data)} bytes) to be an ESP-IDF app image")
    if data[0] != ESP_IMAGE_MAGIC:
        raise ValueError(f"{path}: invalid ESP image magic 0x{data[0]:02x} (expected 0xE9)")
    chip_id = struct.unpack_from("<H", data, 12)[0]
    if chip_id != ESP32S3_CHIP_ID:
        raise ValueError(f"{path}: chip_id=0x{chip_id:04x} (expected ESP32-S3 0x{ESP32S3_CHIP_ID:04x})")

    app_magic, sec_ver = struct.unpack_from("<II", data, 32)
    if app_magic != ESP_APP_DESC_MAGIC:
        raise ValueError(f"{path}: invalid esp_app_desc_t magic 0x{app_magic:08x}")

    version = data[32 + 16 : 32 + 48].split(b"\x00", 1)[0].decode("utf-8", errors="replace")
    project = data[32 + 48 : 32 + 80].split(b"\x00", 1)[0].decode("utf-8", errors="replace")
    idf_ver = data[32 + 112 : 32 + 144].split(b"\x00", 1)[0].decode("utf-8", errors="replace")

    if project != EXPECTED_PROJECT_NAME:
        raise ValueError(f"{path}: project_name={project!r} (expected {EXPECTED_PROJECT_NAME!r})")

    size, digest = sha256_file(path)
    return {
        "version": version,
        "project_name": project,
        "idf_ver": idf_ver,
        "secure_version": sec_ver,
        "size": size,
        "sha256": digest,
    }


def inspect_assets_bin(path: Path) -> dict:
    data = path.read_bytes()
    if len(data) < 20:
        raise ValueError(f"{path}: too small ({len(data)} bytes) for ORBA header")
    magic, format_version, file_count, total_size, expect_crc = struct.unpack_from("<4sIIII", data, 0)
    if magic != ORBA_MAGIC:
        raise ValueError(f"{path}: invalid ORBA magic {magic!r}")
    if format_version != ORBA_FORMAT_VERSION:
        raise ValueError(
            f"{path}: unsupported ORBA format_version={format_version} (expected {ORBA_FORMAT_VERSION})"
        )
    if total_size != len(data):
        raise ValueError(f"{path}: ORBA header total_size={total_size} != file size {len(data)}")
    if 20 + file_count * 40 > total_size:
        raise ValueError(f"{path}: ORBA entry table out of bounds")

    entries: dict[str, tuple[int, int]] = {}
    for i in range(file_count):
        raw_name, ofs, sz = struct.unpack_from("<32sII", data, 20 + i * 40)
        name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
        if ofs < 20 + file_count * 40 or ofs + sz > total_size:
            raise ValueError(f"{path}: entry {name!r} out of bounds")
        entries[name] = (ofs, sz)

    missing = [fn for fn in REQUIRED_FONTS if fn not in entries]
    if missing:
        raise ValueError(f"{path}: missing required fonts: {', '.join(missing)}")

    actual_crc = zlib.crc32(data[20:]) & 0xFFFFFFFF
    if actual_crc != expect_crc:
        raise ValueError(f"{path}: ORBA CRC32 mismatch (got 0x{actual_crc:08x}, header 0x{expect_crc:08x})")

    resource_version = 1
    has_meta = ORBA_META_ENTRY_NAME in entries
    if has_meta:
        m_ofs, m_sz = entries[ORBA_META_ENTRY_NAME]
        try:
            meta_obj = json.loads(data[m_ofs : m_ofs + m_sz].decode("utf-8"))
        except Exception as exc:
            raise ValueError(f"{path}: invalid {ORBA_META_ENTRY_NAME}: {exc}") from exc
        if not isinstance(meta_obj, dict):
            raise ValueError(f"{path}: {ORBA_META_ENTRY_NAME} must be a JSON object")
        if "format_version" in meta_obj and int(meta_obj["format_version"]) != format_version:
            raise ValueError(
                f"{path}: {ORBA_META_ENTRY_NAME} format_version={meta_obj['format_version']} "
                f"!= header format_version={format_version}"
            )
        if "resource_version" not in meta_obj or isinstance(meta_obj["resource_version"], bool):
            raise ValueError(f"{path}: {ORBA_META_ENTRY_NAME} missing integer resource_version")
        resource_version = int(meta_obj["resource_version"])
        if resource_version < 1:
            raise ValueError(f"{path}: invalid resource_version={resource_version} (must be >= 1)")

    size, digest = sha256_file(path)
    return {
        "format_version": format_version,
        "resource_version": resource_version,
        "has_meta": has_meta,
        "file_count": file_count,
        "size": size,
        "sha256": digest,
        "crc32": f"0x{expect_crc:08x}",
    }


def detect_git_describe() -> str:
    try:
        out = subprocess.check_output(
            ["git", "describe", "--tags", "--always", "--dirty"],
            stderr=subprocess.DEVNULL,
            text=True,
        ).strip()
        return out
    except Exception:
        return ""


def verify_manifest_file(path: Path) -> int:
    doc = json.loads(path.read_text(encoding="utf-8"))
    for key in ("schema_version", "ota_protocol_version", "version", "min_assets_version", "app"):
        if key not in doc:
            raise ValueError(f"{path}: missing required key {key!r}")
    proto_ver = int(doc["ota_protocol_version"])
    if proto_ver < 1:
        raise ValueError(f"{path}: invalid ota_protocol_version={proto_ver}")
    app = doc["app"]
    for key in ("url", "size", "sha256"):
        if key not in app:
            raise ValueError(f"{path}: missing app.{key}")
    if len(str(app["sha256"])) != 64:
        raise ValueError(f"{path}: invalid app.sha256 length")
    assets_summary = ""
    if "assets" in doc and doc["assets"] is not None:
        assets = doc["assets"]
        for key in ("format_version", "resource_version", "url", "size", "sha256", "crc32"):
            if key not in assets:
                raise ValueError(f"{path}: missing assets.{key}")
        if int(assets["format_version"]) != ORBA_FORMAT_VERSION:
            raise ValueError(
                f"{path}: assets.format_version ({assets['format_version']}) != {ORBA_FORMAT_VERSION}"
            )
        res_ver = int(assets["resource_version"])
        if res_ver < int(doc["min_assets_version"]):
            raise ValueError(
                f"{path}: assets.resource_version ({res_ver}) < min_assets_version ({doc['min_assets_version']})"
            )
        if "version" in assets and int(assets["version"]) != res_ver:
            raise ValueError(
                f"{path}: assets.version ({assets['version']}) != assets.resource_version ({res_ver})"
            )
        if len(str(assets["sha256"])) != 64:
            raise ValueError(f"{path}: invalid assets.sha256 length")
        assets_summary = f", assets={assets['size']} B (fmt=v{assets['format_version']}, res=v{res_ver})"
    print(
        f"[make_manifest] OK: {path} (version={doc['version']}, proto=v{proto_ver}, "
        f"app={app['size']} B{assets_summary})"
    )
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Generate or verify OTA manifest.json for moss-orb-badge")
    ap.add_argument("--app", type=Path, help="Path to compiled orb_badge.bin")
    ap.add_argument("--assets", type=Path, help="Optional path to packed assets.bin (ORBA v1)")
    ap.add_argument("--out", type=Path, help="Output manifest.json path")
    ap.add_argument("--version", default="", help="Override version (must match app_desc unless --allow-version-mismatch)")
    ap.add_argument("--allow-version-mismatch", action="store_true", help="Allow --version to differ from orb_badge.bin header")
    ap.add_argument("--base-url", default=DEFAULT_BASE_URL, help="Base URL for binary assets (no trailing slash)")
    ap.add_argument("--app-url", default="", help="Explicit URL for orb_badge.bin")
    ap.add_argument("--assets-url", default="", help="Explicit URL for assets.bin")
    ap.add_argument("--min-assets-version", type=int, default=1, help="Minimum compatible assets resource_version")
    ap.add_argument("--ota-protocol-version", type=int, default=DEFAULT_OTA_PROTOCOL_VERSION,
                    help="OTA transaction protocol version declared by manifest (default: 2)")
    ap.add_argument("--min-ota-protocol-version", type=int, default=0,
                    help="Optional minimum running firmware OTA protocol version required to accept manifest")
    ap.add_argument("--notes", default="", help="Release notes text")
    ap.add_argument("--notes-file", type=Path, help="Optional file containing release notes")
    ap.add_argument("--verify", type=Path, help="Verify an existing manifest.json instead of generating")
    args = ap.parse_args()

    if args.verify:
        return verify_manifest_file(args.verify)

    if not args.app or not args.out:
        ap.error("--app and --out are required unless --verify is used")
    if args.min_assets_version < 1:
        raise ValueError(f"--min-assets-version must be >= 1 (got {args.min_assets_version})")
    if args.ota_protocol_version < 1:
        raise ValueError(f"--ota-protocol-version must be >= 1 (got {args.ota_protocol_version})")

    app_info = inspect_app_bin(args.app)
    version = args.version.strip() or app_info["version"] or detect_git_describe()
    if not version:
        raise ValueError("Unable to determine firmware version from orb_badge.bin or git describe")
    if app_info["version"] and version != app_info["version"] and not args.allow_version_mismatch:
        raise ValueError(
            f"--version {version!r} does not match orb_badge.bin esp_app_desc_t.version "
            f"{app_info['version']!r} (rebuild firmware or pass --allow-version-mismatch)"
        )

    base_url = args.base_url.rstrip("/")
    app_url = args.app_url.strip() or f"{base_url}/{args.app.name}"

    notes = args.notes
    if args.notes_file:
        notes = args.notes_file.read_text(encoding="utf-8").strip()

    manifest: dict = {
        "schema_version": 1,
        "ota_protocol_version": args.ota_protocol_version,
        "version": version,
        "min_assets_version": args.min_assets_version,
        "published_at": dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "notes": notes,
        "app": {
            "url": app_url,
            "size": app_info["size"],
            "sha256": app_info["sha256"],
            "idf_version": app_info["idf_ver"],
        },
    }
    if args.min_ota_protocol_version > 0:
        manifest["min_ota_protocol_version"] = args.min_ota_protocol_version

    if args.assets:
        assets_info = inspect_assets_bin(args.assets)
        if assets_info["resource_version"] < args.min_assets_version:
            raise ValueError(
                f"assets.bin resource_version ({assets_info['resource_version']}) < "
                f"--min-assets-version ({args.min_assets_version})"
            )
        assets_url = args.assets_url.strip() or f"{base_url}/{args.assets.name}"
        manifest["assets"] = {
            "format_version": assets_info["format_version"],
            "resource_version": assets_info["resource_version"],
            "version": assets_info["resource_version"],
            "url": assets_url,
            "size": assets_info["size"],
            "sha256": assets_info["sha256"],
            "crc32": assets_info["crc32"],
        }

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(
        f"[make_manifest] wrote {args.out}: version={version}, proto=v{args.ota_protocol_version}, "
        f"app={app_info['size']:,d} B (sha256={app_info['sha256'][:16]}...)"
        + (
            f", assets={manifest['assets']['size']:,d} B "
            f"(fmt=v{manifest['assets']['format_version']}, res=v{manifest['assets']['resource_version']}, "
            f"crc32={manifest['assets']['crc32']})"
            if "assets" in manifest
            else ""
        )
    )
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        raise SystemExit(1)
