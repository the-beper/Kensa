<!--
SPDX-FileCopyrightText: 2026 Kensa contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Contributing to Kensa

This page covers building, checking and packaging Kensa, and the working rules. The [architecture overview](docs/architecture.md) explains the design and maps the code. Issues and pull requests are welcome; for anything larger than a small fix, open an issue first to agree on the approach.

## Contents

- [Repository layout](#repository-layout)
- [Building](#building)
- [Checks](#checks)
- [UI tests](#ui-tests)
- [Flatpak](#flatpak)
- [Live checks](#live-checks)
- [Translations](#translations)
- [How to work here](#how-to-work-here)

## Repository layout

| Path | Content |
| --- | --- |
| `src/` | The C++ and QML app `kensa` (Qt 6.11, KDE Frameworks 6.32, Kirigami): `main.cpp`, `core/`, the static library `kensa_core` that starts and supervises the helper, and `qml/` with `ui/`, built into the static library `kensa_ui` with the QML module `org.kde.kensa` |
| `protocol/` | `kensa.proto`, the contract of both programs, `golden/`, its test frames, and `check_fields.py`, the field gate against `released.proto` |
| `helper/` | The Rust program `kensa-helper`, the one package of the Cargo workspace at the root (`Cargo.toml`, `Cargo.lock`, and `rust-toolchain.toml`, which names the one Rust toolchain), and the crates it links: `deny.toml` bounds their licenses, sources and advisories |
| `tests/` | The C++ tests on the UI harness `UiHarness.h`, `fakes/` (a fake of the Flatpak session helper and a helper that misbehaves on request), the protocol tests and the decode benchmark, `shell_smoke.py`, the repository rules in `test_repo_consistency.py`, and `tooling/`, the Python tests of the build and CI scripts |
| `cmake/` | `KensaTests.cmake`, the function that registers the C++ tests |
| `build/Containerfile` | The build image: Fedora 45 with Qt 6, KDE Frameworks 6, ECM, gettext, the Rust toolchain of `rust-toolchain.toml` and the lint tools |
| `build/build-env.sh` | Runs any command in that image: the only supported way to build and check locally |
| `build/check.sh` | The automated checks in two phases (gates, build), plus the optional `asan` phase: the C++ tests under AddressSanitizer and UndefinedBehaviorSanitizer |
| `build/build-dir.sh` | Prints the build tree of this checkout in the build volume, which the build scripts use |
| `build/dev-run.sh`, `build/dev.Containerfile` | Runs the development build on the desktop, or renders the window into PNG files |
| `build/live-check.sh` | The checks a person runs on a desktop session with the installed Flatpak ([Live checks](#live-checks)) |
| `build/stress.sh` | Repeats tests to find the ones that fail now and then |
| `build/flatpak/` | The Flatpak image (`Containerfile`), the manifest (`io.github.the_beper.Kensa.yml`), the runtime pins (`runtime-pins.conf`), the build, smoke-test, lint and helper-extraction (`extract-helper.sh`) scripts, and the check of the static glibc fallback (`gnu-static-fallback.sh`) |
| `build/crate_licenses.py`, `build/license-files.txt`, `third_party/` | The generator of the crate notices `third_party/crate-licenses.txt`, and the list of the license files every build installs under `share/licenses/` |
| `build/ci/`, `build/release/` | The CI path selection and cache pruning, and the portability checks of the shipped helper; pulling a pinned image, the gates of the Flatpak grants, the runtime pins and the action pins, and `bump_rust.py`, which moves the Rust release |
| `data/` | The desktop file, the AppStream metainfo and the icons (`icons/hicolor`: the scalable SVG, the symbolic icon and the 16, 22, 128 and 256 px PNG renders; `icons/sources`: the 16 and 22 px SVGs drawn on whole pixels, which are not installed) |
| `po/`, `scripts/po.py` | The gettext catalogs and their tooling |
| `docs/` | The architecture overview |
| `REUSE.toml`, `LICENSES/` | The copyright and license of every file, and the license texts |

The PNG icons are renders of the SVGs, committed because no build step draws them: the 16 and 22 px ones from `data/icons/sources/`, the 128 and 256 px ones from the scalable icon. After changing an icon SVG, render them again with librsvg in a throw-away container (the build image has no SVG renderer):

```sh
podman run --rm --security-opt label=disable -v "$PWD/data/icons:/icons" registry.fedoraproject.org/fedora:45 sh -c '
    dnf -y -q install librsvg2-tools && cd /icons &&
    rsvg-convert -w 16 -h 16 -o hicolor/16x16/apps/io.github.the_beper.Kensa.png sources/io.github.the_beper.Kensa-16.svg &&
    rsvg-convert -w 22 -h 22 -o hicolor/22x22/apps/io.github.the_beper.Kensa.png sources/io.github.the_beper.Kensa-22.svg &&
    for n in 128 256; do rsvg-convert -w $n -h $n -o hicolor/${n}x$n/apps/io.github.the_beper.Kensa.png hicolor/scalable/apps/io.github.the_beper.Kensa.svg; done'
```

## Building

Everything builds in the build image, so nothing is installed on the host. `build/build-env.sh <command>` runs a command in a rootless podman container of that image (built from `build/Containerfile` on first use; `KENSA_BUILD_IMAGE` names another image), with the checkout at its own path and the podman volume `kensa-buildtmp` mounted at `/buildtmp`. Inside, `QT_QPA_PLATFORM=offscreen` is set, and the Cargo home and the caches live in the volume, never in the checkout or in the host's `~/.cargo` and `~/.rustup`. The wrapper passes `CMAKE_BUILD_PARALLEL_LEVEL`, `CARGO_BUILD_JOBS` and `CTEST_PARALLEL_LEVEL` into the container: set them to keep the jobs below the number of cores while you use the machine.

Build trees live in the volume, one set per checkout under `/buildtmp/<checkout directory name>-<hash of its path>/` ([How to work here](#how-to-work-here)); `build/build-dir.sh dev` prints the development tree of the checkout you are in (`check`, the default, is the tree of `build/check.sh`):

```sh
dev=$(build/build-dir.sh dev)
build/build-env.sh cmake -S . -B "$dev" -G Ninja -DBUILD_TESTING=ON
build/build-env.sh cmake --build "$dev"
build/build-env.sh ctest --test-dir "$dev" --output-on-failure -j 4
```

A C++ test is one `kensa_add_test(<name> ... LIBS <libraries>)` call in `CMakeLists.txt`: it builds `tests/test_<name>.cpp` as `test_<name>` and registers the CTest test `<name>`; the options of the function are in `cmake/KensaTests.cmake`. A benchmark is such a test with the option `BENCH`, which labels it `bench`: the manual Bench workflow runs `ctest -L bench` on the aarch64 runner. The tests of the host start (`host_launcher`, `ui_helper`) run under `dbus-run-session` against `tests/fakes/FakeFlatpakDevelopment`, a fake of the session helper that runs `HostCommand` on this machine, and `fake_helper`, a helper whose mode (silent, hanging, crashing and others) a test picks through environment variables. `helper_real` runs the helper that cargo built, at the path in `KENSA_HELPER`, which `build/check.sh` exports; without it the test skips, and under `CI` it fails. Outside a Flatpak sandbox, `KENSA_HELPER_ROOT=DIR` makes the helper that the app starts on the machine itself read `/proc` under DIR, as `helper_real` does with `tests/fixtures/hosts/minimal`. In a development tree, after `build/build-env.sh cargo build`: `build/build-env.sh env KENSA_HELPER=$PWD/target/debug/kensa-helper ctest --test-dir "$(build/build-dir.sh dev)" -R helper_real`. `tests/shell_smoke.py`, which starts the built `kensa` offscreen and fails on any QML problem, is a CTest test too.

The Rust side builds with Cargo in the same container:

```sh
build/build-env.sh cargo build
build/build-env.sh cargo test
build/build-env.sh cargo run -p kensa-helper -- self-test
```

`helper/build.rs` generates the protocol messages with `protoc` from `PROTOC` or the `PATH` (the image has 3.19, the Flatpak SDK 35.1, and the Flatpak manifest sets `PROTOC`). After a change of `protocol/kensa.proto`, `build/build-env.sh env KENSA_UPDATE_GOLDEN=1 cargo test --lib golden` rewrites the frames built from code; the recorded ones change only with a new recording ([architecture](docs/architecture.md#protocol-rules)). `KENSA_BENCH_FULL=1` and `KENSA_BENCH_ENFORCE=1` make `test_protocol_bench` run its QBENCHMARK functions and fail above 2 ms, in a Release tree. The hostile frames of `tests/fixtures/hostile/frames/` are rewritten from code by `build/build-env.sh env KENSA_UPDATE_HOSTILE=1 cargo test --test hostile_frames`, and `expect.tsv` there says what each side must do with each one.

The random-input tests run a fixed number of rounds from fixed seeds. `KENSA_FUZZ_ROUNDS=N` (1 to 10000) multiplies the rounds. `KENSA_FUZZ_SEED=N` (a non-negative whole number) draws other inputs, and the same value draws the same inputs again; unset or not a whole number counts as 0, which keeps the fixed seeds. The weekly and manual CI runs set `KENSA_FUZZ_ROUNDS=100` and the run number as `KENSA_FUZZ_SEED`. A long run took about 70 s of Rust tests and 27 s of C++ tests on a development machine. To repeat a failure, give the same two values: `build/build-env.sh env KENSA_FUZZ_ROUNDS=100 KENSA_FUZZ_SEED=<run number> cargo test --locked <test name>` for the helper, and `build/build-env.sh env KENSA_FUZZ_ROUNDS=100 KENSA_FUZZ_SEED=<run number> ctest --test-dir "$(build/build-dir.sh dev)" -R '^(protocol|helper_client)$'` for the C++ tests.

At each release tag, `python3 -I protocol/check_fields.py --freeze` writes `protocol/released.proto`, the schema the field gate compares against; it refuses (exit 1, the problems on stderr) unless `kensa.proto` passes the gate against the old file, and leaves that file as it was. From 0.1.0 on `test_repo_consistency` requires the file. A wire break, which starts `kensa.v2`, removes `released.proto` before the freeze, since the freeze refuses it.

To record a host fixture, work from a checkout on the machine to record, as your own user and not root, and run the helper `target/debug/kensa-helper` built above directly on the host, not through `build/build-env.sh`, whose `/proc` is the container's:

1. Capture with a deadline: `timeout --foreground 120 nice -n 19 target/debug/kensa-helper capture > /tmp/host.tar`. A timeout (exit 124) or any other failure discards the file.
2. List it with `tar -tvf /tmp/host.tar`: only files and links, and a link only as `proc/<pid>/exe -> /usr/bin/<name>`.
3. Create `tests/fixtures/hosts/<form>[-<trait>]-<arch>`, for example `desktop-x86_64`: `<form>` is the kind of machine (desktop, laptop, vm, server, board), `<trait>` one public feature that sets it apart (a distribution, a GPU vendor), `<arch>` the output of `uname -m`. When re-recording, run `git rm -r` on the old directory first so that no stale PID stays.
4. Unpack it with GNU tar, `tar -x --no-same-owner --no-same-permissions -C tests/fixtures/hosts/<name> -f /tmp/host.tar`, never with Python's `tarfile`, whose extraction filters refuse the absolute link targets.
5. Search the new directory, from inside it, for what must not be there, and read the hits, not the files: `grep -rniE -e "$USER" -e "$(uname -n)" -e '/run/media|serial' .`, the same for your full name, `grep -rnE '([0-9]{1,3}\.){3}[0-9]{1,3}|([0-9a-f]{2}:){5}[0-9a-f]{2}|[0-9a-f]{8}-[0-9a-f]{4}-' .`, `grep -rn @ . | grep -v 'user@[0-9]*\.service'` and `grep -rlP '[^\t\n\x20-\x7e]' --exclude=cmdline .`. A `/home` hit in `proc/self/mountinfo` is the kept mount point. The capture redacts the rest ([Capture](docs/architecture.md#capture)); the names of root's system services stay by design, but every tracked file is public. Never edit a fixture by hand: a name that must not be there means deleting the directory, fixing the capture and recording again.
6. Run `build/build-env.sh cargo test`: `every_recorded_host_captures_to_itself` captures each recorded fixture again and fails on any member that is not the same, which also catches a rule that was tightened after the recording.
7. Add its row to [tests/fixtures/hosts/README.md](tests/fixtures/hosts/README.md): the machine, the system, the helper's commit (`git rev-parse --short HEAD`, from a clean checkout) and the number of processes. Then delete `/tmp/host.tar`.

The image carries the toolchain that `rust-toolchain.toml` names: the Rust release of the official archives that the Flatpak manifest also names, with Clippy, rustfmt and the musl targets of both architectures, so development, CI and the Flatpak use one compiler. A development build is for the host's gnu target. The Flatpak builds the static `<arch>-unknown-linux-musl` binary with the `helper` profile of the root `Cargo.toml` (fat LTO, `opt-level = "s"`, `panic = "abort"`, stripped). Cargo and CMake do not call each other.

`build/dev-run.sh` builds the development tree and, with cargo, the helper, then runs `kensa` from the development image (`build/dev.Containerfile`: the build image plus the Breeze style and the KDE platform theme) with that helper as its child, on the desktop's Wayland session, with its data on a tmpfs, so nothing outlives the run and the installed Flatpak's data is untouched. `--release` builds and runs a Release tree of its own (`build/build-dir.sh dev-release`), for timings; with `QT_LOGGING_RULES=kensa.graph.debug=true` set, the graph logs the time and vertex count of every 60th rebuild. With `--shots=` it renders the window offscreen into PNG files under `tmp/shots` instead, for a review of the look, and the container keeps its own processes. It is not the Flatpak. On the desktop the container shares the host's PID and cgroup namespaces, so the helper sees the host's PIDs, start times and cgroup paths. The rootless user namespace limits what it can read: processes of root and of other users show UID 65534 (`nobody` in the container's `/etc/passwd`), and the files that need ptrace access (`io`, `environ`, `smaps_rollup`, and the `exe` and `fd` link targets) are unreadable for every process, yours included. User names, desktop files, icons, the session bus and what the systemd, system bus and userdb probes find come from the container, and there are no portals. For host data the Flatpak stays the reference. In both runs the totals are the host's.

After a change of `build/Containerfile`, remove the local image (`podman rmi localhost/kensa-build:fedora45`) so that `build-env.sh` builds it again on its next run.

## Checks

Run the whole suite before proposing a change:

```sh
build/build-env.sh build/check.sh          # both phases, the gates first
build/build-env.sh build/check.sh gates    # only what needs no build
build/build-env.sh build/check.sh build    # only the builds, the tests and qmllint
build/build-env.sh build/check.sh asan     # the C++ tests under the sanitizers, not part of the default run
```

CI runs the same script (except `asan`), and a new check goes there.

| Phase | Step | What runs |
| --- | --- | --- |
| gates | C++ format | `clang-format --dry-run -Werror` on the `.cpp` and `.h` files of `src/` and `tests/` |
| gates | cppcheck | One `cppcheck --enable=style` run, where any finding fails (the table below) |
| gates | Rust format | `cargo fmt --all --check` |
| gates | Metainfo and desktop file | `xmllint`, `appstreamcli validate --no-net`, `desktop-file-validate` |
| gates | Translations | `po/extract.sh --check`, `scripts/po.py status --strict`, and `msgfmt -c` on the catalog of every language in `po/LINGUAS` ([Translations](#translations)) |
| gates | Python tests | `unittest` discovery in `scripts/`, `tests/` and `tests/tooling/` |
| gates | REUSE | `reuse lint`: every file has a copyright and a license, and every license used has its text in `LICENSES/` |
| gates | Static lint | ShellCheck, actionlint and zizmor (offline), at the versions the image pins |
| gates | Flatpak pins | The pinned runtime and SDK of `build/flatpak/runtime-pins.conf` agree with the manifest, and the Rust archives of the manifest (both architectures, all from one dist date) are the release that `rust-toolchain.toml` names |
| gates | Protocol fields | `protocol/check_fields.py`: `kensa.proto` keeps every message, enum, field and enum value of `protocol/released.proto`, the schema of the last release, reserves the number and name of what it removes and keeps reserved what the release reserved ([rules](docs/architecture.md#protocol-rules)); it passes before the first release |
| build | Clippy | `cargo clippy --locked --all-targets --all-features -- -D warnings` |
| build | Rust tests | `cargo test --locked --all-features`, among them the helper's spike commands against a fake systemd on a private bus (`dbus-daemon` is in the image) |
| build | Crate licenses | `python3 build/crate_licenses.py --check` after `cargo fetch --locked`: `third_party/crate-licenses.txt`, the notices of the linked crates that every build installs, matches `Cargo.lock`. After a change of `Cargo.lock`, including Dependabot's, run `build/build-env.sh sh -c 'cargo fetch --locked && python3 build/crate_licenses.py'` and commit the file |
| build | Build and tests | CMake and Ninja with `BUILD_TESTING=ON` in the checkout's build tree, then ctest with fewer jobs than cores |
| build | qmllint | Every `src/qml/*.qml` must be registered in `CMakeLists.txt`, then the `kensa_ui_qmllint` target; `src/.qmllint.ini` makes any warning fail it, and a `// qmllint disable` needs a reason and the Qt version it is for ("Qt 6.11") in the `//` comment block above it, so that it is revisited when Qt moves (`test_repo_consistency` checks it) |
| asan | Sanitizers | The C++ tests built in the checkout's `asan` tree with `-fsanitize=address,undefined` and run by ctest, leak checks included; neither in the default run nor in CI |

CI (`.github/workflows/ci.yml`) runs the two phases as the `gates` and `check` jobs side by side in the build image, and the `flatpak` and `portability` jobs on both architectures ([Flatpak](#flatpak)). A `deny` job runs `cargo deny check` (advisories, licenses, bans and sources of `deny.toml`, over the gnu and musl targets of both architectures) on code changes and every Monday on `main`, with `cargo-deny` downloaded at its pinned version and checked by SHA-256 (`DENY_VERSION` and `DENY_SHA256` in `ci.yml`: the release's own `.sha256` file), so a new version needs no image change. The weekly run on `main` starts `deny` and the `check` job with the long random-input run ([Building](#building)). The `changes` job skips what a pull request cannot affect (a change of prose alone runs only `gates`, which checks its links), and the final `required` job is green only when every job that had to run passed, so it is the one check to require. CI sets `KENSA_TEST_TIMEOUT_SCALE=3` ([UI tests](#ui-tests)).

`build/check.sh asan` builds the C++ tests separately in the checkout's `asan` tree (`build/build-dir.sh asan`) with AddressSanitizer and UndefinedBehaviorSanitizer, and runs them all, the UI tests included. It needs `libasan` and `libubsan` in the build image and builds the Rust helper unsanitized for `helper_real`. The phase takes much longer than `build`, so it is outside the default run and CI does not run it. Run it after changes to C++ code that owns memory or runs on several threads (object lifetimes, ownership across threads, the helper client and its frame decoding).

`cargo deny --locked check` is not part of `check.sh`: only CI runs it, with the pinned `cargo-deny` that the `deny` job downloads. To run it locally, fetch the same release in the build container (take the version and checksum from `ci.yml`):

```sh
build/build-env.sh sh -c 'd=/buildtmp/tools/cargo-deny; mkdir -p $d && cd $d && v=0.20.2 && t=cargo-deny-$v-x86_64-unknown-linux-musl.tar.gz &&
    curl -fsSLO https://github.com/EmbarkStudios/cargo-deny/releases/download/$v/$t && echo "9f12ed4c49936e09b48bf862b595cde2fe64fcbd9d74dfacac6131ca824c8d5f  $t" | sha256sum -c - &&
    tar -xzf $t --strip-components=1 && cd - && PATH=$d:$PATH cargo deny --locked check'
```

cppcheck runs once with `--enable=style`, which also covers the warning, performance and portability findings. A false positive gets an inline `// cppcheck-suppress <id> ; <reason>` on the line before it. Only these ids are switched off, for the whole tree or for `tests/`, because their findings are almost always false positives or a matter of taste; a new one goes in this table and in `build/check.sh`, and `test_repo_consistency` checks that the two match:

| Id | Where | Why it is off |
| --- | --- | --- |
| `returnByReference` | everywhere | Qt's value getters return by value on purpose (implicit sharing) |
| `unusedStructMember` | everywhere | each header is checked on its own, without the `.cpp` files that use its members |
| `useStlAlgorithm` | everywhere | a plain loop reads as well as `std::find_if` or `std::all_of` |
| `shadowFunction` | everywhere | an argument named after a getter (`state` and `state()`) is the Qt convention |
| `functionStatic` | everywhere | Qt slots (test slots included) and D-Bus adaptor methods have to stay members |
| `knownConditionTrueFalse` | everywhere | it does not follow signals, the event loop, output pointers or `#ifdef` |
| `redundantAssignment`, `unreadVariable` | `tests/` | the fakes of a test read their fields when the next call comes in, which cppcheck does not see |

Code style, beyond what the checks enforce:

- C++ follows `.clang-format` (LLVM with Qt-like knobs): run `build/build-env.sh clang-format -i <files>` before proposing a change, since the gate fails on any drift. QML matches the surrounding code.
- Rust follows rustfmt's defaults and is Clippy clean with `-D warnings`. Errors are `Result` values with context; `unwrap()` and `expect()` stay out of everything but tests, and `helper/Cargo.toml` denies them, together with indexing that can panic. `unsafe` is denied in the helper except in its `sys` module, where each block has a `// SAFETY:` comment, and a new crate needs a reason in its pull request. `helper/clippy.toml` lets tests unwrap. The [helper security rules](docs/architecture.md#helper-security-rules) bind every change to `helper/` and to the protocol.
- Shell scripts are POSIX `sh`, except `build/release/pull-pinned-image.sh` (bash), and clean for the pinned ShellCheck. `.editorconfig` governs the other text files.
- Python tests use `unittest`, so they run in the image with nothing more installed.

## UI tests

Each area is one file, `tests/test_ui_<area>.cpp`, built as `test_ui_<area>` on the shared harness `tests/UiHarness.h`. The harness loads the real `Main` of the QML module offscreen with the `org.kde.desktop` style and fresh XDG folders for every test, and collects every Qt warning: any warning fails the test. Its list of tolerated warnings stays in step with the one in `tests/shell_smoke.py`, and each entry names its cause in the framework or the build image. Its helpers report layout problems (the page in front not filling the window, a control outside it, text in a page's side padding) and compute the contrast of two colours.

| Area | Covers |
| --- | --- |
| `shell` | The window and its placeholder page |
| `keyboard` | What Return and Enter do to the focused item |
| `helper` | The helper's state line and message box on the start page, against the fake session helper |
| `prototypes` | The prototype pages for the process tree and the core graphs (`KENSA_PROTOTYPES`), on a feed that ticks fast: the models under churn inside a `TreeView`, rows that hold still under the pointer, the header sort |
| `translation` | The compiled Italian catalog in C++ and in the start page's explanation, read from the build tree (`locale/<language>/LC_MESSAGES/kensa.mo`) under `it_IT.UTF-8`, the one area that runs in Italian; to run one of its functions alone, set `LC_ALL=it_IT.UTF-8` |

Two C++ tests run without the harness: `models` (a prototype test: the store, the tree model and the sort proxy under churn, with `QAbstractItemModelTester`, and the time of apply plus sort) and `history_graph` (the ring store, the vertices of the graph and its gaps, and the time to write the vertices of 256 series and of a layout planned for the Performance pages, a grid of 256 series, 12 sparklines and 3 main graphs). `history_graph` builds without the prototypes and carries the `bench` label. Their 2 ms limits are checked with `KENSA_BENCH_ENFORCE=1` in a Release tree, and `KENSA_BENCH_ROUNDS` sets the number of ticks of `models`. The offscreen platform draws with the software adaptation, which has no geometry nodes, so the graph item is blank there and in `build/dev-run.sh --shots`; its look needs a GPU session: `build/dev-run.sh --prototype cores` (and `--prototype processes`) opens the prototype pages, where the Edges box picks the antialiasing.

A new area is a file with the same head and tail as the others, one `kensa_add_test(ui_<area> ...)` line in `CMakeLists.txt` and a row in this table.

`KENSA_TEST_TIMEOUT_SCALE` (an integer from 1 to 10, default 1) multiplies every wait of the UI tests. One test function alone: `build/build-env.sh "$(build/build-dir.sh dev)/bin/test_ui_shell" <function>`.

A new asynchronous or UI test is trusted only after 12 runs out of 12 pass, 6 at a time, under `build/stress.sh`, run in the build container (`build/build-env.sh build/stress.sh ...`; the script's usage names the arguments). Its logs go under the checkout's build tree.

Kirigami and Qt Quick behaviours that are known to break offscreen UI tests:

- Two `Shortcut`s with the same sequence are ambiguous and neither fires, and Kirigami templates register their own. Do not add a probe shortcut on a sequence already in use.
- A popup with `CloseOnEscape` (the default) blocks the window's shortcuts while it is `visible`. `opened` turns false when the exit transition starts and `visible` when it ends, so wait for `visible` before pressing a key.
- A `MenuItem` of a closed `Menu` reports `visible` false: open the menu first.
- Pages outside the viewport are disabled, so a page sliding back in ignores a click for its first frame. Wait until the target is `enabled`, and never click in the middle of a slide.
- `ScrollablePage` hands the focus to its scroll view after creation, and `forceActiveFocus()` does not take it back.

Debugging:

- The QML is embedded in `kensa_ui`: `touch` an edited `.qml` file before rebuilding, or the old copy runs.
- Print probes with `fprintf(stderr, …)`: a `qWarning` or `console.warn` lands in the warning list and fails the run.
- To find which item claims a key, send a fresh `QKeyEvent(QEvent::ShortcutOverride, …)` with `setAccepted(false)` to each item of the focus chain and read `isAccepted()`; an event filter on the window sees the event before delivery, so its flag says nothing. If a key press is delivered at all, the shortcut map found no unambiguous match.
- Offscreen renders ignore `QT_SCALE_FACTOR`: a scaled or dark render needs the desktop.

## Flatpak

```sh
build/flatpak/build-flatpak.sh      # dist/Kensa-<arch>.flatpak and dist/flatpak-repo, for the host's arch
build/flatpak/test-flatpak.sh "dist/Kensa-$(uname -m).flatpak"
build/flatpak/lint-flatpak.sh       # Flathub's linter on the metainfo and dist/flatpak-repo
```

The scripts run flatpak-builder and flatpak in throw-away containers of the Flatpak image (`build/flatpak/Containerfile`) and refuse anything but rootless podman. The runtimes and the builder's state live in podman volumes named after `kensa-flatpak`, so nothing is installed on the host. The build compiles a copy of the files that git tracks or would track (`git ls-files --cached --others --exclude-standard`), so ignored folders and the ones `.git/info/exclude` names are never copied into the build. The build installs `org.kde.Sdk//6.11` and `org.kde.Platform//6.11` at the commits that `build/flatpak/runtime-pins.conf` records for the host's architecture, and generates `build/flatpak/cargo-sources.json` (git-ignored) from `Cargo.lock` with a pinned `flatpak-cargo-generator.py`, so the helper's crates come in as sources and the build stays offline; the generator needs `python3-aiohttp` and the pinned `tomlkit` wheel of the Flatpak image.

The manifest, `build/flatpak/io.github.the_beper.Kensa.yml`, has two modules:

| Module | Build |
| --- | --- |
| `kensa-helper` | Cargo, offline, for `<arch>-unknown-linux-musl` with the `helper` profile, with the toolchain installed from the official Rust archives (rustc, cargo, and the gnu and musl `rust-std` of the build architecture), sources pinned by SHA-256; linked with 64 KiB page alignment on aarch64 and installed as `/app/libexec/kensa-helper` |
| `kensa` | CMake and Ninja, without the tests |

The Flatpak SDK needs no Rust extension: `rust-toolchain.toml` names the release, and the archives of the manifest, the `RUST_TOOLCHAIN` of `build/Containerfile` and the toolchain file move together with `build/build-env.sh python3 build/release/bump_rust.py <version>`, which takes the URLs and checksums from the channel manifest of `static.rust-lang.org` and writes nothing the gate of `verify_runtime_pins.py` would refuse. The change of the Containerfile is an image change, so it follows the two-commit rule below.

The fallback if the archives ever become a burden is the same helper for the gnu target with a static glibc, which `build/flatpak/gnu-static-fallback.sh` builds in the KDE SDK (an empty `libm.a`, `-Wl,--fatal-warnings`) and runs in `fedora:45`, `debian:stable-slim`, `ubuntu:22.04` and `alpine:latest`; it is not used by the Flatpak.

The manifest grants only `--socket=wayland`, `--socket=fallback-x11`, `--share=ipc`, `--device=dri` and `--talk-name=org.freedesktop.Flatpak`, each with a comment that says why. `build/release/verify_flatpak_permissions.py` holds the allowlist the smoke test compares the installed grants with; a new grant changes the manifest, the allowlist and [SECURITY.md](SECURITY.md#sandbox-grants) in the same change.

`test-flatpak.sh` installs the bundle in a throw-away container and checks the version, the exact grants, the icons at every installed size, the start-up offscreen with the helper's start modes, that a second launch hands over to the first, and the app's data folder. The app starts twice with `QT_LOGGING_RULES=kensa.*=true`: with `--no-talk-name=org.freedesktop.Flatpak` its log must show the missing grant, a hello in mode `sandboxed` and an applied sample with the system part; with the grant a helper must answer, and the mode it reached (`host` through the container's session helper, or `sandboxed` after a fall-back) is printed as information, not checked. It checks the license files of `build/license-files.txt` and that the helper at `/app/libexec/kensa-helper` is static (no `INTERP` and no `NEEDED` entry) and, on aarch64, aligned to 64 KiB, and runs its `self-test` in the sandbox through `flatpak run --command=`. A real Plasma session is still needed for the look and for anything that involves the desktop.

`lint-flatpak.sh` runs Flathub's `flatpak-builder-lint`, pinned by digest, on the metainfo and on the repository the build exported. Any error fails it, and so does any warning it does not accept. It accepts three findings: `metainfo-missing-screenshots`, because the metainfo gets screenshots only once there are pages worth showing, `appstream-screenshots-not-mirrored-in-ostree`, because only Flathub's own build mirrors screenshots into the repository, and `finish-args-flatpak-spawn-access`, because starting `kensa-helper` on the host is the design ([SECURITY.md](SECURITY.md#host-access)). The check that the app id's GitHub URL answers needs the network and the public repository.

CI's `flatpak` job pulls the `kensa-flatpak` image by the `flatpak_image_sha256` of `runtime-pins.conf` (`build/release/pull-pinned-image.sh`). Both ghcr packages are public, so every job pulls them without logging in; only the `images` job and the Images workflow it calls hold `packages: write`. The job then builds, smoke-tests and lints each architecture natively, x86_64 on `ubuntu-24.04` and aarch64 on `ubuntu-24.04-arm`, without emulation. It also copies the helper out of the repository it exported (`build/flatpak/extract-helper.sh`), and the `portability` job takes it from there on the same runner: `build/ci/portability.sh elf` fails on a program interpreter, a shared library or, on aarch64, segments that are not aligned to 64 KiB, and `build/ci/portability.sh run` runs `--version` and `self-test` on the runner and in fedora:45, debian:stable-slim, ubuntu:22.04 and alpine:latest containers (their tags float on purpose) and writes the cost of a scan on the runner to the job summary. Both scripts run locally too, on a binary built with `cargo build --profile helper --target x86_64-unknown-linux-musl` (`elf` in the build image, `run` on the host with rootless podman). Locally the scripts build for the host's architecture only. To try a bundle on a desktop, install it as a user installation: `flatpak install --user <bundle>`.

## Live checks

Some checks need a real desktop session and cannot run in CI or in a container: the start of the helper through the Flatpak session helper under SELinux or AppArmor, its end with the app, a restart, a hung helper killed through `HostCommandSignal`, an update while Kensa runs, a removed grant and the command that gives it back, the capture of a real `/proc` with the user's own names in it, the polkit dialog of `pkexec`, the systemd client on the real buses, and the look of Kensa's window and of the prototype pages. A person runs `build/live-check.sh` on the host (it needs the installed Flatpak, so it never runs in the build container), and it writes one line per check to the terminal and to a report: `PASS`, `FAIL`, `SKIP`, `INFO`, or `LOOK` for what only eyes can judge, with the answer given. The relevant lines of Kensa's log follow as an appendix. `$HOME` is written as `~`, and the machine id, the user name, the account's full name and the host name are replaced where they stand as whole words, so read the report before sharing it. The report is `dist/live-check-<date>-<time>.txt` in a checkout and `kensa-live-check-<date>-<time>.txt` in the current folder elsewhere (`--report FILE` picks another).

```sh
build/live-check.sh --bundle dist/Kensa-x86_64.flatpak --pkexec --spikes build    # a checkout; add --update-bundle FILE and --visual as needed
build/live-check.sh --help
```

| Step | What it checks |
| --- | --- |
| `env` | The distribution, kernel, desktop and session type, SELinux and AppArmor, and the version and commit of the installed Kensa (information only) |
| `start` | Kensa started offscreen (in a window with `--visual`) starts the helper on the host through its file: the launcher's log, the helper's hello (mode `host`, own file closed, host path same), its `comm`, no descriptor on the helper file, and `flatpak-session-helper` as its parent. A fallback to the app path is a failure that names the error (the SELinux or AppArmor case). On the host it then checks for at least 5 samples with the system part within 15 s after the hello (`samples`), reports the seconds from `flatpak run` to the helper process (information), and measures the helper's CPU over the next 10 samples, which must stay under 50 ms a sample (5 % of a core at one sample a second). With `--visual` you say whether the start page has no message box and shows Processor and Memory values that change. Kensa is then ended with `flatpak kill`, and the helper of its last hello must end by itself within 3 s (`helper exit`; a helper still running is killed and the check fails) |
| `capture` | Needs Kensa installed and does not start it. The installed helper's `capture` runs on the host under `nice`. The archive must be readable by `tar` (`capture`), hold at least one process and only members of the fixed list in [Capture](docs/architecture.md#capture) (`capture list`), and must not contain the user name, full name, host name, `$HOME` or machine id in member names, files or link targets (`capture redaction`; the report names the kind, never the value). Names under 4 characters and generic words such as `admin` are not searched. `capture in the sandbox` runs the sandbox's helper and expects `proc/stat`. Each capture stops after 120 s. The step reads the `/proc` files of every process as the user, and deletes the archive when it ends |
| `restart` | A helper killed on the host comes back with a new PID, on the host, and sends at least 3 samples |
| `hang` | A helper on the host is stopped with `SIGSTOP`. Kensa's log must say `the helper failed: Hung` within 8 s, the watchdog's 4 s of silence plus one interval and a margin (`hang`). Kensa must then kill the stopped helper through `HostCommandSignal` within 5 s (`hang kill`, the only live check of that call). A new helper must answer on the host and send at least 3 samples (`hang restart`). A helper still stopped is resumed and killed, and the failure says so |
| `update` | With `--update-bundle`: another bundle is installed over the running Kensa, and the killed helper restarts and sends at least 3 samples; the launcher's log lines are recorded |
| `grant` | With the grant `--talk-name=org.freedesktop.Flatpak` removed by a user override, the helper runs in the sandbox and sends at least 3 samples (`degraded samples`, the system totals of the degraded mode); with `--visual` Kensa runs in a window meanwhile, and you say whether its message box shows the command that restores host access and no Retry button. Then the script runs that command, word for word (a copy of `overrideCommand` in `src/qml/Main.qml`, which a test keeps equal), and the helper must be back on the host with 3 samples again (`grant restored`). The user override is saved first and restored at the end of the step and on any exit |
| `pkexec` | With `--pkexec`: `act term` through `pkexec` from the host and from the sandbox, and a refused `act kill` of PID 1, each behind a polkit dialog; you say whether the dialog showed the command line. This runs the helper file of the installed Kensa as root, the system installation's when there is one and otherwise the user installation's, a file you can write to: use it only with a bundle you built or trust. The dialog may show your full name, so leave it out of the command line you type into the report |
| `spikes` | With `--spikes`: the two systemd spike commands on the real buses, and no `kensa-spike-*` unit left behind |
| `visual` | With `--visual`, in a checkout on Wayland: the prototype pages through `build/dev-run.sh`, with your answers about the held order, and your preferred edge mode and the rebuild time at scale 1 and 2 and in a light and a dark theme. The window of the installed Kensa in `start` and `grant` needs only a graphical session (`WAYLAND_DISPLAY` or `DISPLAY`) |

A started or restarted helper must send the stated number of samples with the system part within 15 s after its hello.

`--only STEP,...` runs some of them. The script refuses to run as root, touches only the user installation and the user overrides of Kensa (never the system installation or a remote), and signals only processes it started or read from the helper's hello. It ends Kensa by app id with `flatpak kill`, at the end and on an interrupt, which reaches only the Kensa it started: a step does not start Kensa while the session lists one (it waits up to 8 s for an instance that is ending, since Flatpak lists one for a moment after its exit), and a second launch hands over to the running instance, so one Kensa runs in a session. It exits 2 without running anything when called wrongly, as root, while another run holds its lock (`flock` on a file in `$XDG_RUNTIME_DIR`, which must be the user's with mode 700), when a grant override of an interrupted run is still in place (the message says how to restore it), when the report cannot be written, and for `--spikes build` outside a checkout; it exits 1 when a check failed. If the KDE runtime is missing it prints the install command and stops. It reads the launcher's log lines of `src/core/HelperRun.cpp` and `HostLauncher.cpp`, and counts the debug line that `HelperRun` writes for each applied sample (the script turns `kensa.*` debug output on). A change of those messages changes the script and `tests/tooling/test_live_check.py`, which runs it against a fake `flatpak`, `pkexec` and spike helper (as the `nobody` user when the tests run as root, as in CI's `gates` job, since the script refuses root). Only a real run shows how the real Flatpak, SELinux and the polkit agent answer.

In a virtual machine there is no checkout: copy `build/live-check.sh` and the bundle in, install Flatpak and the KDE runtime there, and run `sh live-check.sh --bundle Kensa-x86_64.flatpak --pkexec` (add `--spikes FILE` with a helper built with the `spikes` feature). The steps that need a checkout are skipped, and the report lands in the current folder.

## Translations

Every string the user sees is an `i18n()` call in the interface; the helper shows no text. In QML it is `KI18n.i18n()` and its variants (`KI18n.i18nc()`, `KI18n.i18np()`, `KI18n.i18ncp()`) with `import org.kde.ki18n`, backed by `KLocalization::setupLocalizedContext()` in `main.cpp`; the unprefixed root-context functions are not used, because qmllint reports them as unqualified and its warnings fail the check. When a file gets its first translatable string, add it to `po/POTFILES.in` in the same change (the extraction fails otherwise), then regenerate the template and merge it into the catalogs:

```sh
build/build-env.sh po/extract.sh
build/build-env.sh python3 scripts/po.py todo     # pending entries, as JSON
```

Fill the pending entries of `po/it.po`; `po/en.po` repeats the msgid. `po/kensa.pot` is generated and not tracked: never edit it by hand. The gates fail while a catalog misses a string or has a pending or fuzzy entry (`po/extract.sh --check`, `scripts/po.py status --strict`). CMake compiles the catalogs with `msgfmt -c` and installs them for the translation domain `kensa`. A new language is a `po/<language>.po` file and its code in `po/LINGUAS`. The catalogs name the file of each string but not its line, so moving code does not change them.

The desktop file is translated by hand: its `GenericName`, `Comment` and `Keywords` keys have an `[it]` copy in `data/io.github.the_beper.Kensa.desktop`, and a new language adds its own there. The metainfo is in English only.

Action labels follow the KDE HIG's ellipsis rule ([Text and labels](https://develop.kde.org/hig/text_and_labels/#ellipses)):

- End a label with `…` (the U+2026 character, never three periods) when the action always needs more input before it completes, such as a dialog, a picker or a confirmation.
- Leave it off when the action completes at once or only toggles a state.
- An entry that opens a submenu shows the menu arrow, not an ellipsis.
- A dialog title repeats the action's wording without the ellipsis (`Run New Task…` opens `Run New Task`).

## How to work here

- Follow the [code of conduct](CODE_OF_CONDUCT.md).
- Follow the [KDE HIG](https://develop.kde.org/hig/). A deliberate exception gets a row in the [architecture overview](docs/architecture.md#deliberate-exceptions-to-the-kde-hig) in the same change.
- A change that users or contributors can see updates the docs in the same change: the README, this page, the [architecture overview](docs/architecture.md), [SECURITY.md](SECURITY.md) or [TODO.md](TODO.md). A change of the boundary between the interface and the helper always updates the architecture overview and SECURITY.md.
- Every new file starts with its SPDX header in the file's comment syntax: `SPDX-FileCopyrightText: 2026 Kensa contributors` and `SPDX-License-Identifier: GPL-3.0-or-later` (CC0-1.0 for the metainfo). Files that cannot carry a comment, such as images, are covered by `REUSE.toml`.
- A file copied or ported from another project keeps its authors' copyright lines, and gets an annotation in `REUSE.toml` and a row in [THIRD_PARTY.md](THIRD_PARTY.md) with its source and revision. `reuse lint` cannot notice a missing annotation, because the `**` annotation already gives every file Kensa's license. A new license's text goes in `LICENSES/` (`build/build-env.sh reuse download <license id>`).
- Text that other processes write (names, command lines, paths) is untrusted everywhere: it is shown as plain text only and never parsed on the host ([helper security rules](docs/architecture.md#helper-security-rules)).
- A change of a Containerfile takes two commits. The first changes the Containerfile; once it is on `main`, the Images workflow builds both images natively on each architecture and pushes `ghcr.io/the-beper/kensa-build:fedora45` and `ghcr.io/the-beper/kensa-flatpak:fedora45` (each an index of the x86_64 and aarch64 images, whose digest the `index` job writes to its summary). No CI job runs the aarch64 `kensa-build` image yet; the manual Bench workflow pulls it by its pinned index digest. The second moves the image digests that CI and `build/flatpak/runtime-pins.conf` pin, so that its CI is the first run in the new image. CI builds no Containerfile before the merge: `gates` and `check` run in the pinned `kensa-build` digest and the `flatpak` job pulls the pinned `kensa-flatpak` index, so the Images run of the first commit on `main` is the first build of the changed Containerfile, and a failure there fails that push.
- Build trees are per checkout, under `/buildtmp/<checkout directory name>-<hash of its path>/` (`build/build-dir.sh [check|dev]` prints one), so two worktrees or clones never share one, even when their folders have the same name; the compiler cache and the Cargo registry are shared.
- Comments say only what the code cannot say (a workaround, a constraint of another system, a magic value, two places that must stay in step); they never end with a period, and at most two comment lines stand in a row unless they form a list or a table.
- Docs and comments are in English, with one line per paragraph (no hard wrapping) and sentence-case headings. A page in `docs/` starts with a Contents list.
