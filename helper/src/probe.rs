// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! The capability probes of `Hello`: file checks and bounded reads that never connect to a bus and never take a path from the environment

use std::fs::{self, File};
use std::io::{self, Read};
use std::path::Path;

use kensa_helper::v1;

use crate::sys;

const MOUNTINFO_MAX: u64 = 64 * 1024;
// The `intr` line before `btime` grows with the number of interrupts
const STAT_MAX: u64 = 256 * 1024;
const RELEASE_MAX: u64 = 256;
const COMM_MAX: u64 = 16;

pub fn capabilities(sandboxed: bool) -> v1::Capabilities {
    let euid = sys::effective_uid();
    v1::Capabilities {
        sandboxed,
        euid,
        cgroup: cgroup_mode().into(),
        hidepid: read_lines("/proc/self/mountinfo", MOUNTINFO_MAX)
            .is_ok_and(|text| hidepid_in(&text)),
        pidfd: pidfd_works(),
        systemd: exists("/run/systemd/system"),
        system_bus: exists("/run/dbus/system_bus_socket"),
        user_bus: exists(&format!("/run/user/{euid}/bus")),
        userdb: exists("/run/systemd/userdb/io.systemd.Multiplexer"),
        user_hz: sys::clock_ticks().unwrap_or(0),
        boot_time: read_lines("/proc/stat", STAT_MAX)
            .ok()
            .and_then(|text| boot_time_in(&text))
            .unwrap_or(0),
        kernel_release: read_bounded("/proc/sys/kernel/osrelease", RELEASE_MAX)
            .map(|text| text.trim_ascii_end().to_vec())
            .unwrap_or_default(),
        // No lookup of the peer's scope exists yet
        own_scope_known: false,
    }
}

/// The name of the process as the kernel keeps it, read back from `/proc/self/comm`
pub fn process_name() -> Vec<u8> {
    let mut name = read_bounded("/proc/self/comm", COMM_MAX).unwrap_or_default();
    if name.last() == Some(&b'\n') {
        name.pop();
    }
    name
}

pub(crate) fn read_bounded(path: impl AsRef<Path>, max: u64) -> io::Result<Vec<u8>> {
    let mut text = Vec::new();
    File::open(path)?.take(max).read_to_end(&mut text)?;
    Ok(text)
}

/// The whole lines among the first `max` bytes of a file: a line that the bound cuts is dropped rather than read as a shorter one
fn read_lines(path: &str, max: u64) -> io::Result<Vec<u8>> {
    read_bounded(path, max).map(|text| whole_lines(text, max))
}

pub(crate) fn whole_lines(mut text: Vec<u8>, max: u64) -> Vec<u8> {
    if text.len() as u64 >= max {
        let end = text
            .iter()
            .rposition(|&b| b == b'\n')
            .map_or(0, |at| at + 1);
        text.truncate(end);
    }
    text
}

fn exists(path: &str) -> bool {
    fs::metadata(path).is_ok()
}

// Only the root of a cgroup v2 hierarchy has cgroup.controllers; a hybrid host has it under unified
fn cgroup_mode() -> v1::CgroupMode {
    if exists("/sys/fs/cgroup/cgroup.controllers") {
        v1::CgroupMode::Unified
    } else if exists("/sys/fs/cgroup/unified/cgroup.controllers") {
        v1::CgroupMode::Hybrid
    } else if exists("/sys/fs/cgroup") {
        v1::CgroupMode::Legacy
    } else {
        v1::CgroupMode::Unknown
    }
}

fn pidfd_works() -> bool {
    sys::pidfd_open(std::process::id())
        .and_then(|pidfd| sys::pidfd_send_signal(&pidfd, 0))
        .is_ok()
}

/// Whether the last `/proc` mount in `mountinfo` has a `hidepid` option that hides processes
fn hidepid_in(mountinfo: &[u8]) -> bool {
    mountinfo
        .split(|&byte| byte == b'\n')
        .filter_map(proc_hides)
        .next_back()
        .unwrap_or(false)
}

// A mountinfo line is `id parent major:minor root mount-point options [optional fields] - fstype source super-options`; the kernel prints hidepid among the super options, and `off` is the keyword for 0
fn proc_hides(line: &[u8]) -> Option<bool> {
    let fields: Vec<&[u8]> = line.split(|&byte| byte == b' ').collect();
    let dash = fields.iter().position(|&field| field == b"-")?;
    let mount_point = fields.get(4)?;
    let fs_type = fields.get(dash + 1)?;
    if *mount_point != b"/proc" || *fs_type != b"proc" {
        return None;
    }
    let options = [fields.get(5), fields.get(dash + 3)];
    Some(
        options
            .into_iter()
            .flatten()
            .flat_map(|list| list.split(|&byte| byte == b','))
            .any(|option| {
                option
                    .strip_prefix(b"hidepid=")
                    .is_some_and(|value| value != b"0" && value != b"off")
            }),
    )
}

/// `btime` of `/proc/stat`, the boot time in seconds since the epoch
fn boot_time_in(stat: &[u8]) -> Option<u64> {
    stat.split(|&byte| byte == b'\n').find_map(|line| {
        let value = line.strip_prefix(b"btime ")?;
        std::str::from_utf8(value).ok()?.trim().parse().ok()
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::noise::{Noise, assemble, fuzz_rounds};

    const PROC_LINE: &str =
        "29 22 0:23 / /proc rw,nosuid,nodev,noexec,relatime shared:14 - proc proc rw";

    #[test]
    fn a_line_cut_by_the_bound_is_dropped() {
        let cut = format!("1 2 0:1 / / rw - ext4 /dev/x rw\n{PROC_LINE},hidepid=");
        let max = cut.len() as u64;
        let kept = whole_lines(cut.into_bytes(), max);
        assert_eq!(kept, b"1 2 0:1 / / rw - ext4 /dev/x rw\n");
        assert!(!hidepid_in(&kept));
        // Under the bound the file was read whole, so its last line stands even without a newline
        let whole = format!("{PROC_LINE},hidepid=2").into_bytes();
        assert_eq!(whole_lines(whole.clone(), 4096), whole);
    }

    #[test]
    fn hidepid_is_read_from_the_proc_mount_only() {
        let cases = [
            (PROC_LINE.to_owned(), false),
            (format!("{PROC_LINE},hidepid=2,gid=1001"), true),
            (format!("{PROC_LINE},hidepid=invisible"), true),
            (format!("{PROC_LINE},hidepid=0"), false),
            (format!("{PROC_LINE},hidepid=off"), false),
            // a mount of proc elsewhere, and another file system with the option
            (
                PROC_LINE.replace("/proc", "/mnt/proc") + ",hidepid=2",
                false,
            ),
            (
                "30 22 0:24 / /tmp rw - tmpfs tmpfs rw,hidepid=2".to_owned(),
                false,
            ),
            // no optional fields: the dash comes right after the options
            (
                "29 22 0:23 / /proc rw,hidepid=1 - proc proc rw".to_owned(),
                true,
            ),
            (String::new(), false),
            ("garbage".to_owned(), false),
            ("1 2 3 4 /proc - proc".to_owned(), false),
        ];
        for (line, hides) in cases {
            assert_eq!(hidepid_in(line.as_bytes()), hides, "{line}");
        }
    }

    #[test]
    fn the_last_proc_mount_decides() {
        let hidden = format!("{PROC_LINE},hidepid=2");
        let both = format!("{hidden}\n{PROC_LINE}\n");
        assert!(!hidepid_in(both.as_bytes()));
        let both = format!("{PROC_LINE}\n{hidden}\n");
        assert!(hidepid_in(both.as_bytes()));
    }

    #[test]
    fn btime_is_the_line_that_starts_with_it() {
        let stat = b"cpu  1 2 3\nintr 5 6\nctxt 9\nbtime 1700000000\nprocesses 4\n";
        assert_eq!(boot_time_in(stat), Some(1_700_000_000));
        assert_eq!(boot_time_in(b"btime\n"), None);
        assert_eq!(boot_time_in(b"btime x\n"), None);
        assert_eq!(boot_time_in(b"xbtime 5\n"), None);
        assert_eq!(boot_time_in(b""), None);
    }

    #[test]
    fn the_probes_answer_within_their_bounds_on_this_host() {
        let caps = capabilities(false);
        assert!(!caps.sandboxed);
        assert!(caps.user_hz > 0);
        assert!(!caps.kernel_release.is_empty() && caps.kernel_release.len() <= 256);
        assert!(!caps.own_scope_known);
        let name = process_name();
        assert!(!name.is_empty() && name.len() <= 16);
        assert_ne!(name.last(), Some(&b'\n'));
    }

    #[test]
    fn random_bytes_never_panic_the_probe_parsers() {
        // Neither list can spell a `/proc` mount of type `proc` or a `btime` line, so the lines made on purpose are the only ones that count
        const MOUNT_NOISE: &[&str] = &[
            "1",
            "22",
            "0:23",
            "/",
            "/mnt",
            "rw",
            "ro,nosuid",
            "shared:7",
            "-",
            "tmpfs",
            "hidepid=2",
            "hidepid=0",
            ",",
            " ",
            " ",
            " ",
            "\n",
            "\0",
        ];
        const STAT_NOISE: &[&str] = &["cpu", "1", "22", " ", " ", "-", ":", "\n", "\n", "\0"];
        const OPTIONS: &[&str] = &[
            "rw",
            "nosuid",
            "hidepid=2",
            "hidepid=0",
            "hidepid=off",
            "hidepid=invisible",
            "hidepid=",
            "hidepid",
            "gid=1001",
        ];
        const NOT_BTIME: &[&str] = &[
            "btime x",
            "btime",
            "xbtime 5",
            "btime -5",
            "btime 99999999999999999999",
        ];
        let mut noise = Noise::seeded(0x6a09_e667_f3bc_c908);
        for round in 0..fuzz_rounds(20_000) {
            // A `proc` mount decides by its last occurrence, whichever of its two option lists holds the option
            let mut text = Vec::new();
            let mut hides = false;
            for _ in 0..noise.below(6) {
                if noise.below(2) == 0 {
                    let mut lists: [Vec<&str>; 2] = [Vec::new(), Vec::new()];
                    for list in &mut lists {
                        for _ in 0..noise.below(4) {
                            list.push(noise.pick(OPTIONS));
                        }
                    }
                    let proc_mount = noise.below(4) != 0;
                    let optional = if noise.below(2) == 0 {
                        " shared:14"
                    } else {
                        ""
                    };
                    let line = format!(
                        "29 22 0:23 / /proc rw,{}{optional} - {} proc rw,{}",
                        lists[0].join(","),
                        if proc_mount { "proc" } else { "tmpfs" },
                        lists[1].join(",")
                    );
                    if proc_mount {
                        hides = lists.iter().flatten().any(|option| {
                            option
                                .strip_prefix("hidepid=")
                                .is_some_and(|value| value != "0" && value != "off")
                        });
                    }
                    text.extend_from_slice(line.as_bytes());
                } else {
                    text.extend(assemble(&mut noise, MOUNT_NOISE, 14));
                }
                text.push(b'\n');
            }
            assert_eq!(
                hidepid_in(&text),
                hides,
                "round {round}: {}",
                String::from_utf8_lossy(&text)
            );
            let len = noise.below(300);
            let _ = hidepid_in(&noise.bytes(len));

            // `btime` is the first line that is `btime` and a number
            let mut stat = assemble(&mut noise, STAT_NOISE, 10);
            let mut boot = None;
            for _ in 0..noise.below(4) {
                stat.push(b'\n');
                if noise.below(2) == 0 {
                    stat.extend_from_slice(noise.pick(NOT_BTIME).as_bytes());
                } else {
                    let value = noise.draw() * noise.draw();
                    let pad = if noise.below(3) == 0 { " " } else { "" };
                    stat.extend_from_slice(format!("btime {value}{pad}").as_bytes());
                    if boot.is_none() {
                        boot = Some(value);
                    }
                }
                stat.push(b'\n');
                stat.extend(assemble(&mut noise, STAT_NOISE, 4));
            }
            assert_eq!(
                boot_time_in(&stat),
                boot,
                "round {round}: {}",
                String::from_utf8_lossy(&stat)
            );
            let _ = boot_time_in(&noise.bytes(len));

            let any = noise.bytes(len);
            let max = noise.below(64) as u64;
            let whole = whole_lines(any.clone(), max);
            assert!(any.starts_with(&whole));
            if any.len() as u64 >= max {
                assert!(whole.is_empty() || whole.ends_with(b"\n"));
            } else {
                assert_eq!(whole, any);
            }
        }
    }
}
