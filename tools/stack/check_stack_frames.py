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
from typing import Callable

# Task entry points that must always exist as distinct non-inlined symbols with
# valid Xtensa `entry` prologues in the linked firmware ELF.
REQUIRED_TASK_ENTRIES: tuple[str, ...] = (
    "moss_worker_task_fn",
    "esp_websocket_client_task",
    "ws_tx_task_fn",
    "esp_event_loop_run_task",
    "net_event_handler",
    "net_evt_worker_task",
    "afe_feed_task",
    "afe_fetch_task",
    "audio_play_task",
    "lvgl_worker",
    "frm_worker_task_fn",
    "mtg_worker_task_fn",
)

# Prebuilt third-party library functions with known bounded VLAs whose stack cost
# is explicitly budgeted in `leaf_reserve_bytes` of their CallChainSpec. Never add
# first-party application/HAL functions here.
ALLOWED_VENDOR_DYN_SP: frozenset[str] = frozenset({
    "esp_voip_process_api",
})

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
    "orb_moss_emotion_eval_clause": 256,
    "eval_emotion_core": 256,
    "match_pattern_n": 128,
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
    # Default event loop (`sys_evt`) & offloaded `orb_net_evt` worker
    "net_event_handler": 160,
    "net_evt_worker_task": 256,
    "handle_net_evt_msg": 256,
    "emit_status": 160,
    "on_net_status_changed": 256,
    "orb_web_start": 320,
    "push_web_state_to_ui": 192,
    "orb_net_has_api_key": 128,
    # Audio & ESP-SR AFE / direct linear AEC tasks (orb_afe_feed / orb_afe_fetch / orb_audio_play)
    "afe_feed_task": 160,
    "afe_fetch_task": 160,
    "aec_direct_feed_loop": 256,
    "aec_direct_fetch_loop": 160,
    "orb_aec_post_process_512": 256,
    "orb_res_process_512": 256,
    "orb_res_process_512_ex": 256,
    "res_process_hop": 256,
    "orb_m12_combiner_process": 160,
    "orb_uplink_dsp_process_frame_ex": 160,
    "deliver_mic_frame_20ms": 160,
    "audio_play_task": 160,
    "raw_mic_task": 160,
    "afe_feed": 160,
    "afe_fetch_with_delay": 128,
    "dios_ssp_aec_res_process": 3072,
    # LVGL UI / Electronic Frame / orb_media / orb_web (8192 B LVGL & 10240 B HTTPD SRAM stacks)
    "lvgl_worker": 128,
    "ui_timer_cb": 128,
    "orb_ui_tick": 256,
    "orb_ui_enter_app": 256,
    "orb_power_tick": 128,
    "frame_on_enter": 512,
    "frame_on_tick": 128,
    "frame_on_exit": 128,
    "preview_keep_cb": 256,
    "ribbon_done_cb": 128,
    "draw_ribbon_paths_cb": 128,
    "draw_single_ribbon_guide": 320,
    "orb_frame_ribbon_build": 256,
    "orb_frame_ribbon_step": 128,
    "orb_frame_ribbon_render_phase": 160,
    "render_tile_dual_interior": 128,
    "render_tile_single_interior": 128,
    "render_tile_clamped": 160,
    "orb_frame_ribbon_clear": 128,
    "orb_frame_player_create": 128,
    "orb_frame_player_load_orbm": 128,
    "orb_frame_player_load_fallback": 256,
    "render_fallback_sunset_512_dither": 256,
    "orb_frame_player_tick": 128,
    "orb_media_open": 160,
    "orb_media_verify_file": 160,
    "verify_file_crc_stream": 160,
    "orb_media_save_current_single": 160,
    "orb_media_write_frames": 192,
    "orb_media_parse_meta_json": 320,
    "orb_media_wipe_all": 128,
    "handle_api_media_post": 768,
    "handle_api_info_get": 384,
    # Electronic Frame live worker, ASR file, ImageGen, HTTP & PNG->JPEG (8192 B PSRAM stack)
    "frm_worker_task_fn": 128,
    "frm_worker_loop": 160,
    "worker_do_start_rec": 160,
    "worker_do_stop_rec_and_asr": 256,
    "worker_do_generate": 320,
    "svc_imagegen_generate": 256,
    "svc_imagegen_write_orbm": 160,
    "svc_asr_file_transcribe_pcm": 128,
    "svc_asr_file_transcribe_wav": 256,
    "orb_http_post_json": 320,
    "orb_http_post_multipart": 320,
    "orb_http_get_to_mem": 320,
    "open_get_follow_redirects": 128,
    "read_body_to_mem": 160,
    "orb_net_png_to_jpeg": 160,
    "transcode_png_streaming_pass": 192,
    "transcode_png_full_fallback": 288,
    "orb_frame_jpeg_decode_512": 384,
    # Meeting Notes UI & FATFS retention on LVGL Internal SRAM stack (8192 B)
    "meeting_on_enter": 512,
    "meeting_on_exit": 128,
    "meeting_on_tick": 128,
    "ensure_idle_glow_buf": 128,
    "meeting_live_start": 160,
    "meeting_live_stop": 128,
    "mtg_ui_async_cb": 128,
    "write_note_md_on_lvgl_thread": 256,
    "orb_meeting_notes_enforce_limits": 320,
    "scan_notes_sorted": 256,
    "orb_meeting_notes_reclaim_bytes": 320,
    "orb_meeting_notes_wipe_all": 320,
    # Meeting Notes live worker, realtime ASR & streaming LLM (8192 B PSRAM stack / WS RX stack)
    "mtg_worker_task_fn": 128,
    "mtg_worker_loop": 160,
    "worker_start_recording": 160,
    "worker_stop_and_summarize": 320,
    "worker_abort_recording": 128,
    "mtg_finish_asr_session": 160,
    "mtg_drain_recording_uplink": 128,
    "extract_title_and_bullets": 160,
    "append_summary_gap_notice": 192,
    "svc_asr_rt_start": 160,
    "svc_asr_rt_handle_text_event": 256,
    "asr_ws_event_cb": 128,
    "on_asr_segment": 256,
    "svc_llm_summarize_meeting": 128,
    "svc_llm_chat_stream": 256,
    "orb_http_post_json_stream": 320,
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
            "orb_moss_emotion_eval_clause",
            "eval_emotion_core",
            "match_pattern_n",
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
    CallChainSpec(
        name="sys_evt default event loop -> net_event_handler (enqueue only)",
        task_name="sys_evt",
        max_static_bytes=400,
        leaf_reserve_bytes=1280,
        chain=(
            "esp_event_loop_run_task",
            "esp_event_loop_run",
            "net_event_handler",
        ),
        notes="Thin sys_evt callback only enqueues to orb_net_evt; prevents IP_EVENT_STA_GOT_IP stack overflow.",
    ),
    CallChainSpec(
        name="orb_net_evt Wi-Fi GOT_IP -> on_net_status_changed -> orb_web_start",
        task_name="orb_net_evt",
        max_static_bytes=1024,
        leaf_reserve_bytes=2560,
        chain=(
            "net_evt_worker_task",
            "handle_net_evt_msg",
            "emit_status",
            "on_net_status_changed",
            "orb_web_start",
        ),
        notes="Dedicated internal-SRAM worker for NVS/SNTP/BLE-release/httpd_start (offloaded from sys_evt).",
    ),
    CallChainSpec(
        name="orb_afe_feed I2S TDM -> ESP-SR AEC linear+res processing",
        task_name="orb_afe_feed",
        max_static_bytes=3328,
        leaf_reserve_bytes=3072,
        chain=(
            "afe_feed_task",
            "afe_feed",
            "aec_linear_process",
            "esp_voip_process_api",
            "dios_ssp_aec_process_api",
            "dios_ssp_aec_res_process",
        ),
        notes="PSRAM stack (no flash/NVS ops); reserve covers esp_voip_process_api VLA (~1536 B) + RTOS/ISR spill. Previously overflowed 4096 B stack.",
    ),
    CallChainSpec(
        name="orb_afe_feed direct FP32 linear AEC -> aec_linear_process",
        task_name="orb_afe_feed",
        max_static_bytes=3456,
        leaf_reserve_bytes=3072,
        chain=(
            "afe_feed_task",
            "aec_direct_feed_loop",
            "aec_linear_process",
            "esp_voip_process_api",
            "dios_ssp_aec_process_api",
            "dios_ssp_aec_res_process",
        ),
        notes="PSRAM stack; direct esp_aec.h linear-only loop (worst-case static bound across all AEC backends).",
    ),
    CallChainSpec(
        name="orb_afe_feed direct AEC -> orb_aec_post_process_512 + orb_m12_combiner_process",
        task_name="orb_afe_feed",
        max_static_bytes=768,
        leaf_reserve_bytes=1536,
        chain=(
            "afe_feed_task",
            "aec_direct_feed_loop",
            "orb_aec_post_process_512",
        ),
        notes="PSRAM stack; dual-path pre-NLP DTD + G.168 CNG post-filter (M12 combiner also bounded in FUNCTION_LIMITS).",
    ),
    CallChainSpec(
        name="orb_afe_feed direct AEC -> orb_res_process_512 (22-band Wiener RES)",
        task_name="orb_afe_feed",
        max_static_bytes=768,
        leaf_reserve_bytes=1536,
        chain=(
            "afe_feed_task",
            "aec_direct_feed_loop",
            "orb_res_process_512",
            "orb_res_process_512_ex",
            "res_process_hop",
        ),
        notes="PSRAM stack; 22-band frequency-domain Wiener RES (all FFT/band buffers in PSRAM orb_res_t, <= 256 B stack frame).",
    ),
    CallChainSpec(
        name="orb_afe_feed direct AEC -> orb_m12_combiner_process",
        task_name="orb_afe_feed",
        max_static_bytes=512,
        leaf_reserve_bytes=1536,
        chain=(
            "afe_feed_task",
            "aec_direct_feed_loop",
            "orb_m12_combiner_process",
        ),
        notes="PSRAM stack; polarity-checked LTI dual-mic combiner.",
    ),
    CallChainSpec(
        name="orb_afe_fetch ESP-SR fetch -> WebRTC VAD 16 kHz",
        task_name="orb_afe_fetch",
        max_static_bytes=1280,
        leaf_reserve_bytes=1536,
        chain=(
            "afe_fetch_task",
            "afe_fetch_with_delay",
            "afe_vad_run_multi_mic",
            "vad_process_with_trigger",
            "WebRtcVad_Process",
            "WebRtcVad_CalcVad16khz",
            "GmmProbability",
        ),
        notes="Internal SRAM stack; runs WebRTC VAD 16 kHz and dispatches upper-layer mic callbacks.",
    ),
    CallChainSpec(
        name="orb_afe_fetch 20ms frame delivery -> moss_mic_cb",
        task_name="orb_afe_fetch",
        max_static_bytes=512,
        leaf_reserve_bytes=1536,
        chain=(
            "afe_fetch_task",
            "deliver_mic_frame_20ms",
            "moss_mic_cb",
        ),
        notes="Internal SRAM stack; delivers 20ms PCM frames to MOSS/Meeting/Frame callbacks.",
    ),
    CallChainSpec(
        name="orb_afe_fetch direct AEC SPSC -> orb_uplink_dsp -> moss_mic_cb",
        task_name="orb_afe_fetch",
        max_static_bytes=640,
        leaf_reserve_bytes=1536,
        chain=(
            "afe_fetch_task",
            "aec_direct_fetch_loop",
            "deliver_mic_frame_20ms",
            "orb_uplink_dsp_process_frame_ex",
            "moss_mic_cb",
        ),
        notes="Internal SRAM stack; direct-AEC SPSC reframe + statement-level 360 ms hold uplink leveler + MOSS callback.",
    ),
    CallChainSpec(
        name="orb_audio_play mixer -> ES8311 I2S TX write",
        task_name="orb_audio_play",
        max_static_bytes=512,
        leaf_reserve_bytes=1536,
        chain=(
            "audio_play_task",
            "esp_codec_dev_write",
        ),
        notes="PSRAM stack (no flash/NVS ops); mixes playback ring + SFX and writes I2S DMA.",
    ),
    CallChainSpec(
        name="LVGL Frame enter -> ORBM verify/load (FATFS)",
        task_name="lvgl",
        max_static_bytes=1600,
        leaf_reserve_bytes=3072,
        chain=(
            "lvgl_worker",
            "lv_timer_handler",
            "ui_timer_cb",
            "orb_ui_tick",
            "orb_ui_enter_app",
            "frame_on_enter",
            "orb_frame_player_load_orbm",
            "orb_media_open",
            "orb_media_verify_file",
            "verify_file_crc_stream",
        ),
        notes="Internal SRAM stack; verify_file_crc_stream was 4,160 B before heap-allocating its 4 KB read buffer.",
    ),
    CallChainSpec(
        name="LVGL Frame tick -> player multi-frame tick",
        task_name="lvgl",
        max_static_bytes=960,
        leaf_reserve_bytes=2560,
        chain=(
            "lvgl_worker",
            "lv_timer_handler",
            "ui_timer_cb",
            "orb_ui_tick",
            "frame_on_tick",
            "orb_frame_player_tick",
        ),
        notes="Internal SRAM stack; zero-copy 512x512 display with O(1) multi-frame pointer swap.",
    ),
    CallChainSpec(
        name="LVGL Frame tick -> sparse ribbon flow advection",
        task_name="lvgl",
        max_static_bytes=960,
        leaf_reserve_bytes=2560,
        chain=(
            "lvgl_worker",
            "lv_timer_handler",
            "ui_timer_cb",
            "orb_ui_tick",
            "frame_on_tick",
            "orb_frame_ribbon_step",
            "orb_frame_ribbon_render_phase",
            "render_tile_dual_interior",
        ),
        notes="Internal SRAM stack; pure integer dual-phase flow advection over sparse 4 B tile-local pixel table + partial 16x16 dirty rects.",
    ),
    CallChainSpec(
        name="LVGL Frame ribbon done -> sparse build & initial render",
        task_name="lvgl",
        max_static_bytes=960,
        leaf_reserve_bytes=3584,
        chain=(
            "lvgl_worker",
            "lv_timer_handler",
            "ribbon_done_cb",
            "orb_frame_ribbon_build",
            "orb_frame_ribbon_render_phase",
            "render_tile_dual_interior",
        ),
        notes="Internal SRAM stack; transient build scratch off stack (~19 KB), branchless interior dual-phase kernel.",
    ),
    CallChainSpec(
        name="LVGL Frame preview keep -> orb_media_write_frames",
        task_name="lvgl",
        max_static_bytes=960,
        leaf_reserve_bytes=3584,
        chain=(
            "lvgl_worker",
            "lv_timer_handler",
            "preview_keep_cb",
            "orb_media_save_current_single",
            "orb_media_write_frames",
        ),
        notes="Internal SRAM stack; orb_media_write_frames was 4,592 B before heap-allocating its default meta buffer.",
    ),
    CallChainSpec(
        name="HTTPD POST /api/media -> verify + atomic write",
        task_name="orb_web_httpd",
        max_static_bytes=1280,
        leaf_reserve_bytes=4096,
        chain=(
            "handle_api_media_post",
            "orb_media_verify_file",
            "verify_file_crc_stream",
        ),
        notes="Internal SRAM stack; previously 5,184 + 4,160 = 9,344 B static before httpd/FATFS frames!",
    ),
    CallChainSpec(
        name="HTTPD GET /api/info -> meta JSON parse",
        task_name="orb_web_httpd",
        max_static_bytes=1152,
        leaf_reserve_bytes=4096,
        chain=(
            "handle_api_info_get",
            "orb_media_open",
            "orb_media_parse_meta_json",
        ),
        notes="Internal SRAM stack; previously handle_api_info_get alone was 4,928 B.",
    ),
    CallChainSpec(
        name="Frame live ImageGen -> HTTPS POST /v1/images/generations",
        task_name="orb_frame_live",
        max_static_bytes=1200,
        leaf_reserve_bytes=4096,
        chain=(
            "frm_worker_task_fn",
            "frm_worker_loop",
            "worker_do_generate",
            "svc_imagegen_generate",
            "orb_http_post_json",
            "read_body_to_mem",
        ),
        notes="PSRAM stack; svc_imagegen_generate was 2,240 B and frm_worker_loop 688 B before heap/ctx offload. Reserve covers mbedTLS + LwIP.",
    ),
    CallChainSpec(
        name="Frame live ImageGen -> HTTPS GET asset download",
        task_name="orb_frame_live",
        max_static_bytes=1200,
        leaf_reserve_bytes=4096,
        chain=(
            "frm_worker_task_fn",
            "frm_worker_loop",
            "worker_do_generate",
            "svc_imagegen_generate",
            "orb_http_get_to_mem",
            "read_body_to_mem",
        ),
        notes="PSRAM stack; exact Content-Length allocation + bounded HTTPS redirect; reserve covers mbedTLS + LwIP.",
    ),
    CallChainSpec(
        name="Frame live ImageGen -> PNG->JPEG block-streaming transcode",
        task_name="orb_frame_live",
        max_static_bytes=1200,
        leaf_reserve_bytes=4096,
        chain=(
            "frm_worker_task_fn",
            "frm_worker_loop",
            "worker_do_generate",
            "svc_imagegen_generate",
            "orb_net_png_to_jpeg",
            "transcode_png_streaming_pass",
        ),
        notes="PSRAM stack; 16-row MCU strip streaming; reserve covers libpng + esp_new_jpeg.",
    ),
    CallChainSpec(
        name="Frame live ImageGen -> PNG->JPEG full-frame fallback",
        task_name="orb_frame_live",
        max_static_bytes=1200,
        leaf_reserve_bytes=4096,
        chain=(
            "frm_worker_task_fn",
            "frm_worker_loop",
            "worker_do_generate",
            "svc_imagegen_generate",
            "orb_net_png_to_jpeg",
            "transcode_png_full_fallback",
        ),
        notes="PSRAM stack; fallback for non-512 or interlaced PNGs; reserve covers libpng + esp_new_jpeg.",
    ),
    CallChainSpec(
        name="Frame live ASR -> multipart WAV upload",
        task_name="orb_frame_live",
        max_static_bytes=1200,
        leaf_reserve_bytes=4096,
        chain=(
            "frm_worker_task_fn",
            "frm_worker_loop",
            "worker_do_stop_rec_and_asr",
            "svc_asr_file_transcribe_pcm",
            "svc_asr_file_transcribe_wav",
            "orb_http_post_multipart",
            "read_body_to_mem",
        ),
        notes="PSRAM stack; svc_asr_file_transcribe_wav was 704 B and orb_http_post_multipart 960 B before heap offload.",
    ),
    CallChainSpec(
        name="Meeting live start recording -> ASR WS connect",
        task_name="orb_meeting_live",
        max_static_bytes=1000,
        leaf_reserve_bytes=2560,
        chain=(
            "mtg_worker_task_fn",
            "mtg_worker_loop",
            "worker_start_recording",
            "svc_asr_rt_start",
            "orb_ws_connect",
            "esp_websocket_client_init",
        ),
        notes="PSRAM stack; previously 7,440 B static (mtg_worker_loop 5,024 B + svc_asr_rt_start 2,048 B) causing instant 8 KiB stack overflow.",
    ),
    CallChainSpec(
        name="Meeting live stop -> Nex-N2.6 LLM HTTPS SSE summarize",
        task_name="orb_meeting_live",
        max_static_bytes=1200,
        leaf_reserve_bytes=4096,
        chain=(
            "mtg_worker_task_fn",
            "mtg_worker_loop",
            "worker_stop_and_summarize",
            "svc_llm_summarize_meeting",
            "svc_llm_chat_stream",
            "orb_http_post_json_stream",
        ),
        notes="PSRAM stack; previously 6,208 B static before heap offload; reserve covers mbedTLS + LwIP + SSE streaming.",
    ),
    CallChainSpec(
        name="Meeting live stop -> summary extract & gap notice",
        task_name="orb_meeting_live",
        max_static_bytes=1000,
        leaf_reserve_bytes=2048,
        chain=(
            "mtg_worker_task_fn",
            "mtg_worker_loop",
            "worker_stop_and_summarize",
            "extract_title_and_bullets",
        ),
        notes="PSRAM stack; title/bullets extraction offloaded to PSRAM scratch (previously inlined into 5,024 B mtg_worker_loop).",
    ),
    CallChainSpec(
        name="LVGL enter Meeting app + idle glow LUT",
        task_name="lvgl",
        max_static_bytes=1200,
        leaf_reserve_bytes=3072,
        chain=(
            "lvgl_worker",
            "ui_timer_cb",
            "orb_ui_tick",
            "orb_ui_enter_app",
            "meeting_on_enter",
            "ensure_idle_glow_buf",
        ),
        notes="Internal SRAM stack; LUT glow builder + 5-page Meeting UI init.",
    ),
    CallChainSpec(
        name="LVGL Meeting note write -> retention scan",
        task_name="lvgl",
        max_static_bytes=1200,
        leaf_reserve_bytes=3072,
        chain=(
            "lvgl_worker",
            "mtg_ui_async_cb",
            "write_note_md_on_lvgl_thread",
            "orb_meeting_notes_enforce_limits",
            "scan_notes_sorted",
        ),
        notes="Internal SRAM stack; scan_notes_sorted was 1,312 B before heap offload; reserve covers FATFS + Wear Levelling + Flash.",
    ),
    CallChainSpec(
        name="WS RX Meeting ASR transcript event -> on_asr_segment",
        task_name="websocket_task",
        max_static_bytes=1400,
        leaf_reserve_bytes=2048,
        chain=(
            "esp_websocket_client_task",
            "esp_websocket_client_recv",
            "esp_websocket_client_dispatch_event",
            "esp_event_loop_run",
            "ws_event_handler",
            "asr_ws_event_cb",
            "svc_asr_rt_handle_text_event",
            "on_asr_segment",
        ),
        notes="Internal SRAM stack; JSON segment decode + UI async push.",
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


def _extract_lvgl_task_stack(
    repo_root: Path, disp_path: Path, lv_adapter_hdr: Path
) -> tuple[int, str]:
    if not disp_path.is_file():
        raise FileNotFoundError(f"Source file not found: {disp_path}")
    text = disp_path.read_text(encoding="utf-8")
    sm = re.search(r"task_stack_size\s*=\s*([^;\n,}]+)", text)
    if sm:
        expr = _strip_c_comments(sm.group(1))
        if expr and expr != "0" and expr != "ESP_LV_ADAPTER_DEFAULT_STACK_SIZE":
            rel = disp_path.relative_to(repo_root).as_posix()
            return _eval_c_int_expr(expr), f"{rel} (task_stack_size={expr})"
    fallback = _extract_c_macro(lv_adapter_hdr, "ESP_LV_ADAPTER_DEFAULT_STACK_SIZE")
    rel = lv_adapter_hdr.relative_to(repo_root).as_posix()
    return fallback, f"{rel} (ESP_LV_ADAPTER_DEFAULT_STACK_SIZE)"


def load_task_stack_budgets(
    repo_root: Path,
    sdkconfig_path: Path | None = None,
) -> dict[str, TaskBudget]:
    """Resolve task stack sizes from authoritative C definitions & sdkconfig."""
    moss_src = repo_root / "ui/apps/moss/orb_moss_live.c"
    frame_src = repo_root / "ui/apps/frame/orb_frame_live.c"
    meeting_src = repo_root / "ui/apps/meeting/orb_meeting_live.c"
    ws_src = repo_root / "firmware/components/orb_net/orb_net_ws.c"
    wifi_src = repo_root / "firmware/components/orb_net/orb_net_wifi.c"
    audio_src = repo_root / "firmware/components/orb_hal/orb_hal_audio.c"
    disp_src = repo_root / "firmware/components/orb_hal/orb_hal_display.c"
    web_src = repo_root / "firmware/components/orb_web/orb_web.c"
    esp_ws_src = (
        repo_root
        / "firmware/managed_components/espressif__esp_websocket_client/esp_websocket_client.c"
    )
    lv_adapter_hdr = (
        repo_root
        / "firmware/managed_components/espressif__esp_lvgl_adapter/include/esp_lv_adapter.h"
    )

    moss_stack = _extract_c_macro(moss_src, "MOSS_WORKER_STACK_BYTES")
    frame_stack = _extract_c_macro(frame_src, "FRM_WORKER_STACK_BYTES")
    meeting_stack = _extract_c_macro(meeting_src, "MTG_WORKER_STACK_BYTES")
    ws_tx_stack = _extract_c_macro(ws_src, "ORB_WS_TX_TASK_STACK")
    net_evt_stack = _extract_c_macro(wifi_src, "ORB_NET_EVT_TASK_STACK_BYTES")
    afe_feed_stack = _extract_c_macro(audio_src, "ORB_AFE_FEED_STACK_BYTES")
    afe_fetch_stack = _extract_c_macro(audio_src, "ORB_AFE_FETCH_STACK_BYTES")
    audio_play_stack = _extract_c_macro(audio_src, "ORB_AUDIO_PLAY_STACK_BYTES")
    httpd_stack = _extract_c_macro(web_src, "ORB_WEB_HTTPD_STACK_BYTES")
    ws_rx_stack, ws_rx_src_desc = _extract_ws_client_task_stack(repo_root, ws_src, esp_ws_src)
    lvgl_stack, lvgl_src_desc = _extract_lvgl_task_stack(repo_root, disp_src, lv_adapter_hdr)

    # Verify PSRAM stack capability and resolve sys_evt stack size from sdkconfig/defaults.
    moss_region = "PSRAM"
    sys_evt_stack = 2304
    sys_evt_src_desc = "ESP-IDF default (2304 B)"
    if sdkconfig_path and sdkconfig_path.is_file():
        cfg = parse_sdkconfig(sdkconfig_path)
        ext_mem = cfg.get("CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM")
        if ext_mem != "y":
            raise ValueError(
                f"{sdkconfig_path}: CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM={ext_mem!r} "
                f"(required 'y' for orb_moss_live PSRAM stack)"
            )
        if "CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE" in cfg:
            sys_evt_stack = int(cfg["CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE"])
            sys_evt_src_desc = f"{sdkconfig_path.name} (CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE)"
    else:
        defaults_path = repo_root / "firmware/sdkconfig.defaults"
        if defaults_path.is_file():
            cfg = parse_sdkconfig(defaults_path)
            if cfg.get("CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM") != "y":
                raise ValueError(
                    f"{defaults_path}: CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM must be 'y'"
                )
            if "CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE" in cfg:
                sys_evt_stack = int(cfg["CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE"])
                sys_evt_src_desc = "firmware/sdkconfig.defaults (CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE)"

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
        "sys_evt": TaskBudget(
            task_name="sys_evt",
            stack_bytes=sys_evt_stack,
            stack_region="Internal SRAM",
            source_desc=sys_evt_src_desc,
        ),
        "orb_net_evt": TaskBudget(
            task_name="orb_net_evt",
            stack_bytes=net_evt_stack,
            stack_region="Internal SRAM",
            source_desc="firmware/components/orb_net/orb_net_wifi.c (ORB_NET_EVT_TASK_STACK_BYTES)",
        ),
        "orb_afe_feed": TaskBudget(
            task_name="orb_afe_feed",
            stack_bytes=afe_feed_stack,
            stack_region="PSRAM",
            source_desc="firmware/components/orb_hal/orb_hal_audio.c (ORB_AFE_FEED_STACK_BYTES)",
        ),
        "orb_afe_fetch": TaskBudget(
            task_name="orb_afe_fetch",
            stack_bytes=afe_fetch_stack,
            stack_region="Internal SRAM",
            source_desc="firmware/components/orb_hal/orb_hal_audio.c (ORB_AFE_FETCH_STACK_BYTES)",
        ),
        "orb_audio_play": TaskBudget(
            task_name="orb_audio_play",
            stack_bytes=audio_play_stack,
            stack_region="PSRAM",
            source_desc="firmware/components/orb_hal/orb_hal_audio.c (ORB_AUDIO_PLAY_STACK_BYTES)",
        ),
        "lvgl": TaskBudget(
            task_name="lvgl",
            stack_bytes=lvgl_stack,
            stack_region="Internal SRAM",
            source_desc=lvgl_src_desc,
        ),
        "orb_web_httpd": TaskBudget(
            task_name="orb_web_httpd",
            stack_bytes=httpd_stack,
            stack_region="Internal SRAM",
            source_desc="firmware/components/orb_web/orb_web.c (ORB_WEB_HTTPD_STACK_BYTES)",
        ),
        "orb_frame_live": TaskBudget(
            task_name="orb_frame_live",
            stack_bytes=frame_stack,
            stack_region="PSRAM",
            source_desc="ui/apps/frame/orb_frame_live.c (FRM_WORKER_STACK_BYTES)",
        ),
        "orb_meeting_live": TaskBudget(
            task_name="orb_meeting_live",
            stack_bytes=meeting_stack,
            stack_region="PSRAM",
            source_desc="ui/apps/meeting/orb_meeting_live.c (MTG_WORKER_STACK_BYTES)",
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


_INSN_RE = re.compile(r"^\s*([0-9a-fA-F]+):\s+([0-9a-fA-F]+)\s+(.*)$")
_MOVSP_RE = re.compile(r"\bmovsp\s+a1\s*,")
_SP_ARITH_RE = re.compile(r"\b(?:sub|addi(?:\.n)?|addmi|add(?:\.n)?)\s+a1,\s*a1\b")
_UNCOND_TERM_RE = re.compile(r"^(?:j|j\.l|jx|retw|retw\.n|ret|ret\.n)\b")
_BRANCH_TARGET_RE = re.compile(
    r"^(?:j|j\.l|b[a-z0-9_.]+)\s+(?:.*,\s*)?([0-9a-fA-F]+)(?:\s+<([^+>]+)(?:\+0x[0-9a-fA-F]+)?>)?\b"
)
_MAX_INLINE_GAP_BYTES = 64
_MAX_RESYNCS_PER_FN = 16


@dataclass(frozen=True)
class _InsnLine:
    addr: int
    byte_len: int
    text: str
    raw_line: str


def _parse_insn_lines(disasm_text: str) -> list[_InsnLine]:
    out: list[_InsnLine] = []
    for line in disasm_text.splitlines():
        m = _INSN_RE.match(line)
        if not m:
            continue
        hex_bytes = m.group(2)
        if len(hex_bytes) % 2 != 0:
            continue
        out.append(
            _InsnLine(
                addr=int(m.group(1), 16),
                byte_len=len(hex_bytes) // 2,
                text=m.group(3).strip(),
                raw_line=line.strip(),
            )
        )
    return out


def _is_dyn_sp_insn(insn_text: str) -> bool:
    return bool(_MOVSP_RE.search(insn_text) or _SP_ARITH_RE.search(insn_text))


def _collect_in_fn_branch_targets(
    insns: list[_InsnLine],
    fn_sym: str,
    fn_start: int,
    fn_end: int,
) -> set[int]:
    targets: set[int] = set()
    for insn in insns:
        m = _BRANCH_TARGET_RE.match(insn.text)
        if not m:
            continue
        tgt_sym = m.group(2)
        if tgt_sym is not None and tgt_sym != fn_sym:
            continue
        tgt = int(m.group(1), 16)
        if fn_start <= tgt < fn_end:
            targets.add(tgt)
    return targets


def _find_desync_resync_target(
    insns: list[_InsnLine],
    fn_sym: str,
    fn_start: int,
    fn_end: int,
    hit_addrs: set[int],
    min_gap_start: int,
) -> tuple[int, int] | None:
    """Find the earliest unconditional-jump inline padding/literal gap that caused
    objdump instruction desynchronization at or before a dynamic-SP hit.

    Returns `(gap_start, next_target)` only when:
      1. An unconditional jump/terminator (`j`, `retw.n`, etc.) ends at `gap_start`.
      2. A reachable in-function branch target `next_target` lies strictly ahead within
         `_MAX_INLINE_GAP_BYTES` (`gap_start < next_target <= gap_start + 64`).
      3. No in-function branch targets any address inside `[gap_start, next_target)`
         (proving `[gap_start, next_target)` is unreachable alignment/literal filler).
      4. `next_target` is missing from objdump's decoded instruction start addresses
         (proving objdump stepped over `next_target` and desynchronized) OR a hit
         fell strictly inside the unreachable filler `[gap_start, next_target)`.
      5. At least one dynamic-SP hit lies at or after `gap_start`.
    """
    decoded_addrs = {i.addr for i in insns}
    branch_targets = _collect_in_fn_branch_targets(insns, fn_sym, fn_start, fn_end)
    if not branch_targets:
        return None

    earliest_hit = min(hit_addrs)
    best: tuple[int, int] | None = None
    for insn in insns:
        if not _UNCOND_TERM_RE.match(insn.text):
            continue
        gap_start = insn.addr + insn.byte_len
        if gap_start < min_gap_start:
            continue
        if gap_start > earliest_hit:
            break

        # Earliest reachable branch target strictly after the unreachable gap start.
        cands = [t for t in branch_targets if gap_start < t <= gap_start + _MAX_INLINE_GAP_BYTES]
        if not cands:
            continue
        next_target = min(cands)

        # Ensure nothing branches into [gap_start, next_target); otherwise it's live code!
        if any(gap_start <= t < next_target for t in branch_targets):
            continue

        desynced = (next_target not in decoded_addrs) or any(
            gap_start <= h < next_target for h in hit_addrs
        )
        if desynced:
            best = (gap_start, next_target)
    return best


def _scan_function_dyn_sp(
    fn_sym: str,
    fn_start: int,
    insns: list[_InsnLine],
    resync_fn: Callable[[int, int], str] | None,
) -> list[str]:
    """Scan an audited function for dynamic SP adjustments, resynchronizing ONLY
    across provably unreachable unconditional-jump filler/literal gaps via `resync_fn`."""
    cur_insns = list(insns)
    if not cur_insns:
        return []
    fn_end = max(i.addr + max(i.byte_len, 1) for i in cur_insns)

    min_gap_start = fn_start
    for _ in range(_MAX_RESYNCS_PER_FN):
        hits = [i for i in cur_insns if _is_dyn_sp_insn(i.text)]
        if not hits:
            return []
        if resync_fn is None:
            return [f"{fn_sym}: {h.raw_line}" for h in hits]

        hit_addrs = {h.addr for h in hits}
        gap = _find_desync_resync_target(
            cur_insns, fn_sym, fn_start, fn_end, hit_addrs, min_gap_start
        )
        if gap is None:
            return [f"{fn_sym}: {h.raw_line}" for h in hits]

        gap_start, next_target = gap
        resync_text = resync_fn(next_target, fn_end)
        resync_insns = [
            i for i in _parse_insn_lines(resync_text) if next_target <= i.addr < fn_end
        ]
        # Fail-closed: re-disassembly MUST cleanly start at the exact jump target address.
        if not resync_insns or resync_insns[0].addr != next_target:
            return [f"{fn_sym}: {h.raw_line}" for h in hits]

        prefix = [i for i in cur_insns if i.addr < gap_start]
        cur_insns = prefix + resync_insns
        min_gap_start = next_target

    # Exhausted resync cap: fail-closed with any remaining hits.
    return [f"{fn_sym}: {h.raw_line}" for h in cur_insns if _is_dyn_sp_insn(h.text)]


_SYMTAB_FN_RE = re.compile(
    r"^([0-9a-fA-F]+)\s+\S+\s+F\s+\S+\s+([0-9a-fA-F]+)\s+(?:\.\S+\s+)?(\S+)\s*$"
)


def parse_symtab_fn_sizes(symtab_text: str) -> dict[tuple[int, str], int]:
    """Parse `objdump -t` output into `{(start_addr, exact_sym): st_size}` for ELF functions."""
    sizes: dict[tuple[int, str], int] = {}
    for line in symtab_text.splitlines():
        m = _SYMTAB_FN_RE.match(line)
        if not m:
            continue
        addr = int(m.group(1), 16)
        size = int(m.group(2), 16)
        sym = m.group(3)
        if size > 0:
            sizes[(addr, sym)] = size
    return sizes


def parse_disassembly_text(
    disasm_text: str,
    audited_symbols: set[str],
    *,
    resync_fn: Callable[[int, int], str] | None = None,
    sym_sizes: dict[tuple[int, str], int] | None = None,
) -> ElfAuditData:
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

    fn_re = re.compile(r"^([0-9a-fA-F]+) <([^>]+)>:")
    entry_re = re.compile(r"\bentry\s+a1,\s+(0x[0-9a-fA-F]+|\d+)\b")

    cur_sym: str | None = None
    cur_canon: str | None = None
    cur_fn_start: int = 0
    cur_fn_end: int | None = None
    seen_entry = False
    cur_audited_insns: list[_InsnLine] = []

    def flush_cur_fn() -> None:
        if (
            cur_sym
            and cur_canon
            and cur_canon in audited_symbols
            and cur_canon not in ALLOWED_VENDOR_DYN_SP
            and cur_audited_insns
        ):
            dyn_adjust.extend(
                _scan_function_dyn_sp(cur_sym, cur_fn_start, cur_audited_insns, resync_fn)
            )

    for line in disasm_text.splitlines():
        m = fn_re.match(line)
        if m:
            flush_cur_fn()
            cur_fn_start = int(m.group(1), 16)
            cur_sym = m.group(2)
            cur_canon = canonical_name(cur_sym)
            cur_sz = sym_sizes.get((cur_fn_start, cur_sym), 0) if sym_sizes else 0
            cur_fn_end = (cur_fn_start + cur_sz) if cur_sz > 0 else None
            disassembled_fns.setdefault(cur_canon, []).append(cur_sym)
            seen_entry = False
            cur_audited_insns = []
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
            im = _INSN_RE.match(line)
            if im and len(im.group(2)) % 2 == 0:
                insn_addr = int(im.group(1), 16)
                # Stop at ELF st_size boundary so trailing Xtensa .literal pools between
                # functions are never mistaken for executable instructions of the prior fn.
                if cur_fn_end is not None and insn_addr >= cur_fn_end:
                    continue
                cur_audited_insns.append(
                    _InsnLine(
                        addr=insn_addr,
                        byte_len=len(im.group(2)) // 2,
                        text=im.group(3).strip(),
                        raw_line=line.strip(),
                    )
                )

    flush_cur_fn()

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

    def _resync_range(start_addr: int, stop_addr: int) -> str:
        rproc = subprocess.run(
            [
                objdump,
                "-d",
                f"--start-address=0x{start_addr:x}",
                f"--stop-address=0x{stop_addr:x}",
                elf_path,
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if rproc.returncode != 0:
            return ""
        return rproc.stdout

    sym_sizes: dict[tuple[int, str], int] = {}
    tproc = subprocess.run(
        [objdump, "-t", elf_path],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    if tproc.returncode == 0 and tproc.stdout:
        sym_sizes = parse_symtab_fn_sizes(tproc.stdout)

    return parse_disassembly_text(
        proc.stdout, audited_symbols, resync_fn=_resync_range, sym_sizes=sym_sizes
    )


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
