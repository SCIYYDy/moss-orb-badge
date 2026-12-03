#!/usr/bin/env python3
"""Probe nex-n2.6 Chat Completions (streaming and non-streaming) for meeting summary."""

from __future__ import annotations

import json
import sys
import time
from datetime import datetime
from pathlib import Path
from typing import Any

import requests

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import API_BASE_URL, LOGS_DIR, JsonlLogger, get_api_key

LLM_MODEL = "nex-n2.6"

SYSTEM_PROMPT = (
    "你是严谨的会议纪要助手。请根据带说话人标签的逐字稿生成结构清晰的 Markdown 会议纪要。"
    "必须包含以下部分：\n"
    "1. 标题（# 一级标题）\n"
    "2. 基本信息：时间、参会人（按逐字稿中的说话人标签如 S01、S02 列出，若能从对话推断角色可括号标注）\n"
    "3. 会议要点\n"
    "4. 关键决议\n"
    "5. 待办事项（Markdown 表格或列表，每条必须明确负责人和截止时间）"
)


def build_user_prompt(transcript_data: dict[str, Any]) -> str:
    now_str = datetime.now().strftime("%Y-%m-%d %H:%M")
    lines = transcript_data.get("transcript_lines", [])
    joined = "\n".join(lines)
    return (
        f"会议记录时间：{now_str}\n"
        f"识别到的说话人标签：{', '.join(transcript_data.get('speakers', []))}\n\n"
        f"会议逐字稿：\n{joined}"
    )


def call_non_streaming(
    session: requests.Session,
    key: str,
    messages: list[dict[str, str]],
    logger: JsonlLogger,
) -> dict[str, Any]:
    url = f"{API_BASE_URL}/v1/chat/completions"
    payload = {
        "model": LLM_MODEL,
        "messages": messages,
        "max_tokens": 4096,
        "reasoning_effort": "low",
        "stream": False,
    }
    t0 = time.monotonic()
    r = session.post(
        url,
        headers={"Authorization": f"Bearer {key}", "Content-Type": "application/json"},
        json=payload,
        timeout=(10, 120),
    )
    elapsed_ms = (time.monotonic() - t0) * 1000.0
    r.raise_for_status()
    data = r.json()
    logger.log("llm_non_stream_response", elapsed_ms=round(elapsed_ms, 1), response=data)
    msg = data["choices"][0]["message"]
    return {
        "elapsed_ms": round(elapsed_ms, 1),
        "model": data.get("model"),
        "finish_reason": data["choices"][0].get("finish_reason"),
        "usage": data.get("usage"),
        "content": msg.get("content", ""),
        "reasoning_content_len": len(msg.get("reasoning_content") or ""),
    }


def call_streaming(
    session: requests.Session,
    key: str,
    messages: list[dict[str, str]],
    logger: JsonlLogger,
) -> dict[str, Any]:
    url = f"{API_BASE_URL}/v1/chat/completions"
    payload = {
        "model": LLM_MODEL,
        "messages": messages,
        "max_tokens": 4096,
        "reasoning_effort": "low",
        "stream": True,
        "stream_options": {"include_usage": True},
    }
    t0 = time.monotonic()
    t_first_token = None
    t_first_content = None
    content_parts: list[str] = []
    reasoning_len = 0
    finish_reason = None
    usage = None
    model_used = None
    chunk_count = 0

    with session.post(
        url,
        headers={"Authorization": f"Bearer {key}", "Content-Type": "application/json"},
        json=payload,
        stream=True,
        timeout=(10, 120),
    ) as r:
        r.raise_for_status()
        r.encoding = "utf-8"
        for line in r.iter_lines(decode_unicode=True):
            if not line:
                continue
            if not line.startswith("data: "):
                continue
            raw_data = line[6:].strip()
            if raw_data == "[DONE]":
                logger.log("llm_stream_done", chunk_count=chunk_count)
                break
            chunk = json.loads(raw_data)
            chunk_count += 1
            if t_first_token is None:
                t_first_token = time.monotonic()
            model_used = chunk.get("model") or model_used
            if chunk.get("usage"):
                usage = chunk["usage"]
            choices = chunk.get("choices") or []
            if choices:
                delta = choices[0].get("delta") or {}
                if delta.get("reasoning_content"):
                    reasoning_len += len(delta["reasoning_content"])
                if delta.get("content"):
                    if t_first_content is None:
                        t_first_content = time.monotonic()
                    content_parts.append(delta["content"])
                if choices[0].get("finish_reason"):
                    finish_reason = choices[0]["finish_reason"]
            # Log first few chunks and final usage chunk to keep log compact
            if chunk_count <= 3 or chunk.get("usage") or finish_reason:
                logger.log("llm_stream_chunk", idx=chunk_count, chunk=chunk)

    total_ms = (time.monotonic() - t0) * 1000.0
    return {
        "elapsed_ms": round(total_ms, 1),
        "ttft_any_ms": round((t_first_token - t0) * 1000.0, 1) if t_first_token else None,
        "ttft_content_ms": round((t_first_content - t0) * 1000.0, 1) if t_first_content else None,
        "chunk_count": chunk_count,
        "model": model_used,
        "finish_reason": finish_reason,
        "usage": usage,
        "content": "".join(content_parts),
        "reasoning_content_len": reasoning_len,
    }


def main() -> int:
    key = get_api_key()
    transcript_path = Path(sys.argv[1]) if len(sys.argv) > 1 else LOGS_DIR / "meeting_transcript.json"
    transcript_data = json.loads(transcript_path.read_text(encoding="utf-8"))
    messages = [
        {"role": "system", "content": SYSTEM_PROMPT},
        {"role": "user", "content": build_user_prompt(transcript_data)},
    ]

    log_path = LOGS_DIR / "summary_probe.jsonl"
    sample_md = LOGS_DIR / "sample_meeting_summary.md"
    session = requests.Session()

    with JsonlLogger(log_path, secrets=[key]) as logger:
        non_stream = call_non_streaming(session, key, messages, logger)
        stream = call_streaming(session, key, messages, logger)

        # Save streaming output (or non-stream if empty) as sample markdown deliverable
        md_text = stream["content"].strip() or non_stream["content"].strip()
        sample_md.write_text(md_text + "\n", encoding="utf-8")

        summary = {
            "non_streaming": {k: v for k, v in non_stream.items() if k != "content"},
            "streaming": {k: v for k, v in stream.items() if k != "content"},
            "sample_md_path": str(sample_md),
            "sample_md_bytes": sample_md.stat().st_size,
            "log_path": str(log_path),
        }
        logger.log("summary_probe_metrics", metrics=summary)
        print(json.dumps(summary, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
