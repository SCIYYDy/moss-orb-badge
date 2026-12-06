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
    frame_overrides: dict[str, int] | None = None,
) -> str:
    omit = omit or set()
    no_entry = no_entry or set()
    extra_insns = extra_insns or {}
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
        (fake_repo / "firmware/components/orb_net").mkdir(parents=True)
        (fake_repo / "firmware/managed_components/espressif__esp_websocket_client").mkdir(parents=True)

        shutil.copy2(REPO_ROOT / "ui/apps/moss/orb_moss_live.c", fake_repo / "ui/apps/moss/orb_moss_live.c")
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


if __name__ == "__main__":
    unittest.main()
