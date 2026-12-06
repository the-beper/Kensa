// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

//! The values both sides need, announced in `Hello.limits`; the sample builder keeps within them

use crate::frame::{MAX_FRAME_FROM_HELPER, MAX_FRAME_TO_HELPER};
use crate::v1;

pub const MIN_INTERVAL_MS: u32 = 100;
pub const MAX_INTERVAL_MS: u32 = 10_000;
/// Live process slots
pub const MAX_PROCESSES: usize = 65_536;
pub const MAX_USERS: usize = 4096;
/// App slots run from 1 to this minus 1
pub const MAX_APPS: usize = 4096;
pub const MAX_ACTIONS_IN_FLIGHT: u32 = 4;
pub const MAX_SIGNAL_TARGETS: u32 = 1024;
pub const MAX_READS_IN_FLIGHT: u32 = 8;
/// Units per bus
pub const MAX_UNITS: u32 = 16_384;
/// Devices of one family
pub const MAX_DEVICES: usize = 1024;
/// Addresses of one adapter
pub const MAX_ADDRESSES: usize = 16;
/// Entries of a per-CPU array
pub const MAX_CPUS: usize = 16_384;

pub fn announced() -> v1::Limits {
    v1::Limits {
        max_frame_to_helper: MAX_FRAME_TO_HELPER,
        max_frame_from_helper: MAX_FRAME_FROM_HELPER,
        min_interval_ms: MIN_INTERVAL_MS,
        max_interval_ms: MAX_INTERVAL_MS,
        max_processes: MAX_PROCESSES as u32,
        max_users: MAX_USERS as u32,
        max_apps: MAX_APPS as u32,
        max_actions_in_flight: MAX_ACTIONS_IN_FLIGHT,
        max_signal_targets: MAX_SIGNAL_TARGETS,
        max_reads_in_flight: MAX_READS_IN_FLIGHT,
        max_units: MAX_UNITS,
    }
}
