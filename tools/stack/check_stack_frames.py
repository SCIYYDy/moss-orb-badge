#!/usr/bin/env python3
"""Static Xtensa ESP32-S3 stack-frame & worst-case call-chain checker.

Reads compiled `entry a1, <size>` instructions from `firmware/build/orb_badge.elf`
via `xtensa-esp32s3-elf-objdump`, verifies per-function stack frame caps, and
computes worst-case call-chain stack depths against configured FreeRTOS task
stack sizes. Designed to run locally and in CI (exit code 0 = PASS, 1 = FAIL).

Usage:
  python3 tools/stack/check_stack_frames.py
  python3 tools/stack/check_stack_frames.py --elf firmware/build/orb_badge.elf --markdown
"""

from __future__ import annotations

import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass

# Per-function hard upper bounds (bytes). Catches regressions that place large
# arrays/structs back onto task stacks.
FUNCTION_LIMITS: dict[str, int] = {
    # MOSS Live worker & callbacks (6144 B PSRAM stack / 6144 B WS RX stack)
    "moss_worker_task_fn": 512,
    "moss_worker_loop": 512,
    "worker_start_session": 512,
    "worker_stop_session": 512,
    "worker_handle_user_interrupt": 512,
    "flush_playback_and_enqueue_acks": 256,
    "ack_q_push_locked": 128,
    "drain_downlink_stage": 256,
    "drain_uplink_frames": 256,
    "drain_ack_queue": 256,
    "run_emotion_fallback_if_due": 256,
    "on_live_state": 384,
    "on_live_audio_started": 384,
    "on_live_audio_chunk": 256,
    "on_live_audio_done": 128,
    "on_live_audio_stop": 256,
    "on_live_interrupted": 256,
    "on_live_transcript_ex": 256,
    "on_live_transcript_revised": 256,
    "on_live_emotion": 256,
    "on_live_input_speech": 256,
    "on_live_raw_event": 256,
    "on_live_watchdog_timeout": 128,
    "moss_live_start": 512,
    "moss_mic_cb": 128,
    "orb_moss_emotion_eval": 256,
    "orb_moss_sanitize_subtitle": 256,
    # svc_live protocol layer
    "live_ws_event_cb": 512,
    "live_open_ws": 256,
    "svc_live_chunk_played": 256,
    "svc_live_playback_stopped": 256,
    "svc_live_poll": 256,
    "send_attach_session": 256,
    # orb_net_ws single-TX-task layer
    "orb_ws_connect": 384,
    "ws_tx_task_fn": 256,
    "ws_event_handler": 256,
    "ws_enqueue_tx": 192,
    "orb_ws_send_text": 128,
    "orb_ws_send_binary": 128,
    "orb_ws_close": 128,
    "orb_ws_destroy": 128,
}


@dataclass(frozen=True)
class CallChainSpec:
    name: str
    task_name: str
    task_stack_bytes: int
    stack_region: str
    max_static_bytes: int
    leaf_reserve_bytes: int
    chain: tuple[str, ...]
    notes: str


# Worst-case call chains across the 3 MOSS Live / WebSocket tasks.
# Each chain lists functions from task entry down to our deepest application/IDF
# boundary; `leaf_reserve_bytes` budgets newlib/printf/mbedTLS/LwIP/FreeRTOS
# window-spill + ISR save frames beyond the listed static `entry` frames.
CALL_CHAINS: tuple[CallChainSpec, ...] = (
    CallChainSpec(
        name="MOSS user-tap interrupt (flush + ACK enqueue)",
        task_name="orb_moss_live",
        task_stack_bytes=6144,
        stack_region="PSRAM",
        max_static_bytes=1200,
        leaf_reserve_bytes=1536,
        chain=(
            "moss_worker_task_fn",
            "moss_worker_loop",
            "worker_handle_user_interrupt",
            "flush_playback_and_enqueue_acks",
            "ack_q_push_locked",
            "orb_audio_play_flush",
        ),
        notes="Tap face during SPEAKING; previously 8,176 B (> 6,144 B stack!).",
    ),
    CallChainSpec(
        name="MOSS worker ACK drain -> WS TX enqueue",
        task_name="orb_moss_live",
        task_stack_bytes=6144,
        stack_region="PSRAM",
        max_static_bytes=1200,
        leaf_reserve_bytes=1536,
        chain=(
            "moss_worker_task_fn",
            "moss_worker_loop",
            "drain_ack_queue",
            "svc_live_chunk_played",
            "send_cjson",
            "orb_ws_send_text",
            "ws_enqueue_tx",
        ),
        notes="Bounded playback ACK transmission (cJSON_PrintUnformatted + printf reserve).",
    ),
    CallChainSpec(
        name="MOSS worker session start / reconnect",
        task_name="orb_moss_live",
        task_stack_bytes=6144,
        stack_region="PSRAM",
        max_static_bytes=1500,
        leaf_reserve_bytes=2048,
        chain=(
            "moss_worker_task_fn",
            "moss_worker_loop",
            "worker_start_session",
            "svc_live_connect",
            "live_open_ws",
            "orb_ws_connect",
            "esp_websocket_client_init",
        ),
        notes="Session bootstrap & backoff reconnect (esp_websocket_client + SNTP/task create reserve).",
    ),
    CallChainSpec(
        name="MOSS worker session stop / emotion fallback",
        task_name="orb_moss_live",
        task_stack_bytes=6144,
        stack_region="PSRAM",
        max_static_bytes=1200,
        leaf_reserve_bytes=1536,
        chain=(
            "moss_worker_task_fn",
            "moss_worker_loop",
            "worker_stop_session",
            "svc_live_disconnect",
            "live_close_and_destroy_ws",
            "orb_ws_destroy",
        ),
        notes="Clean teardown + PSRAM buffer reclamation.",
    ),
    CallChainSpec(
        name="WS RX server response.audio.stop",
        task_name="websocket_task",
        task_stack_bytes=6144,
        stack_region="Internal SRAM",
        max_static_bytes=1400,
        leaf_reserve_bytes=2048,
        chain=(
            "esp_websocket_client_task",
            "esp_websocket_client_recv",
            "esp_websocket_client_dispatch_event",
            "esp_event_loop_run",
            "ws_event_handler",
            "live_ws_event_cb",
            "on_live_audio_stop",
            "flush_playback_and_enqueue_acks",
            "ack_q_push_locked",
        ),
        notes="Server barge-in only enqueues ACKs & wakes worker; previously > 6 KiB.",
    ),
    CallChainSpec(
        name="WS RX disconnect cleanup (on_live_state)",
        task_name="websocket_task",
        task_stack_bytes=6144,
        stack_region="Internal SRAM",
        max_static_bytes=1500,
        leaf_reserve_bytes=2048,
        chain=(
            "esp_websocket_client_task",
            "esp_websocket_client_abort_connection",
            "esp_websocket_client_dispatch_event",
            "esp_event_loop_run",
            "ws_event_handler",
            "live_ws_event_cb",
            "on_live_state",
            "post_ui_text",
            "orb_live_async_call",
        ),
        notes="Connection-generation flush of playback, ACK queue, halo & subtitles.",
    ),
    CallChainSpec(
        name="WS RX transcript final -> emotion fallback",
        task_name="websocket_task",
        task_stack_bytes=6144,
        stack_region="Internal SRAM",
        max_static_bytes=1500,
        leaf_reserve_bytes=2048,
        chain=(
            "esp_websocket_client_task",
            "esp_websocket_client_recv",
            "esp_websocket_client_dispatch_event",
            "esp_event_loop_run",
            "ws_event_handler",
            "live_ws_event_cb",
            "on_live_transcript_ex",
            "run_emotion_fallback_if_due",
            "orb_moss_emotion_eval",
            "match_pattern",
        ),
        notes="Bot final transcript recheck + rule evaluation (all scratch off stack).",
    ),
    CallChainSpec(
        name="WS TX single sender + write-error abort",
        task_name="orb_ws_tx",
        task_stack_bytes=5120,
        stack_region="Internal SRAM",
        max_static_bytes=1400,
        leaf_reserve_bytes=2560,
        chain=(
            "ws_tx_task_fn",
            "esp_websocket_client_send_text",
            "esp_websocket_client_send_with_opcode",
            "esp_websocket_client_send_with_exact_opcode",
            "esp_websocket_client_abort_connection",
            "esp_websocket_client_dispatch_event",
            "esp_event_loop_run",
            "ws_event_handler",
            "live_ws_event_cb",
            "on_live_state",
        ),
        notes="Dedicated TX task; reserve covers mbedTLS ssl_write + LwIP send + error dispatch.",
    ),
)


def find_objdump(explicit: str | None) -> str:
    if explicit:
        return explicit
    found = shutil.which("xtensa-esp32s3-elf-objdump")
    if found:
        return found
    candidates = sorted(
        glob.glob(
            os.path.expanduser(
                "~/.espressif/tools/xtensa-esp-elf/*/xtensa-esp-elf/bin/xtensa-esp32s3-elf-objdump"
            )
        ),
        reverse=True,
    )
    if candidates:
        return candidates[0]
    raise FileNotFoundError(
        "xtensa-esp32s3-elf-objdump not found in PATH or ~/.espressif/tools; "
        "source ~/esp/esp-idf/export.sh or pass --objdump."
    )


def canonical_name(sym: str) -> str:
    """Strip GCC IPA clone suffixes (.isra.0, $isra$0, .constprop.0, .part.0)."""
    sym = re.split(r"[\.$](?:isra|constprop|part|cold|lto_priv)", sym, maxsplit=1)[0]
    return sym


def parse_elf_frames(objdump: str, elf_path: str) -> tuple[dict[str, tuple[int, str]], list[str]]:
    """Return ({canonical_fn: (max_frame_bytes, exact_symbol)}, [dynamic_sp_warnings])."""
    proc = subprocess.run(
        [objdump, "-d", elf_path],
        check=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )

    frames: dict[str, tuple[int, str]] = {}
    dyn_adjust: list[str] = []

    fn_re = re.compile(r"^[0-9a-fA-F]+ <([^>]+)>:")
    entry_re = re.compile(r"\bentry\s+a1,\s+(0x[0-9a-fA-F]+|\d+)\b")
    dyn_sp_re = re.compile(r"\b(?:sub|addi)\s+a1,\s*a1,\s*(?:-|\ba\d+)")

    cur_sym: str | None = None
    cur_canon: str | None = None
    seen_entry = False
    insn_in_fn = 0

    for line in proc.stdout.splitlines():
        m = fn_re.match(line)
        if m:
            cur_sym = m.group(1)
            cur_canon = canonical_name(cur_sym)
            seen_entry = False
            insn_in_fn = 0
            continue
        if not cur_sym or not cur_canon:
            continue

        if not seen_entry:
            em = entry_re.search(line)
            if em:
                sz = int(em.group(1), 0)
                seen_entry = True
                prev = frames.get(cur_canon)
                if prev is None or sz > prev[0]:
                    frames[cur_canon] = (sz, cur_sym)
                continue

        insn_in_fn += 1
        if cur_canon in FUNCTION_LIMITS and insn_in_fn <= 12 and dyn_sp_re.search(line):
            dyn_adjust.append(f"{cur_sym}: {line.strip()}")

    return frames, dyn_adjust


def main() -> int:
    parser = argparse.ArgumentParser(description="Check ESP32-S3 Xtensa stack frames in ELF.")
    parser.add_argument(
        "--elf",
        default="firmware/build/orb_badge.elf",
        help="Path to linked ESP32-S3 ELF (default: firmware/build/orb_badge.elf)",
    )
    parser.add_argument("--objdump", default=None, help="Path to xtensa-esp32s3-elf-objdump")
    parser.add_argument(
        "--markdown",
        action="store_true",
        help="Emit Markdown tables suitable for docs/memory-budget.md",
    )
    args = parser.parse_args()

    if not os.path.isfile(args.elf):
        print(f"ERROR: ELF not found: {args.elf}", file=sys.stderr)
        return 1

    try:
        objdump = find_objdump(args.objdump)
    except FileNotFoundError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    frames, dyn_adjust = parse_elf_frames(objdump, args.elf)
    failures: list[str] = []

    if dyn_adjust:
        for w in dyn_adjust:
            failures.append(f"Dynamic SP adjustment in audited function: {w}")

    # 1. Per-function stack frame checks
    fn_rows: list[tuple[str, str, int | None, int, str]] = []
    for base_fn, limit in FUNCTION_LIMITS.items():
        hit = frames.get(base_fn)
        if hit is None:
            fn_rows.append((base_fn, "(inlined)", None, limit, "INLINED"))
        else:
            sz, exact = hit
            status = "OK" if sz <= limit else "FAIL"
            if status == "FAIL":
                failures.append(f"Function {exact} frame {sz} B > limit {limit} B")
            fn_rows.append((base_fn, exact, sz, limit, status))

    # 2. Worst-case call-chain checks
    chain_rows: list[tuple[CallChainSpec, int, int, int, str, str]] = []
    for spec in CALL_CHAINS:
        total_static = 0
        parts: list[str] = []
        for fn in spec.chain:
            hit = frames.get(fn)
            if hit is None:
                parts.append(f"{fn}(inlined)")
            else:
                sz, _ = hit
                total_static += sz
                parts.append(f"{fn}({sz})")
        worst_total = total_static + spec.leaf_reserve_bytes
        margin = spec.task_stack_bytes - worst_total
        ok = (total_static <= spec.max_static_bytes) and (worst_total <= spec.task_stack_bytes)
        status = "PASS" if ok else "FAIL"
        if not ok:
            failures.append(
                f"Call chain '{spec.name}' on {spec.task_name}: "
                f"static={total_static} B (cap {spec.max_static_bytes} B), "
                f"static+reserve={worst_total} B (task stack {spec.task_stack_bytes} B)"
            )
        chain_rows.append((spec, total_static, worst_total, margin, status, " -> ".join(parts)))

    if args.markdown:
        print("### Per-Function Xtensa `entry` Frame Audit")
        print("| Function | ELF Symbol | Frame (B) | Hex | Limit (B) | Status |")
        print("|---|---|---:|---:|---:|---|")
        for base_fn, exact, sz, limit, status in sorted(
            fn_rows, key=lambda r: (-(r[2] or -1), r[0])
        ):
            if sz is None:
                continue
            print(f"| `{base_fn}` | `{exact}` | {sz} | `0x{sz:04x}` | {limit} | {status} |")
        print()
        print("### Worst-Case Call-Chain Stack Depth Table")
        print(
            "| Call Chain | Task (Stack) | Static `entry` Sum | Leaf/RTOS Reserve | "
            "Worst Total | Headroom | Status |"
        )
        print("|---|---|---:|---:|---:|---:|---|")
        for spec, st, wt, margin, status, _ in chain_rows:
            print(
                f"| {spec.name} | `{spec.task_name}` ({spec.task_stack_bytes} B {spec.stack_region}) "
                f"| **{st} B** | {spec.leaf_reserve_bytes} B | **{wt} B** | +{margin} B | {status} |"
            )
    else:
        print(f"=== Xtensa Stack Frame Audit: {args.elf} ===")
        print("\n[1] Audited Functions (non-inlined):")
        for base_fn, exact, sz, limit, status in sorted(
            fn_rows, key=lambda r: (-(r[2] or -1), r[0])
        ):
            if sz is None:
                continue
            print(f"  {status:4s}  {sz:5d} B (0x{sz:04x}) / {limit:4d} B   {exact}")

        print("\n[2] Worst-Case Call Chains:")
        for spec, st, wt, margin, status, trace in chain_rows:
            print(
                f"  {status:4s}  [{spec.task_name} {spec.task_stack_bytes}B {spec.stack_region}] "
                f"{spec.name}"
            )
            print(
                f"        static={st} B (cap {spec.max_static_bytes} B) + "
                f"reserve={spec.leaf_reserve_bytes} B = {wt} B (headroom +{margin} B)"
            )
            print(f"        chain: {trace}")

    if failures:
        print("\nSTACK AUDIT FAILED:", file=sys.stderr)
        for f in failures:
            print(f"  - {f}", file=sys.stderr)
        return 1

    print("\nSTACK AUDIT PASSED (all functions and call chains within budget).")
    return 0


if __name__ == "__main__":
    sys.exit(main())
