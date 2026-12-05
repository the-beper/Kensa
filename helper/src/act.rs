// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! `act <verb> <pid> <start time>`: the one action `pkexec` runs as root, on one process, then exit
//!
//! The grammar has integers at fixed positions and nothing else; the environment is never read. The process is named by its PID and the start time of `/proc/<pid>/stat` field 22, and the signal goes through a pidfd opened before the start time is read. The single reply line on stdout is `ok` or `error <Name>` with a name of the closed error list, and the exit code tells the same: 10 NoSuchProcess, 11 IdentityChanged, 12 Protected, 13 PermissionDenied, 14 Unsupported, 15 NotAllowed (0 is success and 2 a usage error).

use std::ffi::OsStr;
use std::fs;
use std::io::{self, Read, Write};
use std::os::fd::{AsRawFd, OwnedFd};
use std::os::unix::ffi::OsStrExt;

use crate::sys;

const SIGKILL: i32 = 9;
const SIGTERM: i32 = 15;
const PF_KTHREAD: u64 = 0x0020_0000;
// A guard against mistakes, not a security boundary: any user can name a scope like this, and the cgroup text is the target's own to write
const OWN_SCOPE_PREFIX: &[u8] = b"app-flatpak-io.github.the_beper.kensa-";
const OWN_SCOPE_SUFFIX: &[u8] = b".scope";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Verb {
    Term,
    Kill,
}

impl Verb {
    fn signal(self) -> i32 {
        match self {
            Self::Term => SIGTERM,
            Self::Kill => SIGKILL,
        }
    }
}

#[derive(Debug, PartialEq, Eq)]
pub struct Args {
    verb: Verb,
    pid: u32,
    start_time: u64,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Refusal {
    NoSuchProcess,
    IdentityChanged,
    Protected,
    PermissionDenied,
    Unsupported,
    NotAllowed,
}

impl Refusal {
    fn name(self) -> &'static str {
        match self {
            Self::NoSuchProcess => "NoSuchProcess",
            Self::IdentityChanged => "IdentityChanged",
            Self::Protected => "Protected",
            Self::PermissionDenied => "PermissionDenied",
            Self::Unsupported => "Unsupported",
            Self::NotAllowed => "NotAllowed",
        }
    }

    // 0 is success and 2 is a usage error, as in main; the table is in docs/architecture.md
    fn exit_code(self) -> u8 {
        match self {
            Self::NoSuchProcess => 10,
            Self::IdentityChanged => 11,
            Self::Protected => 12,
            Self::PermissionDenied => 13,
            Self::Unsupported => 14,
            Self::NotAllowed => 15,
        }
    }
}

fn digits(text: &[u8]) -> Option<u64> {
    // u64::from_str alone would also accept a leading +
    if text.is_empty() || !text.iter().all(u8::is_ascii_digit) {
        return None;
    }
    std::str::from_utf8(text).ok()?.parse().ok()
}

/// Parses exactly `<verb> <pid> <start time>`: `term` or `kill`, a positive PID that fits a signed 32-bit integer, and a start time in clock ticks
pub fn parse<S: AsRef<OsStr>>(args: &[S]) -> Option<Args> {
    let [verb, pid, start_time] = args else {
        return None;
    };
    let verb = match verb.as_ref().as_bytes() {
        b"term" => Verb::Term,
        b"kill" => Verb::Kill,
        _ => return None,
    };
    let pid = u32::try_from(digits(pid.as_ref().as_bytes())?).ok()?;
    if pid == 0 || i32::try_from(pid).is_err() {
        return None;
    }
    Some(Args {
        verb,
        pid,
        start_time: digits(start_time.as_ref().as_bytes())?,
    })
}

struct Stat {
    flags: u64,
    start_time: u64,
}

/// The numeric fields the action needs, found after the last `)` because the command name may hold spaces and brackets
fn parse_stat(text: &[u8]) -> Option<Stat> {
    let close = text.iter().rposition(|&b| b == b')')?;
    let mut fields = text
        .get(close + 1..)?
        .split(|b| b.is_ascii_whitespace())
        .filter(|field| !field.is_empty());
    // The first field after the name is field 3, the state: flags is field 9 and the start time field 22
    let flags = digits(fields.by_ref().nth(6)?)?;
    let start_time = digits(fields.nth(12)?)?;
    Some(Stat { flags, start_time })
}

/// True when any cgroup path of the process has a component named like Kensa's own scope; the bytes are only searched, never interpreted
fn in_own_scope(cgroup: &[u8]) -> bool {
    cgroup
        .split(|&b| b == b'\n' || b == b'/')
        .any(|part| part.starts_with(OWN_SCOPE_PREFIX) && part.ends_with(OWN_SCOPE_SUFFIX))
}

/// The PID a pidfd refers to, from its entry in `/proc/self/fdinfo`
fn pidfd_pid(pidfd: &OwnedFd) -> Option<u32> {
    let info = read_capped(&format!("/proc/self/fdinfo/{}", pidfd.as_raw_fd())).ok()?;
    let value = info
        .split(|&b| b == b'\n')
        .find_map(|line| line.strip_prefix(b"Pid:"))?;
    let value = value.trim_ascii();
    u32::try_from(digits(value)?).ok()
}

fn refuse_os_error(error: &io::Error) -> Refusal {
    match error.raw_os_error() {
        Some(sys::ESRCH) => Refusal::NoSuchProcess,
        Some(sys::ENOSYS) => Refusal::Unsupported,
        // Any other error is a refusal to act
        _ => Refusal::PermissionDenied,
    }
}

// A /proc file of another user's process is read up to a cap: the cgroup text is theirs to make long
const MAX_PROC_READ: u64 = 64 * 1024;

fn read_capped(path: &str) -> io::Result<Vec<u8>> {
    let mut bytes = Vec::new();
    fs::File::open(path)?
        .take(MAX_PROC_READ)
        .read_to_end(&mut bytes)?;
    Ok(bytes)
}

fn read_proc(pid: u32, file: &str) -> Result<Vec<u8>, Refusal> {
    read_capped(&format!("/proc/{pid}/{file}")).map_err(|error| match error.kind() {
        io::ErrorKind::NotFound => Refusal::NoSuchProcess,
        _ => Refusal::PermissionDenied,
    })
}

fn act(args: &Args) -> Result<(), Refusal> {
    // PID 1, PID 2, this process and its parent are never targets; pkexec runs the helper in place, so the parent is whoever called pkexec
    let own = std::process::id();
    if matches!(args.pid, 1 | 2)
        || args.pid == own
        || args.pid == std::os::unix::process::parent_id()
    {
        return Err(Refusal::Protected);
    }
    // Without pidfd_open there is no action: no fallback to a bare PID
    let pidfd = sys::pidfd_open(args.pid).map_err(|error| refuse_os_error(&error))?;
    let stat = parse_stat(&read_proc(args.pid, "stat")?).ok_or(Refusal::NotAllowed)?;
    if stat.start_time != args.start_time {
        return Err(Refusal::IdentityChanged);
    }
    if stat.flags & PF_KTHREAD != 0 || in_own_scope(&read_proc(args.pid, "cgroup")?) {
        return Err(Refusal::Protected);
    }
    // The pidfd was opened before the start time was read: it must still be the process behind this number
    if pidfd_pid(&pidfd) != Some(args.pid) {
        return Err(Refusal::IdentityChanged);
    }
    sys::pidfd_send_signal(&pidfd, args.verb.signal()).map_err(|error| refuse_os_error(&error))
}

pub fn run(args: Args) -> u8 {
    let (reply, code) = match act(&args) {
        Ok(()) => (String::from("ok"), crate::EXIT_OK),
        Err(refusal) => (format!("error {}", refusal.name()), refusal.exit_code()),
    };
    let _ = writeln!(io::stdout(), "{reply}");
    code
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn act_takes_three_integers_at_fixed_positions() {
        assert_eq!(
            parse(&["term", "4242", "9876543"]),
            Some(Args {
                verb: Verb::Term,
                pid: 4242,
                start_time: 9_876_543
            })
        );
        assert_eq!(
            parse(&["kill", "2147483647", "0"]),
            Some(Args {
                verb: Verb::Kill,
                pid: 2_147_483_647,
                start_time: 0
            })
        );
    }

    #[test]
    fn act_refuses_everything_else() {
        let cases: [&[&str]; 16] = [
            &[],
            &["term"],
            &["term", "1"],
            &["term", "1", "2", "3"],
            &["--root=/", "term", "1"],
            &["TERM", "5", "5"],
            &["stop", "5", "5"],
            &["term", "0", "5"],
            &["term", "-5", "5"],
            &["term", "+5", "5"],
            &["term", "5a", "5"],
            &["term", "2147483648", "5"],
            &["term", "5", "-1"],
            &["term", "5", ""],
            &["term", "5", "18446744073709551616"],
            &["term", " 5", "5"],
        ];
        for args in cases {
            assert_eq!(parse(args), None, "{args:?}");
        }
        assert_eq!(
            parse(&[
                OsStr::from_bytes(b"term\xff"),
                OsStr::new("5"),
                OsStr::new("5")
            ]),
            None
        );
    }

    #[test]
    fn the_stat_fields_come_after_the_last_bracket() {
        // A real line of a shell with a hostile name: spaces, brackets and a digit run in the command
        let line = b"4242 (a) 1 2 3 (b c) S 1 4242 4242 34816 4242 4194304 100 0 0 0 5 6 0 0 20 0 1 0 9876543 1000 100 18446744073709551615 1 1 0 0 0 0 0 0 0 0 0 0 17 3 0 0 0 0 0\n";
        let stat = parse_stat(line).unwrap();
        assert_eq!(stat.flags, 4_194_304);
        assert_eq!(stat.start_time, 9_876_543);
        assert!(parse_stat(b"4242 (x) S 1 2\n").is_none());
        assert!(parse_stat(b"no brackets at all").is_none());
        assert!(
            parse_stat(b"4242 (x) S 1 4242 4242 0 0 flags 0 0 0 0 0 0 0 0 0 0 0 0 5\n").is_none()
        );
    }

    #[test]
    fn kernel_threads_carry_the_flag() {
        let line = b"2 (kthreadd) S 0 0 0 0 -1 2129984 0 0 0 0 0 0 0 0 20 0 1 0 12 0 0 18446744073709551615 0 0 0 0 0 0 0 2147483647 0 0 0 0 17 0 0 0 0 0 0\n";
        let stat = parse_stat(line).unwrap();
        assert_ne!(stat.flags & PF_KTHREAD, 0);
        assert_eq!(stat.start_time, 12);
    }

    #[test]
    fn kensas_own_scope_is_found_by_its_name_only() {
        let own = b"0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-flatpak-io.github.the_beper.kensa-4242.scope\n";
        assert!(in_own_scope(own));
        assert!(in_own_scope(
            b"0::/app.slice/app-flatpak-io.github.the_beper.kensa-4242.scope/sub\n"
        ));
        assert!(in_own_scope(
            b"1:name=x:/a\n0::/app-flatpak-io.github.the_beper.kensa-1.scope\n"
        ));
        for other in [
            &b"0::/user.slice/session-2.scope\n"[..],
            b"0::/app-flatpak-io.github.the_beper.kensa-4242.service\n",
            b"0::/app-flatpak-io.github.other-1.scope\n",
            b"0::/x-app-flatpak-io.github.the_beper.kensa-4242.scope\n",
            b"",
        ] {
            assert!(!in_own_scope(other), "{other:?}");
        }
    }

    #[test]
    fn a_pidfd_names_its_process() {
        let me = std::process::id();
        let pidfd = sys::pidfd_open(me).unwrap();
        assert_eq!(pidfd_pid(&pidfd), Some(me));
    }

    #[test]
    fn the_actor_never_targets_itself_pid_1_or_pid_2() {
        for pid in [
            1,
            2,
            std::process::id(),
            std::os::unix::process::parent_id(),
        ] {
            let args = Args {
                verb: Verb::Term,
                pid,
                start_time: 0,
            };
            assert_eq!(act(&args), Err(Refusal::Protected), "{pid}");
        }
    }
}
