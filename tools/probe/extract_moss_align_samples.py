#!/usr/bin/env python3
"""Extract anonymized MOSS subtitle-alignment telemetry fixtures (JSONL).

Supports two source formats:
  1. `sim-log`: `[moss-live]` stdout logs from `orb_sim --live` or ESP32-S3 serial
     console (lines containing `align run=... played=... recv=... spoken=s/N ...`
     and `transcript role=bot ... final=1 text="..."`).
  2. `probe-jsonl`: raw WebSocket capture logs produced by `tools/probe/live_probe.py`
     (e.g. `docs/probe-logs/live_probe.jsonl`).

Output format (UTF-8 JSONL, anonymized — full run UUIDs truncated to 8 hex chars,
no session IDs / Bearer tokens / API keys):
  Line 1: {"type":"meta","schema":1,"run_id":"run-xxxxxxxx","source_mode":...,
           "source_log":...,"total_audio_ms":...,"total_chars":...,"full_text":...}
  Line 2+: {"type":"sample","t_ms":...,"played_ms":...,"recv_ms":...,
            "arrived_chars":...,"audio_done":0|1}
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Any

ALIGN_LINE_RE = re.compile(
    r"\[moss-live\]\s+t=\+(\d+)ms\s+align\s+run=([^\s]+)\s+"
    r"played=(\d+)ms\s+recv=(\d+)ms\s+spoken=(\d+)/(\d+)\s+"
    r"rate=([0-9.]+)\s+done=([01])"
)
BOT_TRANSCRIPT_RE = re.compile(
    r'\[moss-live\]\s+t=\+(\d+)ms\s+transcript\s+role=bot\s+'
    r'(?:run=([^\s]*)\s+)?turn=[^\s]*\s+final=([01])\s+text="(.*)"\s*$'
)
UUID_RUN_RE = re.compile(r"\brun-([0-9a-fA-F]{8})-[0-9a-fA-F-]{8,}\b")
SECRET_PATTERNS = (
    re.compile(r"Bearer\s+[A-Za-z0-9._-]{12,}", re.IGNORECASE),
    re.compile(r"\bsk-[A-Za-z0-9_-]{12,}\b"),
    re.compile(r"\bmosi_[A-Za-z0-9_-]{12,}\b"),
)


def anonymize_run_id(run_id: str) -> str:
    """Truncate full run UUIDs to `run-<8hex>` so committed fixtures carry no raw UUIDs."""
    m = UUID_RUN_RE.match(run_id.strip())
    if m:
        return f"run-{m.group(1).lower()}"
    cleaned = run_id.strip()[:12]
    return cleaned or "run-anon"


def is_emoji_cp(cp: int) -> bool:
    """Match ui/apps/moss/orb_moss_subtitle.c emoji stripping rules."""
    if cp in (0x200D, 0xFE0E, 0xFE0F, 0x20E3):
        return True
    if 0x1F3FB <= cp <= 0x1F3FF:
        return True
    if 0x1F000 <= cp <= 0x1FAFF:
        return True
    if 0x2600 <= cp <= 0x27BF:
        return True
    if 0x2300 <= cp <= 0x23FF:
        return True
    if 0x2B00 <= cp <= 0x2BFF:
        return True
    if cp in (0x00A9, 0x00AE, 0x203C, 0x2049, 0x2122, 0x2139, 0x3030, 0x303D, 0x3297, 0x3299):
        return True
    return False


def sanitize_subtitle(text: str) -> str:
    """Match orb_moss_sanitize_subtitle(): strip emoji, normalize newlines, collapse spaces."""
    out: list[str] = []
    prev_space = True
    for ch in text:
        cp = ord(ch)
        if is_emoji_cp(cp):
            continue
        if ch in ("\r", "\n", "\t", " "):
            if not prev_space:
                out.append(" ")
                prev_space = True
            continue
        out.append(ch)
        prev_space = False
    while out and out[-1] == " ":
        out.pop()
    return "".join(out)


def extract_from_sim_log(
    log_path: Path, run_prefix: str | None, source_label: str | None
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    samples_by_run: dict[str, list[dict[str, Any]]] = {}
    final_text_by_run: dict[str, str] = {}
    last_bot_text = ""

    with log_path.open("r", encoding="utf-8", errors="replace") as fp:
        for raw_line in fp:
            line = raw_line.rstrip("\r\n")
            m_tr = BOT_TRANSCRIPT_RE.search(line)
            if m_tr:
                rid = anonymize_run_id(m_tr.group(2) or "")
                is_final = m_tr.group(3) == "1"
                txt = sanitize_subtitle(m_tr.group(4))
                if txt:
                    last_bot_text = txt
                    if rid != "run-anon":
                        if is_final or rid not in final_text_by_run:
                            final_text_by_run[rid] = txt
                continue

            m_al = ALIGN_LINE_RE.search(line)
            if m_al:
                t_ms = int(m_al.group(1))
                rid = anonymize_run_id(m_al.group(2))
                played_ms = int(m_al.group(3))
                recv_ms = int(m_al.group(4))
                arrived_chars = int(m_al.group(6))
                audio_done = int(m_al.group(8))
                samples_by_run.setdefault(rid, []).append(
                    {
                        "type": "sample",
                        "t_ms": t_ms,
                        "played_ms": played_ms,
                        "recv_ms": recv_ms,
                        "arrived_chars": arrived_chars,
                        "audio_done": audio_done,
                    }
                )

    if not samples_by_run:
        raise ValueError(f"No `[moss-live] ... align` telemetry lines found in {log_path}")

    chosen_rid: str | None = None
    if run_prefix:
        want = anonymize_run_id(run_prefix)
        for rid in samples_by_run:
            if rid == want or rid.startswith(run_prefix):
                chosen_rid = rid
                break
        if chosen_rid is None:
            raise ValueError(
                f"run '{run_prefix}' not found in {log_path} (available: {sorted(samples_by_run)})"
            )
    else:
        chosen_rid = max(samples_by_run.keys(), key=lambda r: len(samples_by_run[r]))

    samples = samples_by_run[chosen_rid]
    full_text = final_text_by_run.get(chosen_rid, last_bot_text)
    if not full_text:
        raise ValueError(f"Could not locate final bot transcript for {chosen_rid} in {log_path}")

    total_audio_ms = max(s["recv_ms"] for s in samples)
    meta = {
        "type": "meta",
        "schema": 1,
        "run_id": chosen_rid,
        "source_mode": "sim-log",
        "source_log": source_label or log_path.name,
        "extractor": "tools/probe/extract_moss_align_samples.py",
        "gt_note": "Derived linear-weight reference (P/T)*W_full (not manual phoneme timestamps).",
        "total_audio_ms": total_audio_ms,
        "total_chars": len(full_text),
        "full_text": full_text,
    }
    return meta, samples


def extract_from_probe_jsonl(
    jsonl_path: Path, run_id_query: str, step_ms: int, source_label: str | None
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    events: list[dict[str, Any]] = []
    matched_full_rid: str | None = None

    with jsonl_path.open("r", encoding="utf-8") as fp:
        for raw in fp:
            raw = raw.strip()
            if not raw:
                continue
            row = json.loads(raw)
            lt = row.get("log_type", "")
            t_ms = int(round(float(row.get("t_rel_s", 0.0)) * 1000.0))
            if lt == "ws_rx_binary":
                rid = str(row.get("run_id") or "")
                if rid == run_id_query or rid.startswith(run_id_query):
                    matched_full_rid = rid
                    n_bytes = int(row.get("bytes", 0))
                    events.append({"t_ms": t_ms, "kind": "audio_bytes", "bytes": n_bytes})
            elif lt == "ws_rx_json":
                msg = row.get("message") or {}
                action = row.get("action") or msg.get("action") or ""
                data = msg.get("data") or {}
                rid = str(data.get("run_id") or "")
                if rid == run_id_query or rid.startswith(run_id_query):
                    matched_full_rid = rid
                    if action == "response.audio.started":
                        events.append({"t_ms": t_ms, "kind": "audio_started"})
                    elif action == "response.audio.done":
                        events.append({"t_ms": t_ms, "kind": "audio_done"})
                    elif action in ("output.transcript.updated", "output.transcript.done"):
                        txt = sanitize_subtitle(str(data.get("text") or ""))
                        events.append(
                            {
                                "t_ms": t_ms,
                                "kind": "text",
                                "text": txt,
                                "is_final": action == "output.transcript.done",
                            }
                        )

    if not events or matched_full_rid is None:
        raise ValueError(f"run '{run_id_query}' not found in {jsonl_path}")

    events.sort(key=lambda e: e["t_ms"])
    t_start = events[0]["t_ms"]
    full_text = ""
    for ev in events:
        if ev["kind"] == "text" and ev["text"]:
            if ev["is_final"] or len(ev["text"]) >= len(full_text):
                full_text = ev["text"]
    if not full_text:
        raise ValueError(f"No bot transcript text found for '{run_id_query}' in {jsonl_path}")

    total_bytes = sum(ev["bytes"] for ev in events if ev["kind"] == "audio_bytes")
    total_audio_ms = (total_bytes // 2) * 1000 // 16000
    t_end = max(events[-1]["t_ms"], t_start + total_audio_ms)

    samples: list[dict[str, Any]] = []
    ev_idx = 0
    cum_bytes = 0
    arrived_chars = 0
    audio_done = 0
    first_audio_ms: int | None = None

    sim_t = t_start + step_ms
    while True:
        while ev_idx < len(events) and events[ev_idx]["t_ms"] <= sim_t:
            ev = events[ev_idx]
            ev_idx += 1
            if ev["kind"] == "audio_bytes":
                if first_audio_ms is None:
                    first_audio_ms = ev["t_ms"]
                cum_bytes += ev["bytes"]
            elif ev["kind"] == "audio_done":
                audio_done = 1
            elif ev["kind"] == "text":
                arrived_chars = len(ev["text"])

        recv_ms = (cum_bytes // 2) * 1000 // 16000
        if first_audio_ms is not None and sim_t >= first_audio_ms:
            played_ms = min(recv_ms, sim_t - first_audio_ms)
        else:
            played_ms = 0

        samples.append(
            {
                "type": "sample",
                "t_ms": sim_t,
                "played_ms": played_ms,
                "recv_ms": recv_ms,
                "arrived_chars": arrived_chars,
                "audio_done": audio_done,
            }
        )

        if sim_t >= t_end and played_ms >= total_audio_ms and arrived_chars >= len(full_text):
            break
        sim_t += step_ms
        if len(samples) > 1000:
            raise RuntimeError("Exceeded max sample count while extracting probe-jsonl")

    meta = {
        "type": "meta",
        "schema": 1,
        "run_id": anonymize_run_id(matched_full_rid),
        "source_mode": "probe-jsonl",
        "source_log": source_label or str(jsonl_path),
        "extractor": "tools/probe/extract_moss_align_samples.py",
        "gt_note": "Derived linear-weight reference (P/T)*W_full (not manual phoneme timestamps).",
        "total_audio_ms": total_audio_ms,
        "total_chars": len(full_text),
        "full_text": full_text,
    }
    return meta, samples


def verify_fixture(path: Path) -> None:
    text = path.read_text(encoding="utf-8")
    for pat in SECRET_PATTERNS:
        if pat.search(text):
            raise ValueError(f"{path}: potential secret matched {pat.pattern}")
    if UUID_RUN_RE.search(text):
        raise ValueError(f"{path}: un-anonymized full run UUID found")

    lines = [l for l in text.splitlines() if l.strip()]
    if len(lines) < 2:
        raise ValueError(f"{path}: expected meta + at least 1 sample")
    meta = json.loads(lines[0])
    if meta.get("type") != "meta" or meta.get("schema") != 1:
        raise ValueError(f"{path}: invalid meta header")
    full_text = str(meta.get("full_text") or "")
    total_chars = int(meta.get("total_chars", -1))
    if len(full_text) != total_chars or total_chars <= 0:
        raise ValueError(f"{path}: total_chars={total_chars} != len(full_text)={len(full_text)}")

    prev_t = -1
    prev_p = -1
    prev_r = -1
    for i, raw in enumerate(lines[1:], start=2):
        row = json.loads(raw)
        if row.get("type") != "sample":
            raise ValueError(f"{path}:{i}: expected type='sample'")
        t_ms = int(row["t_ms"])
        p_ms = int(row["played_ms"])
        r_ms = int(row["recv_ms"])
        ac = int(row["arrived_chars"])
        if t_ms < prev_t or p_ms < prev_p or r_ms < prev_r:
            raise ValueError(f"{path}:{i}: non-monotonic telemetry")
        if ac < 0 or ac > total_chars:
            raise ValueError(f"{path}:{i}: arrived_chars={ac} out of [0, {total_chars}]")
        prev_t, prev_p, prev_r = t_ms, p_ms, r_ms

    print(
        f"OK {path}: run={meta['run_id']} chars={total_chars} "
        f"audio_ms={meta['total_audio_ms']} samples={len(lines) - 1}"
    )


def main() -> int:
    ap = argparse.ArgumentParser(description="Extract/verify anonymized MOSS align fixtures")
    ap.add_argument("--mode", choices=["sim-log", "probe-jsonl"], help="Input log format")
    ap.add_argument("--input", type=Path, help="Input log file path")
    ap.add_argument("--run-id", default=None, help="Run ID or prefix to extract")
    ap.add_argument("--step-ms", type=int, default=500, help="Sampling period for probe-jsonl (ms)")
    ap.add_argument("--source-label", default=None, help="Sanitized source_log label to record in meta")
    ap.add_argument("-o", "--output", type=Path, default=None, help="Output JSONL fixture path")
    ap.add_argument("--verify", type=Path, nargs="*", help="Verify one or more JSONL fixtures")
    args = ap.parse_args()

    if args.verify:
        for p in args.verify:
            verify_fixture(p)
        return 0

    if not args.mode or not args.input:
        ap.error("--mode and --input are required unless --verify is used")

    if args.mode == "sim-log":
        meta, samples = extract_from_sim_log(args.input, args.run_id, args.source_label)
    else:
        if not args.run_id:
            ap.error("--run-id is required for --mode probe-jsonl")
        meta, samples = extract_from_probe_jsonl(
            args.input, args.run_id, args.step_ms, args.source_label
        )

    out_lines = [json.dumps(meta, ensure_ascii=False)]
    out_lines.extend(json.dumps(s, ensure_ascii=False) for s in samples)
    payload = "\n".join(out_lines) + "\n"

    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(payload, encoding="utf-8")
        verify_fixture(args.output)
    else:
        sys.stdout.write(payload)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
