#!/usr/bin/env python3
"""Probe nex-n2.6 thinking control & latency for prompt+FX JSON generation."""

from __future__ import annotations

import json
import sys
import time
from pathlib import Path
from typing import Any

import requests

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import API_BASE_URL, LOGS_DIR, JsonlLogger, get_api_key

PROMPT_SYS = (
    "你是电子圆屏挂画配置器。把用户的一句话和风格预设改写为严格JSON，不要多余解释。"
    "JSON字段: prompt(中文细腻原画提示词,主体居中,无文字水印), negative_prompt, "
    "fx:{particle_type, particle_color, particle_dir, fog_density, wind_dir, "
    "wind_amplitude, wind_wavelength, wind_speed, wind_bottom_anchor}。"
)
PROMPT_USER = "风格预设：国风仙侠。用户说：月下竹林里白衣剑客吹笛，袖口和发带轻轻飘动。"


def probe_chat(
    session: requests.Session,
    key: str,
    label: str,
    extra: dict[str, Any],
    logger: JsonlLogger,
    stream: bool = True,
) -> dict[str, Any]:
    url = f"{API_BASE_URL}/v1/chat/completions"
    payload: dict[str, Any] = {
        "model": "nex-n2.6",
        "messages": [
            {"role": "system", "content": PROMPT_SYS},
            {"role": "user", "content": PROMPT_USER},
        ],
        "max_tokens": 512,
        "stream": stream,
    }
    if stream:
        payload["stream_options"] = {"include_usage": True}
    payload.update(extra)

    t0 = time.monotonic()
    t_first_any = None
    t_first_content = None
    content_parts: list[str] = []
    reasoning_parts: list[str] = []
    usage = None
    finish_reason = None

    try:
        with session.post(
            url,
            headers={"Authorization": f"Bearer {key}", "Content-Type": "application/json"},
            json=payload,
            stream=stream,
            timeout=(10, 60),
        ) as r:
            status = r.status_code
            if status != 200:
                body = r.text
                elapsed_ms = round((time.monotonic() - t0) * 1000.0, 1)
                res = {"label": label, "extra": extra, "status": status, "elapsed_ms": elapsed_ms, "error": body}
                logger.log("llm_probe_error", result=res)
                return res
            if not stream:
                data = r.json()
                elapsed_ms = round((time.monotonic() - t0) * 1000.0, 1)
                msg = data["choices"][0]["message"]
                res = {
                    "label": label,
                    "extra": extra,
                    "status": 200,
                    "elapsed_ms": elapsed_ms,
                    "ttft_any_ms": elapsed_ms,
                    "ttft_content_ms": elapsed_ms,
                    "usage": data.get("usage"),
                    "finish_reason": data["choices"][0].get("finish_reason"),
                    "content": msg.get("content", ""),
                    "reasoning_len": len(msg.get("reasoning_content") or ""),
                }
                logger.log("llm_probe_ok", result=res)
                return res

            r.encoding = "utf-8"
            for line in r.iter_lines(decode_unicode=True):
                if not line or not line.startswith("data: "):
                    continue
                raw = line[6:].strip()
                if raw == "[DONE]":
                    break
                chunk = json.loads(raw)
                if t_first_any is None:
                    t_first_any = time.monotonic()
                if chunk.get("usage"):
                    usage = chunk["usage"]
                choices = chunk.get("choices") or []
                if choices:
                    delta = choices[0].get("delta") or {}
                    if delta.get("reasoning_content"):
                        reasoning_parts.append(delta["reasoning_content"])
                    if delta.get("content"):
                        if t_first_content is None:
                            t_first_content = time.monotonic()
                        content_parts.append(delta["content"])
                    if choices[0].get("finish_reason"):
                        finish_reason = choices[0]["finish_reason"]

        elapsed_ms = round((time.monotonic() - t0) * 1000.0, 1)
        res = {
            "label": label,
            "extra": extra,
            "status": 200,
            "elapsed_ms": elapsed_ms,
            "ttft_any_ms": round((t_first_any - t0) * 1000.0, 1) if t_first_any else None,
            "ttft_content_ms": round((t_first_content - t0) * 1000.0, 1) if t_first_content else None,
            "usage": usage,
            "finish_reason": finish_reason,
            "content": "".join(content_parts),
            "reasoning_len": len("".join(reasoning_parts)),
        }
        logger.log("llm_probe_ok", result=res)
        return res
    except Exception as exc:
        res = {"label": label, "extra": extra, "status": -1, "error": repr(exc)}
        logger.log("llm_probe_exc", result=res)
        return res


def main() -> int:
    key = get_api_key()
    log_path = LOGS_DIR / "llm_speed_probe.jsonl"
    session = requests.Session()
    cases = [
        ("thinking_disabled", {"thinking": {"type": "disabled"}}),
        ("reasoning_effort_none", {"reasoning_effort": "none"}),
        ("reasoning_effort_minimal", {"reasoning_effort": "minimal"}),
        ("reasoning_effort_low", {"reasoning_effort": "low"}),
        ("reasoning_effort_low_json", {"reasoning_effort": "low", "response_format": {"type": "json_object"}}),
        ("reasoning_effort_low_max256", {"reasoning_effort": "low", "max_tokens": 256, "response_format": {"type": "json_object"}}),
    ]
    results = []
    with JsonlLogger(log_path, secrets=[key]) as logger:
        for label, extra in cases:
            r = probe_chat(session, key, label, extra, logger, stream=True)
            results.append(r)
            print(
                f"[{label}] status={r.get('status')} ttft_any={r.get('ttft_any_ms')}ms "
                f"ttft_content={r.get('ttft_content_ms')}ms total={r.get('elapsed_ms')}ms "
                f"reasoning_len={r.get('reasoning_len')} err={str(r.get('error', ''))[:140]}"
            )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
