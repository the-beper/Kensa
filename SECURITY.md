<!--
SPDX-FileCopyrightText: 2026 Kensa contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Security policy

## Reporting

Use GitHub's private security advisory (`https://github.com/the-beper/Kensa/security/advisories/new`), not a public issue. There is no security team, just one maintainer; for anything time-critical, say so in the advisory text.

Please include the version or commit (`flatpak info io.github.the_beper.Kensa` shows the version), how it was installed (a Flatpak bundle or a build from source), your distribution and desktop, and a minimal reproduction. Leave out process lists, command lines, user names and logs that you do not want to publish.

## Supported versions

No release is published yet (0.0.1 is a development build), so fixes land on `main` only. From the first release on, the most recent release and `main` are supported, and older releases get no backport.

## Scope and threat model

Kensa is a task manager: it is meant to show the processes, services and users of the computer and to act on them, so its security rests on the boundary between the interface, which runs in the Flatpak sandbox, and the host. `kensa-helper`, the program that works on the host, is started by the interface and answers on a socket pair. A build with the `spikes` Cargo feature, which no release and not the Flatpak enables, also has two temporary commands that talk to systemd over D-Bus (one starts a harmless transient unit); they take no argument, and the bundle does not contain them.

### Sandbox grants

The manifest grants the baseline of a desktop app and one way out of the sandbox:

| Grant | Why |
| --- | --- |
| `--socket=wayland` | The window |
| `--socket=fallback-x11` | The window on a session without Wayland. On X11 every client can read the input and the windows of the others; that is a property of X11, not of Kensa |
| `--share=ipc` | The host's System V IPC namespace, which the shared memory of X11 needs |
| `--device=dri` | The GPU, for Qt Quick's hardware rendering |
| `--talk-name=org.freedesktop.Flatpak` | Starts `kensa-helper` on the host through the Flatpak session helper ([Host access](#host-access)) |

The manifest grants no network access, no file-system access and no other bus access. The KDE runtime adds its own to every KDE app: read-only access to `~/.config/kdeglobals`, for the colour scheme and fonts, and talk access to three session-bus names, `org.kde.KGlobalSettings`, `org.kde.kconfig.notify` and `com.canonical.AppMenu.Registrar`. The single-instance name `io.github.the_beper.Kensa` is under the app's own id and needs no grant. The smoke test, `build/flatpak/test-flatpak.sh`, compares the grants of the installed app, the runtime's included, with the allowlist in `build/release/verify_flatpak_permissions.py`, and a new grant changes the manifest, the allowlist and this page in the same change.

### Host access

`--talk-name=org.freedesktop.Flatpak` lets Kensa call `HostCommand` of `org.freedesktop.Flatpak.Development`, which runs any program on the host with your rights. The grant is a way out of the sandbox by design, and it is the only one: Flathub's linter reports it as `finish-args-flatpak-spawn-access`, which `build/flatpak/lint-flatpak.sh` accepts for that reason. Kensa uses it for one program, `kensa-helper`.

| Property | What holds |
| --- | --- |
| What runs | The helper file that the app opened inside the sandbox, passed as descriptor 4 and executed through `/proc/self/fd/4`, or the helper at the app's own path. No other program is started and no argument comes from user input |
| How it talks | One socket pair, inherited as descriptor 3: no path, no listener, nothing else on the machine can connect. The helper closes descriptor 4 and names itself when it starts |
| Requests | A closed set, the requests of `protocol/kensa.proto`; the helper serves `Capture` and answers the others as unsupported. None takes a program, a path or an environment variable from the interface |
| Capture | An archive of `/proc` files for bug reports and tests. The interface does not offer it yet; when it does, Kensa writes it to a file you choose and sends it nowhere ([details](docs/architecture.md#capture)) |
| Capture holds | The system counters, the CPU model, disk device names and, per process, its PID, state, times, memory and numeric user ID |
| Capture replaces | Before anything leaves the helper, with numbered stand-ins: process names (`firefox` becomes `proc3`), command lines (the program becomes `/usr/bin/proc3`, each other argument a run of `x` as long as it was, 200 at most), executable paths, mount points other than `/`, `/boot`, `/home` and `/var`, mount sources, FUSE program names other than a few well-known ones, network interface names and cgroup unit names. Names stay for kernel threads and for the system's own services run by root (`sshd`), so a capture shows which services run |
| Capture never holds | Environments, memory maps, the list of a process's open files, anything under `/etc`, the host name, user names |
| Lifetime | `WATCH_BUS` ends the helper when the app leaves the bus, and the helper ends when the socket does. A helper that stops answering is killed through `HostCommandSignal`, which only the caller that started it may send |
| Actions on processes | `kensa-helper act <verb> <pid> <start time>` ends one process, named by its PID and start time, through a pidfd. It refuses PID 1, PID 2, kernel threads, its own process and its caller, and processes whose cgroup has a scope named like Kensa's own (a guard against mistakes: any user can name a scope so), and it ignores its environment. The interface does not call it yet; as root, through `pkexec`, it will be the only privileged code |
| Version check | The interface compares the helper's version, schema id and protocol version with its own: a helper on the host that differs is killed and the sandboxed one runs, and a sandboxed helper that differs is not used at all. The helper also reports whether the path the app gave it is the file it runs from (same device and inode), which is informational at the start. This is not a defence for `pkexec`: on a user installation the same user can swap the file after the check, so a later `pkexec` call must not rely on it |
| Development override | `KENSA_HELPER` names the helper of a development build and `KENSA_HELPER_ROOT` a folder whose `proc/` the helper reads instead of `/proc`; both are honoured only where there is no Flatpak sandbox (no `/.flatpak-info`). In the sandbox the first would name a file to run on the host and the second would make the helper report another folder as the host, so both are ignored there |

Removing the grant, with Flatseal or `flatpak override --user --no-talk-name=org.freedesktop.Flatpak io.github.the_beper.Kensa`, leaves Kensa in a degraded mode: the same helper runs inside the sandbox and shows system-wide counters only, and a message says how to restore access. The design and the rules the helper follows are in the [architecture overview](docs/architecture.md#helper-security-rules).

Kensa does not request system-bus names, the session-bus name `org.freedesktop.systemd1`, network access, `--device=all`, `host-root`, access to `/sys`, `/run/udev` or the journal files, or file-system grants for desktop and autostart files: the helper covers what they would give, behind a closed set of requests.

### Text from other processes

Process names, command lines and paths are written by whoever started the process, another user included. Kensa shows them as plain text, never as rich text, and does not parse them on the host. A regression that renders such text as markup is a vulnerability, not a styling bug.
