# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""build/build-dir.sh, run from throw-away copies of the checkout so that nothing of the real build volume is touched."""

from __future__ import annotations

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = "build/build-dir.sh"
KINDS = ("check", "dev", "dev-release", "gnu-static", "stress", "asan")
USERS = ("build/check.sh", "build/dev-run.sh", "build/stress.sh", "build/flatpak/gnu-static-fallback.sh")


def make_checkout(parent: Path, name: str) -> Path:
    checkout = parent / name
    target = checkout / SCRIPT
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(ROOT / SCRIPT, target)
    return checkout


def run(checkout: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run([str(checkout / SCRIPT), *args], capture_output=True, text=True, timeout=60, check=False)


class BuildDirTest(unittest.TestCase):
    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.parent = Path(temp.name)

    def test_each_checkout_has_its_own_tree_per_kind(self) -> None:
        first = make_checkout(self.parent / "a", "Kensa")
        second = make_checkout(self.parent / "b", "Kensa")
        paths = {}
        for label, checkout in (("first", first), ("second", second)):
            for kind in KINDS:
                done = run(checkout, kind)
                self.assertEqual(done.returncode, 0, done.stderr)
                paths[label, kind] = done.stdout.strip()
        self.assertEqual(len(set(paths.values())), 2 * len(KINDS))
        for (_, kind), path in paths.items():
            self.assertRegex(path, rf"^/buildtmp/Kensa-[0-9a-f]+/{kind}$")
        self.assertEqual(run(first).stdout.strip(), paths["first", "check"])

    def test_the_path_does_not_depend_on_the_working_directory(self) -> None:
        checkout = make_checkout(self.parent, "Kensa")
        first = run(checkout, "dev").stdout
        done = subprocess.run(["sh", "-c", 'cd build && ./build-dir.sh dev'], cwd=checkout, capture_output=True, text=True, timeout=60, check=False)
        self.assertEqual(done.stdout, first)

    def test_a_symlinked_checkout_is_named_by_its_logical_path(self) -> None:
        real = make_checkout(self.parent, "real")
        link = self.parent / "Kensa"
        link.symlink_to(real)
        done = subprocess.run(["sh", "-c", 'cd "$0" && build/build-dir.sh dev', str(link)], capture_output=True, text=True, timeout=60, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        checksum = subprocess.run(["cksum"], input=str(link), capture_output=True, text=True, timeout=60, check=True).stdout.split()[0]
        self.assertEqual(done.stdout.strip(), f"/buildtmp/Kensa-{int(checksum):x}/dev")

    def test_an_unknown_kind_is_refused(self) -> None:
        done = run(make_checkout(self.parent, "Kensa"), "release")
        self.assertEqual(done.returncode, 2)
        self.assertIn("Usage:", done.stderr)

    def test_the_scripts_take_their_trees_from_it(self) -> None:
        for script in USERS:
            text = (ROOT / script).read_text(encoding="utf-8")
            self.assertIn("build/build-dir.sh", text, script)
            self.assertNotRegex(text, r"/buildtmp/\$\(basename", script)


if __name__ == "__main__":
    unittest.main()
