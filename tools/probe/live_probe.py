#!/usr/bin/env python3
"""Probe MOSS-Live-1.0 WebSocket realtime voice + tool call + interruption."""

from __future__ import annotations

import asyncio
import json
import statistics
import sys
import time
import wave
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import websockets

sys.path.insert(0, str(Path(__file__).resolve().parent))
from common import AUDIO_DIR, LOGS_DIR, WSS_BASE_URL, JsonlLogger, get_api_key

LIVE_MODEL = "moss-live-1.0"
CHUNK_MS = 40  # 40ms per uplink PCM chunk = 1280 bytes at 16kHz mono s16le
CHUNK_BYTES = int(16000 * 2 * CHUNK_MS / 1000)
MAX_SESSION_SEC = 80.0  # Hard safety cap well below 15 min limit

INSTRUCTIONS = (
    "你是一个可爱的桌面小机器人，说话温柔俏皮、每次回答尽量简短（2到4句话以内）。"
    "重要规则：每次回复用户之前，必须先调用一次 set_emotion 工具来设置你当前的情绪和强度，"
    "然后再继续用语音回答用户。"
)

SET_EMOTION_TOOL = {
    "type": "function",
    "name": "set_emotion",
    "description": "设置桌面小机器人当前屏幕展示的表情情绪与强度。每次回复前必须调用。",
    "parameters": {
        "type": "object",
        "properties": {
            "emotion": {
                "type": "string",
                "enum": [
                    "happy",
                    "sad",
                    "angry",
                    "surprised",
                    "thinking",
                    "sleepy",
                    "love",
                    "neutral",
                ],
                "description": "当前情绪类型",
            },
            "intensity": {
                "type": "number",
                "minimum": 0.0,
                "maximum": 1.0,
                "description": "情绪强度，0到1之间的小数",
            },
        },
        "required": ["emotion", "intensity"],
    },
    "execution_mode": "sync",
}


def load_wav_pcm16_16k(path: Path) -> bytes:
    """Read raw PCM bytes from a 16kHz mono 16-bit WAV file."""
    with wave.open(str(path), "rb") as w:
        fmt = (w.getframerate(), w.getnchannels(), w.getsampwidth(), w.getcomptype())
        if fmt != (16000, 1, 2, "NONE"):
            raise ValueError(f"{path} must be 16kHz mono s16le PCM, got {fmt}")
        return w.readframes(w.getnframes())


@dataclass
class AudioChunk:
    run_id: str
    turn_id: str
    chunk_id: str
    pcm: bytes
    duration_ms: float


@dataclass
class RunState:
    run_id: str
    turn_id: str
    audio_done: bool = False
    ended: bool = False
    stopped: bool = False
    chunks_received: int = 0
    bytes_received: int = 0
    chunks_played: int = 0
    first_text_t: float | None = None
    first_audio_t: float | None = None
    done_event: asyncio.Event = field(default_factory=asyncio.Event)


class LiveProbeClient:
    """Async full-duplex MOSS-Live client with simulated playback & interruption."""

    def __init__(self, key: str, logger: JsonlLogger) -> None:
        self.key = key
        self.logger = logger
        self.ws: Any = None
        self.t0 = time.monotonic()

        self.session_attached = asyncio.Event()
        self.session_updated = asyncio.Event()
        self.media_configured = asyncio.Event()
        self.closed_event = asyncio.Event()

        self.session_id: str | None = None
        self.output_sample_rate = 16000
        self.output_channels = 1

        self.pending_context: dict[str, Any] | None = None
        self.runs: dict[tuple[str, str], RunState] = {}
        self.handled_call_ids: set[str] = set()
        self.pending_call_outputs: dict[str, dict[str, Any]] = {}

        # Uplink audio feeder state
        self.uplink_queue: asyncio.Queue[bytes] = asyncio.Queue()
        self.uplink_enabled = False

        # Playback simulation queue (single active audio stream)
        self.play_queue: asyncio.Queue[AudioChunk | None] = asyncio.Queue()
        self.current_playing: AudioChunk | None = None
        self.current_played_ms: float = 0.0
        self.stopped_runs: set[tuple[str, str]] = set()
        self.active_play_started = asyncio.Event()

        # Recorded audio & metrics
        self.downlink_pcm = bytearray()
        self.downlink_chunk_sizes: list[int] = []
        self.tool_call_events: list[dict[str, Any]] = []
        self.turn_markers: list[dict[str, Any]] = []
        self.all_text_events: list[dict[str, Any]] = []
        self.interrupt_observed = asyncio.Event()

    def now_rel(self) -> float:
        return time.monotonic() - self.t0

    async def send_json(self, payload: dict[str, Any]) -> None:
        assert self.ws is not None
        self.logger.log("ws_tx_json", payload=payload)
        await self.ws.send(json.dumps(payload, ensure_ascii=False))

    def get_run(self, run_id: str, turn_id: str) -> RunState:
        k = (run_id, turn_id)
        if k not in self.runs:
            self.runs[k] = RunState(run_id=run_id, turn_id=turn_id)
        return self.runs[k]

    async def enqueue_audio_pcm(self, pcm: bytes, label: str) -> tuple[float, float]:
        """Slice PCM into CHUNK_BYTES pieces and queue for real-time uplink."""
        t_start = self.now_rel()
        for off in range(0, len(pcm), CHUNK_BYTES):
            chunk = pcm[off : off + CHUNK_BYTES]
            if len(chunk) < CHUNK_BYTES:
                chunk = chunk + b"\x00" * (CHUNK_BYTES - len(chunk))
            await self.uplink_queue.put(chunk)
        # Wait until queue drains so caller knows exact end-of-speech time
        await self.uplink_queue.join()
        t_end = self.now_rel()
        self.logger.log(
            "uplink_speech_finished",
            label=label,
            bytes=len(pcm),
            duration_s=round(len(pcm) / 32000.0, 3),
            t_start_s=round(t_start, 4),
            t_end_s=round(t_end, 4),
        )
        return t_start, t_end

    async def uplink_loop(self) -> None:
        """Continuously send queued PCM chunks or silence at real-time pace."""
        silence = b"\x00" * CHUNK_BYTES
        next_tick = time.monotonic()
        try:
            while not self.closed_event.is_set():
                if not self.uplink_enabled:
                    await asyncio.sleep(0.02)
                    next_tick = time.monotonic()
                    continue
                from_queue = False
                try:
                    frame = self.uplink_queue.get_nowait()
                    from_queue = True
                except asyncio.QueueEmpty:
                    frame = silence
                await self.ws.send(frame)
                if from_queue:
                    self.uplink_queue.task_done()
                next_tick += CHUNK_MS / 1000.0
                sleep_s = next_tick - time.monotonic()
                if sleep_s > 0:
                    await asyncio.sleep(sleep_s)
                else:
                    # Resync if lagging
                    next_tick = time.monotonic()
        except asyncio.CancelledError:
            return
        except Exception as exc:
            self.logger.log("uplink_error", error=repr(exc))

    async def playback_loop(self) -> None:
        """Simulate speaker playback at real-time speed and send playback ACKs."""
        try:
            while not self.closed_event.is_set():
                chunk = await self.play_queue.get()
                if chunk is None:
                    self.play_queue.task_done()
                    continue
                rk = (chunk.run_id, chunk.turn_id)
                if rk in self.stopped_runs:
                    self.play_queue.task_done()
                    continue

                self.current_playing = chunk
                self.current_played_ms = 0.0
                self.active_play_started.set()

                step_ms = 20.0
                while self.current_played_ms < chunk.duration_ms:
                    if rk in self.stopped_runs or self.closed_event.is_set():
                        break
                    dt = min(step_ms, chunk.duration_ms - self.current_played_ms)
                    await asyncio.sleep(dt / 1000.0)
                    self.current_played_ms += dt

                if rk not in self.stopped_runs and not self.closed_event.is_set():
                    await self.send_json(
                        {
                            "action": "playback.chunk.completed",
                            "run_id": chunk.run_id,
                            "turn_id": chunk.turn_id,
                            "chunk_id": chunk.chunk_id,
                        }
                    )
                    rs = self.get_run(chunk.run_id, chunk.turn_id)
                    rs.chunks_played += 1
                    if rs.audio_done and rs.chunks_played >= rs.chunks_received:
                        await self.send_json(
                            {
                                "action": "playback.completed",
                                "run_id": chunk.run_id,
                                "turn_id": chunk.turn_id,
                            }
                        )
                        rs.done_event.set()
                self.current_playing = None
                self.current_played_ms = 0.0
                self.play_queue.task_done()
        except asyncio.CancelledError:
            return
        except Exception as exc:
            self.logger.log("playback_error", error=repr(exc))

    async def handle_stop_playback(self, run_id: str, turn_id: str) -> None:
        """Stop playback for a run immediately and send playback.stopped."""
        rk = (run_id, turn_id)
        self.stopped_runs.add(rk)
        played_ms = 0
        if self.current_playing and (self.current_playing.run_id, self.current_playing.turn_id) == rk:
            played_ms = int(round(self.current_played_ms))
        # Drain queued chunks belonging to this run
        kept: list[AudioChunk] = []
        while not self.play_queue.empty():
            item = self.play_queue.get_nowait()
            self.play_queue.task_done()
            if item is not None and (item.run_id, item.turn_id) != rk:
                kept.append(item)
        for item in kept:
            await self.play_queue.put(item)

        await self.send_json(
            {
                "action": "playback.stopped",
                "run_id": run_id,
                "turn_id": turn_id,
                "played_audio_ms": played_ms,
            }
        )
        rs = self.get_run(run_id, turn_id)
        rs.stopped = True
        rs.done_event.set()

    async def recv_loop(self) -> None:
        """Receive text and binary frames from MOSS-Live."""
        try:
            async for pkt in self.ws:
                t_rel = self.now_rel()
                if isinstance(pkt, bytes):
                    nbytes = len(pkt)
                    self.downlink_pcm.extend(pkt)
                    self.downlink_chunk_sizes.append(nbytes)
                    ctx = self.pending_context
                    self.pending_context = None
                    run_id = ctx.get("run_id", "") if ctx else ""
                    turn_id = ctx.get("turn_id", "") if ctx else ""
                    chunk_id = ctx.get("chunk_id", "") if ctx else ""
                    dur_ms = (
                        float(ctx["duration_ms"])
                        if ctx and ctx.get("duration_ms") is not None
                        else (nbytes / (self.output_sample_rate * self.output_channels * 2)) * 1000.0
                    )
                    self.logger.log(
                        "ws_rx_binary",
                        bytes=nbytes,
                        run_id=run_id,
                        turn_id=turn_id,
                        chunk_id=chunk_id,
                        duration_ms=round(dur_ms, 2),
                    )
                    if run_id and turn_id:
                        rs = self.get_run(run_id, turn_id)
                        rs.chunks_received += 1
                        rs.bytes_received += nbytes
                        if rs.first_audio_t is None:
                            rs.first_audio_t = t_rel
                        await self.play_queue.put(
                            AudioChunk(
                                run_id=run_id,
                                turn_id=turn_id,
                                chunk_id=chunk_id,
                                pcm=pkt,
                                duration_ms=dur_ms,
                            )
                        )
                    continue

                msg = json.loads(pkt)
                action = msg.get("action", "")
                data = msg.get("data") or {}
                self.logger.log("ws_rx_json", action=action, message=msg)
                self.all_text_events.append({"t_rel_s": round(t_rel, 4), "action": action, "data": data})

                if action == "session_attached":
                    self.session_id = data.get("session_id")
                    self.session_attached.set()
                elif action == "session.updated":
                    self.session_updated.set()
                elif action == "media.configured":
                    out_cfg = data.get("output_audio") or {}
                    if out_cfg.get("sample_rate"):
                        self.output_sample_rate = int(out_cfg["sample_rate"])
                    if out_cfg.get("channels"):
                        self.output_channels = int(out_cfg["channels"])
                    self.media_configured.set()
                elif action == "response.audio.context":
                    self.pending_context = data
                elif action == "output.transcript.updated":
                    rid, tid = data.get("run_id"), data.get("turn_id")
                    if rid and tid:
                        rs = self.get_run(rid, tid)
                        if rs.first_text_t is None:
                            rs.first_text_t = t_rel
                elif action == "response.audio.done":
                    rid, tid = data.get("run_id"), data.get("turn_id")
                    if rid and tid:
                        rs = self.get_run(rid, tid)
                        rs.audio_done = True
                        if rs.chunks_received == 0 or rs.chunks_played >= rs.chunks_received:
                            if not rs.stopped:
                                await self.send_json(
                                    {"action": "playback.completed", "run_id": rid, "turn_id": tid}
                                )
                                rs.done_event.set()
                elif action == "response.audio.stop":
                    rid, tid = data.get("run_id"), data.get("turn_id")
                    self.interrupt_observed.set()
                    if rid and tid:
                        await self.handle_stop_playback(rid, tid)
                elif action == "response.interrupted":
                    self.interrupt_observed.set()
                    rid, tid = data.get("run_id"), data.get("turn_id")
                    if rid and tid:
                        rs = self.get_run(rid, tid)
                        rs.stopped = True
                        rs.done_event.set()
                elif action == "response.ended":
                    rid, tid = data.get("run_id"), data.get("turn_id")
                    if rid and tid:
                        rs = self.get_run(rid, tid)
                        rs.ended = True
                        if rs.chunks_received == 0:
                            rs.done_event.set()
                elif action == "response.function_call_arguments.done":
                    call_id = data.get("call_id")
                    if call_id and call_id not in self.handled_call_ids:
                        self.handled_call_ids.add(call_id)
                        args_raw = data.get("arguments", "{}")
                        try:
                            args = json.loads(args_raw)
                        except Exception:
                            args = {"raw": args_raw}
                        self.tool_call_events.append(
                            {
                                "t_rel_s": round(t_rel, 4),
                                "call_id": call_id,
                                "name": data.get("name"),
                                "arguments": args,
                                "response_id": data.get("response_id"),
                            }
                        )
                        result_obj = {
                            "status": "applied",
                            "emotion": args.get("emotion", "neutral"),
                            "intensity": args.get("intensity", 0.5),
                        }
                        self.pending_call_outputs[call_id] = result_obj
                        await self.send_json(
                            {
                                "action": "conversation.item.create",
                                "item": {
                                    "type": "function_call_output",
                                    "call_id": call_id,
                                    "output": json.dumps(result_obj, ensure_ascii=False),
                                },
                            }
                        )
                elif action == "conversation.item.created":
                    item = data.get("item") or {}
                    call_id = item.get("call_id")
                    if call_id and call_id in self.pending_call_outputs:
                        self.pending_call_outputs.pop(call_id, None)
                        await self.send_json(
                            {
                                "action": "response.create",
                                "response": {"call_ids": [call_id]},
                            }
                        )
                elif action == "error":
                    self.logger.log("live_protocol_error", data=data)
        except websockets.exceptions.ConnectionClosed as cc:
            self.logger.log("ws_closed", code=cc.code, reason=cc.reason)
        except Exception as exc:
            self.logger.log("recv_error", error=repr(exc))
        finally:
            self.closed_event.set()


async def run_probe() -> dict[str, Any]:
    key = get_api_key()
    q_pcm = load_wav_pcm16_16k(AUDIO_DIR / "question.wav")
    i_pcm = load_wav_pcm16_16k(AUDIO_DIR / "interrupt.wav")

    log_path = LOGS_DIR / "live_probe.jsonl"
    out_wav = AUDIO_DIR / "live_downlink.wav"
    url = f"{WSS_BASE_URL}/v1/realtime?model={LIVE_MODEL}"

    with JsonlLogger(log_path, secrets=[key]) as logger:
        client = LiveProbeClient(key=key, logger=logger)
        headers = {"Authorization": f"Bearer {key}"}
        logger.log("ws_connecting", url=url, headers={"Authorization": "Bearer <REDACTED>"})

        async with websockets.connect(url, additional_headers=headers, open_timeout=20) as ws:
            client.ws = ws
            recv_task = asyncio.create_task(client.recv_loop())
            uplink_task = asyncio.create_task(client.uplink_loop())
            play_task = asyncio.create_task(client.playback_loop())

            try:
                await asyncio.wait_for(
                    _execute_scenario(client, q_pcm, i_pcm, logger),
                    timeout=MAX_SESSION_SEC,
                )
            finally:
                client.uplink_enabled = False
                await ws.close(code=1000, reason="probe done")
                for t in (uplink_task, play_task, recv_task):
                    t.cancel()
                    try:
                        await t
                    except asyncio.CancelledError:
                        pass

        # Save downlink WAV
        with wave.open(str(out_wav), "wb") as w:
            w.setnchannels(client.output_channels)
            w.setsampwidth(2)
            w.setframerate(client.output_sample_rate)
            w.writeframes(bytes(client.downlink_pcm))

        summary = build_summary(client, log_path, out_wav)
        logger.log("probe_summary", summary=summary)
        return summary


async def _execute_scenario(
    client: LiveProbeClient,
    q_pcm: bytes,
    i_pcm: bytes,
    logger: JsonlLogger,
) -> None:
    # 1. attach_session
    await client.send_json({"action": "attach_session", "session_id": None})
    await asyncio.wait_for(client.session_attached.wait(), timeout=15)

    # 2. session.update with persona, instructions, set_emotion tool
    await client.send_json(
        {
            "action": "session.update",
            "session": {
                "persona": {
                    "name": "小圆",
                    "prompt": "你是一个可爱的桌面小机器人，性格软萌活泼，回答简短有趣。",
                },
                "instructions": INSTRUCTIONS,
                "tools": [SET_EMOTION_TOOL],
            },
        }
    )
    await asyncio.wait_for(client.session_updated.wait(), timeout=15)

    # 3. media.configure for 16kHz pcm16 downlink & uplink, client playback
    await client.send_json(
        {
            "action": "media.configure",
            "output_audio": {"format": "pcm16", "sample_rate": 16000},
            "input_audio": {"format": "pcm16"},
            "playback": "client",
        }
    )
    await asyncio.wait_for(client.media_configured.wait(), timeout=15)

    # 4. mic_state enabled and start continuous real-time uplink
    await client.send_json({"action": "mic_state", "enabled": True})
    client.uplink_enabled = True
    await asyncio.sleep(0.5)

    # --- Turn 1: send question.wav + trailing silence, wait for complete response ---
    t1_start, t1_end = await client.enqueue_audio_pcm(q_pcm, label="turn1_question")
    client.turn_markers.append({"turn": 1, "speech_start_s": t1_start, "speech_end_s": t1_end})
    runs_before_t1 = set(client.runs.keys())
    await wait_for_new_run_done(client, runs_before_t1, timeout_s=25.0)
    await asyncio.sleep(1.0)

    # --- Turn 2: send question.wav again, then interrupt mid-speech with interrupt.wav ---
    client.active_play_started.clear()
    runs_before_t2 = set(client.runs.keys())
    t2_start, t2_end = await client.enqueue_audio_pcm(q_pcm, label="turn2_trigger_before_interrupt")
    client.turn_markers.append({"turn": 2, "speech_start_s": t2_start, "speech_end_s": t2_end})

    # Wait until model actually starts playing audio for Turn 2
    await asyncio.wait_for(client.active_play_started.wait(), timeout=20.0)
    await asyncio.sleep(1.6)  # Let model speak ~1.6s before barging in

    # Barge-in!
    t3_start, t3_end = await client.enqueue_audio_pcm(i_pcm, label="turn2_interrupt")
    client.turn_markers.append({"turn": 3, "speech_start_s": t3_start, "speech_end_s": t3_end})
    runs_after_t2 = set(client.runs.keys()) - runs_before_t2
    # Wait for interruption or completion of the barge-in answer
    try:
        await asyncio.wait_for(client.interrupt_observed.wait(), timeout=10.0)
    except asyncio.TimeoutError:
        logger.log("interrupt_timeout_note", note="No response.audio.stop/interrupted within 10s")

    # Wait for any post-interrupt response run to finish
    await asyncio.sleep(0.5)
    await wait_for_all_active_runs(client, exclude=runs_before_t2 | runs_after_t2, timeout_s=25.0)
    await asyncio.sleep(0.5)


async def wait_for_new_run_done(client: LiveProbeClient, seen: set[tuple[str, str]], timeout_s: float) -> None:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        new_keys = [k for k in client.runs if k not in seen]
        if new_keys:
            # Wait until all newly started audio runs complete (a turn may have tool call + audio run)
            for k in list(new_keys):
                rem = max(0.5, deadline - time.monotonic())
                await asyncio.wait_for(client.runs[k].done_event.wait(), timeout=rem)
            # Small grace window for follow-up run after tool output
            await asyncio.sleep(1.0)
            newer = [k for k in client.runs if k not in seen and not client.runs[k].done_event.is_set()]
            if not newer:
                return
        await asyncio.sleep(0.1)
    raise TimeoutError("Timed out waiting for Live response run")


async def wait_for_all_active_runs(
    client: LiveProbeClient,
    exclude: set[tuple[str, str]],
    timeout_s: float,
) -> None:
    deadline = time.monotonic() + timeout_s
    # First wait briefly for a post-interrupt run to appear
    while time.monotonic() < deadline:
        new_keys = [k for k in client.runs if k not in exclude]
        if new_keys:
            for k in list(new_keys):
                rem = max(0.5, deadline - time.monotonic())
                await asyncio.wait_for(client.runs[k].done_event.wait(), timeout=rem)
            await asyncio.sleep(0.8)
            if not [k for k in client.runs if k not in exclude and not client.runs[k].done_event.is_set()]:
                return
        await asyncio.sleep(0.1)


def build_summary(client: LiveProbeClient, log_path: Path, out_wav: Path) -> dict[str, Any]:
    sizes = client.downlink_chunk_sizes
    size_stats = {}
    if sizes:
        size_stats = {
            "count": len(sizes),
            "min_bytes": min(sizes),
            "max_bytes": max(sizes),
            "mean_bytes": round(statistics.mean(sizes), 1),
            "median_bytes": statistics.median(sizes),
            "total_bytes": sum(sizes),
            "duration_s": round(sum(sizes) / (client.output_sample_rate * client.output_channels * 2), 3),
        }

    # Compute latencies relative to Turn 1 speech_end_s
    t1_latencies: dict[str, float | None] = {
        "speech_end_to_first_text_ms": None,
        "speech_end_to_first_audio_ms": None,
        "speech_end_to_tool_call_ms": None,
    }
    if client.turn_markers:
        t1_end = client.turn_markers[0]["speech_end_s"]
        text_after = [e["t_rel_s"] for e in client.all_text_events if e["action"] == "output.transcript.updated" and e["t_rel_s"] >= t1_end]
        audio_after = [r.first_audio_t for r in client.runs.values() if r.first_audio_t is not None and r.first_audio_t >= t1_end]
        tool_after = [tc["t_rel_s"] for tc in client.tool_call_events if tc["t_rel_s"] >= t1_end]
        if text_after:
            t1_latencies["speech_end_to_first_text_ms"] = round((min(text_after) - t1_end) * 1000, 1)
        if audio_after:
            t1_latencies["speech_end_to_first_audio_ms"] = round((min(audio_after) - t1_end) * 1000, 1)
        if tool_after:
            t1_latencies["speech_end_to_tool_call_ms"] = round((min(tool_after) - t1_end) * 1000, 1)

    return {
        "session_id": client.session_id,
        "total_duration_s": round(client.now_rel(), 2),
        "output_sample_rate": client.output_sample_rate,
        "output_channels": client.output_channels,
        "downlink_chunk_stats": size_stats,
        "turn1_latencies": t1_latencies,
        "tool_calls": client.tool_call_events,
        "interrupt_observed": client.interrupt_observed.is_set(),
        "runs_count": len(client.runs),
        "log_path": str(log_path),
        "downlink_wav": str(out_wav),
    }


def main() -> int:
    summary = asyncio.run(run_probe())
    print(json.dumps(summary, ensure_ascii=False, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
