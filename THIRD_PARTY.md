<!--
SPDX-FileCopyrightText: 2026 Kensa contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Third-party components

Kensa is GPL-3.0-or-later. This page lists the code from other projects that it links, builds into the Flatpak or carries in this repository. The per-file licenses are in [REUSE.toml](REUSE.toml) and the license texts in [LICENSES/](LICENSES/).

## From the KDE runtime

The Flatpak runs on `org.kde.Platform` 6.11 from Flathub. These libraries come with it and are not part of the bundle:

| Component | Used for | License |
| --- | --- | --- |
| [Qt 6](https://www.qt.io) (Core, Gui, Widgets, Quick, Qml, Quick Controls 2, D-Bus) | The application framework | LGPL-3.0-only |
| [KDE Frameworks 6](https://develop.kde.org/products/frameworks/) (Kirigami, KCoreAddons, KI18n, KDBusAddons) | The interface, the application data, translations, the single instance | LGPL, per file |

## Built into the Flatpak

The manifest, `build/flatpak/io.github.the_beper.kensa.yml`, builds `kensa-helper` as a static binary for the `<arch>-unknown-linux-musl` target with Rust 1.98.1, the compiler of Flathub's `org.freedesktop.Sdk.Extension.rust-stable`. The target's `rust-std` archive, pinned by SHA-256 per arch, provides the libraries linked into the helper:

| Component | Used for | License |
| --- | --- | --- |
| The Rust standard library (`std`, `core`, `alloc`) | The helper's standard library | MIT OR Apache-2.0 |
| [musl](https://musl.libc.org) (`libc.a` and its C start files) | The C library of the static helper | MIT |
| [LLVM libunwind](https://github.com/llvm/llvm-project/tree/main/libunwind) (`libunwind.a`) | Stack unwinding for the Rust standard library | Apache-2.0 WITH LLVM-exception |

The licenses in this table are the upstream projects' own; they are not yet checked against the license files inside the archive. The helper has no crate dependency yet.

## Carried over from Kinefin and KuickShare

Kensa's build, CI, packaging and test infrastructure started as copies of files from two GPL-3.0-or-later projects, adapted to Kensa. [REUSE.toml](REUSE.toml) lists those files and adds their copyright holders.

| Project | Revision | What came from it |
| --- | --- | --- |
| [Kinefin](https://github.com/the-beper/Kinefin) | `c5b4878` | The repository files, the build image and its wrappers, the checks, the CI workflows, the Flatpak scripts and gates, the UI test harness and the repository tests, the translation tooling, the entry point of the app |
| [KuickShare](https://github.com/the-beper/KuickShare), itself derived from Packet | `b555a88` | The Rust parts of the build image, the checks, CI and the Flatpak manifest, the runtime pins with the rust-stable extension, the zizmor policy, the qmllint settings |
