# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""The ELF checks of build/ci/portability.sh, run against a readelf that prints what the real one prints for a static musl binary, a dynamic one and a misaligned aarch64 one."""

from __future__ import annotations

import os
from pathlib import Path
import re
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

    def test_a_wrong_command_is_a_usage_error_and_a_missing_file_is_named(self) -> None:
        for args in (["elf"], ["other", "x"], []):
            with self.subTest(args=args):
                result = subprocess.run([str(SCRIPT), *args], capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, 2)
        for mode in ("elf", "run"):
            with self.subTest(mode=mode):
                result = subprocess.run([str(SCRIPT), mode, "/nonexistent/kensa-helper"], capture_output=True, text=True, check=False)
                self.assertEqual(result.returncode, 1)
                self.assertIn("no such file: /nonexistent/kensa-helper", result.stderr)


FAKE_PODMAN = """#!/bin/sh
echo "$*" >>"$FAKE_DIR/podman.log"
case "$1" in
    info) echo true ;;
    pull) ;;
    run)
        [ -z "${FAKE_FAIL_RUN:-}" ] || exit 3
        # The helper is the file bind-mounted at /kensa-helper: run it on the host, as the container would
        for arg in "$@"; do
            case $arg in *:/kensa-helper:ro) helper=${arg%%:*} ;; esac
        done
        while [ "$1" != /kensa-helper ]; do shift; done
        shift
        exec "$helper" "$@"
        ;;
    *) exit 2 ;;
esac
"""

REPORT = """arch={arch}
kernel_release=6.1.0
flatpak_sandbox=no
visible_pids=3
cgroup_v2=yes
"""
SCAN = """scan_processes=3
scan_kernel_threads=1
scan_reads_per_run=7
scan_runs=20
scan_first_ms=0.50
scan_median_ms=0.25
scan_p95_ms=0.31
"""


def fake_helper(arch: str, scan: str) -> str:
    report = REPORT.format(arch=arch) + scan
    return f"#!/bin/sh\ncase \"$1\" in\n    --version) echo 'kensa-helper 0.0.1' ;;\n    self-test) cat <<'EOF'\n{report}EOF\n        ;;\nesac\n"


class RunWithFakePodman(unittest.TestCase):
    def run_script(self, helper_text: str, fail_run: bool = False) -> tuple[subprocess.CompletedProcess[str], str, str]:
        with tempfile.TemporaryDirectory() as directory:
            fake = Path(directory)
            podman = fake / "podman"
            podman.write_text(FAKE_PODMAN, encoding="utf-8")
            podman.chmod(0o755)
            helper = fake / "helper"
            helper.write_text(helper_text, encoding="utf-8")
            helper.chmod(0o644)
            summary = fake / "summary"
            env = {"PATH": f"{fake}:{os.environ['PATH']}", "FAKE_DIR": str(fake), "TMPDIR": str(fake), "GITHUB_STEP_SUMMARY": str(summary)}
            if fail_run:
                env["FAKE_FAIL_RUN"] = "1"
            result = subprocess.run([str(SCRIPT), "run", str(helper)], env=env, capture_output=True, text=True, check=False)
            log = (fake / "podman.log").read_text(encoding="utf-8") if (fake / "podman.log").exists() else ""
            return result, log, summary.read_text(encoding="utf-8") if summary.exists() else ""

    def test_a_helper_that_answers_everywhere_passes_and_is_summarised(self) -> None:
        machine = os.uname().machine
        result, log, summary = self.run_script(fake_helper(machine, SCAN))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(summary, f"Scan of 3 processes on this {machine} runner: median 0.25 ms, 95th percentile 0.31 ms, over 20 scans\n")
        runs = [line for line in log.splitlines() if line.startswith("run ")]
        # --version and self-test in each of four images, none with a network
        self.assertEqual(len(runs), 8)
        for line in runs:
            self.assertIn("--network=none", line)
            self.assertIn("--pull=never", line)
        self.assertEqual(len([line for line in log.splitlines() if line.startswith("pull ")]), 4)

    def test_a_report_without_the_scan_fails(self) -> None:
        result, _, summary = self.run_script(fake_helper(os.uname().machine, ""))
        self.assertEqual(result.returncode, 1)
        self.assertIn("reports no scan timing", result.stderr)
        self.assertEqual(summary, "")

    def test_a_helper_of_another_arch_fails_before_any_container(self) -> None:
        result, log, summary = self.run_script(fake_helper("riscv64", SCAN))
        self.assertEqual(result.returncode, 1)
        self.assertIn("does not name the arch", result.stderr)
        self.assertNotIn("pull ", log)
        self.assertEqual(summary, "")

    def test_a_helper_that_fails_in_a_container_fails_the_run(self) -> None:
        result, _, summary = self.run_script(fake_helper(os.uname().machine, SCAN), fail_run=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("failed in", result.stderr)
        self.assertEqual(summary, "")


class PinnedImages(unittest.TestCase):
    def test_the_four_images_are_pinned_by_index_digest_from_the_right_registries(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        images = re.search(r'(?m)^images="([^"]*)"$', text).group(1).split()
        self.assertEqual(len(images), 4)
        for image in images:
            with self.subTest(image=image):
                self.assertRegex(image, r"^(registry\.fedoraproject\.org/fedora|mirror\.gcr\.io/library/(debian|ubuntu|alpine))@sha256:(?!0{64}$)[0-9a-f]{64}$")
        self.assertEqual(sorted(image.split("@")[0].rsplit("/", 1)[1] for image in images), ["alpine", "debian", "fedora", "ubuntu"])
        self.assertEqual(len({image.split("@")[1] for image in images}), 4)
        self.assertNotIn("docker.io", text)


if __name__ == "__main__":
    unittest.main()
