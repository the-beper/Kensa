<!--
SPDX-FileCopyrightText: 2026 Kensa contributors
SPDX-License-Identifier: GPL-3.0-or-later
-->

# Host fixtures

Each directory is a `--root` for the helper: a `proc/` tree that the helper's `capture` wrote on a real machine, or that a person wrote by hand. The recorded ones are extracted as they came and never edited; the test `every_recorded_host_captures_to_itself` in `helper/src/capture.rs` captures each of them again and requires the result to equal the tree. How to record one is in [CONTRIBUTING](../../../CONTRIBUTING.md#building).

| Fixture | Source | Machine | System | Recorded with | Processes |
| --- | --- | --- | --- | --- | --- |
| `minimal` | hand-written | none (round numbers) | none | none | 3 |
| `desktop-x86_64` | recorded | AMD CPU with 16 logical CPUs, 31 GiB of memory, AMD GPU (`amdgpu` kernel threads), NVMe storage | SELinux, cgroup v2, KDE Plasma login manager (the `plasmalogin` service) | `c47416f` | 518 |
