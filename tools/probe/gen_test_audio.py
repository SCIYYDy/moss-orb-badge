#!/usr/bin/env python3
"""Generate 16kHz mono s16le WAV test audio via moss-tts-1.5-flash."""

from __future__ import annotations

import json
import subprocess
import sys
import time
import wave
from pathlib import Path
from typing import Any

import requests

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import API_BASE_URL, AUDIO_DIR, LOGS_DIR, JsonlLogger, get_api_key

TTS_MODEL = "moss-tts-1.5-flash"
# Preferred distinct voices (female / male) documented in MOSS API reference
DEFAULT_VOICE_A = "6c3152b1-1d4f-4e49-ade3-09f447712fec"  # 暖暖（女声）
DEFAULT_VOICE_B = "6cc93520-3207-4f7a-bca9-2d560b9c306b"  # 沐沐（男声）

MEETING_TURNS: list[tuple[str, str, str]] = [
    (
        "A",
        "大家好，今天同步一下 Orb Badge 桌面小圆屏项目第一阶段的进展。",
        DEFAULT_VOICE_A,
    ),
    (
        "B",
        "Waveshare ESP32-S3 圆屏板预计周五到货，到货后我第一时间焊接调试麦克风和功放。",
        DEFAULT_VOICE_B,
    ),
    (
        "A",
        "设备端存储有限，需要定一下本地缓存策略，同时确定接口验证的格式标准。",
        DEFAULT_VOICE_A,
    ),
    (
        "B",
        "音频固定用十六千赫兹单声道十六位小端 PCM；本地只保留最近五场纪要 Markdown，通过热点网页扫码下载。",
        DEFAULT_VOICE_B,
    ),
    (
        "A",
        "那就正式定下来按最近五场滚动保留。下周三前我确认表情和圆屏 UI，你下周一前提交接口实测文档。",
        DEFAULT_VOICE_A,
    ),
    (
        "B",
        "没问题，下周一中午前提交仓库，咱们下周三再碰一次联调细节。",
        DEFAULT_VOICE_B,
    ),
    (
        "A",
        "另外记得把 TLS 根证书和断线重连策略也写进文档，方便后面写固件代码时直接参考。",
        DEFAULT_VOICE_A,
    ),
    (
        "B",
        "好的，今天下午就把证书链核对清楚，没别的问题就先散会吧。",
        DEFAULT_VOICE_B,
    ),
]


def query_voices(session: requests.Session, key: str, logger: JsonlLogger) -> list[dict[str, Any]]:
    """Query public voices from GET /v1/audio/voices."""
    r = session.get(
        f"{API_BASE_URL}/v1/audio/voices",
        params={"scope": "public", "limit": 20},
        headers={"Authorization": f"Bearer {key}"},
        timeout=20,
    )
    r.raise_for_status()
    data = r.json()
    voices = data.get("data", [])
    logger.log(
        "voices_list",
        status_code=r.status_code,
        count=len(voices),
        sample=[{"id": v.get("id"), "name": v.get("name")} for v in voices[:6]],
    )
    return voices


def warmup_voices(session: requests.Session, key: str, voice_ids: list[str], logger: JsonlLogger) -> None:
    """Warm up voice IDs via POST /v1/audio/voices/warmup."""
    r = session.post(
        f"{API_BASE_URL}/v1/audio/voices/warmup",
        headers={"Authorization": f"Bearer {key}", "Content-Type": "application/json"},
        json={"voice_ids": voice_ids, "force_refresh": False},
        timeout=30,
    )
    r.raise_for_status()
    data = r.json()
    logger.log("voices_warmup", status_code=r.status_code, response=data)
    items = data.get("data", {}).get("items", [])
    not_ready = [it for it in items if it.get("state") != "ready"]
    if not_ready:
        raise RuntimeError(f"Voices failed warmup: {not_ready}")


def synthesize_pcm_to_16k_wav(
    session: requests.Session,
    key: str,
    text: str,
    voice_id: str,
    out_wav: Path,
    logger: JsonlLogger,
    tag: str,
) -> float:
    """Synthesize speech as streaming PCM and resample to 16kHz mono s16le WAV."""
    raw_pcm = out_wav.with_suffix(".raw.pcm")
    t_start = time.monotonic()
    t_first_byte = None
    total_bytes = 0

    with session.post(
        f"{API_BASE_URL}/v1/audio/speech",
        headers={"Authorization": f"Bearer {key}", "Content-Type": "application/json"},
        json={
            "model": TTS_MODEL,
            "input": text,
            "voice_id": voice_id,
            "language": "Chinese",
            "user_voice_warm_up": True,
            "stream": True,
            "response_format": "pcm",
            "stream_format": "audio",
        },
        stream=True,
        timeout=(10, 120),
    ) as resp:
        resp.raise_for_status()
        sr = int(resp.headers.get("X-Sample-Rate", "48000"))
        ch = int(resp.headers.get("X-Channels", "1"))
        bits = int(resp.headers.get("X-Bit-Depth", "16"))
        trace_id = resp.headers.get("X-Trace-ID", "")
        with raw_pcm.open("wb") as f:
            for chunk in resp.iter_content(chunk_size=4096):
                if not chunk:
                    continue
                if t_first_byte is None:
                    t_first_byte = time.monotonic()
                total_bytes += len(chunk)
                f.write(chunk)

    t_done = time.monotonic()
    cmd = [
        "ffmpeg",
        "-y",
        "-loglevel",
        "error",
        "-f",
        f"s{bits}le",
        "-ar",
        str(sr),
        "-ac",
        str(ch),
        "-i",
        str(raw_pcm),
        "-ar",
        "16000",
        "-ac",
        "1",
        "-c:a",
        "pcm_s16le",
        str(out_wav),
    ]
    subprocess.run(cmd, check=True)
    raw_pcm.unlink(missing_ok=True)

    with wave.open(str(out_wav), "rb") as w:
        dur = w.getnframes() / float(w.getframerate())

    logger.log(
        "tts_synth",
        tag=tag,
        voice_id=voice_id,
        trace_id=trace_id,
        src_sample_rate=sr,
        src_channels=ch,
        src_bit_depth=bits,
        raw_bytes=total_bytes,
        ttfb_ms=round(((t_first_byte or t_done) - t_start) * 1000, 1),
        total_ms=round((t_done - t_start) * 1000, 1),
        out_wav=str(out_wav.name),
        duration_s=round(dur, 3),
    )
    return dur


def concat_wavs_with_silence(
    wav_paths: list[Path],
    out_wav: Path,
    gap_ms: int = 500,
) -> float:
    """Concatenate 16kHz mono s16le WAV files with silence gaps between segments."""
    silence_bytes = b"\x00" * int(16000 * 2 * (gap_ms / 1000.0))
    with wave.open(str(out_wav), "wb") as out:
        out.setnchannels(1)
        out.setsampwidth(2)
        out.setframerate(16000)
        for idx, p in enumerate(wav_paths):
            with wave.open(str(p), "rb") as inp:
                if (inp.getframerate(), inp.getnchannels(), inp.getsampwidth()) != (16000, 1, 2):
                    raise ValueError(f"Unexpected WAV format in {p}")
                out.writeframes(inp.readframes(inp.getnframes()))
            if idx < len(wav_paths) - 1:
                out.writeframes(silence_bytes)
    with wave.open(str(out_wav), "rb") as w:
        return w.getnframes() / float(w.getframerate())


def main() -> int:
    key = get_api_key()
    AUDIO_DIR.mkdir(parents=True, exist_ok=True)
    log_path = LOGS_DIR / "tts_gen.jsonl"
    session = requests.Session()

    with JsonlLogger(log_path, secrets=[key]) as logger:
        voices = query_voices(session, key, logger)
        voice_a = DEFAULT_VOICE_A
        voice_b = DEFAULT_VOICE_B
        # Ensure we use warmed-up voices; fallback to queried voices only if needed
        try:
            warmup_voices(session, key, [voice_a, voice_b], logger)
        except Exception:
            if len(voices) >= 2:
                voice_a, voice_b = voices[0]["id"], voices[1]["id"]
                warmup_voices(session, key, [voice_a, voice_b], logger)
            else:
                raise

        q_wav = AUDIO_DIR / "question.wav"
        q_dur = synthesize_pcm_to_16k_wav(
            session,
            key,
            "今天有点累，给我讲个简短的小笑话吧。",
            voice_a,
            q_wav,
            logger,
            tag="question",
        )

        i_wav = AUDIO_DIR / "interrupt.wav"
        i_dur = synthesize_pcm_to_16k_wav(
            session,
            key,
            "等一下先别讲了，换个话题，用一句话夸夸我吧。",
            voice_a,
            i_wav,
            logger,
            tag="interrupt",
        )

        turn_wavs: list[Path] = []
        turn_meta: list[dict[str, Any]] = []
        for idx, (spk, text, vid) in enumerate(MEETING_TURNS, start=1):
            t_wav = AUDIO_DIR / f"meeting_turn_{idx:02d}_{spk}.wav"
            vid_actual = voice_a if spk == "A" else voice_b
            dur = synthesize_pcm_to_16k_wav(
                session,
                key,
                text,
                vid_actual,
                t_wav,
                logger,
                tag=f"meeting_turn_{idx:02d}_{spk}",
            )
            turn_wavs.append(t_wav)
            turn_meta.append({"turn": idx, "speaker_hint": spk, "voice_id": vid_actual, "duration_s": round(dur, 3), "text": text})

        m_wav = AUDIO_DIR / "meeting_60s.wav"
        m_dur = concat_wavs_with_silence(turn_wavs, m_wav, gap_ms=600)
        # Pad trailing 1.0s silence if needed for clean ASR endpointing
        if m_dur < 55.0:
            pad_needed_ms = int((58.0 - m_dur) * 1000)
            # Distribute pause or repeat wrap-up? Let's check actual duration first!
            logger.log("meeting_duration_note", duration_s=round(m_dur, 3), pad_needed_ms=pad_needed_ms)

        manifest = {
            "question_wav": str(q_wav),
            "question_duration_s": round(q_dur, 3),
            "interrupt_wav": str(i_wav),
            "interrupt_duration_s": round(i_dur, 3),
            "meeting_wav": str(m_wav),
            "meeting_duration_s": round(m_dur, 3),
            "turns": turn_meta,
        }
        (AUDIO_DIR / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")
        print(json.dumps({
            "question_wav": str(q_wav),
            "question_duration_s": round(q_dur, 3),
            "interrupt_wav": str(i_wav),
            "interrupt_duration_s": round(i_dur, 3),
            "meeting_wav": str(m_wav),
            "meeting_duration_s": round(m_dur, 3),
            "log": str(log_path),
        }, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
