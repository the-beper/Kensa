# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""The job selection of build/ci/changes.sh: what a pull request or a push changed decides which jobs of ci.yml run."""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[2] / "build/ci/changes.sh"


class ChangeSelection(unittest.TestCase):
    def setUp(self) -> None:
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.repo = Path(self.dir.name)
        self.git("init", "-q", "-b", "main")
        self.git("config", "user.name", "CI Test")
        self.git("config", "user.email", "ci@example.invalid")
        self.write("README.md", "readme\n")
        self.write("src/main.cpp", "// baseline\n")
        self.git("add", ".")
        self.git("commit", "-qm", "baseline")
        self.base = self.head()

    def git(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(["git", *args], cwd=self.repo, text=True, capture_output=True,
                              check=True, timeout=15)

    def write(self, path: str, value: str) -> None:
        p = self.repo / path
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(value, encoding="utf-8")

    def head(self) -> str:
        return self.git("rev-parse", "HEAD").stdout.strip()

    def commit_file(self, path: str) -> None:
        self.write(path, "changed\n")
        self.git("add", ".")
        self.git("commit", "-qm", path)

    def selection(self, event: str = "pull_request", base: str | None = None,
                  before: str | None = None) -> str:
        env = os.environ.copy()
        env.pop("GITHUB_OUTPUT", None)
        env.pop("BEFORE_SHA", None)
        env.update(EVENT_NAME=event, BASE_SHA=self.base if base is None else base)
        if before is not None:
            env.update(BEFORE_SHA=before)
        result = subprocess.run(["sh", str(SCRIPT)], cwd=self.repo, env=env,
                                text=True, capture_output=True, check=True, timeout=15)
        return result.stdout

    def test_a_source_change_requires_the_checks_and_the_packaging(self) -> None:
        for path in ("src/main.cpp", "src/qml/Main.qml", "helper/src/main.rs", "helper/Cargo.toml", "Cargo.toml", "Cargo.lock",
                     "rust-toolchain.toml", "CMakeLists.txt", "cmake/KensaTests.cmake", "po/it.po", "data/io.github.the_beper.Kensa.desktop",
                     "LICENSES/GPL-3.0-or-later.txt", "REUSE.toml"):
            with self.subTest(path=path):
                self.commit_file(path)
                self.assertIn("code=true packaging=true", self.selection())
                self.git("reset", "-q", "--hard", self.base)

    def test_the_schema_requires_the_packaging_and_the_golden_frames_do_not(self) -> None:
        # helper/build.rs reads the .proto; the frames of protocol/golden are only test inputs
        self.commit_file("protocol/kensa.proto")
        self.assertIn("code=true packaging=true", self.selection())
        self.git("reset", "-q", "--hard", self.base)
        for path in ("protocol/golden/hello.bin", "protocol/golden/hello.txt"):
            with self.subTest(path=path):
                self.commit_file(path)
                self.assertIn("code=true packaging=false", self.selection())
                self.git("reset", "-q", "--hard", self.base)

    def test_the_notices_the_app_installs_require_the_packaging(self) -> None:
        # build/license-files.txt lists them: prose to read, but part of the bundle
        for path in ("LICENSE", "THIRD_PARTY.md", "third_party/crate-licenses.txt"):
            with self.subTest(path=path):
                self.commit_file(path)
                self.assertIn("code=true packaging=true", self.selection())
                self.git("reset", "-q", "--hard", self.base)

    def test_the_build_scripts_and_the_workflows_require_the_packaging(self) -> None:
        for path in ("build/flatpak/io.github.the_beper.Kensa.yml", "build/flatpak/runtime-pins.conf", "build/flatpak/test-flatpak.sh",
                     "build/check.sh", "build/release/pull-pinned-image.sh", ".github/workflows/ci.yml"):
            with self.subTest(path=path):
                self.commit_file(path)
                self.assertIn("code=true packaging=true", self.selection())
                self.git("reset", "-q", "--hard", self.base)

    def test_a_test_or_script_change_runs_the_checks_but_not_the_packaging(self) -> None:
        for path in ("tests/test_new.py", "tests/tooling/test_x.py", "tests/test_ui_shell.cpp", "scripts/po.py"):
            with self.subTest(path=path):
                self.commit_file(path)
                self.assertIn("code=true packaging=false", self.selection())
                self.git("reset", "-q", "--hard", self.base)

    def test_a_prose_only_change_runs_the_gates_alone(self) -> None:
        # The gates check the links and anchors of the Markdown files and the licence headers of every file
        for path in ("README.md", "docs/architecture.md", ".github/ISSUE_TEMPLATE/bug_report.yml", ".gitignore"):
            with self.subTest(path=path):
                self.commit_file(path)
                selection = self.selection()
                self.assertIn("code=false packaging=false", selection)
                self.assertIn("gates=true", selection)
                self.git("reset", "-q", "--hard", self.base)

    def test_every_change_runs_the_gates(self) -> None:
        for path in ("src/main.cpp", "tests/test_new.py", "build/check.sh"):
            with self.subTest(path=path):
                self.commit_file(path)
                self.assertIn("gates=true", self.selection())
                self.git("reset", "-q", "--hard", self.base)
        for event in ("push", "workflow_dispatch"):
            with self.subTest(event=event):
                self.assertIn("gates=true", self.selection(event=event, before=self.base))
        self.assertIn("gates=true", self.selection(base="unknown"))

    def test_the_weekly_run_selects_the_code_jobs_only(self) -> None:
        # The code flag starts the check job (the long random-input run) and the deny job
        self.assertIn("code=true packaging=false images=false gates=false", self.selection(event="schedule"))

    def test_unknown_base_runs_all_jobs(self) -> None:
        self.assertIn("code=true packaging=true", self.selection(base="unknown"))

    def test_main_push_runs_all_jobs(self) -> None:
        self.assertIn("code=true packaging=true", self.selection(event="push"))

    def test_push_changing_an_image_input_publishes_the_images(self) -> None:
        for path in ("build/Containerfile", "build/flatpak/Containerfile", ".github/workflows/images.yml"):
            with self.subTest(path=path):
                before = self.head()
                self.commit_file(path)
                self.assertIn("code=true packaging=true images=true",
                              self.selection(event="push", before=before))

    def test_the_development_image_and_a_pin_bump_do_not_publish_the_images(self) -> None:
        # The development image is built locally on top of the build image, and a digest bump follows a publication
        for path in ("build/dev.Containerfile", "build/flatpak/runtime-pins.conf", "build/check.sh"):
            with self.subTest(path=path):
                before = self.head()
                self.commit_file(path)
                self.assertIn("code=true packaging=true images=false", self.selection(event="push", before=before))

    def test_image_input_changed_in_an_earlier_pushed_commit_publishes(self) -> None:
        before = self.head()
        self.commit_file("build/Containerfile")
        self.commit_file("src/main.cpp")
        self.assertIn("images=true", self.selection(event="push", before=before))

    def test_push_with_unknown_previous_commit_may_publish_the_images(self) -> None:
        # The zeros are what GitHub gives the first push to a new repository or branch
        self.commit_file("build/Containerfile")
        for before in ("0" * 40, "unknown", "1" * 40):
            with self.subTest(before=before):
                self.assertIn("code=true packaging=true images=maybe",
                              self.selection(event="push", before=before))
        self.assertIn("images=maybe", self.selection(event="push"))

    def test_unknown_previous_commit_warns_on_stderr(self) -> None:
        env = os.environ.copy()
        env.pop("GITHUB_OUTPUT", None)
        env.update(EVENT_NAME="push", BEFORE_SHA="1" * 40)
        result = subprocess.run(["sh", str(SCRIPT)], cwd=self.repo, env=env, text=True,
                                capture_output=True, check=True, timeout=15)
        self.assertIn("images=maybe", result.stderr)

    def test_pull_request_and_manual_runs_never_publish_the_images(self) -> None:
        self.commit_file("build/Containerfile")
        self.assertIn("images=false", self.selection())
        self.assertIn("images=false", self.selection(event="workflow_dispatch", before=self.base))
        self.assertIn("images=false", self.selection(base="unknown"))

    def test_outputs_file_gets_maybe_for_an_unknown_previous_commit(self) -> None:
        out = self.repo / "github-output"
        env = os.environ.copy()
        env.update(EVENT_NAME="push", BEFORE_SHA="1" * 40, GITHUB_OUTPUT=str(out))
        subprocess.run(["sh", str(SCRIPT)], cwd=self.repo, env=env, text=True,
                       capture_output=True, check=True, timeout=15)
        self.assertEqual(out.read_text().splitlines(), ["code=true", "packaging=true", "images=maybe", "gates=true"])

    def test_outputs_file_gets_the_images_flag(self) -> None:
        before = self.head()
        self.commit_file("build/Containerfile")
        out = self.repo / "github-output"
        env = os.environ.copy()
        env.update(EVENT_NAME="push", BEFORE_SHA=before, GITHUB_OUTPUT=str(out))
        subprocess.run(["sh", str(SCRIPT)], cwd=self.repo, env=env, text=True,
                       capture_output=True, check=True, timeout=15)
        self.assertEqual(out.read_text().splitlines(), ["code=true", "packaging=true", "images=true", "gates=true"])


if __name__ == "__main__":
    unittest.main()
