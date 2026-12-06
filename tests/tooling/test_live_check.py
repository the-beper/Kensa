# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""build/live-check.sh: its contract read from the script, and its steps run against a fake `flatpak`, `pkexec`, `systemctl` and spike helper. The script refuses root, so a test that runs as root (CI's gates job) runs it as the `nobody` user."""

from __future__ import annotations

import fcntl
import os
from pathlib import Path
import pwd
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
APP_ID = "io.github.the_beper.Kensa"
COMMIT = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
NEW_COMMIT = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"

# The log lines are the ones src/core/HostLauncher.cpp writes; the helper is a copy of sh named kensa-helper, started by a copy of sh named flatpak-session-helper, as on the host
FAKE_FLATPAK = """#!/bin/sh
app=io.github.the_beper.Kensa
override=$HOME/.local/share/flatpak/overrides/$app
echo "$*" >> "$FAKE_DIR/calls.log"
commit=$(cat "$FAKE_DIR/commit" 2>/dev/null || echo "$FAKE_COMMIT")
say() { echo "kensa.core.host: $*" >&2; }
run() {
    trap 'kill "$session" 2>/dev/null; [ ! -s "$FAKE_DIR/pid" ] || kill -KILL "$(cat "$FAKE_DIR/pid")" 2>/dev/null; exit 0' TERM
    if grep -qs 'org.freedesktop.Flatpak=none' "$override"; then
        say "starting the helper on the host through its file"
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
            say "starting the helper on the host through its file"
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
ps)
    echo Application
    [ -z "${FAKE_RUNNING:-}" ] || echo "$app"
    ;;
kill) ;;
info)
    [ "$2" = --user ] || exit 1
    case $3 in
    --show-location) echo "$FAKE_DIR/deploy-$commit" ;;
    --show-commit) echo "$commit" ;;
    *) printf '          ID: %s\\n     Version: 0.0.1\\n      Commit: %s\\n' "$app" "$commit" ;;
    esac
    ;;
install)
    printf '%s\\n' "$FAKE_NEW_COMMIT" > "$FAKE_DIR/commit"
    mkdir -p "$FAKE_DIR/deploy-$FAKE_NEW_COMMIT/files/libexec"
    cp "$FAKE_DIR/kensa-helper" "$FAKE_DIR/deploy-$FAKE_NEW_COMMIT/files/libexec/kensa-helper"
    mv "$FAKE_DIR/deploy-$commit" "$FAKE_DIR/deploy-$commit.removed"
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
run)
    shift
    case "$*" in
    *--command=flatpak-spawn*)
        while [ "$1" != --host ]; do shift; done
        shift
        exec "$@"
        ;;
    esac
    run
    ;;
*) exit 2 ;;
esac
"""

# What pkexec runs: the act call against a real process, with the check of the start time that the helper makes
FAKE_PKEXEC = """#!/bin/sh
echo "$*" >> "$FAKE_DIR/pkexec.log"
[ "$1" = --disable-internal-agent ] || exit 2
shift 2
[ "$1" = act ] || exit 2
case $2 in
term)
    start=$(sed 's/.*) //' "/proc/$3/stat" | cut -d' ' -f20)
    [ "$start" = "$4" ] || { echo "error IdentityChanged"; exit 11; }
    kill -TERM "$3"
    echo ok
    ;;
kill)
    echo "error Protected"
    exit 12
    ;;
esac
"""

FAKE_SPIKES = """#!/bin/sh
case $1 in
spike-units) printf 'units=3\\nactive_state.active=2\\nwatch_seconds=5\\nunit_new=1\\nunit_removed=0\\nproperties_changed=2\\n' ;;
spike-transient-unit) printf 'unit=kensa-spike-1.service\\njob=/org/x\\nresult=%s\\n' "${FAKE_RESULT:-done}" ;;
*) exit 2 ;;
esac
"""

FAKE_SYSTEMCTL = """#!/bin/sh
[ -z "${FAKE_LEFT:-}" ] || echo "kensa-spike-1.service loaded failed failed Kensa spike"
"""


def unprivileged() -> dict[str, int]:
    """The arguments that run a child as `nobody` when the test itself is root, since the script refuses root."""
    if os.geteuid() != 0:
        return {}
    try:
        entry = pwd.getpwnam("nobody")
        return {"user": entry.pw_uid, "group": entry.pw_gid}
    except KeyError:
        return {"user": 65534, "group": 65534}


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


class Base(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.base = Path(self.directory.name)
        self.fake = self.base / "fake"
        self.home = self.base / "home"
        self.scratch = self.base / "scratch"
        self.run_dir = self.base / "run"
        for folder in (self.fake, self.home, self.scratch, self.run_dir):
            folder.mkdir()
        self.run_dir.chmod(0o700)
        self.report = self.home / "report.txt"
        self.override = self.home / ".local/share/flatpak/overrides" / APP_ID
        self.lock = self.run_dir / "kensa-live-check.lock"
        sh = shutil.which("sh")
        assert sh is not None
        for name in ("kensa-helper", "flatpak-session-helper"):
            shutil.copy(sh, self.fake / name)
        for name, text in (("flatpak", FAKE_FLATPAK), ("pkexec", FAKE_PKEXEC), ("systemctl", FAKE_SYSTEMCTL), ("spikes-helper", FAKE_SPIKES)):
            (self.fake / name).write_text(text, encoding="utf-8")
            (self.fake / name).chmod(0o755)
        helper = self.fake / f"deploy-{COMMIT}/files/libexec/kensa-helper"
        helper.parent.mkdir(parents=True)
        shutil.copy(sh, helper)
        self.bundle = self.base / "Kensa.flatpak"
        self.bundle.write_bytes(b"bundle")

    def hand_over(self) -> None:
        """Gives the whole tree to the user the script runs as, when that is not this one."""
        drop = unprivileged()
        if not drop:
            return
        self.base.chmod(0o755)
        for directory, names, files in os.walk(self.base):
            for name in [*names, *files]:
                os.chown(os.path.join(directory, name), drop["user"], drop["group"], follow_symlinks=False)
        os.chown(self.base, drop["user"], drop["group"])

    def environment(self, **extra: str) -> dict[str, str]:
        environment = {
            "PATH": f"{self.fake}:{os.environ['PATH']}", "HOME": str(self.home), "XDG_RUNTIME_DIR": str(self.run_dir), "TMPDIR": str(self.scratch),
            "FAKE_DIR": str(self.fake), "FAKE_COMMIT": COMMIT, "FAKE_NEW_COMMIT": NEW_COMMIT,
        }
        environment.update(extra)
        return environment

    def script(self, *args: str, stdin: str = "", script: Path = SCRIPT, **extra: str) -> subprocess.CompletedProcess[str]:
        self.hand_over()
        return subprocess.run([str(script), *args], env=self.environment(**extra), input=stdin, capture_output=True, text=True, check=False, timeout=180, **unprivileged())

    def check(self, *args: str, stdin: str = "", **extra: str) -> subprocess.CompletedProcess[str]:
        """A run that must leave nothing behind: no process of the fakes, no temporary folder, no lock, no modifying call that is not for the user."""
        result = self.script("--report", str(self.report), *args, stdin=stdin, **extra)
        self.assertEqual(executables_under(self.fake), [], "a fake helper or session helper was left running")
        self.assertEqual(list(self.scratch.iterdir()), [], "the script left its temporary directory behind")
        self.assertTrue(self.lock_is_free(), "the script left its lock held")
        calls = (self.fake / "calls.log").read_text(encoding="utf-8").splitlines() if (self.fake / "calls.log").exists() else []
        for call in calls:
            if re.match(r"(install|override|uninstall) ", call):
                self.assertIn("--user", call)
            self.assertNotIn("remote", call)
        return result

    def lock_is_free(self) -> bool:
        """The lock file may stay, since the script never removes it; what must not stay is a holder"""
        if not self.lock.exists():
            return True
        with self.lock.open("a") as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                return False
            fcntl.flock(lock, fcntl.LOCK_UN)
        return True

    def text(self) -> str:
        return self.report.read_text(encoding="utf-8")


class Contract(Base):
    """What the script may and may not do, read from its text, and its refusals."""

    source = SCRIPT.read_text(encoding="utf-8")

    def test_help_says_how_to_call_it_and_exits_zero(self) -> None:
        result = self.script("--help")
        self.assertEqual(result.returncode, 0, result.stderr)
        for option in ("--bundle", "--update-bundle", "--pkexec", "--spikes", "--visual", "--only", "--report"):
            self.assertIn(option, result.stdout)
        self.assertIn("Usage: build/live-check.sh", result.stdout)
        self.assertIn("as root", result.stdout)

    def test_a_wrong_call_exits_two(self) -> None:
        for args in (["--nope"], ["--only", "bogus"], ["--bundle"], ["--bundle", "/nonexistent.flatpak"], ["--spikes", "/nonexistent"]):
            with self.subTest(args=args):
                result = self.script(*args)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)

    def test_spikes_build_needs_a_checkout(self) -> None:
        folder = self.base / "copy"
        folder.mkdir()
        copy = folder / "live-check.sh"
        shutil.copy(SCRIPT, copy)
        result = self.script("--spikes", "build", script=copy)
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("needs a checkout", result.stderr)

    def test_a_report_that_cannot_be_written_exits_two_and_leaves_no_lock(self) -> None:
        result = self.script("--report", "/proc/nonexistent/report.txt", "--only", "env")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("cannot write the report", result.stderr)
        self.assertTrue(self.lock_is_free())

    def test_the_script_is_executable_with_an_spdx_header(self) -> None:
        self.assertTrue(SCRIPT.stat().st_mode & stat.S_IXUSR)
        self.assertTrue(self.source.startswith("#!/bin/sh\n# SPDX-FileCopyrightText: 2026 Kensa contributors\n# SPDX-License-Identifier: GPL-3.0-or-later\n"))

    def test_every_install_override_and_uninstall_is_for_the_user_installation(self) -> None:
        calls = [line.strip() for line in self.source.splitlines() if re.match(r"\s*(if (! )?)?(flatpak|fpc) (install|override|uninstall)\b", line)]
        self.assertGreaterEqual(len(calls), 3, calls)
        for call in calls:
            with self.subTest(call=call):
                self.assertIn("--user", call)

    def test_it_never_touches_remotes_kills_by_name_or_escalates(self) -> None:
        for forbidden in ("remote-add", "remote-modify", "remote-delete", "pkill", "killall", "sudo", "--system "):
            with self.subTest(forbidden=forbidden):
                self.assertNotIn(forbidden, self.source)

    def test_it_refuses_root(self) -> None:
        self.assertRegex(self.source, r'\[ "\$\(id -u\)" -ne 0 \] \|\| die "refusing to run as root')
        if os.geteuid() == 0:
            result = subprocess.run([str(SCRIPT), "--only", "env"], env=self.environment(), capture_output=True, text=True, check=False)
            self.assertEqual(result.returncode, 2)
            self.assertIn("refusing to run as root", result.stderr)


class FakeFlatpak(Base):
    def test_the_helper_starts_on_the_host_and_restarts_after_a_kill(self) -> None:
        result = self.check("--only", "env,start,restart")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.text()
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
        report = self.text()
        self.assertRegex(report, r"FAIL  start through the file: .*fell back to the app path.*AccessDenied: denied by policy")
        self.assertRegex(report, r"FAIL  hello: .*own file 'absent' \(want closed\); the log says: .*AccessDenied")

    def test_a_kensa_that_already_runs_is_not_started_over(self) -> None:
        result = self.check("--only", "start", FAKE_RUNNING="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("FAIL  start: Kensa is already running", self.text())
        calls = (self.fake / "calls.log").read_text(encoding="utf-8").splitlines()
        self.assertEqual([call for call in calls if call.startswith("run ")], [])

    def test_a_bundle_is_installed_for_the_user_only(self) -> None:
        result = self.check("--bundle", str(self.bundle), "--only", "env")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(f"install --user --noninteractive --bundle {self.bundle}", (self.fake / "calls.log").read_text(encoding="utf-8"))
        self.assertIn("PASS  bundle: installed for this user", self.text())

    def test_the_grant_step_restores_the_override_it_found(self) -> None:
        original = "[Context]\nshared=network;\n"
        self.override.parent.mkdir(parents=True)
        self.override.write_text(original, encoding="utf-8")
        result = self.check("--only", "grant")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.override.read_text(encoding="utf-8"), original)
        report = self.text()
        self.assertRegex(report, r"PASS  grant removed: .*\(org.freedesktop.DBus.Error.ServiceUnknown\).*mode sandboxed")
        self.assertIn("PASS  override restored: the file of the user override is as it was", report)
        self.assertRegex(report, r"PASS  grant restored: the helper \d+ is back on the host through its file")

    def test_the_grant_step_removes_an_override_that_was_not_there(self) -> None:
        result = self.check("--only", "grant")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(self.override.exists())
        self.assertIn("PASS  override restored: there was no user override and there is none now", self.text())

    def test_an_override_left_by_an_interrupted_run_is_refused_and_kept(self) -> None:
        left = "[Session Bus Policy]\norg.freedesktop.Flatpak=none\n"
        self.override.parent.mkdir(parents=True)
        self.override.write_text(left, encoding="utf-8")
        result = self.check("--only", "env")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("flatpak override --user --talk-name=org.freedesktop.Flatpak", result.stderr)
        self.assertEqual(self.override.read_text(encoding="utf-8"), left)

    def test_an_interrupted_grant_step_restores_the_override(self) -> None:
        original = "[Context]\nsockets=x11;\n"
        self.override.parent.mkdir(parents=True)
        self.override.write_text(original, encoding="utf-8")
        self.hand_over()
        process = subprocess.Popen([str(SCRIPT), "--report", str(self.report), "--only", "grant"], env=self.environment(),
                                   stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, **unprivileged())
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
        self.assertTrue(self.lock_is_free())
        self.assertIn("the report is partial", self.text())

    def test_a_second_run_is_refused_while_the_first_holds_the_lock(self) -> None:
        self.lock.touch()
        with self.lock.open("a") as held:
            fcntl.flock(held, fcntl.LOCK_EX)
            result = self.script("--report", str(self.report), "--only", "env")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("another run", result.stderr)

    def test_a_lock_file_without_a_holder_does_not_block_a_run(self) -> None:
        self.lock.touch()
        result = self.check("--only", "env")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_a_runtime_folder_that_others_can_write_is_refused(self) -> None:
        self.run_dir.chmod(0o777)
        result = self.script("--report", str(self.report), "--only", "env")
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn("mode 700", result.stderr)

    def test_pkexec_calls_the_installed_helper_from_the_host_and_from_the_sandbox(self) -> None:
        result = self.check("--pkexec", "--only", "pkexec", stdin="y\nthe dialog text\ny\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.text()
        for expected in (
            "PASS  pkexec term from the host: pkexec printed ok and the sleep ",
            "PASS  pkexec kill of PID 1: refused: error Protected (exit 12)",
            "PASS  pkexec term from the sandbox: pkexec printed ok and the sleep ",
            "LOOK  pkexec dialog shows the command line of the act call: yes",
            "LOOK  pkexec dialog of the call from the sandbox is the same: yes",
            "INFO  pkexec dialog text: the dialog text",
            "INFO  pkexec helper: the user installation's file",
        ):
            self.assertIn(expected, report)
        calls = (self.fake / "pkexec.log").read_text(encoding="utf-8").splitlines()
        helper = f"{self.fake}/deploy-{COMMIT}/files/libexec/kensa-helper"
        self.assertEqual(len(calls), 3, calls)
        for call in calls:
            self.assertTrue(call.startswith(f"--disable-internal-agent {helper} act "), call)
        self.assertRegex(calls[0], r"act term \d+ \d+$")
        self.assertRegex(calls[1], r"act kill 1 \d+$")
        self.assertIn("as root through pkexec", result.stdout)

    def test_pkexec_is_skipped_without_its_option(self) -> None:
        result = self.check("--only", "pkexec")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("SKIP  pkexec: pass --pkexec", self.text())
        self.assertFalse((self.fake / "pkexec.log").exists())

    def test_the_spike_commands_pass_when_no_unit_is_left(self) -> None:
        result = self.check("--spikes", str(self.fake / "spikes-helper"), "--only", "spikes")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.text()
        self.assertIn("PASS  spike-units: 3 units, in 5 s: 1 new, 0 removed, 2 property changes", report)
        self.assertIn("PASS  spike-transient-unit: kensa-spike-1.service ran: result=done, and no kensa-spike unit is left", report)

    def test_a_unit_left_behind_or_a_failed_job_fails_the_spikes(self) -> None:
        result = self.check("--spikes", str(self.fake / "spikes-helper"), "--only", "spikes", FAKE_LEFT="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("FAIL  spike-transient-unit: a unit is left behind: kensa-spike-1.service", self.text())
        result = self.check("--spikes", str(self.fake / "spikes-helper"), "--only", "spikes", FAKE_RESULT="failed")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("FAIL  spike-transient-unit: result 'failed'", self.text())

    def test_an_update_while_kensa_runs_restarts_the_helper_of_the_new_deploy(self) -> None:
        result = self.check("--update-bundle", str(self.bundle), "--only", "update")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.text()
        for expected in (
            "INFO  update: installed commit 0123456789ab replaced by fedcba987654 while Kensa ran",
            "PASS  update deploy directory: the running deploy's directory was renamed away",
            "INFO  update launcher: ",
        ):
            self.assertIn(expected, report)
        self.assertRegex(report, r"PASS  update restart: killed \d+, a new helper \d+ answers in mode host")


if __name__ == "__main__":
    unittest.main()
