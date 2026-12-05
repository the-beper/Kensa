#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
"""Starts the real kensa binary offscreen and fails on any QML load problem.

Usage: shell_smoke.py <kensa binary>. The app must still be running after the grace period (killed by this script, which is the pass), with a private HOME-like tree and its own session bus; any QML warning, a crash or an early exit fails.
"""
import os
import subprocess
import sys
import tempfile

# Scaled like the waits of the UI tests (tests/UiHarness.h), an integer from 1 to 10: a slow runner loads the QML later
_SCALE = os.environ.get("KENSA_TEST_TIMEOUT_SCALE", "")
GRACE_SECONDS = 6 * (min(max(int(_SCALE), 1), 10) if _SCALE.isdigit() else 1)
BAD_MARKERS = ("qml:", ".qml:", "is not a type", "failed to load", "Cannot assign", "ReferenceError", "TypeError", "Unable to", "Could not load")

# Messages that are not the app's behaviour, each with the reason it is tolerated; the same list as kKnownNoise in tests/UiHarness.h, none so far
KNOWN_NOISE: tuple[str, ...] = ()


def run(binary: str) -> int:
    with tempfile.TemporaryDirectory() as home:
        env = dict(os.environ)
        env.update(
            QT_QPA_PLATFORM="offscreen",
            # Without these the app's messages never reach stderr under a bare session bus
            QT_LOGGING_TO_CONSOLE="1",
            QT_FORCE_STDERR_LOGGING="1",
            XDG_DATA_HOME=f"{home}/data",
            XDG_CONFIG_HOME=f"{home}/config",
            XDG_CACHE_HOME=f"{home}/cache",
            XDG_RUNTIME_DIR=f"{home}/run",
        )
        os.makedirs(env["XDG_RUNTIME_DIR"], mode=0o700)
        command = ["dbus-run-session", "--", "timeout", "--signal=TERM", str(GRACE_SECONDS), binary]
        result = subprocess.run(command, env=env, capture_output=True, text=True, errors="replace")
        output = result.stdout + result.stderr
        # timeout(1) answers 124 when it had to stop a still-running app: the pass
        if result.returncode != 124:
            print(f"kensa exited early with {result.returncode}:\n{output}")
            return 1
        bad = [
            line
            for line in output.splitlines()
            if any(marker in line for marker in BAD_MARKERS) and not any(noise in line for noise in KNOWN_NOISE)
        ]
        if bad:
            print("QML problems:\n" + "\n".join(bad))
            return 1
    return 0


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    if run(os.path.abspath(sys.argv[1])):
        return 1
    print("shell loaded without QML problems")
    return 0


if __name__ == "__main__":
    sys.exit(main())
