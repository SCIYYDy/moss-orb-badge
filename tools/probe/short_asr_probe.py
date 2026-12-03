#!/usr/bin/env python3
"""Benchmark 3-5s push-to-talk audio: Realtime WS ASR vs HTTP File Transcription."""

from __future__ import annotations

import asyncio
import base64
import json
import sys
import time
import wave
from pathlib import Path
from typing import Any
from urllib.parse import urlencode

import requests
import websockets

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import API_BASE_URL, AUDIO_DIR, LOGS_DIR, WSS_BASE_URL, JsonlLogger, get_api_key

ASR_MODEL = "moss-transcribe-diarize-flash-2026-09-02"
CHUNK_MS = 50
CHUNK_FRAMES = int(16000 * CHUNK_MS / 1000)


async def run_realtime_short(wav_path: Path, key: str, logger: JsonlLogger) -> dict[str, Any]:
    query = urlencode({"model": ASR_MODEL})
    url = f"{WSS_BASE_URL}/v1/audio/transcriptions/realtime?{query}"

    with wave.open(str(wav_path), "rb") as w:
        fmt = (w.getframerate(), w.getnchannels(), w.getsampwidth(), w.getcomptype())
        if fmt != (16000, 1, 2, "NONE"):
            raise ValueError(f"Expected 16kHz mono s16le WAV, got {fmt}")
        duration_s = w.getnframes() / 16000.0
        pcm = w.readframes(w.getnframes())

    t_connect_start = time.monotonic()
    async with websockets.connect(
        url,
        additional_headers={"Authorization": f"Bearer {key}"},
        open_timeout=15,
    ) as ws:
        t_ws_open = time.monotonic()
        created = json.loads(await ws.recv())
        t_created = time.monotonic()
        logger.log("rt_session_created", event=created)

        partials: dict[str, dict[str, Any]] = {}
        finals: dict[str, dict[str, Any]] = {}
        t_first_partial = None
        t_first_done = None
        t_last_done = None
        t_completed = None
        completed_ev = asyncio.Event()

        async def recv_loop() -> None:
            nonlocal t_first_partial, t_first_done, t_last_done, t_completed
            try:
                async for raw in ws:
                    now = time.monotonic()
                    ev = json.loads(raw)
                    kind = ev.get("type")
                    logger.log("rt_rx", event=ev)
                    if kind == "transcript.segment.partial":
                        if t_first_partial is None:
                            t_first_partial = now
                        sid = ev["segment_id"]
                        old = partials.get(sid)
                        if sid not in finals and (old is None or ev["revision"] > old["revision"]):
                            partials[sid] = ev
                    elif kind == "transcript.segment.done":
                        if t_first_done is None:
                            t_first_done = now
                        t_last_done = now
                        sid = ev["segment_id"]
                        finals[sid] = ev
                        partials.pop(sid, None)
                    elif kind == "session.completed":
                        t_completed = now
                        completed_ev.set()
                        return
                    elif kind == "error":
                        completed_ev.set()
                        return
            except websockets.exceptions.ConnectionClosed as cc:
                logger.log("rt_closed", code=cc.code, reason=cc.reason)
                completed_ev.set()

        recv_task = asyncio.create_task(recv_loop())
        t_first_audio = time.monotonic()
        next_tick = t_first_audio
        chunk_bytes = CHUNK_FRAMES * 2
        idx = 0
        for off in range(0, len(pcm), chunk_bytes):
            idx += 1
            c = pcm[off : off + chunk_bytes]
            await ws.send(
                json.dumps(
                    {
                        "type": "input_audio_buffer.append",
                        "event_id": f"evt_{idx:04d}",
                        "audio": base64.b64encode(c).decode("ascii"),
                    }
                )
            )
            next_tick += len(c) / 32000.0
            sleep_s = next_tick - time.monotonic()
            if sleep_s > 0:
                await asyncio.sleep(sleep_s)

        # Simulate push-to-talk release: send session.stop immediately after audio ends
        t_stop_sent = time.monotonic()
        await ws.send(json.dumps({"type": "session.stop"}))
        await asyncio.wait_for(completed_ev.wait(), timeout=30.0)
        await recv_task

    ordered = sorted(finals.values(), key=lambda s: s.get("start", 0.0))
    text = "".join(s.get("text", "") for s in ordered)
    return {
        "audio_duration_s": round(duration_s, 3),
        "ws_handshake_ms": round((t_ws_open - t_connect_start) * 1000.0, 1),
        "session_created_ms": round((t_created - t_connect_start) * 1000.0, 1),
        "first_audio_to_first_partial_ms": round((t_first_partial - t_first_audio) * 1000.0, 1) if t_first_partial else None,
        "stop_to_last_done_ms": round((t_last_done - t_stop_sent) * 1000.0, 1) if t_last_done else None,
        "stop_to_session_completed_ms": round((t_completed - t_stop_sent) * 1000.0, 1) if t_completed else None,
        "text": text,
        "segments": ordered,
    }


def run_http_file_asr(wav_path: Path, key: str, logger: JsonlLogger) -> dict[str, Any]:
    url = f"{API_BASE_URL}/v1/audio/transcriptions"
    t0 = time.monotonic()
    with wav_path.open("rb") as f:
        r = requests.post(
            url,
            headers={"Authorization": f"Bearer {key}"},
            files={"file": (wav_path.name, f, "audio/wav")},
            data={"model": ASR_MODEL, "response_format": "diarized_json"},
            timeout=(10, 120),
        )
    elapsed_ms = round((time.monotonic() - t0) * 1000.0, 1)
    r.raise_for_status()
    data = r.json()
    logger.log("http_file_asr", elapsed_ms=elapsed_ms, response=data)
    return {
        "status_code": r.status_code,
        "elapsed_ms": elapsed_ms,
        "text": data.get("text", ""),
        "duration": data.get("duration"),
        "segments": data.get("segments", []),
    }


def main() -> int:
    key = get_api_key()
    wav_path = Path(sys.argv[1]) if len(sys.argv) > 1 else AUDIO_DIR / "interrupt.wav"
    log_path = LOGS_DIR / "short_asr_probe.jsonl"

    with JsonlLogger(log_path, secrets=[key]) as logger:
        rt1 = asyncio.run(run_realtime_short(wav_path, key, logger))
        rt2 = asyncio.run(run_realtime_short(wav_path, key, logger))
        http1 = run_http_file_asr(wav_path, key, logger)
        http2 = run_http_file_asr(wav_path, key, logger)

        summary = {
            "wav": wav_path.name,
            "realtime_run1": {k: v for k, v in rt1.items() if k != "segments"},
            "realtime_run2": {k: v for k, v in rt2.items() if k != "segments"},
            "http_file_run1": {k: v for k, v in http1.items() if k != "segments"},
            "http_file_run2": {k: v for k, v in http2.items() if k != "segments"},
            "log_path": "docs/probe-logs/short_asr_probe.jsonl",
        }
        logger.log("short_asr_summary", summary=summary)
        print(json.dumps(summary, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
