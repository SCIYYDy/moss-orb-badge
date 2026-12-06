#!/usr/bin/env python3
"""Static Xtensa ESP32-S3 stack-frame & worst-case call-chain checker.

Reads compiled `entry a1, <size>` instructions from `firmware/build/orb_badge.elf`
via `xtensa-esp32s3-elf-objdump`, validates that objdump actually targets Xtensa
and emits non-empty disassembly, resolves FreeRTOS task stack budgets from the
authoritative C source constants and `sdkconfig`, enforces an explicit inline
allowlist (missing non-allowlisted symbols and unrecognized prologues fail),
and scans full audited function bodies for dynamic SP adjustments (`movsp a1`
or direct `a1` arithmetic).

Exit code: 0 = PASS, 1 = FAIL.

Usage:
  python3 tools/stack/check_stack_frames.py
  python3 tools/stack/check_stack_frames.py --elf firmware/build/orb_badge.elf --markdown
"""

from __future__ import annotations

import argparse
import ast
import glob
import os
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

# Task entry points that must always exist as distinct non-inlined symbols with
# valid Xtensa `entry` prologues in the linked firmware ELF.
REQUIRED_TASK_ENTRIES: tuple[str, ...] = (
    "moss_worker_task_fn",
    "esp_websocket_client_task",
    "ws_tx_task_fn",
)

# Static helper functions genuinely inlined by Xtensa GCC (-O2) under our build
# configuration, mapped to the enclosing non-inlined caller whose `entry` frame
# absorbs their stack usage. Any missing symbol NOT listed here (or whose parent
# caller is also missing) fails the audit instead of silently counting as 0 B.
ALLOWED_INLINED: dict[str, str] = {
    "moss_worker_loop": "moss_worker_task_fn",
    "worker_start_session": "moss_worker_task_fn",
    "worker_handle_user_interrupt": "moss_worker_task_fn",
    "drain_downlink_stage": "moss_worker_task_fn",
    "esp_websocket_client_send_with_opcode": "esp_websocket_client_send_text",
}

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
class TaskBudget:
    task_name: str
    stack_bytes: int
    stack_region: str
    source_desc: str


@dataclass(frozen=True)
class CallChainSpec:
    name: str
    task_name: str
    max_static_bytes: int
    leaf_reserve_bytes: int
    chain: tuple[str, ...]
    notes: str


# Worst-case call chains across the 3 MOSS Live / WebSocket tasks.
# Task stack sizes are loaded dynamically from source constants + sdkconfig;
# `leaf_reserve_bytes` budgets newlib/printf/mbedTLS/LwIP/FreeRTOS
# window-spill + ISR save frames beyond the listed static `entry` frames.
CALL_CHAINS: tuple[CallChainSpec, ...] = (
    CallChainSpec(
        name="MOSS user-tap interrupt (flush + ACK enqueue)",
        task_name="orb_moss_live",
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


@dataclass
class ElfAuditData:
    disassembled_fns: dict[str, list[str]]
    frames: dict[str, tuple[int, str]]
    dyn_adjust: list[str]
    total_entry_count: int


def _strip_c_comments(expr: str) -> str:
    expr = re.sub(r"/\*.*?\*/", "", expr, flags=re.S)
    expr = re.sub(r"//.*$", "", expr)
    return expr.strip()


def _eval_c_int_expr(raw_expr: str) -> int:
    """Safely evaluate a simple C integer constant expression (e.g. `6144U`, `4*1024`)."""
    cleaned = _strip_c_comments(raw_expr)
    cleaned = re.sub(r"\b(0x[0-9a-fA-F]+|\d+)[uUlL]+\b", r"\1", cleaned)
    cleaned = cleaned.replace("/", "//")
    node = ast.parse(cleaned, mode="eval")

    def _eval(n: ast.AST) -> int:
        if isinstance(n, ast.Expression):
            return _eval(n.body)
        if isinstance(n, ast.Constant) and isinstance(n.value, int) and not isinstance(n.value, bool):
            return int(n.value)
        if isinstance(n, ast.UnaryOp):
            val = _eval(n.operand)
            if isinstance(n.op, ast.UAdd):
                return val
            if isinstance(n.op, ast.USub):
                return -val
        if isinstance(n, ast.BinOp):
            left = _eval(n.left)
            right = _eval(n.right)
            if isinstance(n.op, ast.Add):
                return left + right
            if isinstance(n.op, ast.Sub):
                return left - right
            if isinstance(n.op, ast.Mult):
                return left * right
            if isinstance(n.op, ast.FloorDiv):
                return left // right
        raise ValueError(f"Unsupported C constant expression: {raw_expr!r}")

    val = _eval(node)
    if val <= 0:
        raise ValueError(f"Task stack size must be > 0, got {val} from {raw_expr!r}")
    return val


def _extract_c_macro(path: Path, macro_name: str) -> int:
    if not path.is_file():
        raise FileNotFoundError(f"Source file for {macro_name} not found: {path}")
    text = path.read_text(encoding="utf-8")
    m = re.search(rf"^\s*#define\s+{re.escape(macro_name)}\s+(.+)$", text, flags=re.M)
    if not m:
        raise ValueError(f"Could not find `#define {macro_name}` in {path}")
    return _eval_c_int_expr(m.group(1))


def _extract_ws_client_task_stack(
    repo_root: Path, net_ws_path: Path, esp_ws_path: Path
) -> tuple[int, str]:
    if not net_ws_path.is_file():
        raise FileNotFoundError(f"Source file not found: {net_ws_path}")
    text = net_ws_path.read_text(encoding="utf-8")
    m = re.search(
        r"esp_websocket_client_config_t\s+\w+\s*=\s*\{(.*?)\};",
        text,
        flags=re.S,
    )
    if not m:
        raise ValueError(f"Could not find esp_websocket_client_config_t initializer in {net_ws_path}")
    sm = re.search(r"\.task_stack\s*=\s*([^,\n}]+)", m.group(1))
    if sm:
        expr = _strip_c_comments(sm.group(1))
        if expr != "0":
            rel = net_ws_path.relative_to(repo_root).as_posix()
            return _eval_c_int_expr(expr), f"{rel} (.task_stack={expr})"
    fallback = _extract_c_macro(esp_ws_path, "WEBSOCKET_TASK_STACK")
    rel = esp_ws_path.relative_to(repo_root).as_posix()
    return fallback, f"{rel} (WEBSOCKET_TASK_STACK)"


def parse_sdkconfig(sdkconfig_path: Path) -> dict[str, str]:
    vals: dict[str, str] = {}
    if not sdkconfig_path.is_file():
        return vals
    for raw in sdkconfig_path.read_text(encoding="utf-8", errors="ignore").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if "=" in line:
            k, v = line.split("=", 1)
            vals[k.strip()] = v.strip().strip('"')
    return vals


def load_task_stack_budgets(
    repo_root: Path,
    sdkconfig_path: Path | None = None,
) -> dict[str, TaskBudget]:
    """Resolve task stack sizes from authoritative C definitions & sdkconfig."""
    moss_src = repo_root / "ui/apps/moss/orb_moss_live.c"
    ws_src = repo_root / "firmware/components/orb_net/orb_net_ws.c"
    esp_ws_src = (
        repo_root
        / "firmware/managed_components/espressif__esp_websocket_client/esp_websocket_client.c"
    )

    moss_stack = _extract_c_macro(moss_src, "MOSS_WORKER_STACK_BYTES")
    ws_tx_stack = _extract_c_macro(ws_src, "ORB_WS_TX_TASK_STACK")
    ws_rx_stack, ws_rx_src_desc = _extract_ws_client_task_stack(repo_root, ws_src, esp_ws_src)

    # Verify PSRAM stack capability in sdkconfig if available (default firmware/sdkconfig).
    moss_region = "PSRAM"
    if sdkconfig_path and sdkconfig_path.is_file():
        cfg = parse_sdkconfig(sdkconfig_path)
        ext_mem = cfg.get("CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM")
        if ext_mem != "y":
            raise ValueError(
                f"{sdkconfig_path}: CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM={ext_mem!r} "
                f"(required 'y' for orb_moss_live PSRAM stack)"
            )
    else:
        defaults_path = repo_root / "firmware/sdkconfig.defaults"
        if defaults_path.is_file():
            cfg = parse_sdkconfig(defaults_path)
            if cfg.get("CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM") != "y":
                raise ValueError(
                    f"{defaults_path}: CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM must be 'y'"
                )

    return {
        "orb_moss_live": TaskBudget(
            task_name="orb_moss_live",
            stack_bytes=moss_stack,
            stack_region=moss_region,
            source_desc="ui/apps/moss/orb_moss_live.c (MOSS_WORKER_STACK_BYTES)",
        ),
        "websocket_task": TaskBudget(
            task_name="websocket_task",
            stack_bytes=ws_rx_stack,
            stack_region="Internal SRAM",
            source_desc=ws_rx_src_desc,
        ),
        "orb_ws_tx": TaskBudget(
            task_name="orb_ws_tx",
            stack_bytes=ws_tx_stack,
            stack_region="Internal SRAM",
            source_desc="firmware/components/orb_net/orb_net_ws.c (ORB_WS_TX_TASK_STACK)",
        ),
    }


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


def verify_xtensa_objdump(objdump: str, elf_path: str) -> None:
    """Verify objdump supports Xtensa BFD targets and recognizes the ELF as Xtensa."""
    info_proc = subprocess.run(
        [objdump, "-i"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    info_out = info_proc.stdout.lower()
    if info_proc.returncode != 0 or "xtensa" not in info_out or "elf32-xtensa" not in info_out:
        raise RuntimeError(
            f"objdump '{objdump}' is not a valid Xtensa binutils objdump "
            f"(rc={info_proc.returncode}, missing elf32-xtensa/xtensa in `-i` output)"
        )

    hdr_proc = subprocess.run(
        [objdump, "-f", elf_path],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    hdr_out = hdr_proc.stdout.lower()
    if (
        hdr_proc.returncode != 0
        or "elf32-xtensa" not in hdr_out
        or "architecture: xtensa" not in hdr_out
    ):
        raise RuntimeError(
            f"objdump '{objdump} -f {elf_path}' did not report elf32-xtensa / architecture: xtensa "
            f"(rc={hdr_proc.returncode})"
        )


def canonical_name(sym: str) -> str:
    """Strip GCC IPA clone suffixes (.isra.0, $isra$0, .constprop.0, .part.0)."""
    sym = re.split(r"[\.$](?:isra|constprop|part|cold|lto_priv)", sym, maxsplit=1)[0]
    return sym


def parse_disassembly_text(disasm_text: str, audited_symbols: set[str]) -> ElfAuditData:
    """Parse Xtensa objdump `-d` output into function symbols, `entry` frames, and dynamic SP hits."""
    if not disasm_text or not disasm_text.strip():
        raise RuntimeError("objdump -d produced empty disassembly output")
    lower_head = disasm_text[:4096].lower()
    if "elf32-xtensa" not in lower_head or "disassembly of section" not in disasm_text.lower():
        raise RuntimeError(
            "objdump -d output is missing Xtensa ELF disassembly headers "
            "('elf32-xtensa' / 'Disassembly of section')"
        )

    disassembled_fns: dict[str, list[str]] = {}
    frames: dict[str, tuple[int, str]] = {}
    dyn_adjust: list[str] = []
    total_entry_count = 0

    fn_re = re.compile(r"^[0-9a-fA-F]+ <([^>]+)>:")
    entry_re = re.compile(r"\bentry\s+a1,\s+(0x[0-9a-fA-F]+|\d+)\b")
    # In Xtensa Windowed ABI, GCC emits `movsp a1, a<reg>` for alloca/VLA/>32KiB frames.
    # Also catch direct `a1` arithmetic (`addi/addi.n/addmi/sub/add/add.n a1, a1, ...`)
    # across the ENTIRE function body (not capped at the first 12 instructions).
    movsp_re = re.compile(r"\bmovsp\s+a1\s*,")
    sp_arith_re = re.compile(r"\b(?:sub|addi(?:\.n)?|addmi|add(?:\.n)?)\s+a1,\s*a1\b")

    cur_sym: str | None = None
    cur_canon: str | None = None
    seen_entry = False

    for line in disasm_text.splitlines():
        m = fn_re.match(line)
        if m:
            cur_sym = m.group(1)
            cur_canon = canonical_name(cur_sym)
            disassembled_fns.setdefault(cur_canon, []).append(cur_sym)
            seen_entry = False
            continue
        if not cur_sym or not cur_canon:
            continue

        if not seen_entry:
            em = entry_re.search(line)
            if em:
                sz = int(em.group(1), 0)
                seen_entry = True
                total_entry_count += 1
                prev = frames.get(cur_canon)
                if prev is None or sz > prev[0]:
                    frames[cur_canon] = (sz, cur_sym)
                continue

        if cur_canon in audited_symbols:
            if movsp_re.search(line) or sp_arith_re.search(line):
                dyn_adjust.append(f"{cur_sym}: {line.strip()}")

    if not disassembled_fns or total_entry_count == 0:
        raise RuntimeError(
            f"Disassembly yielded {len(disassembled_fns)} functions and {total_entry_count} "
            f"`entry` frames (expected > 0)"
        )

    return ElfAuditData(
        disassembled_fns=disassembled_fns,
        frames=frames,
        dyn_adjust=dyn_adjust,
        total_entry_count=total_entry_count,
    )


def parse_elf_frames(
    objdump: str,
    elf_path: str,
    audited_symbols: set[str],
) -> ElfAuditData:
    """Validate Xtensa objdump, disassemble ELF, and parse stack frames."""
    verify_xtensa_objdump(objdump, elf_path)
    proc = subprocess.run(
        [objdump, "-d", elf_path],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"objdump -d failed (rc={proc.returncode}): {proc.stderr.strip()}"
        )
    return parse_disassembly_text(proc.stdout, audited_symbols)


def resolve_audited_symbol(
    sym: str,
    audit: ElfAuditData,
    *,
    allow_inline: bool,
) -> tuple[int | None, str, str | None]:
    """Resolve symbol to `(frame_bytes_or_none_if_inlined, display_sym, failure_or_none)`."""
    hit = audit.frames.get(sym)
    if hit is not None:
        sz, exact = hit
        return sz, exact, None

    # Symbol header appeared in disassembly, yet no `entry a1, <size>` was recognized.
    if sym in audit.disassembled_fns:
        exact_syms = ", ".join(audit.disassembled_fns[sym])
        return (
            None,
            f"({exact_syms}: no entry)",
            f"Unrecognized stack frame prologue (no `entry a1, <size>`) in symbol '{exact_syms}'",
        )

    # Symbol is absent from ELF disassembly: only permit explicitly allowlisted inline helpers
    # whose parent caller actually exists with a recognized frame.
    if allow_inline and sym in ALLOWED_INLINED:
        parent = ALLOWED_INLINED[sym]
        if parent in audit.frames:
            return None, f"(inlined into {parent})", None
        return (
            None,
            f"(missing parent {parent})",
            f"Allowlisted inline helper '{sym}' missing both itself and parent caller '{parent}'",
        )

    return (
        None,
        "(MISSING)",
        f"Missing required symbol '{sym}' from ELF disassembly (not in inline allowlist)",
    )


def run_audit(
    elf_path: str,
    objdump_bin: str | None,
    repo_root: Path,
    sdkconfig_path: Path | None,
    markdown: bool = False,
) -> int:
    if not os.path.isfile(elf_path):
        print(f"ERROR: ELF not found: {elf_path}", file=sys.stderr)
        return 1

    try:
        task_budgets = load_task_stack_budgets(repo_root, sdkconfig_path)
    except (FileNotFoundError, ValueError) as exc:
        print(f"ERROR resolving task stack budgets: {exc}", file=sys.stderr)
        return 1

    try:
        objdump = find_objdump(objdump_bin)
    except FileNotFoundError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    audited_symbols: set[str] = set(REQUIRED_TASK_ENTRIES) | set(FUNCTION_LIMITS.keys())
    for spec in CALL_CHAINS:
        audited_symbols.update(spec.chain)

    try:
        audit = parse_elf_frames(objdump, elf_path, audited_symbols)
    except RuntimeError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1

    failures: list[str] = []

    if audit.dyn_adjust:
        for w in audit.dyn_adjust:
            failures.append(f"Dynamic SP adjustment in audited function: {w}")

    # 0. Required task entry points (never allowed to be missing or inlined)
    for entry_fn in REQUIRED_TASK_ENTRIES:
        _, _, err = resolve_audited_symbol(entry_fn, audit, allow_inline=False)
        if err:
            failures.append(f"Required task entry check failed: {err}")

    # 1. Per-function stack frame checks
    fn_rows: list[tuple[str, str, int | None, int, str]] = []
    seen_fn_errors: set[str] = set()
    for base_fn, limit in FUNCTION_LIMITS.items():
        allow_inline = base_fn not in REQUIRED_TASK_ENTRIES
        sz, exact, err = resolve_audited_symbol(base_fn, audit, allow_inline=allow_inline)
        if err:
            if err not in seen_fn_errors:
                failures.append(err)
                seen_fn_errors.add(err)
            fn_rows.append((base_fn, exact, None, limit, "FAIL"))
        elif sz is None:
            fn_rows.append((base_fn, exact, None, limit, "INLINED"))
        else:
            status = "OK" if sz <= limit else "FAIL"
            if status == "FAIL":
                failures.append(f"Function {exact} frame {sz} B > limit {limit} B")
            fn_rows.append((base_fn, exact, sz, limit, status))

    # 2. Worst-case call-chain checks
    chain_rows: list[tuple[CallChainSpec, TaskBudget, int, int, int, str, str]] = []
    for spec in CALL_CHAINS:
        budget = task_budgets[spec.task_name]
        total_static = 0
        parts: list[str] = []
        chain_err = False
        for fn in spec.chain:
            allow_inline = fn not in REQUIRED_TASK_ENTRIES
            sz, _, err = resolve_audited_symbol(fn, audit, allow_inline=allow_inline)
            if err:
                chain_err = True
                if err not in seen_fn_errors:
                    failures.append(err)
                    seen_fn_errors.add(err)
                parts.append(f"{fn}(MISSING/ERR)")
            elif sz is None:
                parts.append(f"{fn}(inlined)")
            else:
                total_static += sz
                parts.append(f"{fn}({sz})")
        worst_total = total_static + spec.leaf_reserve_bytes
        margin = budget.stack_bytes - worst_total
        ok = (
            not chain_err
            and (total_static <= spec.max_static_bytes)
            and (worst_total <= budget.stack_bytes)
        )
        status = "PASS" if ok else "FAIL"
        if not ok and not chain_err:
            failures.append(
                f"Call chain '{spec.name}' on {spec.task_name}: "
                f"static={total_static} B (cap {spec.max_static_bytes} B), "
                f"static+reserve={worst_total} B (task stack {budget.stack_bytes} B)"
            )
        chain_rows.append(
            (spec, budget, total_static, worst_total, margin, status, " -> ".join(parts))
        )

    if markdown:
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
        for spec, budget, st, wt, margin, status, _ in chain_rows:
            print(
                f"| {spec.name} | `{spec.task_name}` ({budget.stack_bytes} B {budget.stack_region}) "
                f"| **{st} B** | {spec.leaf_reserve_bytes} B | **{wt} B** | +{margin} B | {status} |"
            )
    else:
        print(f"=== Xtensa Stack Frame Audit: {elf_path} ===")
        print(
            f"Parsed {len(audit.disassembled_fns)} ELF symbols, "
            f"{audit.total_entry_count} `entry` frames."
        )
        print("\n[0] Task Stack Budgets (resolved from source/config):")
        for budget in task_budgets.values():
            print(
                f"  {budget.task_name:16s} {budget.stack_bytes:5d} B ({budget.stack_region}) "
                f"<- {budget.source_desc}"
            )

        print("\n[1] Audited Functions (non-inlined):")
        for base_fn, exact, sz, limit, status in sorted(
            fn_rows, key=lambda r: (-(r[2] or -1), r[0])
        ):
            if sz is None:
                continue
            print(f"  {status:4s}  {sz:5d} B (0x{sz:04x}) / {limit:4d} B   {exact}")

        print("\n[2] Worst-Case Call Chains:")
        for spec, budget, st, wt, margin, status, trace in chain_rows:
            print(
                f"  {status:4s}  [{spec.task_name} {budget.stack_bytes}B {budget.stack_region}] "
                f"{spec.name}"
            )
            print(
                f"        static={st} B (cap {spec.max_static_bytes} B) + "
                f"reserve={spec.leaf_reserve_bytes} B = {wt} B (headroom {margin:+d} B)"
            )
            print(f"        chain: {trace}")

    if failures:
        print("\nSTACK AUDIT FAILED:", file=sys.stderr)
        for f in failures:
            print(f"  - {f}", file=sys.stderr)
        return 1

    print("\nSTACK AUDIT PASSED (all functions and call chains within budget).")
    return 0


def main() -> int:
    default_repo_root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description="Check ESP32-S3 Xtensa stack frames in ELF.")
    parser.add_argument(
        "--elf",
        default="firmware/build/orb_badge.elf",
        help="Path to linked ESP32-S3 ELF (default: firmware/build/orb_badge.elf)",
    )
    parser.add_argument("--objdump", default=None, help="Path to xtensa-esp32s3-elf-objdump")
    parser.add_argument(
        "--repo-root",
        default=str(default_repo_root),
        help="Repository root for resolving C task stack constants",
    )
    parser.add_argument(
        "--sdkconfig",
        default=None,
        help="Path to generated sdkconfig (defaults to <elf>/../../sdkconfig or firmware/sdkconfig)",
    )
    parser.add_argument(
        "--markdown",
        action="store_true",
        help="Emit Markdown tables suitable for docs/memory-budget.md",
    )
    args = parser.parse_args()

    repo_root = Path(args.repo_root).resolve()
    sdkconfig_path: Path | None = None
    if args.sdkconfig:
        sdkconfig_path = Path(args.sdkconfig)
    else:
        elf_parent_sdk = Path(args.elf).resolve().parent.parent / "sdkconfig"
        fw_sdk = repo_root / "firmware" / "sdkconfig"
        if elf_parent_sdk.is_file():
            sdkconfig_path = elf_parent_sdk
        elif fw_sdk.is_file():
            sdkconfig_path = fw_sdk

    return run_audit(
        elf_path=args.elf,
        objdump_bin=args.objdump,
        repo_root=repo_root,
        sdkconfig_path=sdkconfig_path,
        markdown=args.markdown,
    )


if __name__ == "__main__":
    sys.exit(main())
