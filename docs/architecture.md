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

This page is for contributors: the design, the rules at the boundary between the two programs, and a map of the code. How to build, test and check it is in [CONTRIBUTING.md](../CONTRIBUTING.md). Most of the design is not built yet. The tree holds the window with a placeholder page that shows the state of the helper and the processor and memory totals, the start and supervision of the helper, a helper that sends the system part of each sample on its socket and writes a capture, and `act` (and, in a build with the `spikes` feature only, two temporary systemd checks), and every part that does not exist yet is marked as planned.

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
| `kensa` | In the sandbox, one instance (`KDBusService::Unique`) | The interface, the models, the history, the desktop integration; starts and supervises the helper | The window with a placeholder page that shows the processor and memory totals, and `HostLauncher` |
| `kensa-helper serve` | On the host, a child of `flatpak-session-helper`, one per run of `kensa` | Host data, app identity, actions on the user's own processes, host D-Bus services, host tools | Starts and sends the system part of each sample; the rest of the data is planned |
| `kensa-helper serve --sandboxed` | In the sandbox, a child of `kensa` | The degraded mode: system-wide counters only | Starts and sends the same system part; the other counters are planned |
| `kensa-helper act` | On the host, as root through `pkexec`; one action, then it exits | Actions on other users' processes, and raised priority | Ends one process; the interface does not call it yet |
| `kensa-helper capture` | Anywhere, by hand; `serve` runs the same code for the `Capture` request | Writes a redacted archive of `/proc` files ([Capture](#capture)) | Exists |
| `kensa-helper self-test` | Anywhere | Prints what the helper sees of the system it runs on, as `key=value` lines, and how long a scan of its processes takes | Exists |
| `kensa-helper spike-units` and `spike-transient-unit` | On the host | Temporary checks of the systemd client: the first lists the units of the system manager, subscribes and counts unit changes for 5 s (read only); the second starts a harmless transient unit, `kensa-spike-<pid>.service` running `/usr/bin/true`, on the user manager (a write). Neither takes an argument, and both exist only in a build with the `spikes` Cargo feature, which no release and not the Flatpak enables. Both are deleted when the systemd client of the Services page replaces them | Exists, behind a feature |

The start, the supervision, the link on the `kensa.v1` frames of `protocol/kensa.proto`, the system part of the sample, the capture and `act` exist; the process, app, user and device data and the other requests are planned. Today a sample carries the system part read from `/proc` (CPU total and kernel time, memory, load, threads, uptime, open files, the PID count) and nothing else yet: no per-CPU values, devices or processes. The helper serves `Capture` and answers every other request with `Unsupported`.

### How the helper starts

`kensa` opens its own copy of the helper, `/app/libexec/kensa-helper`, and calls `HostCommand` of `org.freedesktop.Flatpak.Development` with that file as fd 4 and one end of a socket pair as fd 3, running `/proc/self/fd/4 serve`. A restart after a Flatpak update therefore still runs the build of the running deploy; if that start fails, Kensa runs the helper from the deploy's path instead. The `WATCH_BUS` flag makes the session helper signal the helper when `kensa` goes away, and the helper also exits at the end of file on fd 3.

The helper speaks first, before any scan. Its `Hello` carries the protocol version, the helper's version and schema id, the limits both sides apply, what the interface checks about the helper's own start (its PID and name, fd 4, the `--host-path` inode check) and the capabilities it found where it runs: whether it is sandboxed, its effective UID, the cgroup mode, `hidepid` on `/proc`, pidfds, systemd, the system and user bus sockets, the userdb socket, the clock tick, the boot time and the kernel release. The probes are bounded file checks and never connect to a bus, so `Hello` never waits on one. The interface will turn the capabilities into features it shows, hides or explains (planned). No `Hello` within 3 s counts as a failed start.

The helper's `--host-path` argument is the helper's path on the host, which the interface builds from `app-path` in `/.flatpak-info`. The helper reports whether that file is the very file it runs from (same device and inode as `/proc/self/exe`) in its hello. A `different` or `missing` answer changes nothing at the start (the app-path start runs the file at that path, so it always says `same`); it tells the administrator path that the path is stale. The interface also compares the helper's version, schema id and protocol version with its own. If a helper on the host differs, the interface kills it and runs the sandboxed one, with a message box that asks to start Kensa again. The sandboxed helper is the interface's own file and the one `KENSA_HELPER` names outside a sandbox is a development build, so a mismatch there means a stale build, and then no helper runs. This check is not a defence for the `pkexec` path: on a user installation the deploy files belong to the same user, so code running as that user can swap the file between the check and the `pkexec` call, and a later change that runs `pkexec` must not rely on it. The command that the administrator path will run, and that is tried by hand until the interface calls it, is `pkexec --disable-internal-agent <host path> act term <pid> <start time>`; the start time is field 22 of `/proc/<pid>/stat`.

### Samples

After `Configure` (interval, profile, the columns shown), the helper samples on its own timer and sends one `Sample` per tick. The interface answers `Ack` once the GUI thread has applied it, and while a sample is unacknowledged the helper skips its next scan, so a busy interface costs neither CPU nor socket buffer. A sample is columnar and a difference against what the app holds: a process is sent once as an added record with its text (command line, executable, cgroup), under a slot the helper gives it, and later samples carry packed numbers indexed by that slot. A change of a process that stays (a new parent, an exec) is a changed record with a text state that says what happens to the stored text; an identity gets at most one changed record per 5 s, carrying its latest state, except for the text that follows a pending record: it goes out as soon as it is read and leaves the 5 s window where it was, unless the process changed in the same sample, in which case the limit applies. Text that does not fit the 4 MiB of text a sample may carry goes out as pending and follows in a changed record, the text that waits first, so that rows and text arrive over a few samples on a host with tens of thousands of processes; a quarter of those 4 MiB is kept for app records, so a backlog of text cannot hold back a new app and the rows that name it. The builder commits what a sample says at encoding time, so the app ends the link when it refuses a sample: the helper does not resend it.

On the app's side `HelperClient` reads, splits, checks and decodes the frames on a thread of its own, so a stalled GUI thread never blocks the socket, and the GUI thread applies each sample to the `SampleStore` of the running helper (`HelperRun`).

### Failures and the degraded mode

When the helper exits, breaks the protocol, or sends no sample for four intervals (at least 4 s) after the last `Ack`, the interface kills it if needed and starts it again after 0.5, 1, 2 and 4 s, at most four times a minute. After that it falls back to the degraded mode, with a message box that names the failure and offers Retry. A paused helper still sends header-only samples, so the rule holds while paused.

In the degraded mode the interface tries the host again after 1, 5 and 15 minutes, then every 15 minutes. A probe starts a host helper beside the sandboxed one and takes over after its first applied sample, so the pages keep their data; a failed probe is logged and the message box stays. A missing grant and a version mismatch are never probed, since trying again cannot mend them, and a probe that finds either ends the probes and, while the sandboxed helper runs, the message box names it; for the other failures Retry tries the host at once.

The state of the helper (starting, on the host, in the sandbox, restarting, none) shows on the start page, only while it starts or restarts, and a message box names a failure that lasts: without the grant it gives the command that restores it and asks to start Kensa again, since an override applies from the next start; after a version mismatch it asks for the same restart; with no helper at all it suggests reinstalling and reporting; in the other cases it offers Retry. The texts say what the user can do first and call the helper "the program that reads" the data. `KENSA_HELPER` (the helper to run) and `KENSA_HELPER_ROOT` (the folder it reads `/proc` from) are honoured only outside a Flatpak sandbox, where they name a development build and a fixture host. The degraded mode is also what runs when `--talk-name=org.freedesktop.Flatpak` is removed. The same binary then runs inside the sandbox and the pages keep the system-wide counters (CPU, memory, swap, pressure, disks, network, GPU, sensors, batteries); a message box names the main things that are missing (processes, apps and services; the page for each lists the rest) and the command that restores host access, `flatpak override --user --talk-name=org.freedesktop.Flatpak io.github.the_beper.Kensa`. Since nothing else in the manifest leads out of the sandbox, the degraded mode is a real containment mode.

### Capture

`kensa-helper capture [--root=DIR]` writes to stdout an uncompressed ustar archive of `/proc` files (system counters and per-process data), for bug reports and test fixtures, and the `Capture` request sends the same archive as events of at most 1 MiB, then one reply with its size. Both run `helper/src/capture.rs`. A capture is at most 64 MiB; the request also has a 60 s deadline, and one runs at a time. The archive holds a fixed list, redacted in the helper before a byte leaves it:

| Captured | Redaction |
| --- | --- |
| `/proc/stat`, `meminfo`, `loadavg`, `uptime`, `sys/fs/file-nr`, `diskstats`, `pressure/*` | none |
| `/proc/cpuinfo` | `Serial` lines dropped |
| `/proc/swaps` | anything but a device directly under `/dev` becomes `/swap<n>` |
| `/proc/self/mountinfo` | mount points other than `/`, `/boot`, `/home` and `/var` become `/mnt/<n>`, sources `dev<n>`, roots within the file system `/<n>`, FUSE subtypes (`fuse.<subtype>`, `fuseblk.<subtype>`) other than a few well-known ones `<n>`; only generic mount options are kept, and of the super options only `rw` or `ro` and, on `proc`, `hidepid=` and `subset=` |
| per process `stat`, `status` | the name stays for a kernel thread and for a system service of root; any other name becomes `proc<n>` |
| per process `cmdline` | the program becomes `/usr/bin/<name>`, every other argument a run of `x` as long as it was, 200 at most |
| per process `exe` link | `/usr/bin/<name>` |
| per process `cgroup` | components other than the standard slices become `unit-<n>` |
| per process `io`, the user's own processes only | none |

A system service of root is a process of UID 0 in the root cgroup, `init.scope` or a `.service` of `system.slice`, whose `argv[0]` is a program of that name in `/usr/bin`, `/usr/sbin`, `/usr/lib`, `/usr/libexec`, `/bin`, `/sbin` or `/lib`, whose `stat` and `status` names agree, and whose name is not of the form `proc<n>`; so a capture shows which system services run. A root system service named `proc<n>` is not kept either, so that the capture of an extracted capture numbers the names as the first did. A kernel thread keeps its name except for a network interface in it (`napi/<if>-N`, `wg-crypt-<if>`), which becomes `if<n>`. The interfaces come from `/proc/net/dev`, read but not archived; after `napi/`, `wg-crypt-` and `wg-kex-` the interface is replaced even when that file does not list it, as for one in another network namespace.

Never captured: environments, memory maps, file descriptors, anything under `/etc`, the host name, user names; `/sys` files will join the fixed list with the collectors that read them, each with its redaction. Every file is opened without following a link at its end, refused when it is not a regular file or its resolved directory is outside the root's `proc`, and cut at 4 MiB for the system-wide files and 64 KiB for a process's. The app writes the chunks to a file in the folder of the target path, which replaces the target only once the archive is whole, so a failed capture leaves the target as it was; no menu offers it yet.

## Decisions

| Decision | Reason |
| --- | --- |
| Flatpak only, for x86_64 and aarch64; no native packages and no AppImage | One package to build and test, natively on both architectures in CI. The sandbox bounds the interface, which shows text that any process can write, and the KDE runtime brings the updates of Qt and KDE Frameworks without a Kensa release |
| The interface is C++20, Qt 6 and Kirigami | Kirigami, KDE Frameworks and QML are C++-first: `KDBusService`, `KConfig`, `KNotification`, `KStatusNotifierItem` and `KGlobalAccel` need no bindings, and the build, the UI test harness and the checks come from two existing C++ and QML apps ([THIRD_PARTY.md](../THIRD_PARTY.md#carried-over-from-kinefin-and-kuickshare)) |
| The host work is a separate Rust program, built static for `<arch>-unknown-linux-musl` and started once per run | The helper is the only code outside the sandbox, it reads data that other users' processes control, and as root it serves the administrator path, so a parser bug there must not become memory corruption. A static binary uses no library of the host, so one build serves every distribution. One start per run, rather than one per sample or action, keeps the cost of a start out of every tick |
| One grant out of the sandbox, `--talk-name=org.freedesktop.Flatpak` | System-bus and user-manager calls run in the helper, so the sandbox needs no system-bus names and no session-bus `org.freedesktop.systemd1`, which would be a way out as wide as the Flatpak grant. With a single way out, removing it contains the app, and Kensa still runs in the degraded mode |
| A closed, versioned protocol: protobuf frames over a socket pair | The socket pair has no path and no listener, so nothing else on the machine can connect. A closed set of requests can be reviewed: no request carries an argv, a shell string, a path or an environment variable. One `.proto` file describes both sides, and the [protocol rules](#protocol-rules) keep peers of different versions compatible |
| Text from other processes is parsed only in the interface (planned) | The helper measures and computes numbers; names, command lines, paths and other users' cgroup paths cross the protocol as bytes, so a parser bug on that text stays inside the sandbox |
| Administrator actions run one at a time through `pkexec` (planned) | A Flatpak cannot install a polkit policy, so the helper runs `pkexec kensa-helper act <verb> <pid> <start time> [<value>]` for each action, and no root process stays behind. pkexec's prompt keeps the end of a long command line, where the verb and the target stand. An administrator session and a root service, both opt-in, are planned after 1.0 |
| Releases will come from a signed Flatpak repository on GitHub Pages (planned); no Flathub submission is planned | Both architectures are built by this repository's CI and signed with the project's key. The design keeps a Flathub submission possible: one grant out of the sandbox, a real degraded mode, a manifest that can be written by hand |
| GPL-3.0-or-later | The license of the projects Kensa takes files from or plans to port code from (Kinefin, KuickShare, Mission Center's magpie, Resources and TuxManager), so copied and ported files keep their terms |

## Helper security rules

The helper is the only code of Kensa outside the sandbox. It is not a boundary against Kensa's own interface, which can already start host commands through the same grant. Its rules matter because the administrator path reuses its code, and because a closed set of requests can be reviewed while a "run this" primitive cannot.

The rules bind every change to `helper/`, to the protocol and to the code of the interface that speaks it. Today the helper has `--version`, `self-test`, `serve`, `capture` and `act` and, behind the `spikes` feature, two systemd checks (typed, no argument, a 5 s deadline on every D-Bus call); of these rules the lints, the start rule, the root mode, the protected processes and the deadlines already apply (in `helper/Cargo.toml`, `helper/src/serve.rs`, `helper/src/act.rs` and `helper/src/bus.rs`). `serve --root=DIR` and `capture --root=DIR` move only the reads of the system part and of the capture under DIR, never the probes of `Hello`; the app passes `--root` to `serve` only from `KENSA_HELPER_ROOT`, outside a sandbox, and `capture --root` is for hand use.

| Rule | Detail |
| --- | --- |
| Closed request set | Only the requests of `protocol/kensa.proto`: a kind the helper does not serve is answered `Unsupported` and arguments outside its rules `NotAllowed`, and the link stays. Requests run in classes with an in-flight limit each (four actions, eight reads, one capture), and one past the limit is answered `Busy` at once. No string from the interface reaches `exec`, `open` or a shell: processes are named by PID and start time, units by names checked against systemd's naming rules, and host tools (`journalctl`, `udevadm`) run from fixed argv templates with validated, typed arguments. Run new task is not a request: the interface runs it through its own `HostCommand`, so the helper never executes what a user typed |
| Process identity | A process is its PID and its start time (field 22 of `/proc/<pid>/stat`). The helper opens a pidfd first (`pidfd_open`), then reads and compares the start time, then acts through the pidfd (`pidfd_send_signal`). For calls with no pidfd variant (`setpriority`, `sched_setaffinity`, `ioprio_set`) it acts by PID and then checks through the pidfd that the process is still alive, answering `IdentityChanged` otherwise |
| No pidfd, no action | Without `pidfd_open` (Linux before 5.3) every action is refused with `Unsupported`; there is no fallback to bare PIDs |
| Protected processes | PID 1, PID 2, kernel threads, the helper and its children, and every process in Kensa's own scope (`app-flatpak-io.github.the_beper.Kensa-*.scope`) are refused with `Protected` |
| Bounds | Frames are capped at 64 KiB toward the helper and 16 MiB from it, both announced in `Hello`; a larger length prefix closes the connection, and every decoder on both sides allocates within the frame it reads. The app reads at most `min(announced cap, 16 MiB)` and reads the first frame, `Hello`, under a fixed 64 KiB (`LocalFrameCap` and `HelloFrameCap` in `src/protocol/Frame.h`). The helper cuts text before it sends it and the app cuts again when it stores it: `comm` at 64 bytes, `exe` and cgroup paths at 4 KiB, a `cmdline` at 32 KiB, user names at 256 bytes and app texts at 1 KiB. The app refuses a whole sample, leaving its store untouched, that names a slot at or above 65,536 or beyond the rows plus the new ones, frees or lists a slot twice, adds a row on a live slot, has columns of different lengths or a state byte above 127, or has more than 65,536 new processes, 4,096 users or 4,096 apps (counted on the wire, before QtProtobuf makes an object for each entry). Environments, maps and tool output will have a cap per part |
| Deadlines | Every request has one: 5 s for D-Bus calls, 10 s for host tools, and none while an authorisation prompt is open, which the user can cancel. Reads that can block (a process stuck in the kernel, a dead network mount) run off the sampling thread with a deadline of their own |
| Allow lists | Signals TERM and KILL in v1, and STOP, CONT, HUP, INT, USR1 and USR2 in later minors; nice from -20 to 19; affinity within the possible CPUs; I/O classes and levels within range; unit names by systemd's rules |
| Text from other users | `comm`, `cmdline`, the `exe` target, environments, maps, fd targets and other users' cgroup paths cross the protocol as bytes and are parsed only in the interface, and so is the JSON of host tools and services (journal entries, userdb records). The interface shows such text as plain text only; `tests/test_qml_text_sources.cpp` keeps rich-text properties to translated literals |
| Errors | A closed enum (`NoSuchProcess`, `IdentityChanged`, `Protected`, `PermissionDenied`, `NotAllowed`, `Timeout`, `Cancelled`, `Unsupported`, `NoSuchUnit`, `Failed`, `Busy`, `TooLarge`), plus the interface's own `HelperGone`, `CannotWrite` and `CaptureRunning`, which never travel; the interface maps them to translated text. No string from the helper is ever shown to the user; details go to the log |
| Root mode | `act <verb> <pid> <start time>` (`term` or `kill` for now, and the `[<value>]` of later verbs) takes integers at fixed positions only, reads the numeric fields of `stat`, searches the target's `cgroup` file for Kensa's own scope name (a guard against mistakes, since any user can name a scope so, not a security boundary) and reads its own pidfd's entry in `fdinfo`, each file up to 64 KiB, checks the identity again as root, refuses PID 1, PID 2 and kernel threads, ignores the environment, refuses `--root`, acts once and exits. It answers `ok` or `error <Name>` on stdout with a name of the closed error list, and the exit code says the same: 10 `NoSuchProcess`, 11 `IdentityChanged`, 12 `Protected`, 13 `PermissionDenied`, 14 `Unsupported`, 15 `NotAllowed` (an unreadable `stat`), 0 success and 2 a usage error. The helper gives `pkexec` the path the interface passed only after checking that it is the same file as the running helper |
| Start | The helper closes fd 4 (its own file) at once and sets its process name. It will drop `LD_PRELOAD` and `LD_LIBRARY_PATH` before it starts any host tool, which applies once the first host tool exists: none does yet |
| Panics | Parsers return errors. Clippy's `unwrap_used`, `expect_used` and `indexing_slicing` are denied, and the `helper` profile the Flatpak builds with has `panic = "abort"`, so a panic that slips through ends the helper and the restart path takes over |
| `unsafe` | Only in the `sys` module (`pidfd_open`, `pidfd_send_signal`, `prctl`, `clock_gettime`, `sysconf`, `geteuid`, closing the inherited file and taking the socket), each block with a `// SAFETY:` comment, and denied everywhere else |
| Libraries | The standard library; `zbus` with only the `proxy` and `default-rt` features (its own single-threaded runtime, so no tokio and no async-io) and `zruntime`, that runtime, named only to put a deadline on each wait, both behind the `spikes` feature until the systemd client is written; `prost` for the protocol messages (with `prost-build` at build time); `libc` for the declarations of the system calls in `sys`; any other crate needs a reason in review and a row in [THIRD_PARTY.md](../THIRD_PARTY.md). `deny.toml` checks licenses, sources and advisories of the whole graph. No NSS and no `dlopen`: the helper reads `/etc/passwd` and asks the userdb socket for user names |
| Hardware | The helper never wakes a runtime-suspended GPU: it reads the device's `power/runtime_status` before any other file of it |
| Files | The helper writes only the `Hidden=true` autostart copies the user asks for, and keeps no state on the host, so nothing of it outlives an uninstall |
| Documentation | A change of the boundary updates this page and [SECURITY.md](../SECURITY.md) in the same change |

## Protocol rules

`protocol/kensa.proto` is the only description of the contract between the two programs. `prost-build` generates the Rust side in `helper/build.rs` and `qt_add_protobuf` the C++ side, both with the `protoc` of the SDK or the build image (`PROTOC` or the `PATH`), and no generated code is committed. The schema is v1 and may still change until the 0.1.0 tag, which freezes it: it has the handshake (`Hello` with its limits and capabilities, `Configure`, `Ack`), the `Sample` and the `Request`, `Reply` and `Event` messages. Both sides implement the handshake, the one-sample credit, replies that carry only a status, and the capture (`helper/src/serve.rs`, `src/core/HelperClient.cpp`); the sample builder and the app's store build and decode every part of a sample, and the chunks of a capture are the only events so far.

| Rule | Detail |
| --- | --- |
| Framing | A 4-byte little-endian length, then one protobuf `Envelope`: a `oneof` of `Hello`, `Configure`, `Sample`, `Ack`, `Request`, `Reply` and `Event`; `helper/src/frame.rs` reads and writes it, `src/protocol/Frame.h` only splits frames off a buffer, and the caps travel in `Hello.limits`. Every builder of a frame from the helper counts each record against a byte budget of the cap minus 64 KiB (`Budget` in `frame.rs`) and defers what does not fit, so a frame never passes the cap and the helper never exits for its size; `encode_frame` keeps a final check, which is a bug if it trips |
| Threads and credit | The helper has three threads: a reader decodes and checks the app's frames and hands requests to the dispatcher, which answers or starts them at once; the sampler owns the timer, the credit and the builder; a writer, the only code that writes the socket, drains a queue of 8 frames plus one sample slot, so frames never interleave, and a full queue stops the reader. A capture adds two threads, a worker and a timer for its deadline; they share one lock, so that the chunks come before the reply and nothing of the request comes after it. The credit is one sample: the helper scans and sends again only after the `Ack` of the previous sample, and `skipped` counts the ticks in between. The app's `HelperClient` writes only from its own thread, without blocking, into an outgoing buffer of at most 1 MiB, and ends the link past it |
| Violations by the app | The helper exits 1 with one line on stderr on a frame over its cap, a stream that ends inside a frame, a body that does not decode, a `Configure` out of bounds (interval, profile, columns or locale) or a request id that does not increase. It ignores an envelope without a body and a `Hello`, `Sample`, `Reply` or `Event` from the app |
| Violations by the helper | The app ends the link on the same framing faults, a first frame that is not `Hello`, a `Hello` without a protocol version or with limits that cannot be used, a second `Hello`, a sample while the previous one is unacknowledged, a sample whose sequence number is not the next, a sample the store refuses, a reply for an id never sent or already answered, an event that is not a chunk of the capture in flight, chunks that add up to more than 64 MiB, a `CaptureDone` size that differs from the bytes written, and any body that only the app sends. It ignores an envelope without a body. A `Hello` of another protocol version is not a fault of the link: the client passes it on and reads nothing after it, and the run treats it as a version mismatch |
| Package | `kensa.v1`; a change that breaks the wire creates `kensa.v2` and raises the major version in `Hello` |
| Field numbers | From the 0.1.0 tag on, never reused or retyped, and a removed field becomes `reserved`; until then the numbers may be rewritten |
| Schema id | `Hello.schema_id` is the FNV-1a 64 of the bytes of `protocol/kensa.proto`: `helper/build.rs` writes it into `OUT_DIR`, CMake generates `SchemaId.h` from the file (an edit reconfigures), and a test on each side compares the constant with the file |
| Additions | From the 0.1.0 tag on, an addition raises the minor version and an older peer skips the fields it does not know |
| Field gate | `protocol/check_fields.py`, in the gates, parses `kensa.proto` and `released.proto` (the schema of the last release, written at its tag with `--freeze`, which refuses unless the comparison below is clean), accepting only the subset the file uses. It fails when the package changes, a message or enum is removed or becomes another kind, a field or enum value changes number, type, `repeated` or `oneof`, a number of the release names another member, a number or a name the release reserved is no longer reserved (a wider range does) or is used again, or a field or value is removed without reserving both its number and its name; additions pass. Without `released.proto` it passes, which `test_repo_consistency` allows only while the version is 0.0.x |
| Hostile frames | `tests/fixtures/hostile/frames/` holds frames toward the helper and from it, generated from code by the Rust test `hostile_frames`, which fails when the committed files differ from the code, and `expect.tsv` gives the outcome of each: `close` (the link ends: the helper exits 1 with one line on stderr, or the client ends its link on the wire), `close:store` (the frame passes the wire and the app ends the link at a sample its store refuses, as `HelperRun` does), `refuse:<error>` (toward the helper only: it answers the request with that error and the link stays), `ignore` or `accept`. The real helper takes the ones toward it and `test_hostile_frames` gives `HelperClient` the others, with a store that ends the link as the run does, and a valid sample after each `ignore` row to show that the link works. Each side also cuts one valid frame at every byte: the helper exits 1 only when the stream ends inside the frame, and the client delivers the sample only when it arrives whole |
| Random input | Tests feed seeded noise to the helper's frame reader and its capture, system and probe parsers, and to the client, the limits scan and the decoder of the app. The rounds and seeds are fixed unless `KENSA_FUZZ_ROUNDS` and `KENSA_FUZZ_SEED` are set, as the weekly and manual CI runs do (100 times the rounds, the run number as the seed; [CONTRIBUTING](../CONTRIBUTING.md#building)) |
| Golden frames | `protocol/golden/` holds one `.bin` frame and one `.txt` rendering per case: the handshake and configuration frames, the small samples built in code with the awkward bytes of real hosts (NUL, quote, backslash, newline, invalid UTF-8) and every text state, the hidden, paused and device samples, one frame of each request, reply and event, and two samples recorded on a desktop host with the names, command lines, cgroup paths and user names replaced. The rendering is written by a test-only renderer that walks the frame's bytes with the descriptor set `prost-build` writes, so a schema change needs no change to it. The Rust tests write the frames only with `KENSA_UPDATE_GOLDEN=1` (the recorded ones also need `KENSA_RECORDED_DIR`, see `helper/src/golden.rs`) and check the others against the code; the C++ test `protocol` decodes every frame, serialises it back to the bytes prost wrote and checks what the store makes of the samples. The coded `hello` carries a fixed schema id. A schema change fails both sides until the frames are regenerated on purpose |
| Generator versions | Observed on 2026-12-05 for the draft schema and not checked again for v1 *(unverified)*: the build image had `protoc` 3.19 and the SDK 35.1, both gave a byte-identical descriptor set, and the SDK's and the image's `qtprotobufgen` gave identical C++. The golden frames do not depend on it, since both sides decode the same bytes |
| Decoding cost | The C++ side decodes with QtProtobuf into `SampleStore`, which holds the row table, the apps, the users, the device info and the last `System`, checks a sample whole before it changes anything (in the order the `Sample` comment of `protocol/kensa.proto` gives: users, apps gone, apps, gone, added, changed, the columns, the sparse I/O and GPU blocks, devices and system, with the limits as they stand after the sample) and reports the changed slots and roles as one update per sample. A changed record carries a text state: unchanged keeps the stored text, present replaces it, pending and unavailable clear it. `ProtobufDecoder` first scans the frame on the wire (`withinLimits`): repeated messages and unpacked scalars count over all their occurrences, packed arrays over all their chunks, a singular message that appears twice is refused, a tag that does not fit 32 bits and field 0 are refused, only the unknown fields of a small budget pass, and of the other bodies only `Hello`, a capture chunk and a `Reply` without a body or with `CaptureDone` pass, each with its own bounds, until a request needs more. `test_protocol_bench` times decode plus apply of a steady sample at 1,000 and 5,000 processes; `KENSA_BENCH_ENFORCE=1` fails it above 2 ms at 1,000 (use a Release build). A hand-written decoder is not needed |
| Shared values | Values both sides need, such as the frame caps and the deadlines, travel in `Hello`, never as constants repeated in two languages; the local safety bounds of each side (the text cuts and the store limits of the Bounds rule above) are the exception |
| One build | The helper started for a run comes from the same deploy as the interface, and `Hello` carries its version, schema id and protocol version, which the interface compares with its own ([How the helper starts](#how-the-helper-starts)). `test_helper_real` runs the cargo-built helper against the interface's own client, so a drift between the two halves fails a test |

## Code map

What exists today:

| Path | Content |
| --- | --- |
| `src/main.cpp` | The entry point: `QApplication` with the `org.kde.desktop` style unless another is set, `KAboutData`, the translation domain `kensa`, the single instance (`KDBusService::Unique`), then `Main` from the QML module `org.kde.kensa`; it also takes the PNG renders of `build/dev-run.sh --shots=` |
| `src/core/` | The static library `kensa_core`: `SystemTotals` (the processor and memory totals of the current helper, for the start page), `HostLauncher` (chooses where the helper runs, restarts it, falls back to the sandbox and probes the host), `HelperRun` (one started helper: its process, the checks of its `Hello`, its store and its watchdog), `HelperClient` (the frames on the socket, on a thread of its own, and the file a capture is written to), `HostCall` and `PortalSpawn.h` (the D-Bus calls and their marshalling), `FlatpakInfo`, and `HistoryStore` (one ring of floats per series; a series that a tick leaves out gets NaN, which a graph draws as a gap) |
| `src/ui/` | `HostLauncherQml.h` and `HistoryQml.h`, which give QML the launcher's and the history store's types, `ReturnPressesButtons` (a window filter: Return and Enter press the focused push, tool or round button when the focused item does not use the key), and the scene-graph item `HistoryGraph` (a snapshot in `updatePolish()`, vertices written in `preprocess()` on the render thread, into geometry allocated once) with `HistoryGeometry`, its vertex code |
| Prototypes (`KENSA_PROTOTYPES`) | `src/core/`: `ProcessStore`, `AppTreeModel` (Apps, Background and System groups for a `TreeView`) and `SortProxy` (sorts once per sample, holds the order while the pointer is over the list), fed by `FakeProcessSource`; `src/ui/`: `PrototypeFeed`, `PrototypeQml.h` (the types for QML); `src/qml/ProcessesPage.qml` and `GraphsPage.qml`, opened by the hidden option `--prototype processes` or `--prototype cores`, without starting the helper. The option is off in the Flatpak (`-DKENSA_PROTOTYPES=OFF`) and on in the development and test trees |
| `src/qml/` | `Main.qml`, the window with the helper's state, its message box and the processor and memory totals on its placeholder page, and `MessageBox.qml`, built into the static library `kensa_ui` |
| `helper/` | The Rust package `kensa-helper`, the one member of the Cargo workspace at the root: `--version`, `self-test`, which prints `key=value` lines (architecture, kernel release, whether it runs in a Flatpak sandbox, the PIDs it sees, cgroup v2, and the first, median and 95th-percentile time of a scan), `timing.rs`, which times it, `collect/system.rs`, the system part of a sample (`/proc/stat`, `meminfo`, `loadavg`, `uptime`, `sys/fs/file-nr`, the PID count), `collect/proc.rs`, the process scanner (stat for every process, status and the user's own io for user processes, cmdline and cgroup the first time a (PID, start time, comm) is seen, only stat for kernel threads), `bus.rs`, the zbus client of the two spike commands, tested against a fake systemd in `helper/tests/`, and `hostile_frames.rs` there writes the hostile frames and feeds the real helper the ones toward it; `noise.rs` is the seeded random input of the unit tests; its library has the generated messages and the schema id (`build.rs`), the frames and their byte budget (`frame.rs`), the limits announced in `Hello` (`limits.rs`) and the builder of samples (`sample.rs`: rows by slot with added, changed and gone records, text states and per-identity limits, apps, users, the sparse I/O and GPU blocks, devices, and the text and frame budgets), not yet fed by the process scanner; `capture.rs`, the archive of the capture with its list and redaction, whose kept-name rules the golden-frame checks of recorded hosts reuse; `serve` (`src/serve.rs`, the frames on the socket and the dispatcher of requests; `--root=DIR` reads `/proc` under DIR, for tests and recorded hosts), the capability probes of `Hello` (`src/probe.rs`), `act` (`src/act.rs`) and the `sys` module, the only one with `unsafe` code |
| `protocol/` | `kensa.proto`, the golden frames and `check_fields.py`, the field gate |
| `src/protocol/` | The static library `kensa_protocol`, linked into `kensa_core`: the QtProtobuf classes, the generated `SchemaId.h`, `nextFrame`, `SampleStore` (the process, app, user and device state and the per-sample diff) and `ProtobufDecoder` |
| `tests/` | The UI harness `UiHarness.h` (the real `Main` offscreen, where any Qt warning fails the test), `test_ui_shell.cpp`, `test_ui_keyboard.cpp`, `test_ui_helper.cpp`, `test_ui_translation.cpp` (the Italian catalog through `KI18n`), `test_host_launcher.cpp`, `test_helper_client.cpp` (the client against frames written by hand), `test_hostile_frames.cpp` (the client against the shared hostile frames of `fixtures/hostile/frames`), `Noise.h` (the seeded random input of the C++ random-input tests), `test_helper_real.cpp` (the real helper, on the fixture host `fixtures/hosts/minimal`, a hand-written `/proc`), `fixtures/hosts/desktop-x86_64` (a capture of a desktop host), `fakes/` (the fake session helper and the fake helper, which speaks frames and misbehaves on request), `test_qml_text_sources.cpp`, `test_protocol.cpp` and `test_protocol_bench.cpp` (the golden frames are checked by the Rust renderer, not by C++ text), `shell_smoke.py` (the binary started offscreen), `test_repo_consistency.py` (repository rules) and `tooling/` (tests of the build and CI scripts; `test_live_check.py` runs `build/live-check.sh` against a fake `flatpak`, `pkexec` and spike helper) |
| `build/` | The build image and its wrapper, the checks, the Flatpak manifest and scripts, the CI helpers, listed in [CONTRIBUTING.md](../CONTRIBUTING.md#repository-layout), and `live-check.sh`, which a person runs on a desktop session for the checks no test can make, such as the helper's start through the Flatpak session helper under SELinux or AppArmor ([Live checks](../CONTRIBUTING.md#live-checks)) |
| `po/`, `scripts/po.py` | The gettext catalogs (English and Italian) and their tooling |
| `data/` | The desktop file, the AppStream metainfo and the icons |

Planned:

| Path | Content |
| --- | --- |
| `helper/src/` | The collectors (processes, disks, network, GPU, sensors, apps, users), the other requests and the actions, and the D-Bus client |
| `src/core/` | The prototype process store moves here from the prototypes above |
| `src/models/` | The tree and table models of processes, services, users and startup apps, and the sort proxy |
| `src/integration/` | The Plasma integrations (KWin windows, the global shortcut, the tray), notifications, the update monitor |
| `tests/fixtures/` | Captures of more machines, with `/sys` once the device collectors read it |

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
