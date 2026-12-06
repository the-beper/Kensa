# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""build/live-check.sh: its contract read from the script, and its start, restart and grant steps run against a fake `flatpak` that logs what Kensa's launcher logs."""

from __future__ import annotations

import os
from pathlib import Path
import re
import shutil
import signal
import stat
import subprocess
import tempfile
import time
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "build/live-check.sh"
APP_ID = "io.github.the_beper.kensa"
COMMIT = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"

# The log lines are the ones src/core/HostLauncher.cpp writes; the helper is a copy of sh named kensa-helper, started by a copy of sh named flatpak-session-helper, as on the host
FAKE_FLATPAK = """#!/bin/sh
app=io.github.the_beper.kensa
override=$HOME/.local/share/flatpak/overrides/$app
say() { echo "kensa.core.host: $*" >&2; }
run() {
    trap 'kill "$session" 2>/dev/null; [ ! -s "$FAKE_DIR/pid" ] || kill -KILL "$(cat "$FAKE_DIR/pid")" 2>/dev/null; exit 0' TERM
    if grep -qs 'org.freedesktop.Flatpak=none' "$override"; then
        say "HostCommand failed: org.freedesktop.DBus.Error.ServiceUnknown: The name is not activatable"
        say "no helper on the host (NoGrant): running it in the sandbox"
        say "starting the helper in the sandbox"
        say "the helper 4242 answers: version 0.0.1, build x, mode sandboxed, name kensa-helper, own file absent, host path unchecked"
        while :; do sleep 1; done
    fi
    while :; do
        rm -f "$FAKE_DIR/pid"
        own=closed
        if [ -n "${FAKE_FALLBACK:-}" ]; then
            own=absent
            say "HostCommand failed: org.freedesktop.DBus.Error.AccessDenied: denied by policy"
            say "starting the helper on the host from the app path"
        else
            say "starting the helper on the host through its file"
        fi
        "$FAKE_DIR/flatpak-session-helper" -c '"$1" -c "$3" & echo $! >"$2"; wait' x "$FAKE_DIR/kensa-helper" "$FAKE_DIR/pid" 'while :; do sleep 1; done' &
        session=$!
        until [ -s "$FAKE_DIR/pid" ]; do sleep 0.1; done
        say "the helper $(cat "$FAKE_DIR/pid") answers: version 0.0.1, build x, mode host, name kensa-helper, own file $own, host path same"
        wait "$session"
    done
}
case $1 in
--version) echo "Flatpak 1.16.0" ;;
ps) echo Application ;;
info)
    [ "$2" = --user ] || exit 1
    if [ "$3" = --show-location ]; then echo "$FAKE_DIR/deploy"; exit 0; fi
    printf '          ID: %s\\n     Version: 0.0.1\\n      Commit: %s\\n' "$app" "$FAKE_COMMIT"
    ;;
override)
    for arg in "$@"; do
        case $arg in
        --no-talk-name=*)
            mkdir -p "$(dirname "$override")"
            printf '[Session Bus Policy]\\norg.freedesktop.Flatpak=none\\n' > "$override"
            ;;
        esac
    done
    ;;
run) run ;;
*) exit 2 ;;
esac
"""


def live_check(*args: str, fake: Path | None = None, home: Path | None = None, **env: str) -> subprocess.CompletedProcess[str]:
    environment = {"PATH": os.environ["PATH"], "HOME": str(home or "/nonexistent")}
    if fake is not None:
        environment.update({"PATH": f"{fake}:{os.environ['PATH']}", "FAKE_DIR": str(fake), "FAKE_COMMIT": COMMIT})
    environment.update(env)
    return subprocess.run([str(SCRIPT), *args], env=environment, stdin=subprocess.DEVNULL, capture_output=True, text=True, check=False, timeout=180)


def executables_under(directory: Path) -> list[str]:
    """The processes whose program lives in the directory, found through /proc."""
    found = []
    for proc in Path("/proc").iterdir():
        if proc.name.isdigit():
            try:
                exe = os.readlink(proc / "exe")
            except OSError:
                continue
            if exe.startswith(str(directory)):
                found.append(f"{proc.name} {exe}")
    return found


class Contract(unittest.TestCase):
    """What the script may and may not do, read from its text."""

    text = SCRIPT.read_text(encoding="utf-8")

    def test_help_says_how_to_call_it_and_exits_zero(self) -> None:
        result = live_check("--help")
        self.assertEqual(result.returncode, 0, result.stderr)
        for option in ("--bundle", "--update-bundle", "--pkexec", "--spikes", "--visual", "--only", "--report"):
            self.assertIn(option, result.stdout)
        self.assertIn("Usage: build/live-check.sh", result.stdout)

    def test_a_wrong_call_exits_two(self) -> None:
        for args in (["--nope"], ["--only", "bogus"], ["--bundle"], ["--bundle", "/nonexistent.flatpak"], ["--spikes", "/nonexistent"]):
            with self.subTest(args=args):
                result = live_check(*args)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)

    def test_the_script_is_executable_with_an_spdx_header(self) -> None:
        self.assertTrue(SCRIPT.stat().st_mode & stat.S_IXUSR)
        self.assertTrue(self.text.startswith("#!/bin/sh\n# SPDX-FileCopyrightText: 2026 Kensa contributors\n# SPDX-License-Identifier: GPL-3.0-or-later\n"))

    def test_every_install_override_and_uninstall_is_for_the_user_installation(self) -> None:
        calls = [line.strip() for line in self.text.splitlines() if re.match(r"\s*(if (! )?)?flatpak (install|override|uninstall)\b", line)]
        self.assertGreaterEqual(len(calls), 3, calls)
        for call in calls:
            with self.subTest(call=call):
                self.assertIn("--user", call)

    def test_it_never_touches_remotes_kills_by_name_or_escalates(self) -> None:
        for forbidden in ("remote-add", "remote-modify", "remote-delete", "pkill", "killall", "sudo", "--system "):
            with self.subTest(forbidden=forbidden):
                self.assertNotIn(forbidden, self.text)

    def test_it_refuses_root(self) -> None:
        self.assertRegex(self.text, r'\[ "\$\(id -u\)" -ne 0 \] \|\| die "refusing to run as root')


class FakeFlatpak(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        base = Path(self.directory.name)
        self.fake = base / "fake"
        self.home = base / "home"
        self.fake.mkdir()
        self.home.mkdir()
        flatpak = self.fake / "flatpak"
        flatpak.write_text(FAKE_FLATPAK, encoding="utf-8")
        flatpak.chmod(0o755)
        sh = shutil.which("sh")
        assert sh is not None
        for name in ("kensa-helper", "flatpak-session-helper"):
            shutil.copy(sh, self.fake / name)
        self.scratch = base / "scratch"
        self.scratch.mkdir()
        self.report = self.home / "report.txt"
        self.override = self.home / ".local/share/flatpak/overrides" / APP_ID

    def check(self, *args: str, **env: str) -> subprocess.CompletedProcess[str]:
        result = live_check("--report", str(self.report), *args, fake=self.fake, home=self.home, TMPDIR=str(self.scratch), **env)
        self.assertEqual(executables_under(self.fake), [], "a fake helper or session helper was left running")
        self.assertEqual(list(self.scratch.iterdir()), [], "the script left its temporary directory behind")
        return result

    def test_the_helper_starts_on_the_host_and_restarts_after_a_kill(self) -> None:
        result = self.check("--only", "env,start,restart")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.report.read_text(encoding="utf-8")
        for expected in (
            "INFO  Kensa: version 0.0.1, commit 0123456789ab, user installation",
            "PASS  start through the file",
            "PASS  helper comm: kensa-helper",
            "PASS  helper parent: flatpak-session",
            "PASS  restart: killed ",
        ):
            self.assertIn(expected, report)
        self.assertRegex(report, r"PASS  hello: the helper \d+ answers: version 0.0.1, mode host, name kensa-helper, own file closed, host path same")
        self.assertRegex(report, r"PASS  helper descriptors: none of its \d+ descriptors")
        self.assertIn("0 check(s) failed; the report is in ~/report.txt", report)
        self.assertIn("-- kensa-start", report)
        self.assertNotIn(str(self.home), report)
        self.assertEqual(result.stdout.splitlines()[0], "Kensa live checks")

    def test_the_fallback_to_the_app_path_is_a_failure_with_the_error_text(self) -> None:
        result = self.check("--only", "start", FAKE_FALLBACK="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.report.read_text(encoding="utf-8")
        self.assertRegex(report, r"FAIL  start through the file: .*fell back to the app path.*AccessDenied: denied by policy")
        # With the fallback the own file is absent, which is what the hello must say
        self.assertRegex(report, r"PASS  hello: .*own file absent")

    def test_the_grant_step_restores_the_override_it_found(self) -> None:
        original = "[Context]\nshared=network;\n"
        self.override.parent.mkdir(parents=True)
        self.override.write_text(original, encoding="utf-8")
        result = self.check("--only", "grant")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.override.read_text(encoding="utf-8"), original)
        report = self.report.read_text(encoding="utf-8")
        self.assertRegex(report, r"PASS  grant removed: .*\(org.freedesktop.DBus.Error.ServiceUnknown\).*mode sandboxed")
        self.assertIn("PASS  override restored: the file of the user override is as it was", report)
        self.assertRegex(report, r"PASS  grant restored: the helper \d+ is back on the host through its file")

    def test_the_grant_step_removes_an_override_that_was_not_there(self) -> None:
        result = self.check("--only", "grant")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(self.override.exists())
        self.assertIn("PASS  override restored: there was no user override and there is none now", self.report.read_text(encoding="utf-8"))

    def test_an_interrupted_grant_step_restores_the_override(self) -> None:
        original = "[Context]\nsockets=x11;\n"
        self.override.parent.mkdir(parents=True)
        self.override.write_text(original, encoding="utf-8")
        environment = {"PATH": f"{self.fake}:{os.environ['PATH']}", "HOME": str(self.home), "FAKE_DIR": str(self.fake), "FAKE_COMMIT": COMMIT,
                       "TMPDIR": str(self.scratch)}
        process = subprocess.Popen([str(SCRIPT), "--report", str(self.report), "--only", "grant"], env=environment,
                                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.addCleanup(process.kill)
        deadline = time.monotonic() + 30
        # The override of the removed grant is written before Kensa starts, and Kensa is then left running by the fake
        while "none" not in self.override.read_text(encoding="utf-8"):
            self.assertLess(time.monotonic(), deadline, "the script never removed the grant")
            time.sleep(0.1)
        process.send_signal(signal.SIGTERM)
        self.assertEqual(process.wait(timeout=60), 143)
        self.assertEqual(self.override.read_text(encoding="utf-8"), original)
        self.assertEqual(executables_under(self.fake), [])
        self.assertEqual(list(self.scratch.iterdir()), [])
        self.assertIn("the report is partial", self.report.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
