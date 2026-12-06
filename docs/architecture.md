<!--
SPDX-FileCopyrightText: 2026 Kensa contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Architecture

## Contents

- [Overview](#overview)
- [Decisions](#decisions)
- [Helper security rules](#helper-security-rules)
- [Protocol rules](#protocol-rules)
- [Code map](#code-map)
- [Prototypes to finish](#prototypes-to-finish)
- [Deliberate exceptions to the KDE HIG](#deliberate-exceptions-to-the-kde-hig)
- [Known limitations](#known-limitations)

Kensa is a task manager for KDE Plasma 6 made of two programs: `kensa`, a C++20, Qt 6 and Kirigami application that runs in the Flatpak sandbox and owns the whole interface, and `kensa-helper`, a Rust program built as a static binary that does the work on the host behind a closed, versioned protocol.

This page is for contributors: the design, the rules at the boundary between the two programs, and a map of the code. How to build, test and check it is in [CONTRIBUTING.md](../CONTRIBUTING.md). Most of the design is not built yet. The tree holds the window with a placeholder page that shows the state of the helper, the start and supervision of the helper, a helper that answers on its socket, and `act` (and, in a build with the `spikes` feature only, two temporary systemd checks), and every part that does not exist yet is marked as planned.

## Overview

A Flatpak app has a PID namespace of its own and sees only its own processes, so a task manager needs code on the host, whatever language it is written in. Kensa splits the work along that line:

```mermaid
flowchart LR
    subgraph SB["Flatpak sandbox"]
        UI["kensa: QML pages, models, history, desktop integration"]
        DH["kensa-helper serve --sandboxed: degraded mode only"]
    end
    subgraph HOST["Host, with the user's rights"]
        FSH["flatpak-session-helper"]
        H["kensa-helper serve"]
        SRC["/proc, /sys, cgroups, /etc, desktop files"]
        BUS["system bus and user manager"]
        TOOLS["journalctl, udevadm"]
    end
    subgraph ROOT["Host, as root, one action"]
        PK["pkexec kensa-helper act"]
    end
    UI -- "HostCommand" --> FSH
    FSH -- "starts" --> H
    UI <-- "protobuf frames on a socket pair" --> H
    H --> SRC
    H --> BUS
    H --> TOOLS
    H --> PK
    UI -. "grant removed" .-> DH
```

| Process | Runs | Job | State |
| --- | --- | --- | --- |
| `kensa` | In the sandbox, one instance (`KDBusService::Unique`) | The interface, the models, the history, the desktop integration; starts and supervises the helper | The window with a placeholder page, and `HostLauncher` |
| `kensa-helper serve` | On the host, a child of `flatpak-session-helper`, one per run of `kensa` | Host data, app identity, actions on the user's own processes, host D-Bus services, host tools | Starts and answers on its socket; the data is planned |
| `kensa-helper serve --sandboxed` | In the sandbox, a child of `kensa` | The degraded mode: system-wide counters only | Starts; the counters are planned |
| `kensa-helper act` | On the host, as root through `pkexec`; one action, then it exits | Actions on other users' processes, and raised priority | Ends one process; the interface does not call it yet |
| `kensa-helper self-test` | Anywhere | Prints what the helper sees of the system it runs on, as `key=value` lines, and how long a scan of its processes takes | Exists |
| `kensa-helper spike-units` and `spike-transient-unit` | On the host | Temporary checks of the systemd client: the first lists the units of the system manager, subscribes and counts unit changes for 5 s (read only); the second starts a harmless transient unit, `kensa-spike-<pid>.service` running `/usr/bin/true`, on the user manager (a write). Neither takes an argument, and both exist only in a build with the `spikes` Cargo feature, which no release and not the Flatpak enables. Both are deleted when the systemd client of the Services page replaces them | Exists, behind a feature |

The start, the supervision and `act` exist; the rest of this section is planned. Until the protocol client exists, the helper and the interface speak a line protocol of the start (`hello`, `sample`, `ack` and `configure`, documented in `helper/src/serve.rs`), which `HelperLink` reads. A client on the `kensa.v1` frames of `protocol/kensa.proto` replaces both the line protocol and `HelperLink` next; `Hello` of the frames already carries the pid, process name, fd 4 and host-path results and the version that the line protocol's hello reports.

### How the helper starts

`kensa` opens its own copy of the helper, `/app/libexec/kensa-helper`, and calls `HostCommand` of `org.freedesktop.Flatpak.Development` with that file as fd 4 and one end of a socket pair as fd 3, running `/proc/self/fd/4 serve`. A restart after a Flatpak update therefore still runs the build of the running deploy; if that start fails, Kensa runs the helper from the deploy's path instead. The `WATCH_BUS` flag makes the session helper signal the helper when `kensa` goes away, and the helper also exits at the end of file on fd 3.

The helper speaks first. Its `Hello` carries the protocol version, the build, the frame caps, what the interface checks about the helper's own start (its PID and name, fd 4, the `--host-path` inode check) and the capabilities it found on the host (cgroup v2, pidfds, a reachable system bus, the host tools in `PATH`, the page size and others), which the interface turns into features it shows, hides or explains. No `Hello` within 3 s counts as a failed start.

The helper's `--host-path` argument is the helper's path on the host, which the interface builds from `app-path` in `/.flatpak-info`. The helper reports whether that file is the very file it runs from (same device and inode as `/proc/self/exe`) in its hello. A `different` or `missing` answer changes nothing at the start (the app-path start runs the file at that path, so it always says `same`); it tells the administrator path that the path is stale. The interface also compares the helper's version with its own: a helper on the host of another version is killed and the sandboxed helper runs instead, with a message box that asks to start Kensa again. This check is not a defence for the `pkexec` path: on a user installation the deploy files belong to the same user, so code running as that user can swap the file between the check and the `pkexec` call, and a later change that runs `pkexec` must not rely on it. The command that the administrator path will run, and that is tried by hand until the interface calls it, is `pkexec --disable-internal-agent <host path> act term <pid> <start time>`; the start time is field 22 of `/proc/<pid>/stat`.

### Samples

After `Configure` (interval, profile, the columns shown), the helper samples on its own timer and sends one `Sample` per tick. The interface answers `Ack` once the GUI thread has applied it, and while a sample is unacknowledged the helper skips its next scan, so a busy interface costs neither CPU nor socket buffer. A sample is columnar and a difference against what the app holds: a process is sent once as an added record with its text (command line, executable, cgroup), under a slot the helper gives it, and later samples carry packed numbers indexed by that slot. A change of a process that stays (a new parent, an exec) is a changed record with a text state that says what happens to the stored text; an identity gets at most one changed record per 5 s, carrying its latest state, except for the text that follows a pending record: it goes out as soon as it is read and leaves the 5 s window where it was, unless the process changed in the same sample, in which case the limit applies. Text that does not fit the 4 MiB of text a sample may carry goes out as pending and follows in a changed record, the text that waits first, so that rows and text arrive over a few samples on a host with tens of thousands of processes; a quarter of those 4 MiB is kept for app records, so a backlog of text cannot hold back a new app and the rows that name it. The builder commits what a sample says at encoding time, so an app that refuses a sample must end the link: the helper does not resend it, which the app's client on frames does once it replaces the line protocol.

### Failures and the degraded mode

When the helper exits, or sends no sample for four intervals, the interface kills it if needed and starts it again after 0.5, 1, 2 and 4 s, at most four times a minute. After that it falls back to the degraded mode, with a message box that names the failure and offers Retry.

The state of the helper (starting, on the host, in the sandbox, restarting, none) shows on the start page, only while it starts or restarts, and a message box names a failure that lasts: without the grant it gives the command that restores it and asks to start Kensa again, since an override applies from the next start; after a version mismatch it asks for the same restart; with no helper at all it suggests reinstalling and reporting; in the other cases it offers Retry. The texts say what the user can do first and call the helper "the program that reads" the data. Running the helper from `KENSA_HELPER` is honoured only outside a Flatpak sandbox, where it names a development build. The degraded mode is also what runs when `--talk-name=org.freedesktop.Flatpak` is removed. The same binary then runs inside the sandbox and the pages keep the system-wide counters (CPU, memory, swap, pressure, disks, network, GPU, sensors, batteries); a message box names the main things that are missing (processes, apps and services; the page for each lists the rest) and the command that restores host access, `flatpak override --user --talk-name=org.freedesktop.Flatpak io.github.the_beper.Kensa`. Since nothing else in the manifest leads out of the sandbox, the degraded mode is a real containment mode.

## Decisions

| Decision | Reason |
| --- | --- |
| Flatpak only, for x86_64 and aarch64; no native packages and no AppImage | One package to build and test, natively on both architectures in CI. The sandbox bounds the interface, which shows text that any process can write, and the KDE runtime brings the updates of Qt and KDE Frameworks without a Kensa release |
| The interface is C++20, Qt 6 and Kirigami | Kirigami, KDE Frameworks and QML are C++-first: `KDBusService`, `KConfig`, `KNotification`, `KStatusNotifierItem` and `KGlobalAccel` need no bindings, and the build, the UI test harness and the checks come from two existing C++ and QML apps ([THIRD_PARTY.md](../THIRD_PARTY.md#carried-over-from-kinefin-and-kuickshare)) |
| The host work is a separate Rust program, built static for `<arch>-unknown-linux-musl` and started once per run | The helper is the only code outside the sandbox, it reads data that other users' processes control, and as root it serves the administrator path, so a parser bug there must not become memory corruption. A static binary uses no library of the host, so one build serves every distribution. One start per run, rather than one per sample or action, keeps the cost of a start out of every tick |
| One grant out of the sandbox, `--talk-name=org.freedesktop.Flatpak` | System-bus and user-manager calls run in the helper, so the sandbox needs no system-bus names and no session-bus `org.freedesktop.systemd1`, which would be a way out as wide as the Flatpak grant. With a single way out, removing it contains the app, and Kensa still runs in the degraded mode |
| A closed, versioned protocol: protobuf frames over a socket pair (planned) | The socket pair has no path and no listener, so nothing else on the machine can connect. A closed set of requests can be reviewed: no request carries an argv, a shell string, a path or an environment variable. One `.proto` file describes both sides, and the [protocol rules](#protocol-rules) keep peers of different versions compatible |
| Text from other processes is parsed only in the interface (planned) | The helper measures and computes numbers; names, command lines, paths and other users' cgroup paths cross the protocol as bytes, so a parser bug on that text stays inside the sandbox |
| Administrator actions run one at a time through `pkexec` (planned) | A Flatpak cannot install a polkit policy, so the helper runs `pkexec kensa-helper act <verb> <pid> <start time> [<value>]` for each action, and no root process stays behind. pkexec's prompt keeps the end of a long command line, where the verb and the target stand. An administrator session and a root service, both opt-in, are planned after 1.0 |
| Releases will come from a signed Flatpak repository on GitHub Pages (planned); no Flathub submission is planned | Both architectures are built by this repository's CI and signed with the project's key. The design keeps a Flathub submission possible: one grant out of the sandbox, a real degraded mode, a manifest that can be written by hand |
| GPL-3.0-or-later | The license of the projects Kensa takes files from or plans to port code from (Kinefin, KuickShare, Mission Center's magpie, Resources and TuxManager), so copied and ported files keep their terms |

## Helper security rules

The helper is the only code of Kensa outside the sandbox. It is not a boundary against Kensa's own interface, which can already start host commands through the same grant. Its rules matter because the administrator path reuses its code, and because a closed set of requests can be reviewed while a "run this" primitive cannot.

The rules bind every change to `helper/`, to the protocol and to the code of the interface that speaks it. Today the helper has `--version`, `self-test`, `serve` and `act` and, behind the `spikes` feature, two systemd checks (typed, no argument, a 5 s deadline on every D-Bus call); of these rules the lints, the start rule, the root mode, the protected processes and the deadlines already apply (in `helper/Cargo.toml`, `helper/src/serve.rs`, `helper/src/act.rs` and `helper/src/bus.rs`).

| Rule | Detail |
| --- | --- |
| Closed request set | Only the requests of `protocol/kensa.proto`; anything else is refused with `NotAllowed`. No string from the interface reaches `exec`, `open` or a shell: processes are named by PID and start time, units by names checked against systemd's naming rules, and host tools (`journalctl`, `udevadm`) run from fixed argv templates with validated, typed arguments. Run new task is not a request: the interface runs it through its own `HostCommand`, so the helper never executes what a user typed |
| Process identity | A process is its PID and its start time (field 22 of `/proc/<pid>/stat`). The helper opens a pidfd first (`pidfd_open`), then reads and compares the start time, then acts through the pidfd (`pidfd_send_signal`). For calls with no pidfd variant (`setpriority`, `sched_setaffinity`, `ioprio_set`) it acts by PID and then checks through the pidfd that the process is still alive, answering `IdentityChanged` otherwise |
| No pidfd, no action | Without `pidfd_open` (Linux before 5.3) every action is refused with `Unsupported`; there is no fallback to bare PIDs |
| Protected processes | PID 1, PID 2, kernel threads, the helper and its children, and every process in Kensa's own scope (`app-flatpak-io.github.the_beper.Kensa-*.scope`) are refused with `Protected` |
| Bounds | Frames are capped at 64 KiB toward the helper and 16 MiB from it, both announced in `Hello`; a larger length prefix closes the connection, and every decoder on both sides allocates within the frame it reads. The app reads at most `min(announced cap, 16 MiB)` and reads the first frame, `Hello`, under a fixed 64 KiB (`LocalFrameCap` and `HelloFrameCap` in `src/protocol/Frame.h`). The helper cuts text before it sends it and the app cuts again when it stores it: `comm` at 64 bytes, `exe` and cgroup paths at 4 KiB, a `cmdline` at 32 KiB, user names at 256 bytes and app texts at 1 KiB. The app refuses a whole sample, leaving its store untouched, that names a slot at or above 65,536 or beyond the rows plus the new ones, frees or lists a slot twice, adds a row on a live slot, has columns of different lengths or a state byte above 127, or has more than 65,536 new processes, 4,096 users or 4,096 apps (counted on the wire, before QtProtobuf makes an object for each entry). Environments, maps and tool output will have a cap per part |
| Deadlines | Every request has one: 5 s for D-Bus calls, 10 s for host tools, and none while an authorisation prompt is open, which the user can cancel. Reads that can block (a process stuck in the kernel, a dead network mount) run off the sampling thread with a deadline of their own |
| Allow lists | Signals TERM and KILL in v1, and STOP, CONT, HUP, INT, USR1 and USR2 in later minors; nice from -20 to 19; affinity within the possible CPUs; I/O classes and levels within range; unit names by systemd's rules |
| Text from other users | `comm`, `cmdline`, the `exe` target, environments, maps, fd targets and other users' cgroup paths cross the protocol as bytes and are parsed only in the interface, and so is the JSON of host tools and services (journal entries, userdb records). The interface shows such text as plain text only; `tests/test_qml_text_sources.cpp` keeps rich-text properties to translated literals |
| Errors | A closed enum (`NoSuchProcess`, `IdentityChanged`, `Protected`, `PermissionDenied`, `NotAllowed`, `Timeout`, `Cancelled`, `Unsupported`, `HelperGone`) that the interface maps to translated text. No string from the helper is ever shown to the user; details go to the log |
| Root mode | `act <verb> <pid> <start time>` (`term` or `kill` for now, and the `[<value>]` of later verbs) takes integers at fixed positions only, reads the numeric fields of `stat`, searches the target's `cgroup` file for Kensa's own scope name (a guard against mistakes, since any user can name a scope so, not a security boundary) and reads its own pidfd's entry in `fdinfo`, each file up to 64 KiB, checks the identity again as root, refuses PID 1, PID 2 and kernel threads, ignores the environment, refuses `--root`, acts once and exits. It answers `ok` or `error <Name>` on stdout with a name of the closed error list, and the exit code says the same: 10 `NoSuchProcess`, 11 `IdentityChanged`, 12 `Protected`, 13 `PermissionDenied`, 14 `Unsupported`, 15 `NotAllowed` (an unreadable `stat`), 0 success and 2 a usage error. The helper gives `pkexec` the path the interface passed only after checking that it is the same file as the running helper |
| Start | The helper closes fd 4 (its own file) at once and sets its process name. It will drop `LD_PRELOAD` and `LD_LIBRARY_PATH` before it starts any host tool, which applies once the first host tool exists: none does yet |
| Panics | Parsers return errors. Clippy's `unwrap_used`, `expect_used` and `indexing_slicing` are denied, and the `helper` profile the Flatpak builds with has `panic = "abort"`, so a panic that slips through ends the helper and the restart path takes over |
| `unsafe` | Only in the `sys` module (`pidfd_open`, `pidfd_send_signal`, `prctl`, closing the inherited file and taking the socket), each block with a `// SAFETY:` comment, and denied everywhere else. Its libc declarations are hand-written until the `libc` crate arrives |
| Libraries | The standard library; `zbus` with only the `proxy` and `default-rt` features (its own single-threaded runtime, so no tokio and no async-io) and `zruntime`, that runtime, named only to put a deadline on each wait, both behind the `spikes` feature until the systemd client is written; `prost` for the protocol messages (with `prost-build` at build time), and later `libc`; any other crate needs a reason in review and a row in [THIRD_PARTY.md](../THIRD_PARTY.md). `deny.toml` checks licenses, sources and advisories of the whole graph. No NSS and no `dlopen`: the helper reads `/etc/passwd` and asks the userdb socket for user names |
| Hardware | The helper never wakes a runtime-suspended GPU: it reads the device's `power/runtime_status` before any other file of it |
| Files | The helper writes only the `Hidden=true` autostart copies the user asks for, and keeps no state on the host, so nothing of it outlives an uninstall |
| Documentation | A change of the boundary updates this page and [SECURITY.md](../SECURITY.md) in the same change |

## Protocol rules

`protocol/kensa.proto` is the only description of the contract between the two programs. `prost-build` generates the Rust side in `helper/build.rs` and `qt_add_protobuf` the C++ side, both with the `protoc` of the SDK or the build image (`PROTOC` or the `PATH`), and no generated code is committed. The schema is v1 and may still change until the 0.1.0 tag, which freezes it: it has the handshake (`Hello` with its limits and capabilities, `Configure`, `Ack`), the `Sample` and the `Request`, `Reply` and `Event` messages. Only the sample part is built on both sides yet; the helper still speaks a line protocol to the app until the link moves to frames.

| Rule | Detail |
| --- | --- |
| Framing | A 4-byte little-endian length, then one protobuf `Envelope`: a `oneof` of `Hello`, `Configure`, `Sample`, `Ack`, `Request`, `Reply` and `Event`; `helper/src/frame.rs` reads and writes it, `src/protocol/Frame.h` only splits frames off a buffer, and the caps travel in `Hello.limits`. Every builder of a frame from the helper counts each record against a byte budget of the cap minus 64 KiB (`Budget` in `frame.rs`) and defers what does not fit, so a frame never passes the cap and the helper never exits for its size; `encode_frame` keeps a final check, which is a bug if it trips |
| Package | `kensa.v1`; a change that breaks the wire creates `kensa.v2` and raises the major version in `Hello` |
| Field numbers | From the 0.1.0 tag on, never reused or retyped, and a removed field becomes `reserved`; until then the numbers may be rewritten |
| Schema id | `Hello.schema_id` is the FNV-1a 64 of the bytes of `protocol/kensa.proto`: `helper/build.rs` writes it into `OUT_DIR`, CMake generates `SchemaId.h` from the file (an edit reconfigures), and a test on each side compares the constant with the file |
| Additions | From the 0.1.0 tag on, an addition raises the minor version and an older peer skips the fields it does not know |
| Golden frames | `protocol/golden/` holds one `.bin` frame and one `.txt` rendering per case: the handshake and configuration frames, the small samples built in code with the awkward bytes of real hosts (NUL, quote, backslash, newline, invalid UTF-8) and every text state, the hidden, paused and device samples, one frame of each request, reply and event, and two samples recorded on a desktop host with the names, command lines, cgroup paths and user names replaced. The rendering is written by a test-only renderer that walks the frame's bytes with the descriptor set `prost-build` writes, so a schema change needs no change to it. The Rust tests write the frames only with `KENSA_UPDATE_GOLDEN=1` (the recorded ones also need `KENSA_RECORDED_DIR`, see `helper/src/golden.rs`) and check the others against the code; the C++ test `protocol` decodes every frame, serialises it back to the bytes prost wrote and checks what the store makes of the samples. The coded `hello` carries a fixed schema id. A schema change fails both sides until the frames are regenerated on purpose |
| Generator versions | Observed on 2026-12-05 for the draft schema and not checked again for v1 *(unverified)*: the build image had `protoc` 3.19 and the SDK 35.1, both gave a byte-identical descriptor set, and the SDK's and the image's `qtprotobufgen` gave identical C++. The golden frames do not depend on it, since both sides decode the same bytes |
| Decoding cost | The C++ side decodes with QtProtobuf into `SampleStore`, which holds the row table, the apps, the users, the device info and the last `System`, checks a sample whole before it changes anything (in the order the `Sample` comment of `protocol/kensa.proto` gives: users, apps gone, apps, gone, added, changed, the columns, the sparse I/O and GPU blocks, devices and system, with the limits as they stand after the sample) and reports the changed slots and roles as one update per sample. A changed record carries a text state: unchanged keeps the stored text, present replaces it, pending and unavailable clear it. `ProtobufDecoder` first scans the frame on the wire (`withinLimits`): repeated messages and unpacked scalars count over all their occurrences, packed arrays over all their chunks, a singular message that appears twice is refused, a tag that does not fit 32 bits and field 0 are refused, only the unknown fields of a small budget pass, and every body of the envelope but the sample is refused until the client decodes it. `test_protocol_bench` times decode plus apply of a steady sample at 1,000 and 5,000 processes; `KENSA_BENCH_ENFORCE=1` fails it above 2 ms at 1,000 (use a Release build). A hand-written decoder is not needed |
| Shared values | Values both sides need, such as the frame caps and the deadlines, travel in `Hello`, never as constants repeated in two languages; the local safety bounds of each side (the text cuts and the store limits of the Bounds rule above) are the exception |
| One build | The helper started for a run comes from the same deploy as the interface, and `Hello` carries its version and schema id. A helper started on the host whose version differs from the interface's (the line protocol of the start already carries it) is killed and the degraded mode runs with a message box; the schema id travels in `Hello` and is compared once the link moves to frames |

## Code map

What exists today:

| Path | Content |
| --- | --- |
| `src/main.cpp` | The entry point: `QApplication` with the `org.kde.desktop` style unless another is set, `KAboutData`, the translation domain `kensa`, the single instance (`KDBusService::Unique`), then `Main` from the QML module `org.kde.kensa`; it also takes the PNG renders of `build/dev-run.sh --shots=` |
| `src/core/` | The static library `kensa_core`: `HostLauncher` (starts the helper through `HostCommand` or in the sandbox, restarts it, kills it when it stops answering), `HostCall` and `PortalSpawn.h` (the D-Bus calls and their marshalling), `HelperLink` (the socket and the line protocol of the start), `FlatpakInfo` |
| `src/ui/` | `HostLauncherQml.h`, which gives QML the launcher's type, and the scene-graph item `HistoryGraph` (a snapshot in `updatePolish()`, vertices written in `preprocess()` on the render thread, into geometry allocated once) with `HistoryGeometry`, its vertex code |
| Prototypes (`KENSA_PROTOTYPES`) | `src/core/`: `ProcessStore`, `AppTreeModel` (Apps, Background and System groups for a `TreeView`), `SortProxy` (sorts once per sample, holds the order while the pointer is over the list) and `HistoryStore` (one ring of floats per series), fed by `FakeProcessSource`; `src/ui/`: `PrototypeFeed`, `PrototypeQml.h` (the types for QML); `src/qml/ProcessesPage.qml` and `GraphsPage.qml`, opened by the hidden option `--prototype processes` or `--prototype cores`, without starting the helper. The option is off in the Flatpak (`-DKENSA_PROTOTYPES=OFF`) and on in the development and test trees |
| `src/qml/` | `Main.qml`, the window with the helper's state and message box on its placeholder page, and `MessageBox.qml`, built into the static library `kensa_ui` |
| `helper/` | The Rust package `kensa-helper`, the one member of the Cargo workspace at the root: `--version`, `self-test`, which prints `key=value` lines (architecture, kernel release, whether it runs in a Flatpak sandbox, the PIDs it sees, cgroup v2, and the first, median and 95th-percentile time of a scan), `timing.rs`, which times it, `collect/proc.rs`, the process scanner (stat for every process, status and the user's own io for user processes, cmdline and cgroup the first time a (PID, start time, comm) is seen, only stat for kernel threads), `bus.rs`, the zbus client of the two spike commands, tested against a fake systemd in `helper/tests/`; its library has the generated messages and the schema id (`build.rs`), the frames and their byte budget (`frame.rs`), the limits announced in `Hello` (`limits.rs`) and the builder of samples (`sample.rs`: rows by slot with added, changed and gone records, text states and per-identity limits, apps, users, the sparse I/O and GPU blocks, devices, and the text and frame budgets), not yet fed by the scanner; `serve` (`src/serve.rs`), `act` (`src/act.rs`) and the `sys` module, the only one with `unsafe` code |
| `protocol/` | `kensa.proto` and the golden frames |
| `src/protocol/` | The static library `kensa_protocol`: the QtProtobuf classes, the generated `SchemaId.h`, `nextFrame`, `SampleStore` (the process, app, user and device state and the per-sample diff) and `ProtobufDecoder` |
| `tests/` | The UI harness `UiHarness.h` (the real `Main` offscreen, where any Qt warning fails the test), `test_ui_shell.cpp`, `test_ui_helper.cpp`, `test_host_launcher.cpp`, `fakes/` (the fake session helper and the fake helper), `test_qml_text_sources.cpp`, `test_protocol.cpp` and `test_protocol_bench.cpp` (the golden frames are checked by the Rust renderer, not by C++ text), `shell_smoke.py` (the binary started offscreen), `test_repo_consistency.py` (repository rules) and `tooling/` (tests of the build and CI scripts; `test_live_check.py` runs `build/live-check.sh` against a fake `flatpak`, `pkexec` and spike helper) |
| `build/` | The build image and its wrapper, the checks, the Flatpak manifest and scripts, the CI helpers, listed in [CONTRIBUTING.md](../CONTRIBUTING.md#repository-layout), and `live-check.sh`, which a person runs on a desktop session for the checks no test can make, such as the helper's start through the Flatpak session helper under SELinux or AppArmor ([Live checks](../CONTRIBUTING.md#live-checks)) |
| `po/`, `scripts/po.py` | The gettext catalogs (English and Italian) and their tooling |
| `data/` | The desktop file, the AppStream metainfo and the icons |

Planned:

| Path | Content |
| --- | --- |
| `protocol/check_fields.py` | The field-number check against the last release tag |
| `helper/src/` | The collectors (processes, system, disks, network, GPU, sensors, apps, users), the actions, the D-Bus client, the `sys` module, and the modes `serve`, `act` and `capture` |
| `src/core/` | The protocol client (`HelperClient`), which replaces `HelperLink`; the prototype process and history stores move here from the prototypes above |
| `src/models/` | The tree and table models of processes, services, users and startup apps, and the sort proxy |
| `src/integration/` | The Plasma integrations (KWin windows, the global shortcut, the tray), notifications, the update monitor |
| `tests/fixtures/` | Recorded `/proc` and `/sys` trees of real machines, and hostile input |

## Prototypes to finish

`ProcessStore` (of the prototypes) and the protocol's `SampleStore` both keep one row per slot and diff each sample against the last. `SampleStore` is the one that decodes the protocol; the next milestone keeps one of them, the models taking their updates from it, and deletes the other with `FakeProcessSource`.

The development pages are a look at the models and at `HistoryGraph`, not the Processes and Performance pages. The real pages need what the prototypes leave out:

| Requirement | Detail |
| --- | --- |
| Keyboard and selection | A current row and keyboard selection in the tree, selection kept by process (PID and start time) through updates |
| Accessibility | An accessible name and current value for every cell of the graph, and names for the tree's rows and columns |
| Header | A header view with the direction of the sort, and sorting by keyboard |
| Look | Row backgrounds and hover, spacing from the theme's units, right-to-left layouts, and the title case the HIG asks for in group names |
| Rendering | The graph on the GPU: the edge style is chosen from renders on real hardware, and the time of a frame there is measured |

## Deliberate exceptions to the KDE HIG

The [KDE HIG](https://develop.kde.org/hig/) is followed. This section is the only owner of the deliberate exceptions: each one gets a row with its reason in the same change that adds it. There is none yet.

## Known limitations

These follow from the design and apply as the features arrive.

| Limitation | Detail |
| --- | --- |
| Process actions need Linux 5.3 or later | They act through pidfds, and are refused without `pidfd_open` |
| App grouping needs cgroup v2 | Without it, processes show as a flat list |
| systemd is optional | Without it there are no Services page, no sessions and no App history |
| Administrator actions ask for the password every time | A Flatpak cannot install a polkit policy, so each action on another user's process is its own `pkexec` prompt |
| Window titles, Switch to and Not responding need Plasma | They use KWin's D-Bus interface; on other desktops these actions are hidden and the core pages work |
| No host data without the Flatpak grant | The degraded mode has no processes, apps, services, users, startup apps, app history or actions |
| Not run on a real aarch64 device | CI builds and tests aarch64 on native runners, and checks the helper's alignment and `self-test` in four distributions there; no aarch64 machine has run Kensa, and the scan cost on a small board is not measured |
| NVIDIA and Intel GPUs will be checked against recorded data only | Until such hardware is at hand, their code paths will be tested with fixtures alone |
