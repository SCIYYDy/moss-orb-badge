#!/usr/bin/env python3
"""Probe moss-transcribe-diarize-flash-2026-09-02 realtime WebSocket ASR."""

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

import websockets

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import AUDIO_DIR, LOGS_DIR, WSS_BASE_URL, JsonlLogger, get_api_key

ASR_MODEL = "moss-transcribe-diarize-flash-2026-09-02"
CHUNK_MS = 50  # 50ms -> 800 samples -> 1600 PCM bytes at 16kHz mono s16le
CHUNK_FRAMES = int(16000 * CHUNK_MS / 1000)


async def run_asr_probe(wav_path: Path) -> dict[str, Any]:
    key = get_api_key()
    query = urlencode({"model": ASR_MODEL, "keyterms": json.dumps(["Orb Badge", "ESP32-S3", "PCM", "Markdown"])})
    url = f"{WSS_BASE_URL}/v1/audio/transcriptions/realtime?{query}"
    log_path = LOGS_DIR / "asr_probe.jsonl"
    transcript_out = LOGS_DIR / "meeting_transcript.json"

    with wave.open(str(wav_path), "rb") as w:
        fmt = (w.getframerate(), w.getnchannels(), w.getsampwidth(), w.getcomptype())
        if fmt != (16000, 1, 2, "NONE"):
            raise ValueError(f"{wav_path} must be 16kHz mono s16le PCM, got {fmt}")
        audio_duration_s = w.getnframes() / 16000.0
        pcm_all = w.readframes(w.getnframes())

    partials: dict[str, dict[str, Any]] = {}
    final_segments: dict[str, dict[str, Any]] = {}
    first_partial_t: float | None = None
    first_done_t: float | None = None
    transcript_done_ev: dict[str, Any] | None = None
    session_completed_t: float | None = None
    first_audio_sent_t: float | None = None
    last_audio_sent_t: float | None = None
    errors: list[dict[str, Any]] = []

    with JsonlLogger(log_path, secrets=[key]) as logger:
        logger.log("ws_connecting", url=url, wav=wav_path.name, duration_s=round(audio_duration_s, 3))
        t0 = time.monotonic()

        async with websockets.connect(
            url,
            additional_headers={"Authorization": f"Bearer {key}"},
            open_timeout=20,
        ) as ws:
            created = json.loads(await ws.recv())
            logger.log("ws_rx_json", event=created)
            if created.get("type") != "session.created":
                raise RuntimeError(f"Expected session.created, got {created}")

            completed_ev = asyncio.Event()

            async def receiver() -> None:
                nonlocal first_partial_t, first_done_t, transcript_done_ev, session_completed_t
                try:
                    async for raw in ws:
                        t_rel = time.monotonic() - t0
                        ev = json.loads(raw)
                        kind = ev.get("type")
                        logger.log("ws_rx_json", event=ev)
                        if kind == "error":
                            errors.append(ev)
                            completed_ev.set()
                            return
                        if kind == "transcript.segment.partial":
                            if first_partial_t is None:
                                first_partial_t = t_rel
                            sid = ev["segment_id"]
                            old = partials.get(sid)
                            if sid not in final_segments and (old is None or ev["revision"] > old["revision"]):
                                partials[sid] = {**ev, "_rx_t_rel_s": round(t_rel, 4)}
                        elif kind == "transcript.segment.done":
                            if first_done_t is None:
                                first_done_t = t_rel
                            sid = ev["segment_id"]
                            final_segments[sid] = {**ev, "_rx_t_rel_s": round(t_rel, 4)}
                            partials.pop(sid, None)
                        elif kind == "transcript.done":
                            transcript_done_ev = ev
                        elif kind == "session.completed":
                            session_completed_t = t_rel
                            completed_ev.set()
                            return
                except websockets.exceptions.ConnectionClosed as cc:
                    logger.log("ws_closed", code=cc.code, reason=cc.reason)
                    completed_ev.set()

            recv_task = asyncio.create_task(receiver())
            chunk_bytes = CHUNK_FRAMES * 2
            idx = 0
            next_tick = time.monotonic()
            for off in range(0, len(pcm_all), chunk_bytes):
                if completed_ev.is_set():
                    break
                idx += 1
                chunk = pcm_all[off : off + chunk_bytes]
                if first_audio_sent_t is None:
                    first_audio_sent_t = time.monotonic() - t0
                await ws.send(
                    json.dumps(
                        {
                            "type": "input_audio_buffer.append",
                            "event_id": f"evt_{idx:06d}",
                            "audio": base64.b64encode(chunk).decode("ascii"),
                        }
                    )
                )
                last_audio_sent_t = time.monotonic() - t0
                next_tick += len(chunk) / 32000.0
                sleep_s = next_tick - time.monotonic()
                if sleep_s > 0:
                    await asyncio.sleep(sleep_s)

            if not completed_ev.is_set():
                stop_msg = {"type": "session.stop"}
                logger.log("ws_tx_json", event=stop_msg)
                await ws.send(json.dumps(stop_msg))

            await asyncio.wait_for(completed_ev.wait(), timeout=60.0)
            await recv_task

        ordered = sorted(final_segments.values(), key=lambda s: s.get("start", 0.0))
        speakers = sorted({s.get("speaker") or s.get("speaker_status") or "UNKNOWN" for s in ordered})
        full_lines = [
            f"[{s.get('speaker') or s.get('speaker_status') or 'UNKNOWN'} {s.get('start', 0):.2f}-{s.get('end', 0):.2f}s] {s.get('text', '')}"
            for s in ordered
        ]

        result = {
            "session_id": created.get("session_id"),
            "task_id": created.get("task_id"),
            "audio_duration_s": round(audio_duration_s, 3),
            "speakers": speakers,
            "segments_count": len(ordered),
            "segments": ordered,
            "transcript_lines": full_lines,
            "transcript_done": transcript_done_ev,
            "latencies": {
                "first_audio_to_first_partial_ms": round((first_partial_t - first_audio_sent_t) * 1000, 1)
                if first_partial_t is not None and first_audio_sent_t is not None
                else None,
                "first_audio_to_first_done_ms": round((first_done_t - first_audio_sent_t) * 1000, 1)
                if first_done_t is not None and first_audio_sent_t is not None
                else None,
                "stop_to_session_completed_ms": round((session_completed_t - last_audio_sent_t) * 1000, 1)
                if session_completed_t is not None and last_audio_sent_t is not None
                else None,
                "end_to_end_total_s": round(session_completed_t, 3) if session_completed_t is not None else None,
            },
            "errors": errors,
            "log_path": str(log_path),
            "transcript_path": str(transcript_out),
        }
        transcript_out.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
        logger.log("asr_summary", summary={k: v for k, v in result.items() if k != "segments"})
        return result


def main() -> int:
    wav_path = Path(sys.argv[1]) if len(sys.argv) > 1 else AUDIO_DIR / "meeting_60s.wav"
    res = asyncio.run(run_asr_probe(wav_path))
    print(json.dumps({k: v for k, v in res.items() if k != "segments"}, ensure_ascii=False, indent=2))
    return 1 if res.get("errors") else 0


if __name__ == "__main__":
    raise SystemExit(main())
