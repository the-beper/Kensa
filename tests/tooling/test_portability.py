# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""The ELF checks of build/ci/portability.sh, run against a readelf that prints what the real one prints for a static musl binary, a dynamic one and a misaligned aarch64 one."""

from __future__ import annotations

import os
from pathlib import Path
import stat
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "build/ci/portability.sh"

HEADER = """ELF Header:
  Class:                             ELF64
  Type:                              DYN (Position-Independent Executable file)
  Machine:                           {machine}
"""
PROGRAM = """Program Headers:
  Type           Offset   VirtAddr           PhysAddr           FileSiz  MemSiz   Flg Align
{interp}  LOAD           0x000000 0x0000000000000000 0x0000000000000000 0x000a48 0x000a48 R   {align}
  LOAD           0x000a50 0x0000000000010a50 0x0000000000010a50 0x03c0b4 0x03c0b4 R E {align}
  DYNAMIC        0x04aaf0 0x000000000005aaf0 0x000000000005aaf0 0x000100 0x000100 RW  0x8
"""
INTERP = "  INTERP         0x000238 0x0000000000000238 0x0000000000000238 0x00001c 0x00001c R   0x1\n"
DYNAMIC = """Dynamic section at offset 0x4aaf0 contains 6 entries:
  Tag        Type                         Name/Value
{needed}  0x000000000000001e (FLAGS)                 STATIC_TLS
  0x0000000000000000 (NULL)                0x0
"""
NEEDED = " 0x0000000000000001 (NEEDED)                     Shared library: [libc.so.6]\n"

FAKE_READELF = """#!/bin/sh
case "$1" in
    -hW) cat "$FAKE_DIR/header" ;;
    -lW) cat "$FAKE_DIR/program" ;;
    -dW) cat "$FAKE_DIR/dynamic" ;;
    *) exit 2 ;;
esac
"""


class ElfChecks(unittest.TestCase):
    def check(self, *, machine: str = "AArch64", align: str = "0x10000", interp: bool = False, needed: bool = False) -> subprocess.CompletedProcess[str]:
        with tempfile.TemporaryDirectory() as directory:
            fake = Path(directory)
            (fake / "header").write_text(HEADER.format(machine=machine), encoding="utf-8")
            (fake / "program").write_text(PROGRAM.format(interp=INTERP if interp else "", align=align), encoding="utf-8")
            (fake / "dynamic").write_text(DYNAMIC.format(needed=NEEDED if needed else ""), encoding="utf-8")
            readelf = fake / "readelf"
            readelf.write_text(FAKE_READELF, encoding="utf-8")
            readelf.chmod(readelf.stat().st_mode | stat.S_IXUSR)
            helper = fake / "kensa-helper"
            helper.write_bytes(b"")
            env = {"PATH": f"{fake}:{os.environ['PATH']}", "FAKE_DIR": str(fake)}
            return subprocess.run([str(SCRIPT), "elf", str(helper)], env=env, capture_output=True, text=True, check=False)

    def test_a_static_binary_with_64_kib_segments_passes_on_aarch64(self) -> None:
        result = self.check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("aligned to 64 KiB", result.stdout)

    def test_a_static_x86_64_binary_needs_no_special_alignment(self) -> None:
        result = self.check(machine="Advanced Micro Devices X86-64", align="0x1000")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("64 KiB", result.stdout)

    def test_an_aarch64_binary_with_4_kib_segments_fails(self) -> None:
        result = self.check(align="0x1000")
        self.assertEqual(result.returncode, 1)
        self.assertIn("0x1000", result.stderr)

    def test_a_program_interpreter_fails(self) -> None:
        result = self.check(interp=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("interpreter", result.stderr)

    def test_a_shared_library_fails(self) -> None:
        result = self.check(needed=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("libc.so.6", result.stderr)

    def test_a_missing_helper_or_a_wrong_command_is_a_usage_error(self) -> None:
        for args in (["elf", "/nonexistent/kensa-helper"], ["elf"], ["other", "x"], []):
            with self.subTest(args=args):
                result = subprocess.run([str(SCRIPT), *args], capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, 2)


if __name__ == "__main__":
    unittest.main()
