// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

//! Builds the columnar `Sample` from a table of processes

use std::collections::{HashMap, HashSet};

use crate::v1;

/// One process as the collector sees it: the static fields travel once, the values every sample
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Process {
    pub slot: u32,
    pub pid: u32,
    pub start_time: u64,
    pub ppid: u32,
    pub uid: u32,
    pub kernel_thread: bool,
    pub comm: Vec<u8>,
    pub cmdline: Vec<u8>,
    pub exe: Vec<u8>,
    pub cgroup: Vec<u8>,
    pub app_slot: u32,
    pub cpu_permille: u32,
    pub rss_kib: u64,
    pub swap_kib: u64,
    pub io_read_bps: u64,
    pub io_write_bps: u64,
    pub threads: u32,
    pub state: u8,
    pub nice: i32,
    pub gpu_engine_ns: u64,
}

#[derive(Clone, Debug, Default)]
pub struct Table {
    pub system: Option<v1::System>,
    pub users: Vec<v1::User>,
    pub apps: Vec<v1::App>,
    pub processes: Vec<Process>,
}

#[derive(Clone, Copy, Debug, Default)]
pub struct Header {
    pub seq: u64,
    pub monotonic_ns: u64,
    pub skipped: u32,
}

type Identity = (u32, u64);

fn identities(table: Option<&Table>) -> HashMap<u32, Identity> {
    table
        .map(|table| {
            let rows = table.processes.iter();
            rows.map(|p| (p.slot, (p.pid, p.start_time))).collect()
        })
        .unwrap_or_default()
}

/// The sample for `current`: strings and static fields only for processes, users and apps that `previous` did not have, and the slots that no longer name the same process in `gone`
pub fn build_sample(header: Header, current: &Table, previous: Option<&Table>) -> v1::Sample {
    let before = identities(previous);
    let now = identities(Some(current));

    let new_processes = current
        .processes
        .iter()
        .filter(|p| before.get(&p.slot) != Some(&(p.pid, p.start_time)))
        .map(|p| v1::NewProcess {
            slot: p.slot,
            pid: p.pid,
            start_time: p.start_time,
            ppid: p.ppid,
            uid: p.uid,
            kernel_thread: p.kernel_thread,
            comm: p.comm.clone(),
            cmdline: p.cmdline.clone(),
            exe: p.exe.clone(),
            cgroup: p.cgroup.clone(),
            app_slot: p.app_slot,
        })
        .collect();

    let gone = previous
        .map(|previous| {
            previous
                .processes
                .iter()
                .filter(|p| now.get(&p.slot) != before.get(&p.slot))
                .map(|p| p.slot)
                .collect()
        })
        .unwrap_or_default();

    let known_users: HashSet<u32> = previous
        .map(|previous| previous.users.iter().map(|user| user.uid).collect())
        .unwrap_or_default();
    let known_apps: HashSet<u32> = previous
        .map(|previous| previous.apps.iter().map(|app| app.slot).collect())
        .unwrap_or_default();

    v1::Sample {
        seq: header.seq,
        monotonic_ns: header.monotonic_ns,
        skipped: header.skipped,
        system: current.system.clone(),
        users: current
            .users
            .iter()
            .filter(|user| !known_users.contains(&user.uid))
            .cloned()
            .collect(),
        apps: current
            .apps
            .iter()
            .filter(|app| !known_apps.contains(&app.slot))
            .cloned()
            .collect(),
        new_processes,
        gone,
        columns: Some(columns(&current.processes)),
    }
}

fn columns(processes: &[Process]) -> v1::Columns {
    v1::Columns {
        slot: processes.iter().map(|p| p.slot).collect(),
        cpu_permille: processes.iter().map(|p| p.cpu_permille).collect(),
        rss_kib: processes.iter().map(|p| p.rss_kib).collect(),
        swap_kib: processes.iter().map(|p| p.swap_kib).collect(),
        io_read_bps: processes.iter().map(|p| p.io_read_bps).collect(),
        io_write_bps: processes.iter().map(|p| p.io_write_bps).collect(),
        threads: processes.iter().map(|p| p.threads).collect(),
        state: processes.iter().map(|p| p.state).collect(),
        nice: processes.iter().map(|p| p.nice).collect(),
        gpu_engine_ns: processes.iter().map(|p| p.gpu_engine_ns).collect(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::golden::{header, small_tables, synthetic};

    #[test]
    fn the_first_sample_carries_every_string_and_no_gone() {
        let (first, _) = small_tables();
        let sample = build_sample(header(1), &first, None);
        assert_eq!(sample.new_processes.len(), first.processes.len());
        assert!(sample.gone.is_empty());
        assert_eq!(sample.users.len(), first.users.len());
        assert_eq!(sample.apps.len(), first.apps.len());
        assert_eq!(
            sample.columns.map(|c| c.slot.len()),
            Some(first.processes.len())
        );
    }

    #[test]
    fn a_steady_sample_has_no_strings() {
        let first = synthetic(1000, 0);
        let second = synthetic(1000, 1);
        let sample = build_sample(header(2), &second, Some(&first));
        assert!(sample.new_processes.is_empty());
        assert!(sample.gone.is_empty());
        assert!(sample.users.is_empty());
        assert_eq!(sample.columns.map(|c| c.slot.len()), Some(1000));
    }

    #[test]
    fn a_reused_slot_is_gone_and_new_in_the_same_sample() {
        let (first, second) = small_tables();
        let sample = build_sample(header(2), &second, Some(&first));
        assert_eq!(sample.gone, [2, 4]);
        let new: Vec<(u32, u32)> = sample
            .new_processes
            .iter()
            .map(|p| (p.slot, p.pid))
            .collect();
        assert_eq!(new, [(2, 900), (5, 901)]);
        assert!(sample.users.is_empty());
    }
}
