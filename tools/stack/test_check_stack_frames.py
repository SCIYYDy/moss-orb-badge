#!/usr/bin/env python3
"""Unit and negative-regression tests for tools/stack/check_stack_frames.py."""

from __future__ import annotations

import os
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[1]
CHECKER_SCRIPT = SCRIPT_DIR / "check_stack_frames.py"

sys.path.insert(0, str(SCRIPT_DIR))
import check_stack_frames as csf  # noqa: E402


def _all_non_inlined_symbols() -> list[str]:
    syms = set(csf.REQUIRED_TASK_ENTRIES) | set(csf.FUNCTION_LIMITS.keys())
    for spec in csf.CALL_CHAINS:
        syms.update(spec.chain)
    return sorted(s for s in syms if s not in csf.ALLOWED_INLINED)


def _build_synthetic_disassembly(
    *,
    omit: set[str] | None = None,
    no_entry: set[str] | None = None,
    extra_insns: dict[str, list[str]] | None = None,
    raw_fn_bodies: dict[str, tuple[str, int, list[str]]] | None = None,
    frame_overrides: dict[str, int] | None = None,
) -> str:
    omit = omit or set()
    no_entry = no_entry or set()
    extra_insns = extra_insns or {}
    raw_fn_bodies = raw_fn_bodies or {}
    frame_overrides = frame_overrides or {}

    lines = [
        "",
        "dummy.elf:     file format elf32-xtensa-le",
        "",
        "",
        "Disassembly of section .flash.text:",
        "",
    ]
    addr = 0x42000000
    for sym in _all_non_inlined_symbols():
        if sym in omit:
            continue
        if sym in raw_fn_bodies:
            exact_sym, start_addr, body_lines = raw_fn_bodies[sym]
            lines.append(f"{start_addr:08x} <{exact_sym}>:")
            lines.extend(body_lines)
            lines.append("")
            continue
        lines.append(f"{addr:08x} <{sym}>:")
        if sym not in no_entry:
            sz = frame_overrides.get(sym, 64)
            lines.append(f"{addr:x}:\t008136        \tentry\ta1, {sz}")
            addr += 3
        for insn in extra_insns.get(sym, []):
            lines.append(f"{addr:x}:\t000000        \t{insn}")
            addr += 3
        lines.append(f"{addr:x}:\tf01d      \tretw.n")
        lines.append("")
        addr += 4
    return "\n".join(lines)


def _write_mock_objdump(
    path: Path,
    *,
    i_out: str,
    f_out: str,
    d_out: str,
    resync_map: dict[str, str] | None = None,
    rc_i: int = 0,
    rc_f: int = 0,
    rc_d: int = 0,
) -> None:
    i_file = path.parent / f"{path.name}_i.txt"
    f_file = path.parent / f"{path.name}_f.txt"
    d_file = path.parent / f"{path.name}_d.txt"
    i_file.write_text(i_out, encoding="utf-8")
    f_file.write_text(f_out, encoding="utf-8")
    d_file.write_text(d_out, encoding="utf-8")

    resync_files: dict[str, str] = {}
    for idx, (start_hex, text) in enumerate((resync_map or {}).items()):
        rf = path.parent / f"{path.name}_r{idx}.txt"
        rf.write_text(text, encoding="utf-8")
        resync_files[start_hex.lower()] = str(rf)

    script = f"""#!/usr/bin/env python3
import sys
arg = sys.argv[1] if len(sys.argv) > 1 else ""
if arg == "-i":
    sys.stdout.write(open({str(i_file)!r}, encoding="utf-8").read())
    sys.exit({rc_i})
if arg == "-f":
    sys.stdout.write(open({str(f_file)!r}, encoding="utf-8").read())
    sys.exit({rc_f})
if arg == "-d":
    resync_files = {resync_files!r}
    for a in sys.argv[2:]:
        if a.startswith("--start-address="):
            key = a.split("=", 1)[1].lower()
            if key in resync_files:
                sys.stdout.write(open(resync_files[key], encoding="utf-8").read())
                sys.exit(0)
            sys.exit(1)
    sys.stdout.write(open({str(d_file)!r}, encoding="utf-8").read())
    sys.exit({rc_d})
sys.exit(2)
"""
    path.write_text(script, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)


class StackAuditHardeningTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp_dir = Path(self._tmp.name)
        self.dummy_elf = self.tmp_dir / "orb_badge.elf"
        self.dummy_elf.write_bytes(b"\x7fELFdummy")

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def _run_cli(
        self,
        *,
        objdump_path: Path | str,
        repo_root: Path = REPO_ROOT,
        sdkconfig: Path | None = None,
    ) -> subprocess.CompletedProcess[str]:
        cmd = [
            sys.executable,
            str(CHECKER_SCRIPT),
            "--elf",
            str(self.dummy_elf),
            "--objdump",
            str(objdump_path),
            "--repo-root",
            str(repo_root),
        ]
        if sdkconfig is not None:
            cmd.extend(["--sdkconfig", str(sdkconfig)])
        return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def _valid_i(self) -> str:
        return "BFD header file version\nelf32-xtensa-le\n  xtensa\n"

    def _valid_f(self) -> str:
        return "dummy.elf:     file format elf32-xtensa-le\narchitecture: xtensa, flags 0x00000112:\n"

    def test_rejects_usr_bin_true_empty_output(self) -> None:
        true_bin = "/usr/bin/true" if os.path.exists("/usr/bin/true") else shutil.which("true")
        self.assertIsNotNone(true_bin)
        res = self._run_cli(objdump_path=true_bin)
        self.assertNotEqual(res.returncode, 0, msg=f"stdout={res.stdout}\nstderr={res.stderr}")
        self.assertIn("not a valid Xtensa binutils objdump", res.stderr)

    def test_rejects_non_xtensa_objdump(self) -> None:
        mock = self.tmp_dir / "bad_objdump"
        _write_mock_objdump(
            mock,
            i_out="elf64-x86-64\n  i386:x86-64\n",
            f_out="dummy.elf: file format elf64-x86-64\narchitecture: i386:x86-64\n",
            d_out="",
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("not a valid Xtensa binutils objdump", res.stderr)

    def test_rejects_empty_disassembly_with_xtensa_headers(self) -> None:
        mock = self.tmp_dir / "empty_disasm_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out="",
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("empty disassembly output", res.stderr)

    def test_passes_valid_synthetic_xtensa_disassembly(self) -> None:
        mock = self.tmp_dir / "good_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertEqual(res.returncode, 0, msg=f"stdout={res.stdout}\nstderr={res.stderr}")
        self.assertIn("STACK AUDIT PASSED", res.stdout)

    def test_rejects_missing_non_allowlisted_symbol(self) -> None:
        mock = self.tmp_dir / "missing_sym_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(omit={"on_live_state"}),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Missing required symbol 'on_live_state'", res.stderr)

    def test_rejects_missing_required_task_entry(self) -> None:
        mock = self.tmp_dir / "missing_entry_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(omit={"ws_tx_task_fn"}),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Required task entry check failed", res.stderr)

    def test_rejects_present_symbol_without_entry_prologue(self) -> None:
        mock = self.tmp_dir / "no_entry_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(no_entry={"on_live_state"}),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Unrecognized stack frame prologue", res.stderr)

    def test_rejects_late_movsp_dynamic_sp_beyond_12_insns(self) -> None:
        mock = self.tmp_dir / "late_movsp_objdump"
        filler = ["mov.n\ta8, a2"] * 20 + ["movsp\ta1, a8"]
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(extra_insns={"on_live_state": filler}),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Dynamic SP adjustment in audited function", res.stderr)
        self.assertIn("movsp", res.stderr)

    def test_rejects_late_direct_sp_arith_beyond_12_insns(self) -> None:
        mock = self.tmp_dir / "late_addi_objdump"
        filler = ["mov.n\ta8, a2"] * 20 + ["addi\ta1, a1, -128"]
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(extra_insns={"on_live_state": filler}),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Dynamic SP adjustment in audited function", res.stderr)
        self.assertIn("addi", res.stderr)

    def test_reads_task_stack_size_from_source_and_fails_when_reduced(self) -> None:
        fake_repo = self.tmp_dir / "repo"
        (fake_repo / "ui/apps/moss").mkdir(parents=True)
        (fake_repo / "ui/apps/frame").mkdir(parents=True)
        (fake_repo / "ui/apps/meeting").mkdir(parents=True)
        (fake_repo / "firmware/components/orb_net").mkdir(parents=True)
        (fake_repo / "firmware/components/orb_hal").mkdir(parents=True)
        (fake_repo / "firmware/components/orb_web").mkdir(parents=True)
        (fake_repo / "firmware/managed_components/espressif__esp_websocket_client").mkdir(parents=True)
        (fake_repo / "firmware/managed_components/espressif__esp_lvgl_adapter/include").mkdir(parents=True)

        shutil.copy2(REPO_ROOT / "ui/apps/moss/orb_moss_live.c", fake_repo / "ui/apps/moss/orb_moss_live.c")
        shutil.copy2(REPO_ROOT / "ui/apps/frame/orb_frame_live.c", fake_repo / "ui/apps/frame/orb_frame_live.c")
        shutil.copy2(REPO_ROOT / "ui/apps/meeting/orb_meeting_live.c", fake_repo / "ui/apps/meeting/orb_meeting_live.c")
        shutil.copy2(REPO_ROOT / "firmware/components/orb_net/orb_net_wifi.c", fake_repo / "firmware/components/orb_net/orb_net_wifi.c")
        shutil.copy2(REPO_ROOT / "firmware/components/orb_hal/orb_hal_audio.c", fake_repo / "firmware/components/orb_hal/orb_hal_audio.c")
        shutil.copy2(REPO_ROOT / "firmware/components/orb_hal/orb_hal_display.c", fake_repo / "firmware/components/orb_hal/orb_hal_display.c")
        shutil.copy2(REPO_ROOT / "firmware/components/orb_web/orb_web.c", fake_repo / "firmware/components/orb_web/orb_web.c")
        shutil.copy2(
            REPO_ROOT / "firmware/managed_components/espressif__esp_lvgl_adapter/include/esp_lv_adapter.h",
            fake_repo / "firmware/managed_components/espressif__esp_lvgl_adapter/include/esp_lv_adapter.h",
        )
        ws_c = fake_repo / "firmware/components/orb_net/orb_net_ws.c"
        ws_txt = (REPO_ROOT / "firmware/components/orb_net/orb_net_ws.c").read_text(encoding="utf-8")
        # Shrink ORB_WS_TX_TASK_STACK below WS TX worst-case static+reserve (640+2560=3200 B).
        ws_txt = ws_txt.replace("#define ORB_WS_TX_TASK_STACK        5120U", "#define ORB_WS_TX_TASK_STACK        3072U")
        ws_c.write_text(ws_txt, encoding="utf-8")
        shutil.copy2(REPO_ROOT / "firmware/sdkconfig.defaults", fake_repo / "firmware/sdkconfig.defaults")

        mock = self.tmp_dir / "good_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(),
        )
        res = self._run_cli(
            objdump_path=mock,
            repo_root=fake_repo,
            sdkconfig=fake_repo / "firmware/sdkconfig.defaults",
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("task stack 3072 B", res.stderr)

    def test_resyncs_j_skipped_inline_literal_desync_false_positive(self) -> None:
        """Real ESP32-S3 byte pattern from flush_playback_and_enqueue_acks$constprop$0:
        `420be11d: j 420be124` jumps over 4-byte inline padding `420be120..420be123`
        (`00 31 e6 12`), causing sequential objdump to desynchronize and decode
        `420be123: d4c112` as a bogus `addi a1, a1, -44` straddling real `420be124: l32r a12`.
        """
        desync_body = [
            "420be118:\t12ea21        \tl32r\ta2, 42082cc0",
            "420be11b:\t699c      \tbeqz.n\ta9, 420be135 <flush_playback_and_enqueue_acks$constprop$0+0x79>",
            "420be11d:\t0000c6        \tj\t420be124 <flush_playback_and_enqueue_acks$constprop$0+0x68>",
            "420be120:\te63100        \tee.ldf.64.xp\tf3, f14, a0, a1",
            "420be123:\td4c112        \taddi\ta1, a1, -44",
            "420be126:\te7a112        \tmovi\ta1, 0x1e7",
            "420be129:\t02dd12        \taddmi\ta1, a13, 0x200",
            "420be12c:\t50a0b2        \tmovi\ta11, 80",
            "420be12f:\t12aa81        \tl32r\ta8, 42082bd8",
            "420be132:\t0008e0        \tcallx8\ta8",
            "420be135:\tf01d      \tretw.n",
        ]
        fn_body = [
            "420be0bc:\t008136        \tentry\ta1, 64",
            *desync_body,
        ]
        disasm = _build_synthetic_disassembly(
            raw_fn_bodies={
                "flush_playback_and_enqueue_acks": (
                    "flush_playback_and_enqueue_acks$constprop$0",
                    0x420BE0BC,
                    fn_body,
                )
            }
        )

        # Without resync_fn (pre-fix behavior / fail-closed), bogus addi a1 is flagged.
        no_resync = csf.parse_disassembly_text(disasm, {"flush_playback_and_enqueue_acks"})
        self.assertEqual(len(no_resync.dyn_adjust), 1)
        self.assertIn("420be123", no_resync.dyn_adjust[0])

        # With resync at jump target 0x420be124, real instructions contain no dynamic SP adjust.
        true_resync = "\n".join(
            [
                "dummy.elf:     file format elf32-xtensa-le",
                "Disassembly of section .flash.text:",
                "420be124 <flush_playback_and_enqueue_acks$constprop$0+0x68>:",
                "420be124:\t12d4c1        \tl32r\ta12, 42082c74",
                "420be127:\t12e7a1        \tl32r\ta10, 42082cc4",
                "420be12a:\t02dd      \tmov.n\ta13, a2",
                "420be12c:\t50a0b2        \tmovi\ta11, 80",
                "420be12f:\t12aa81        \tl32r\ta8, 42082bd8",
                "420be132:\t0008e0        \tcallx8\ta8",
                "420be135:\tf01d      \tretw.n",
            ]
        )
        mock = self.tmp_dir / "resync_ok_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=disasm,
            resync_map={"0x420be124": true_resync},
        )
        res = self._run_cli(objdump_path=mock)
        self.assertEqual(res.returncode, 0, msg=f"stdout={res.stdout}\nstderr={res.stderr}")
        self.assertIn("STACK AUDIT PASSED", res.stdout)

    def test_still_rejects_real_addi_a1_after_j_resync(self) -> None:
        """If a real `addi a1, a1, -128` exists in the resynchronized code after a `j` gap,
        the audit MUST still fail (no silent ignoring of dynamic SP adjustments)."""
        fn_body = [
            "420be0bc:\t008136        \tentry\ta1, 64",
            "420be11d:\t0000c6        \tj\t420be124 <flush_playback_and_enqueue_acks$constprop$0+0x68>",
            "420be120:\te63100        \tee.ldf.64.xp\tf3, f14, a0, a1",
            "420be123:\td4c112        \taddi\ta1, a1, -44",
            "420be126:\te7a112        \tmovi\ta1, 0x1e7",
            "420be129:\t02dd12        \taddmi\ta1, a13, 0x200",
            "420be12c:\t80c112        \taddi\ta1, a1, -128",
            "420be12f:\tf01d      \tretw.n",
        ]
        disasm = _build_synthetic_disassembly(
            raw_fn_bodies={
                "flush_playback_and_enqueue_acks": (
                    "flush_playback_and_enqueue_acks$constprop$0",
                    0x420BE0BC,
                    fn_body,
                )
            }
        )
        resync_with_real_addi = "\n".join(
            [
                "dummy.elf:     file format elf32-xtensa-le",
                "Disassembly of section .flash.text:",
                "420be124 <flush_playback_and_enqueue_acks$constprop$0+0x68>:",
                "420be124:\t12d4c1        \tl32r\ta12, 42082c74",
                "420be127:\t12e7a1        \tl32r\ta10, 42082cc4",
                "420be12a:\t02dd      \tmov.n\ta13, a2",
                "420be12c:\t80c112        \taddi\ta1, a1, -128",
                "420be12f:\tf01d      \tretw.n",
            ]
        )
        mock = self.tmp_dir / "resync_real_addi_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=disasm,
            resync_map={"0x420be124": resync_with_real_addi},
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Dynamic SP adjustment in audited function", res.stderr)
        self.assertIn("420be12c", res.stderr)

    def test_still_rejects_reachable_addi_a1_inside_j_span_when_branch_targets_it(self) -> None:
        """If another branch targets the bytes after `j`, they are live code (not unreachable
        filler) and any `addi a1, a1` inside MUST fail the audit."""
        fn_body = [
            "420be0bc:\t008136        \tentry\ta1, 64",
            "420be0bf:\t000016        \tbeqz\ta9, 420be0c5 <flush_playback_and_enqueue_acks+0x9>",
            "420be0c2:\t0000c6        \tj\t420be0c8 <flush_playback_and_enqueue_acks+0xc>",
            "420be0c5:\td4c112        \taddi\ta1, a1, -44",
            "420be0c8:\tf01d      \tretw.n",
        ]
        disasm = _build_synthetic_disassembly(
            raw_fn_bodies={
                "flush_playback_and_enqueue_acks": (
                    "flush_playback_and_enqueue_acks",
                    0x420BE0BC,
                    fn_body,
                )
            }
        )
        mock = self.tmp_dir / "reachable_addi_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=disasm,
            resync_map={"0x420be0c8": "420be0c8:\tf01d      \tretw.n\n"},
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("Dynamic SP adjustment in audited function", res.stderr)
        self.assertIn("420be0c5", res.stderr)

    def test_rejects_psram_stack_disabled_in_sdkconfig(self) -> None:
        bad_sdk = self.tmp_dir / "sdkconfig"
        bad_sdk.write_text("# CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM is not set\n", encoding="utf-8")
        mock = self.tmp_dir / "good_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(),
        )
        res = self._run_cli(objdump_path=mock, sdkconfig=bad_sdk)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM", res.stderr)

    def test_rejects_bloated_sys_evt_net_event_handler(self) -> None:
        """Regression guard: putting large structs (e.g. wifi_ap_record_t) back onto
        sys_evt's net_event_handler must fail the stack audit."""
        mock = self.tmp_dir / "sys_evt_bloat_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(frame_overrides={"net_event_handler": 400}),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("net_event_handler", res.stderr)

    def test_rejects_undersized_afe_feed_stack_for_esp_sr_aec(self) -> None:
        """Regression guard: shrinking ORB_AFE_FEED_STACK_BYTES back to 4096 B must
        fail the stack audit against ESP-SR AEC's 2672 B dios_ssp_aec_res_process frame."""
        fake_repo = self.tmp_dir / "repo_afe"
        (fake_repo / "ui/apps/moss").mkdir(parents=True)
        (fake_repo / "ui/apps/frame").mkdir(parents=True)
        (fake_repo / "ui/apps/meeting").mkdir(parents=True)
        (fake_repo / "firmware/components/orb_net").mkdir(parents=True)
        (fake_repo / "firmware/components/orb_hal").mkdir(parents=True)
        (fake_repo / "firmware/components/orb_web").mkdir(parents=True)
        (fake_repo / "firmware/managed_components/espressif__esp_websocket_client").mkdir(parents=True)
        (fake_repo / "firmware/managed_components/espressif__esp_lvgl_adapter/include").mkdir(parents=True)

        shutil.copy2(REPO_ROOT / "ui/apps/moss/orb_moss_live.c", fake_repo / "ui/apps/moss/orb_moss_live.c")
        shutil.copy2(REPO_ROOT / "ui/apps/frame/orb_frame_live.c", fake_repo / "ui/apps/frame/orb_frame_live.c")
        shutil.copy2(REPO_ROOT / "ui/apps/meeting/orb_meeting_live.c", fake_repo / "ui/apps/meeting/orb_meeting_live.c")
        shutil.copy2(REPO_ROOT / "firmware/components/orb_net/orb_net_wifi.c", fake_repo / "firmware/components/orb_net/orb_net_wifi.c")
        shutil.copy2(REPO_ROOT / "firmware/components/orb_net/orb_net_ws.c", fake_repo / "firmware/components/orb_net/orb_net_ws.c")
        shutil.copy2(REPO_ROOT / "firmware/components/orb_hal/orb_hal_display.c", fake_repo / "firmware/components/orb_hal/orb_hal_display.c")
        shutil.copy2(REPO_ROOT / "firmware/components/orb_web/orb_web.c", fake_repo / "firmware/components/orb_web/orb_web.c")
        shutil.copy2(
            REPO_ROOT / "firmware/managed_components/espressif__esp_lvgl_adapter/include/esp_lv_adapter.h",
            fake_repo / "firmware/managed_components/espressif__esp_lvgl_adapter/include/esp_lv_adapter.h",
        )
        audio_txt = (REPO_ROOT / "firmware/components/orb_hal/orb_hal_audio.c").read_text(encoding="utf-8")
        audio_txt = audio_txt.replace("#define ORB_AFE_FEED_STACK_BYTES     8192U", "#define ORB_AFE_FEED_STACK_BYTES     4096U")
        (fake_repo / "firmware/components/orb_hal/orb_hal_audio.c").write_text(audio_txt, encoding="utf-8")
        shutil.copy2(REPO_ROOT / "firmware/sdkconfig.defaults", fake_repo / "firmware/sdkconfig.defaults")

        mock = self.tmp_dir / "afe_feed_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(frame_overrides={"dios_ssp_aec_res_process": 2672}),
        )
        res = self._run_cli(
            objdump_path=mock,
            repo_root=fake_repo,
            sdkconfig=fake_repo / "firmware/sdkconfig.defaults",
        )
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("orb_afe_feed", res.stderr)
        self.assertIn("task stack 4096 B", res.stderr)

    def test_ignores_trailing_literal_pool_bytes_beyond_elf_st_size(self) -> None:
        """Trailing Xtensa .literal pool data after `sym_start + st_size` (e.g. a DRAM pointer
        0x3fcb112a whose low 16 bits decode as `add.n a1, a1, a2`) must not trigger a false
        positive, while a real dynamic SP instruction inside `[sym_start, sym_start + st_size)`
        must still fail."""
        symtab = "420c0dbc l     F .flash.text\t00000020 on_live_emotion\n"
        sizes = csf.parse_symtab_fn_sizes(symtab)
        self.assertEqual(sizes, {(0x420C0DBC, "on_live_emotion"): 0x20})

        disasm_trailing_pool = "\n".join(
            [
                "dummy.elf:     file format elf32-xtensa-le",
                "Disassembly of section .flash.text:",
                "420c0dbc <on_live_emotion>:",
                "420c0dbc:\t00a136        \tentry\ta1, 80",
                "420c0dd8:\tf01d      \tretw.n",
                "420c15f0:\t112a      \tadd.n\ta1, a1, a2",
            ]
        )
        ok_data = csf.parse_disassembly_text(
            disasm_trailing_pool, {"on_live_emotion"}, sym_sizes=sizes
        )
        self.assertEqual(ok_data.dyn_adjust, [])

        disasm_in_body = "\n".join(
            [
                "dummy.elf:     file format elf32-xtensa-le",
                "Disassembly of section .flash.text:",
                "420c0dbc <on_live_emotion>:",
                "420c0dbc:\t00a136        \tentry\ta1, 80",
                "420c0dc4:\t112a      \tadd.n\ta1, a1, a2",
                "420c0dd8:\tf01d      \tretw.n",
            ]
        )
        bad_data = csf.parse_disassembly_text(
            disasm_in_body, {"on_live_emotion"}, sym_sizes=sizes
        )
        self.assertEqual(len(bad_data.dyn_adjust), 1)
        self.assertIn("420c0dc4", bad_data.dyn_adjust[0])

    def test_rejects_bloated_frame_media_write_frames_on_lvgl_stack(self) -> None:
        """Regression guard: putting large metadata/copy buffers back onto
        orb_media_write_frames's LVGL stack frame must fail the stack audit."""
        mock = self.tmp_dir / "frame_media_bloat_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(frame_overrides={"orb_media_write_frames": 4096}),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("orb_media_write_frames", res.stderr)

    def test_rejects_bloated_svc_imagegen_generate_on_frame_worker_stack(self) -> None:
        """Regression guard: placing prompt_buf/auth_val/key_buf back onto
        svc_imagegen_generate's stack frame must fail the stack audit."""
        mock = self.tmp_dir / "frame_imagegen_bloat_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(frame_overrides={"svc_imagegen_generate": 2240}),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("svc_imagegen_generate", res.stderr)

    def test_rejects_bloated_mtg_worker_loop_on_meeting_worker_stack(self) -> None:
        """Regression guard: inlining summary/PCM buffers back onto mtg_worker_loop
        (previously 5,024 B on 8 KiB PSRAM stack) must fail the stack audit."""
        mock = self.tmp_dir / "mtg_worker_bloat_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(frame_overrides={"mtg_worker_loop": 5024}),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("mtg_worker_loop", res.stderr)

    def test_rejects_bloated_svc_asr_rt_start_on_meeting_worker_stack(self) -> None:
        """Regression guard: placing url/kt_enc/auth_val/key_buf back onto
        svc_asr_rt_start (previously 2,048 B) must fail the stack audit."""
        mock = self.tmp_dir / "asr_rt_bloat_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(frame_overrides={"svc_asr_rt_start": 2048}),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("svc_asr_rt_start", res.stderr)

    def test_rejects_bloated_scan_notes_sorted_on_lvgl_stack(self) -> None:
        """Regression guard: placing dir_path[512]+full[640] back onto
        scan_notes_sorted (previously 1,312 B on LVGL SRAM stack) must fail."""
        mock = self.tmp_dir / "scan_notes_bloat_objdump"
        _write_mock_objdump(
            mock,
            i_out=self._valid_i(),
            f_out=self._valid_f(),
            d_out=_build_synthetic_disassembly(frame_overrides={"scan_notes_sorted": 1312}),
        )
        res = self._run_cli(objdump_path=mock)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("scan_notes_sorted", res.stderr)


if __name__ == "__main__":
    unittest.main()
