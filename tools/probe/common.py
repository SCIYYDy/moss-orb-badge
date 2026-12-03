"""Shared helpers for orb-badge API probe scripts."""

from __future__ import annotations

import json
import os
import re
import time
from pathlib import Path
from typing import Any

API_BASE_URL = "https://api.mosi.cn"
WSS_BASE_URL = "wss://api.mosi.cn"
DEFAULT_SECRETS_PATH = Path.home() / ".config" / "orb-badge" / "secrets.env"
REPO_ROOT = Path(__file__).resolve().parents[2]
PROBE_DIR = Path(__file__).resolve().parent
AUDIO_DIR = PROBE_DIR / "audio"
LOGS_DIR = REPO_ROOT / "docs" / "probe-logs"


def load_secrets(path: Path | None = None) -> dict[str, str]:
    """Load key=value pairs from secrets.env into a dict and os.environ."""
    target = path or Path(os.environ.get("ORB_SECRETS_PATH", DEFAULT_SECRETS_PATH))
    loaded: dict[str, str] = {}
    if target.exists():
        for raw_line in target.read_text(encoding="utf-8").splitlines():
            line = raw_line.strip()
            if not line or line.startswith("#"):
                continue
            if line.startswith("export "):
                line = line[len("export "):].strip()
            if "=" not in line:
                continue
            k, v = line.split("=", 1)
            k = k.strip()
            v = v.strip().strip('"').strip("'")
            loaded[k] = v
            os.environ.setdefault(k, v)
    return loaded


def get_api_key() -> str:
    """Return MOSS_API_KEY from environment or secrets.env."""
    load_secrets()
    key = os.environ.get("MOSS_API_KEY", "").strip()
    if not key:
        raise RuntimeError(f"MOSS_API_KEY not found in env or {DEFAULT_SECRETS_PATH}")
    return key


def mask_secret(value: str) -> str:
    """Mask a secret token, preserving only short prefix/suffix."""
    if not value:
        return "***"
    if len(value) <= 10:
        return "***"
    return f"{value[:6]}...{value[-4:]}"


def redact_text(text: str, secrets: list[str] | None = None) -> str:
    """Redact Bearer tokens, home directory username, and known secrets from text."""
    out = re.sub(
        r"(Authorization:\s*Bearer\s+)([^\s\"']+)",
        r"\1<REDACTED>",
        text,
        flags=re.IGNORECASE,
    )
    out = re.sub(
        r"(Bearer\s+)([A-Za-z0-9._\-]{12,})",
        r"\1<REDACTED>",
        out,
    )
    home_str = str(Path.home())
    if home_str and home_str != "/":
        out = out.replace(home_str, "~")
    for sec in secrets or []:
        if sec and len(sec) >= 6:
            out = out.replace(sec, "<REDACTED>")
    return out


def redact_obj(obj: Any, secrets: list[str] | None = None) -> Any:
    """Recursively redact secrets inside JSON-like structures."""
    if isinstance(obj, dict):
        result = {}
        for k, v in obj.items():
            if str(k).lower() in {"authorization", "api_key", "x-api-key"} and isinstance(v, str):
                result[k] = redact_text(v, secrets) if "bearer" in v.lower() else "<REDACTED>"
            else:
                result[k] = redact_obj(v, secrets)
        return result
    if isinstance(obj, list):
        return [redact_obj(x, secrets) for x in obj]
    if isinstance(obj, str):
        return redact_text(obj, secrets)
    return obj


class JsonlLogger:
    """Write timestamped, redacted JSONL probe records."""

    def __init__(self, path: Path, secrets: list[str] | None = None) -> None:
        self.path = path
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.secrets = secrets or []
        self._t0 = time.monotonic()
        self._fp = self.path.open("w", encoding="utf-8")

    def log(self, event_type: str, **fields: Any) -> None:
        record = {
            "ts_wall": round(time.time(), 6),
            "t_rel_s": round(time.monotonic() - self._t0, 6),
            "log_type": event_type,
            **redact_obj(fields, self.secrets),
        }
        self._fp.write(json.dumps(record, ensure_ascii=False) + "\n")
        self._fp.flush()

    def close(self) -> None:
        self._fp.close()

    def __enter__(self) -> "JsonlLogger":
        return self

    def __exit__(self, *_: Any) -> None:
        self.close()
