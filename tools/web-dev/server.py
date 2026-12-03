#!/usr/bin/env python3
"""
Local development & simulation HTTP server for moss-orb-badge Task D.

Simulates the ESP32-S3 orb_web HTTP API on localhost and writes received ORBM
files to `sim/data/media/current.orbm` (via `incoming.orbm` + CRC check + rename)
so the desktop simulator can display them immediately.

Usage:
    python3 tools/web-dev/server.py [--port 8787] [--token devtoken] [--one-time]
"""

from __future__ import annotations

import argparse
import gzip
import json
import os
import re
import secrets
import struct
import threading
import zlib
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

REPO_ROOT = Path(__file__).resolve().parents[2]
WEB_DIR = REPO_ROOT / "web"
SIM_MEDIA_DIR = REPO_ROOT / "sim" / "data" / "media"
SIM_NOTES_DIR = REPO_ROOT / "sim" / "data" / "notes"

NOTE_ID_RE = re.compile(r"^[A-Za-z0-9_-]{1,64}$")
DEFAULT_QUOTA_BYTES = int(6.5 * 1024 * 1024)  # 6,815,744 bytes (matches partitions.csv 6.5 MB)


def parse_orbm_summary(path: Path) -> dict | None:
    if not path.is_file():
        return None
    size = path.stat().st_size
    if size < 24:
        return None
    try:
        with path.open("rb") as f:
            hdr = f.read(20)
            if len(hdr) < 20 or hdr[:4] != b"ORBM":
                return None
            version, frames, width, height, fps_x100, _reserved, meta_len = struct.unpack(
                "<HHHHHHI", hdr[4:20]
            )
            meta_obj = None
            if 0 < meta_len <= 65536 and 20 + meta_len <= size:
                raw_meta = f.read(meta_len)
                try:
                    meta_obj = json.loads(raw_meta.decode("utf-8"))
                except Exception:
                    meta_obj = None
            return {
                "version": version,
                "frames": frames,
                "width": width,
                "height": height,
                "fps": round(fps_x100 / 100.0, 2) if fps_x100 else 0,
                "file_size": size,
                "meta": meta_obj,
            }
    except OSError:
        return None


def validate_orbm_file(path: Path) -> tuple[bool, str, dict | None]:
    size = path.stat().st_size
    if size < 28:
        return False, "file too small", None
    with path.open("rb") as f:
        hdr = f.read(20)
        if hdr[:4] != b"ORBM":
            return False, "bad ORBM magic", None
        version, frames, width, height, fps_x100, _reserved, meta_len = struct.unpack(
            "<HHHHHHI", hdr[4:20]
        )
        if version != 1:
            return False, f"unsupported version {version}", None
        if frames < 1 or frames > 1800:
            return False, f"invalid frame count {frames}", None
        if width != 512 or height != 512:
            return False, f"invalid dimensions {width}x{height}", None
        table_end = 20 + meta_len + 8 * frames
        if meta_len > 65536 or table_end + 4 > size:
            return False, "metadata or frame table out of bounds", None
        raw_meta = f.read(meta_len)
        try:
            meta_obj = json.loads(raw_meta.decode("utf-8"))
        except Exception as e:
            return False, f"invalid metadata JSON: {e}", None

        table_bytes = f.read(8 * frames)
        for i in range(frames):
            off, fsz = struct.unpack_from("<II", table_bytes, i * 8)
            if fsz == 0 or fsz > 256 * 1024 or off < table_end or off + fsz > size - 4:
                return False, f"invalid frame {i} offset/size ({off}, {fsz})", None

        f.seek(0)
        crc_calc = 0
        remain = size - 4
        while remain > 0:
            chunk = f.read(min(65536, remain))
            if not chunk:
                return False, "unexpected EOF", None
            crc_calc = zlib.crc32(chunk, crc_calc)
            remain -= len(chunk)
        expected_crc = struct.unpack("<I", f.read(4))[0]
        if (crc_calc & 0xFFFFFFFF) != expected_crc:
            return False, f"CRC32 mismatch (got {crc_calc & 0xFFFFFFFF:#x}, expected {expected_crc:#x})", None

    return True, "ok", {
        "frames": frames,
        "width": width,
        "height": height,
        "fps": round(fps_x100 / 100.0, 2) if fps_x100 else 0,
        "file_size": size,
        "meta": meta_obj,
    }


class DevState:
    def __init__(self, quota_bytes: int, token: str, one_time: bool) -> None:
        self.quota_bytes = quota_bytes
        self.token = token
        self.one_time = one_time
        self.upload_lock = threading.Lock()
        self.token_lock = threading.Lock()
        SIM_MEDIA_DIR.mkdir(parents=True, exist_ok=True)
        SIM_NOTES_DIR.mkdir(parents=True, exist_ok=True)

    def free_bytes(self) -> int:
        cur = SIM_MEDIA_DIR / "current.orbm"
        used = cur.stat().st_size if cur.is_file() else 0
        return max(0, self.quota_bytes - used)

    def check_token(self, tok: str) -> bool:
        with self.token_lock:
            return bool(tok) and secrets.compare_digest(tok, self.token)

    def consume_token_if_one_time(self) -> str | None:
        if not self.one_time:
            return None
        with self.token_lock:
            self.token = secrets.token_hex(6)
            return self.token


def make_handler(state: DevState):
    class OrbDevHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt: str, *args) -> None:
            print(f"[web-dev] {self.address_string()} - {fmt % args}")

        def send_json(self, code: int, payload: dict, close_conn: bool = False) -> None:
            body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            if close_conn:
                self.send_header("Connection", "close")
                self.close_connection = True
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def send_html_file(self, path: Path) -> None:
            raw = path.read_bytes()
            accept_enc = self.headers.get("Accept-Encoding", "")
            self.send_response(HTTPStatus.OK)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            if "gzip" in accept_enc:
                gz = gzip.compress(raw, compresslevel=6)
                self.send_header("Content-Encoding", "gzip")
                self.send_header("Content-Length", str(len(gz)))
                self.end_headers()
                self.wfile.write(gz)
            else:
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)

        def do_GET(self) -> None:
            parsed = urlsplit(self.path)
            path = parsed.path
            qs = parse_qs(parsed.query)

            if path == "/" or path == "/index.html":
                self.send_html_file(WEB_DIR / "index.html")
                return

            if path == "/api/info":
                cur_path = SIM_MEDIA_DIR / "current.orbm"
                summary = parse_orbm_summary(cur_path)
                self.send_json(HTTPStatus.OK, {
                    "device_name": "moss-orb-badge (dev)",
                    "firmware_version": "0.2.0-dev",
                    "free_bytes": state.free_bytes(),
                    "total_bytes": state.quota_bytes,
                    "has_media": summary is not None,
                    "media": summary,
                    "busy": state.upload_lock.locked(),
                    "auth_required": True,
                })
                return

            if path.startswith("/notes/"):
                tail = path[len("/notes/"):]
                if tail.endswith(".md"):
                    note_id = tail[:-3]
                    if not NOTE_ID_RE.match(note_id):
                        self.send_json(HTTPStatus.BAD_REQUEST, {"error": "invalid_note_id"})
                        return
                    md_path = SIM_NOTES_DIR / f"{note_id}.md"
                    if not md_path.is_file():
                        self.send_json(HTTPStatus.NOT_FOUND, {"error": "note_not_found"})
                        return
                    data = md_path.read_bytes()
                    self.send_response(HTTPStatus.OK)
                    self.send_header("Content-Type", "text/markdown; charset=utf-8")
                    if "raw" not in qs:
                        self.send_header("Content-Disposition", f'attachment; filename="{note_id}.md"')
                    self.send_header("Cache-Control", "no-store")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                    return
                else:
                    note_id = tail
                    if not NOTE_ID_RE.match(note_id):
                        self.send_json(HTTPStatus.BAD_REQUEST, {"error": "invalid_note_id"})
                        return
                    md_path = SIM_NOTES_DIR / f"{note_id}.md"
                    if not md_path.is_file():
                        self.send_json(HTTPStatus.NOT_FOUND, {"error": "note_not_found"})
                        return
                    self.send_html_file(WEB_DIR / "notes.html")
                    return

            self.send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})

        def do_POST(self) -> None:
            parsed = urlsplit(self.path)
            if parsed.path != "/api/media":
                self.send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})
                return

            qs = parse_qs(parsed.query)
            tok = self.headers.get("X-Orb-Token", "") or (qs.get("token", [""])[0])
            if not state.check_token(tok):
                self.send_json(HTTPStatus.UNAUTHORIZED, {
                    "error": "unauthorized",
                    "message": "访问令牌无效或已过期"
                }, close_conn=True)
                return

            if not state.upload_lock.acquire(blocking=False):
                self.send_json(HTTPStatus.CONFLICT, {
                    "error": "busy",
                    "message": "正在接收另一个上传"
                }, close_conn=True)
                return

            incoming_path = SIM_MEDIA_DIR / "incoming.orbm"
            current_path = SIM_MEDIA_DIR / "current.orbm"
            try:
                cl_header = self.headers.get("Content-Length")
                if not cl_header:
                    self.send_json(HTTPStatus.LENGTH_REQUIRED, {"error": "length_required"}, close_conn=True)
                    return
                content_len = int(cl_header)
                if content_len <= 0:
                    self.send_json(HTTPStatus.BAD_REQUEST, {"error": "empty_body"}, close_conn=True)
                    return
                free_now = state.free_bytes()
                if content_len > free_now:
                    self.send_json(HTTPStatus.REQUEST_ENTITY_TOO_LARGE, {
                        "error": "insufficient_space",
                        "message": f"空间不足：需要 {content_len} 字节，剩余 {free_now} 字节",
                        "free_bytes": free_now
                    }, close_conn=True)
                    return

                remain = content_len
                with incoming_path.open("wb") as f:
                    while remain > 0:
                        chunk = self.rfile.read(min(8192, remain))
                        if not chunk:
                            raise IOError("truncated request body")
                        f.write(chunk)
                        remain -= len(chunk)

                ok, reason, info = validate_orbm_file(incoming_path)
                if not ok:
                    incoming_path.unlink(missing_ok=True)
                    self.send_json(HTTPStatus.BAD_REQUEST, {
                        "error": "invalid_orbm",
                        "message": reason
                    })
                    return

                os.replace(incoming_path, current_path)
                new_tok = state.consume_token_if_one_time()
                if new_tok:
                    print(f"[web-dev] One-time token consumed. New token: {new_tok}")
                print(f"[web-dev] Saved {current_path} ({info['file_size']} bytes, {info['frames']} frames @ {info['fps']} fps)")
                self.send_json(HTTPStatus.OK, {"ok": True, **(info or {})})
            except Exception as e:
                incoming_path.unlink(missing_ok=True)
                self.send_json(HTTPStatus.INTERNAL_SERVER_ERROR, {"error": "write_failed", "message": str(e)})
            finally:
                state.upload_lock.release()

    return OrbDevHandler


def main() -> None:
    parser = argparse.ArgumentParser(description="moss-orb-badge local web dev server")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8787)
    parser.add_argument("--token", default="orb-dev-2026")
    parser.add_argument("--quota-bytes", type=int, default=DEFAULT_QUOTA_BYTES)
    parser.add_argument("--one-time", action="store_true", help="Rotate token after each upload")
    args = parser.parse_args()

    state = DevState(quota_bytes=args.quota_bytes, token=args.token, one_time=args.one_time)
    server = ThreadingHTTPServer((args.host, args.port), make_handler(state))
    print(f"[web-dev] Listening on http://{args.host}:{args.port}/?token={state.token}")
    print(f"[web-dev] Media dir: {SIM_MEDIA_DIR} (quota={args.quota_bytes} bytes)")
    print(f"[web-dev] Notes dir: {SIM_NOTES_DIR}")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n[web-dev] Shutting down")
        server.server_close()


if __name__ == "__main__":
    main()
