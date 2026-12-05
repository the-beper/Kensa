<!--
SPDX-FileCopyrightText: 2026 Kensa contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Kensa

<p align="center">
  <img src="data/icons/hicolor/scalable/apps/io.github.the_beper.kensa.svg" width="112" alt="Kensa icon" />
</p>

<p align="center">
  <b>Task manager for KDE Plasma.</b><br>
  Planned: processes grouped by app, live performance graphs and systemd services in a Kirigami interface, with the Windows Task Manager and Mission Center as the references for its features.
</p>

<p align="center">
  <a href="https://github.com/the-beper/Kensa/actions/workflows/ci.yml"><img src="https://github.com/the-beper/Kensa/actions/workflows/ci.yml/badge.svg" alt="CI" /></a>
  <img src="https://img.shields.io/badge/License-GPL--3.0--or--later-blue" alt="License" />
</p>

## Why

Plasma System Monitor shows processes, applications and sensors, but it has no pages for services, startup apps, app history or signed-in users. Mission Center, a GTK and libadwaita app modelled on the Windows Task Manager, adds services but not the rest.

Kensa is a task manager written for Plasma. Its features follow two references: the Windows 11 Task Manager, wherever Linux has the data, and Mission Center. The interface is Kirigami and KDE Frameworks. Plasma integrations such as window titles, Switch to, Ctrl+Shift+Esc and a tray icon are planned as optional parts, so the core pages work on any desktop. Beyond parity, Kensa plans extras that neither reference has: usage history recorded in the background with a drill-down into past spikes, process properties in the style of System Informer, and actions on whole apps through their cgroups.

Kensa is a Flatpak. The sandbox hides the host's processes, so a small helper written in Rust does the host work behind a closed protocol, through one documented way out of the sandbox. The [architecture overview](docs/architecture.md) explains the design and the rules the helper follows.

## Status

Early development. The repository holds the window with a placeholder page that shows the state of the helper, the start of the helper on the host (or in the sandbox when the grant is missing), the helper's `serve` and `act` modes with a self-test, the build, the checks and the Flatpak packaging. The Flatpak is built for x86_64; CI is set up to build and test it for aarch64 too, and that build has not run yet. There is nothing to install yet; [TODO.md](TODO.md) lists what is planned.

## Documentation

| Page | For |
| --- | --- |
| [Architecture](docs/architecture.md) | The design, the helper's security rules and the code map, for contributors |
| [Contributing](CONTRIBUTING.md) | Building, checks, the Flatpak, translations, the working rules |
| [Security](SECURITY.md) | Reporting a vulnerability, the threat model |
| [TODO](TODO.md) | What is planned for the first release, for 1.0 and after |
| [Third-party components](THIRD_PARTY.md) | What Kensa uses and builds in, with the licenses |

To report a problem, [open an issue](https://github.com/the-beper/Kensa/issues/new/choose). Security problems go through a private report, as [SECURITY.md](SECURITY.md) describes.

## License

GPL-3.0-or-later. See [LICENSE](LICENSE), and [THIRD_PARTY.md](THIRD_PARTY.md) for the third-party code it uses.

_Kensa is an independent open-source project, not affiliated with or endorsed by Microsoft or the Mission Center project._

## AI disclosure

Generative AI assisted me in writing the code and drafting the documentation.
