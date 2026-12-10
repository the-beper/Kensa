# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""build/live-check.sh: its contract read from the script, and its steps run against a fake `flatpak`, `pkexec`, `systemctl` and spike helper. The script refuses root, so a test that runs as root (CI's gates job) runs it as the `nobody` user."""

from __future__ import annotations

import fcntl
import io
import os
from pathlib import Path
import pwd
import re
import shutil
import signal
import stat
import subprocess
import tarfile
import tempfile
import time
import unittest


ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "build/live-check.sh"
APP_ID = "io.github.the_beper.Kensa"
COMMIT = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
NEW_COMMIT = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"

# The log lines are the ones src/core/HelperRun.cpp and HostLauncher.cpp write, a sample line every 0.15 s once the hello is out (without the system part when FAKE_NO_SYSTEM is set, none when FAKE_NO_SAMPLES is); the helper is a copy of sh named kensa-helper, started by a copy of sh named flatpak-session-helper, as on the host, and it burns CPU when FAKE_BUSY is set; with FAKE_ENDS Kensa ends 0.3 s after the hello; flatpak kill ends the app, and its helper with it unless FAKE_HELPER_STAYS is set, and does nothing when FAKE_KILL_NOOP is; FAKE_HANG says what the app does with a stopped helper (see watch); with FAKE_STALE_HUNG the app logs a Hung failure before its first hello, with FAKE_FAIL_LINE a failure line before the first sample of a helper that goes on; with FAKE_NO_RESTART a helper that ends is not replaced; FAKE_SANDBOXED runs the helper in the sandbox as a missing grant does, and FAKE_GRANT_FAIL makes the override that gives the grant back fail; after a run --command, ps keeps listing the app for its next FAKE_LINGER calls, as Flatpak lists an instance for a moment after its exit
FAKE_FLATPAK = """#!/bin/sh
app=io.github.the_beper.Kensa
override=$HOME/.local/share/flatpak/overrides/$app
echo "$*" >> "$FAKE_DIR/calls.log"
commit=$(cat "$FAKE_DIR/commit" 2>/dev/null || echo "$FAKE_COMMIT")
say() { echo "kensa.core.host: $*" >&2; }
linger() { [ -z "${FAKE_LINGER:-}" ] || echo "$FAKE_LINGER" > "$FAKE_DIR/linger"; }
stop_app() {
    rm -f "$FAKE_DIR/app.pid"
    kill "$sampler_pid" 2>/dev/null
    if [ -z "${FAKE_HELPER_STAYS:-}" ]; then
        kill "$session" 2>/dev/null
        [ ! -s "$FAKE_DIR/pid" ] || kill -KILL "$(cat "$FAKE_DIR/pid")" 2>/dev/null
    fi
    exit 0
}
# The app's watchdog: a stopped helper is reported as hung and killed; with FAKE_HANG=ignore it is left alone, with FAKE_HANG=keep it is reported and left stopped while another starts
watch() {
    while :; do
        state=$(sed 's/.*) //' "/proc/$1/stat" 2>/dev/null | cut -d' ' -f1)
        case $state in
        '' | Z) break ;;
        T)
            case ${FAKE_HANG:-} in
            ignore) ;;
            keep) say "the helper failed: Hung"; return 0 ;;
            *) say "the helper failed: Hung"; kill -KILL "$1"; break ;;
            esac
            ;;
        esac
        sleep 0.1
    done
    wait "$session"
}
# The sampler is a subshell, where $$ is the app: it ends when the app is killed without its TERM handler
app_alive() {
    state=$(sed 's/.*) //' "/proc/$$/stat" 2>/dev/null | cut -d' ' -f1)
    [ -n "$state" ] && [ "$state" != Z ]
}
sampler() {
    if [ -n "${FAKE_NO_SAMPLES:-}" ]; then
        while app_alive; do sleep 1; done
        exit 0
    fi
    [ -z "${FAKE_FAIL_LINE:-}" ] || say "the helper failed: Exited"
    n=0
    while app_alive; do
        sleep 0.15
        n=$((n + 1))
        if [ -n "${FAKE_NO_SYSTEM:-}" ]; then say "the sample $n is applied, without the system part"; else say "the sample $n is applied, with the system part"; fi
    done
}
run() {
    sampler_pid=
    session=
    body='while :; do sleep 1; done'
    [ -z "${FAKE_BUSY:-}" ] || body='while :; do :; done'
    trap stop_app TERM
    echo $$ > "$FAKE_DIR/app.pid"
    if [ -n "${FAKE_SANDBOXED:-}" ] || grep -qs 'org.freedesktop.Flatpak=none' "$override"; then
        say "starting the helper on the host through its file"
        say "HostCommand failed: org.freedesktop.DBus.Error.ServiceUnknown: The name is not activatable"
        say "no helper on the host (NoGrant): running it in the sandbox"
        say "starting the helper in the sandbox"
        say "the helper 4242 answers: version 0.0.1, mode sandboxed, name kensa-helper, own file absent, host path unchecked"
        sampler &
        sampler_pid=$!
        while :; do sleep 1; done
    fi
    [ -z "${FAKE_STALE_HUNG:-}" ] || say "the helper failed: Hung"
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
        "$FAKE_DIR/flatpak-session-helper" -c '"$1" -c "$3" & echo $! >"$2"; wait' x "$FAKE_DIR/kensa-helper" "$FAKE_DIR/pid" "$body" &
        session=$!
        until [ -s "$FAKE_DIR/pid" ]; do sleep 0.1; done
        say "the helper $(cat "$FAKE_DIR/pid") answers: version 0.0.1, mode host, name kensa-helper, own file $own, host path same"
        sampler &
        sampler_pid=$!
        if [ -n "${FAKE_ENDS:-}" ]; then
            sleep 0.3
            rm -f "$FAKE_DIR/app.pid"
            kill "$sampler_pid" "$session"
            kill -KILL "$(cat "$FAKE_DIR/pid")"
            exit 0
        fi
        watch "$(cat "$FAKE_DIR/pid")"
        kill "$sampler_pid" 2>/dev/null
        if [ -n "${FAKE_NO_RESTART:-}" ]; then
            while :; do sleep 1; done
        fi
    done
}
case $1 in
--version) echo "Flatpak 1.16.0" ;;
ps)
    echo Application
    [ -z "${FAKE_RUNNING:-}" ] || echo "$app"
    left=$(cat "$FAKE_DIR/linger" 2>/dev/null || echo 0)
    if [ "$left" -gt 0 ]; then
        echo "$app"
        echo $((left - 1)) > "$FAKE_DIR/linger"
        echo "$app" >> "$FAKE_DIR/lingered"
    fi
    ;;
kill)
    [ -z "${FAKE_KILL_NOOP:-}" ] || exit 0
    pid=$(cat "$FAKE_DIR/app.pid" 2>/dev/null)
    if [ -n "$pid" ] && [ "$(cat "/proc/$pid/comm" 2>/dev/null)" = flatpak ]; then kill -TERM "$pid"; fi
    ;;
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
        --talk-name=*)
            [ -z "${FAKE_GRANT_FAIL:-}" ] || { echo "error: the override could not be written" >&2; exit 1; }
            mkdir -p "$(dirname "$override")"
            printf '[Session Bus Policy]\\norg.freedesktop.Flatpak=talk\\n' > "$override"
            ;;
        esac
    done
    ;;
run)
    shift
    case "$*" in
    *--command=/app/libexec/kensa-helper*)
        [ -z "${FAKE_SANDBOX_FAIL:-}" ] || { echo "the sandbox capture failed" >&2; exit 1; }
        rc=0
        "$FAKE_DIR/deploy-$commit/files/libexec/kensa-helper" capture || rc=$?
        linger
        exit "$rc"
        ;;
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

# The helper of the installed deploy: it answers capture with the archive the test prepared, and refuses a terminal as the real one does
FAKE_DEPLOY_HELPER = """#!/bin/sh
[ "$1" = capture ] || exit 2
[ ! -t 1 ] || exit 3
[ -z "${FAKE_CAPTURE_EXIT:-}" ] || { echo "the capture failed" >&2; exit "$FAKE_CAPTURE_EXIT"; }
cat "$FAKE_DIR/capture.tar"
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

# The account of the user, with a full name that the redaction check can look for
FAKE_GETENT = """#!/bin/sh
echo "$2:x:1000:1000:Fiona Quillfeather,,,:/home/$2:/bin/sh"
"""


# What a capture holds on a host that leaks nothing
CLEAN_CAPTURE = {
    "proc/stat": b"cpu  1 2 3 4\n",
    "proc/meminfo": b"MemTotal:       16318464 kB\n",
    "proc/1/stat": b"1 (proc1) S 0 1 1 0\n",
    "proc/1/cmdline": b"/usr/bin/proc1\0xxxx",
}
CLEAN_LINKS = {"proc/1/exe": "/usr/bin/proc1"}


def box_command() -> str:
    """The command that the message box of a missing grant shows, overrideCommand in src/qml/Main.qml."""
    found = re.search(r'^\s*readonly property string overrideCommand: "([^"]*)"$', (ROOT / "src/qml/Main.qml").read_text(encoding="utf-8"), re.MULTILINE)
    assert found is not None, "src/qml/Main.qml has no overrideCommand"
    return found.group(1)


def unprivileged() -> dict[str, int]:
    """The arguments that run a child as `nobody` when the test itself is root, since the script refuses root."""
    if os.geteuid() != 0:
        return {}
    try:
        entry = pwd.getpwnam("nobody")
        return {"user": entry.pw_uid, "group": entry.pw_gid}
    except KeyError:
        return {"user": 65534, "group": 65534}


def searchable(name: str) -> bool:
    """Whether the script looks for this name in a capture: 4 characters or more, and not a generic word that its report keeps."""
    generic = {"user", "users", "admin", "test", "kensa", "flatpak", "localhost", "linux"}
    os_release = Path("/etc/os-release") if Path("/etc/os-release").exists() else Path("/usr/lib/os-release")
    found = re.search(r"^ID=\"?([^\"\n]*)", os_release.read_text(encoding="utf-8"), re.MULTILINE) if os_release.exists() else None
    if found:
        generic.add(found.group(1).lower())
    return len(name) >= 4 and name.lower() not in generic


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
        for name, text in (("flatpak", FAKE_FLATPAK), ("pkexec", FAKE_PKEXEC), ("systemctl", FAKE_SYSTEMCTL), ("getent", FAKE_GETENT), ("spikes-helper", FAKE_SPIKES)):
            (self.fake / name).write_text(text, encoding="utf-8")
            (self.fake / name).chmod(0o755)
        helper = self.fake / f"deploy-{COMMIT}/files/libexec/kensa-helper"
        helper.parent.mkdir(parents=True)
        helper.write_text(FAKE_DEPLOY_HELPER, encoding="utf-8")
        helper.chmod(0o755)
        self.write_capture(CLEAN_CAPTURE, CLEAN_LINKS)
        self.bundle = self.base / "Kensa.flatpak"
        self.bundle.write_bytes(b"bundle")

    def write_capture(self, files: dict[str, bytes], links: dict[str, str]) -> None:
        """The ustar archive that the fake helper of the deploy writes for capture."""
        with tarfile.open(self.fake / "capture.tar", "w", format=tarfile.USTAR_FORMAT) as archive:
            for name, data in files.items():
                member = tarfile.TarInfo(name)
                member.size = len(data)
                member.mode = 0o644
                archive.addfile(member, io.BytesIO(data))
            for name, target in links.items():
                member = tarfile.TarInfo(name)
                member.type = tarfile.SYMTYPE
                member.linkname = target
                member.mode = 0o777
                archive.addfile(member)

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

    def check(self, *args: str, stdin: str = "", script: Path = SCRIPT, **extra: str) -> subprocess.CompletedProcess[str]:
        """A run that must leave nothing behind: no process of the fakes, no temporary folder, no lock, no modifying call that is not for the user."""
        result = self.script("--report", str(self.report), *args, stdin=stdin, script=script, **extra)
        self.assertEqual(executables_under(self.fake), [], "a fake helper or session helper was left running")
        self.assertEqual(list(self.scratch.iterdir()), [], "the script left its temporary directory behind")
        self.assertTrue(self.lock_is_free(), "the script left its lock held")
        calls = (self.fake / "calls.log").read_text(encoding="utf-8").splitlines() if (self.fake / "calls.log").exists() else []
        for call in calls:
            if re.match(r"(install|override|uninstall) ", call):
                self.assertIn("--user", call)
            self.assertNotIn("remote", call)
        return result

    def shortened(self, *changes: tuple[str, str]) -> Path:
        """A copy of the script with some of its text replaced: a wait cut, which keeps a test short, or a step that forces a state."""
        source = SCRIPT.read_text(encoding="utf-8")
        for old, new in changes:
            self.assertIn(old, source)
            source = source.replace(old, new)
        copy = self.base / "short-wait.sh"
        copy.write_text(source, encoding="utf-8")
        copy.chmod(0o755)
        return copy

    def calls(self) -> list[str]:
        """The arguments of every call of the fake flatpak, in order."""
        log = self.fake / "calls.log"
        return log.read_text(encoding="utf-8").splitlines() if log.exists() else []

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
        self.assertIn("restart, hang, update", result.stdout)

    def test_the_grant_command_is_the_one_the_message_box_shows(self) -> None:
        copied = re.search(r"^grant_command='([^']*)'$", self.source, re.MULTILINE)
        assert copied is not None, "build/live-check.sh has no grant_command"
        self.assertEqual(copied.group(1), box_command())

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
            "INFO  helper start: ",
        ):
            self.assertIn(expected, report)
        self.assertRegex(report, r"PASS  samples: \d+ samples with the system part came within [\d.]+ s after the hello was seen")
        self.assertRegex(report, r"PASS  helper CPU: [\d.]+ ms per sample over \d+ samples, [\d.]+ % of one core at one sample a second")
        self.assertRegex(report, r"PASS  restart: .*; \d+ samples with the system part came within")
        self.assertRegex(report, r"PASS  hello: the helper \d+ answers: version 0.0.1, mode host, name kensa-helper, own file closed, host path same")
        self.assertRegex(report, r"PASS  helper descriptors: none of its \d+ descriptors")
        self.assertRegex(report, r"PASS  helper exit: the helper \d+ ended by itself [\d.]+ s after Kensa ended")
        self.assertIn(f"kill {APP_ID}", self.calls())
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

    def test_samples_without_the_system_part_fail_and_skip_the_cpu_check(self) -> None:
        result = self.check("--only", "start", FAKE_NO_SYSTEM="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertIn("FAIL  samples: the samples came without the system part", report)
        self.assertIn("SKIP  helper CPU: no samples with the system part to count", report)

    def test_a_helper_that_burns_cpu_fails_the_cpu_check(self) -> None:
        result = self.check("--only", "start", FAKE_BUSY="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertRegex(self.text(), r"FAIL  helper CPU: [\d.]+ ms per sample over \d+ samples, [\d.]+ % of one core at one sample a second, over the limit of 50 ms \(5 %\)")

    def test_no_sample_within_the_wait_fails_the_samples_check(self) -> None:
        """The wait of 15 s is cut to 2 s in a copy of the script, which keeps the test short."""
        copy = self.shortened(("samples_after_hello 5 15", "samples_after_hello 5 2"))
        result = self.check("--only", "start", script=copy, FAKE_NO_SAMPLES="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertIn("FAIL  samples: only 0 of 5 samples with the system part came within 2 s after the hello was seen", report)
        self.assertIn("SKIP  helper CPU: no samples with the system part to count", report)

    def test_kensa_ending_during_the_wait_fails_the_samples_check(self) -> None:
        result = self.check("--only", "start", FAKE_ENDS="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertRegex(self.text(), r"FAIL  samples: Kensa ended after \d+ of 5 samples with the system part")

    def test_a_helper_that_outlives_kensa_fails_the_exit_check_and_is_killed(self) -> None:
        result = self.check("--only", "start", FAKE_HELPER_STAYS="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertRegex(report, r"(?m)^FAIL  helper exit: the helper \d+ still runs 3 s after Kensa ended: the script killed it$")
        self.assertIn("PASS  samples: ", report)

    def test_a_stopped_helper_is_reported_hung_killed_and_replaced(self) -> None:
        result = self.check("--only", "hang")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.text()
        self.assertRegex(report, r"PASS  hang: the log says 'the helper failed: Hung' [\d.]+ s after the helper \d+ was stopped with SIGSTOP")
        self.assertRegex(report, r"PASS  hang kill: the stopped helper \d+ is gone: Kensa killed it through HostCommandSignal")
        self.assertRegex(report, r"PASS  hang restart: a new helper \d+ answers in mode host \(own file closed, host path same\); \d+ samples with the system part came within")

    def test_a_hang_without_the_hung_line_fails_and_the_script_kills_the_stopped_helper(self) -> None:
        """The wait of 8 s for the line is cut to 2 s in a copy of the script."""
        copy = self.shortened(("hang_limit=8", "hang_limit=2"))
        result = self.check("--only", "hang", script=copy, FAKE_HANG="ignore")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertRegex(report, r"(?m)^FAIL  hang: the log does not say 'the helper failed: Hung' within 2 s after the helper \d+ was stopped; the helper was still stopped, so the script resumed and killed it$")
        self.assertNotIn("hang kill", report)
        self.assertNotIn("hang restart", report)

    def test_a_stopped_helper_that_kensa_does_not_kill_fails_and_the_script_kills_it(self) -> None:
        """The wait of 5 s for the helper's end is cut to 1 s in a copy of the script."""
        copy = self.shortened(("gone_limit=5", "gone_limit=1"))
        result = self.check("--only", "hang", script=copy, FAKE_HANG="keep")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertIn("PASS  hang: the log says 'the helper failed: Hung' ", report)
        self.assertRegex(report, r"(?m)^FAIL  hang kill: the stopped helper \d+ is still there \(state T\) 1 s after the Hung line: Kensa did not kill it through HostCommandSignal, so the script resumed and killed it$")
        self.assertRegex(report, r"PASS  hang restart: a new helper \d+ answers in mode host")

    def test_a_hung_line_from_before_the_stop_does_not_count(self) -> None:
        """The wait of 8 s for the line is cut to 2 s in a copy of the script."""
        copy = self.shortened(("hang_limit=8", "hang_limit=2"))
        result = self.check("--only", "hang", script=copy, FAKE_STALE_HUNG="1", FAKE_HANG="ignore")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertRegex(self.text(), r"(?m)^FAIL  hang: the log does not say 'the helper failed: Hung' within 2 s after the helper \d+ was stopped; ")

    def test_kensa_not_ended_by_flatpak_kill_skips_the_exit_check(self) -> None:
        """The wait of 8 s for Kensa's end is cut to 1 s in a copy of the script."""
        copy = self.shortened(('while alive "$kensa_pid" && [ "$n" -lt 40 ]', 'while alive "$kensa_pid" && [ "$n" -lt 5 ]'))
        result = self.check("--only", "start", script=copy, FAKE_KILL_NOOP="1")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.text()
        self.assertIn("INFO  Kensa end: flatpak kill did not end Kensa within 8 s, so the script killed its flatpak run process", report)
        self.assertIn("SKIP  helper exit: Kensa was not ended by flatpak kill", report)
        self.assertNotIn("PASS  helper exit", report)

    def test_a_helper_that_failed_after_its_hello_skips_the_exit_check(self) -> None:
        result = self.check("--only", "start", FAKE_FAIL_LINE="1")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(self.text(), r"(?m)^SKIP  helper exit: the log says 'the helper failed' after the hello of the helper \d+, so its end would not show whether it ends with Kensa$")

    def test_a_helper_gone_before_kensa_ends_skips_the_exit_check(self) -> None:
        """A copy of the script kills the helper just before the check, and the fake starts no other."""
        copy = self.shortened(("    # Once per run, the helper of the last hello must end with Kensa\n", '    kill -s KILL "$helper_pid"; wait_gone "$helper_pid" 5 || true\n'))
        result = self.check("--only", "start", script=copy, FAKE_NO_RESTART="1")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertRegex(self.text(), r"(?m)^SKIP  helper exit: the helper \d+ was already gone when the script ended Kensa$")

    def test_a_sandboxed_helper_skips_the_exit_check(self) -> None:
        result = self.check("--only", "start", FAKE_SANDBOXED="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertIn("SKIP  helper exit: the helper runs in mode 'sandboxed', not on the host", report)
        self.assertIn(f"kill {APP_ID}", self.calls())

    def test_an_instance_listed_after_the_sandbox_capture_does_not_block_the_next_start(self) -> None:
        result = self.check("--only", "start,capture,restart", FAKE_LINGER="5")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.text()
        self.assertIn("PASS  capture in the sandbox: ", report)
        self.assertRegex(report, r"PASS  restart: killed \d+, a new helper \d+ answers in mode host")
        self.assertNotIn("already running", report)
        self.assertEqual(len((self.fake / "lingered").read_text(encoding="utf-8").splitlines()), 5, "flatpak ps never listed the ended capture")

    def test_a_kensa_that_already_runs_is_not_started_over(self) -> None:
        """The wait of 8 s for the instance to end is cut to 1 s in a copy of the script."""
        copy = self.shortened(('    if ! no_instance_within 8; then\n        fail "$1"', '    if ! no_instance_within 1; then\n        fail "$1"'))
        result = self.check("--only", "start", script=copy, FAKE_RUNNING="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("FAIL  start: Kensa is already running in this session, and a second launch would hand over to it: close it and run again", self.text())
        calls = (self.fake / "calls.log").read_text(encoding="utf-8").splitlines()
        self.assertGreater(len([call for call in calls if call.startswith("ps ")]), 1, "the script did not wait for the instance to end")
        self.assertEqual([call for call in calls if call.startswith(("run ", "kill "))], [], "the script must not start or kill a Kensa that already runs")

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
        self.assertRegex(report, rf"PASS  grant restored: after the command from Kensa's message box \({re.escape(box_command())}\), the helper \d+ is back on the host through its file; \d+ samples with the system part")
        self.assertRegex(report, r"PASS  degraded samples: the sandboxed helper sends the system totals of the degraded mode: \d+ samples with the system part came within")
        self.assert_box_command_gave_the_grant_back()

    def test_the_grant_step_removes_an_override_that_was_not_there(self) -> None:
        result = self.check("--only", "grant")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(self.override.exists())
        self.assertIn("PASS  override restored: there was no user override and there is none now", self.text())
        self.assert_box_command_gave_the_grant_back()

    def assert_box_command_gave_the_grant_back(self) -> None:
        """The box's command, word for word, ran once, between the start without the grant and the start after it; the fake runs the helper on the host only when an override gives the grant back."""
        calls = self.calls()
        given_back = box_command().removeprefix("flatpak ")
        self.assertEqual(calls.count(given_back), 1, calls)
        removed = calls.index(f"override --user --no-talk-name=org.freedesktop.Flatpak {APP_ID}")
        runs = [index for index, call in enumerate(calls) if call.startswith("run ")]
        self.assertEqual(len(runs), 2, calls)
        self.assertLess(removed, runs[0])
        self.assertLess(runs[0], calls.index(given_back))
        self.assertLess(calls.index(given_back), runs[1])

    def test_visual_shows_kensa_in_a_window_and_reports_the_answers(self) -> None:
        result = self.check("--visual", "--only", "start,grant", stdin="y\nn\n", WAYLAND_DISPLAY="wayland-test")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.text()
        self.assertIn("LOOK  start page has no message box and shows Processor and Memory values that change: yes", report)
        self.assertIn("LOOK  grant box has no Retry button and shows the command that restores host access: no", report)
        self.assertIn(f"show the command '{box_command()}' and no Retry button?", result.stdout)
        runs = [call for call in self.calls() if call.startswith("run ")]
        self.assertEqual(len(runs), 3, runs)
        # The start and the removed grant run in a window, the restored grant offscreen
        self.assertEqual(["QT_QPA_PLATFORM=offscreen" in run for run in runs], [False, False, True])

    def test_a_failed_box_command_fails_the_grant_restore_and_the_override_is_restored(self) -> None:
        original = "[Context]\nshared=network;\n"
        self.override.parent.mkdir(parents=True)
        self.override.write_text(original, encoding="utf-8")
        result = self.check("--only", "grant", FAKE_GRANT_FAIL="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertIn(f"FAIL  grant restored: the command from Kensa's message box ({box_command()}) failed: error: the override could not be written", report)
        self.assertIn("PASS  override restored: the file of the user override is as it was", report)
        self.assertEqual(self.override.read_text(encoding="utf-8"), original)
        self.assertEqual(len([call for call in self.calls() if call.startswith("run ")]), 1)

    def test_visual_with_an_x11_display_only_shows_kensa_in_a_window(self) -> None:
        result = self.check("--visual", "--only", "start", stdin="y\n", DISPLAY=":0")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("LOOK  start page has no message box and shows Processor and Memory values that change: yes", self.text())
        runs = [call for call in self.calls() if call.startswith("run ")]
        self.assertEqual(len(runs), 1, runs)
        self.assertNotIn("QT_QPA_PLATFORM=offscreen", runs[0])

    def test_visual_without_a_graphical_session_skips_the_window_looks(self) -> None:
        result = self.check("--visual", "--only", "start,grant")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.text()
        self.assertIn("SKIP  start page look: no graphical session (WAYLAND_DISPLAY or DISPLAY)", report)
        self.assertIn("SKIP  grant box look: no graphical session (WAYLAND_DISPLAY or DISPLAY)", report)
        self.assertNotIn("LOOK", report)
        self.assertTrue(all("QT_QPA_PLATFORM=offscreen" in call for call in self.calls() if call.startswith("run ")))

    def test_capture_passes_and_does_not_start_kensa(self) -> None:
        result = self.check("--only", "capture")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        report = self.text()
        for expected in (
            "PASS  capture: exit 0, and tar lists 5 members",
            "PASS  capture list: all 5 members are on the fixed list",
            "INFO  capture: 5 members, 1 processes, ",
            "PASS  capture in the sandbox: ",
        ):
            self.assertIn(expected, report)
        self.assertRegex(report, r"PASS  capture redaction: no .* in the member names, files and link targets")
        self.assertNotIn("SKIP", report)
        calls = (self.fake / "calls.log").read_text(encoding="utf-8").splitlines()
        self.assertEqual([call for call in calls if call.startswith("run ") and "--command=/app/libexec/kensa-helper" not in call], [])
        self.assertEqual(len([call for call in calls if call.startswith("run ")]), 1)

    def test_a_member_off_the_fixed_list_fails_the_list_check_without_its_name_and_skips_the_extraction(self) -> None:
        self.write_capture({**CLEAN_CAPTURE, "proc/net/dev": b"lo: 1\n"}, CLEAN_LINKS)
        result = self.check("--only", "capture")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertIn("FAIL  capture list: members not on the fixed list: 1 of 6", report)
        self.assertIn("PASS  capture: exit 0, and tar lists 6 members", report)
        self.assertIn("SKIP  capture redaction: the archive is not extracted while it holds members off the fixed list", report)
        self.assertNotIn("net/dev", report + result.stdout)

    def test_a_capture_that_exits_non_zero_fails(self) -> None:
        result = self.check("--only", "capture", FAKE_CAPTURE_EXIT="7")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertIn("FAIL  capture: exit 7, and tar lists no members: the capture failed", report)
        self.assertNotIn("capture list", report)

    def test_an_archive_that_tar_cannot_read_fails_without_the_text_of_tar(self) -> None:
        (self.fake / "capture.tar").write_bytes(b"not a tar archive\n" * 200)
        result = self.check("--only", "capture")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertRegex(report, r"(?m)^FAIL  capture: exit 0, and tar lists no members$")
        self.assertNotIn("tar:", report + result.stdout)

    def test_an_archive_without_a_process_fails(self) -> None:
        self.write_capture({"proc/stat": b"cpu  1 2 3 4\n", "proc/meminfo": b"MemTotal:       16318464 kB\n"}, {})
        result = self.check("--only", "capture")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("FAIL  capture: exit 0, and tar lists 2 members, but none of a process", self.text())

    def test_a_missing_helper_file_fails_the_capture(self) -> None:
        (self.fake / f"deploy-{COMMIT}/files/libexec/kensa-helper").unlink()
        result = self.check("--only", "capture")
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn("FAIL  capture: no executable helper at ", self.text())

    def test_a_capture_that_times_out_says_so(self) -> None:
        slow = self.base / "slow"
        slow.mkdir()
        (slow / "timeout").write_text("#!/bin/sh\nexit 124\n", encoding="utf-8")
        (slow / "timeout").chmod(0o755)
        result = self.check("--only", "capture", PATH=f"{slow}:{self.fake}:{os.environ['PATH']}")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertIn("FAIL  capture: timed out after 120 s", report)
        self.assertIn("FAIL  capture in the sandbox: timed out after 120 s", report)

    def test_a_failed_capture_in_the_sandbox_fails_that_check_only(self) -> None:
        result = self.check("--only", "capture", FAKE_SANDBOX_FAIL="1")
        self.assertEqual(result.returncode, 1, result.stdout)
        report = self.text()
        self.assertIn("PASS  capture: exit 0, and tar lists 5 members", report)
        self.assertIn("PASS  capture redaction: ", report)
        self.assertIn("FAIL  capture in the sandbox: no readable archive that holds proc/stat: the sandbox capture failed", report)

    def assert_leak(self, kind: str, value: str, *placeholders: str) -> None:
        """A capture that holds the value in a file: the redaction check fails at the kind, and neither the value nor what the report writes in its place reaches the report or the terminal."""
        self.write_capture({**CLEAN_CAPTURE, "proc/1/cmdline": f"/usr/bin/{value}\0xxxx".encode()}, CLEAN_LINKS)
        result = self.check("--only", "capture")
        self.assertEqual(result.returncode, 1, result.stdout)
        for shown in (self.text(), result.stdout):
            self.assertRegex(shown, rf"(?m)^FAIL  capture redaction: found in the capture: {kind}$")
            for hidden in (value, *placeholders):
                self.assertNotIn(hidden, shown)

    def test_the_user_name_in_a_member_fails_the_redaction_check_without_being_printed(self) -> None:
        name = pwd.getpwuid(unprivileged().get("user", os.geteuid())).pw_name
        if not searchable(name):
            self.skipTest(f"the user name is a generic word or too short for the check ({len(name)} characters)")
        self.assert_leak("user name", name, "<user>")

    def test_the_host_name_in_a_member_fails_the_redaction_check_without_being_printed(self) -> None:
        host = Path("/proc/sys/kernel/hostname").read_text(encoding="utf-8").strip()
        if not searchable(host):
            self.skipTest(f"the host name is a generic word or too short for the check ({len(host)} characters)")
        self.assert_leak("host name", host, "<host>")

    def test_the_machine_id_in_a_member_fails_the_redaction_check_without_being_printed(self) -> None:
        path = Path("/etc/machine-id")
        machine = path.read_text(encoding="utf-8").strip() if path.is_file() else ""
        if not machine:
            self.skipTest("this host has no machine id")
        self.assert_leak("machine id", machine, "<machine-id>")

    def test_the_full_name_in_a_member_fails_the_redaction_check_without_being_printed(self) -> None:
        self.assert_leak("full name", "Quillfeather", "<name>", "Fiona")

    def test_the_home_folder_in_a_file_or_a_link_fails_the_redaction_check(self) -> None:
        for where, files, links in (
            ("file", {**CLEAN_CAPTURE, "proc/1/cmdline": f"{self.home}/bin/tool\0xxxx".encode()}, CLEAN_LINKS),
            ("link", CLEAN_CAPTURE, {"proc/1/exe": f"{self.home}/bin/tool"}),
        ):
            with self.subTest(where=where):
                self.write_capture(files, links)
                result = self.check("--only", "capture")
                self.assertEqual(result.returncode, 1, result.stdout)
                for shown in (self.text(), result.stdout):
                    self.assertRegex(shown, r"(?m)^FAIL  capture redaction: found in the capture: home folder$")
                    self.assertNotIn(str(self.home), shown)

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
        self.assertRegex(report, r"PASS  update restart: killed \d+, a new helper \d+ answers in mode host.*; \d+ samples with the system part came within")


if __name__ == "__main__":
    unittest.main()
