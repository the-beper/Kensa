<!--
SPDX-FileCopyrightText: 2026 Kensa contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Security policy

## Reporting

Use GitHub's private security advisory (`https://github.com/the-beper/Kensa/security/advisories/new`), not a public issue. There is no security team, just one maintainer; for anything time-critical, say so in the advisory text.

Please include the version or commit (`flatpak info io.github.the_beper.kensa` shows the version), how it was installed (a Flatpak bundle or a build from source), your distribution and desktop, and a minimal reproduction. Leave out process lists, command lines, user names and logs that you do not want to publish.

## Supported versions

No release is published yet (0.0.1 is a development build), so fixes land on `main` only. From the first release on, the most recent release and `main` are supported, and older releases get no backport.

## Scope and threat model

Kensa is a task manager: it is meant to show the processes, services and users of the computer and to act on them, so its security rests on the boundary between the interface, which runs in the Flatpak sandbox, and the host. Today only the interface exists. The bundle does not reach the host, and `kensa-helper`, the program that will, only runs a self-test that reports what it sees of the system it runs on. A build with the `spikes` Cargo feature, which no release and not the Flatpak enables, also has two temporary commands that talk to systemd over D-Bus (one starts a harmless transient unit); they take no argument, and the bundle does not contain them.

### Sandbox grants

The manifest grants only the baseline of a desktop app:

| Grant | Why |
| --- | --- |
| `--socket=wayland` | The window |
| `--socket=fallback-x11` | The window on a session without Wayland. On X11 every client can read the input and the windows of the others; that is a property of X11, not of Kensa |
| `--share=ipc` | The host's System V IPC namespace, which the shared memory of X11 needs |
| `--device=dri` | The GPU, for Qt Quick's hardware rendering |

The manifest grants no network access and no file-system or bus access. The KDE runtime adds its own to every KDE app: read-only access to `~/.config/kdeglobals`, for the colour scheme and fonts, and talk access to three session-bus names, `org.kde.KGlobalSettings`, `org.kde.kconfig.notify` and `com.canonical.AppMenu.Registrar`. The single-instance name `io.github.the_beper.kensa` is under the app's own id and needs no grant. The smoke test, `build/flatpak/test-flatpak.sh`, compares the grants of the installed app, the runtime's included, with the allowlist in `build/release/verify_flatpak_permissions.py`, and a new grant changes the manifest, the allowlist and this page in the same change.

### Host access (planned)

The process list, host data and every action will come through one more grant, `--talk-name=org.freedesktop.Flatpak`, which lets Kensa start `kensa-helper` on the host with your rights. That grant is a way out of the sandbox by design. When it arrives, this page gains the helper's threat model; the design and the rules the helper follows are in the [architecture overview](docs/architecture.md#helper-security-rules). Removing the grant, with Flatseal or `flatpak override`, will leave Kensa in a degraded mode that stays inside the sandbox and shows system-wide counters only.

Kensa will not request system-bus names, the session-bus name `org.freedesktop.systemd1`, network access, `--device=all`, `host-root`, access to `/sys`, `/run/udev` or the journal files, or file-system grants for desktop and autostart files: the helper covers what they would give, behind a closed set of requests.

### Text from other processes

Process names, command lines and paths are written by whoever started the process, another user included. Kensa shows them as plain text, never as rich text, and does not parse them on the host. A regression that renders such text as markup is a vulnerability, not a styling bug.
