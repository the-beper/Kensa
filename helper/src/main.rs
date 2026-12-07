// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#[cfg(feature = "spikes")]
mod bus;

mod act;
mod collect;
// Each crate root uses a part of the test noise
#[cfg(test)]
#[allow(dead_code)]
mod noise;
mod probe;
mod serve;
// The only module with unsafe code
#[allow(unsafe_code)]
mod sys;
mod timing;

use std::ffi::{OsStr, OsString};
use std::fs;
use std::io::{self, IsTerminal, Write};
use std::os::unix::ffi::OsStrExt;
use std::path::PathBuf;
use std::process::ExitCode;

use kensa_helper::capture::{self, Params, Stopped};

const EXIT_OK: u8 = 0;
const EXIT_FAILURE: u8 = 1;
const EXIT_USAGE: u8 = 2;

const SCAN_RUNS: usize = 20;

const VERSION: &str = concat!("kensa-helper ", env!("CARGO_PKG_VERSION"));

const USAGE: &str = "\
Usage: kensa-helper --version
       kensa-helper self-test
       kensa-helper serve [--fd=N] [--host-path=PATH] [--root=DIR] [--sandboxed]
       kensa-helper act term|kill PID START_TIME
       kensa-helper capture [--root=DIR]

Host helper of the Kensa task manager, started by the app.

  --version   print the version and exit
  self-test   print key=value lines about this system, with the time a scan of its processes takes; exit 1 if a probe failed
  serve       talk to the app on the socket inherited as descriptor N (3 by default);
              with --root, read /proc under DIR instead of /, for tests and recorded hosts
  act         send SIGTERM or SIGKILL to the process with this PID and start time (field 22
              of /proc/PID/stat); run by pkexec, it answers `ok` or `error <Name>` on stdout
  capture     write to stdout, which must not be a terminal, a redacted tar archive of /proc
              files (system counters and per-process data), for bug reports and test fixtures;
              with --root, read them under DIR instead of /
";

// Only a build with the `spikes` feature has these two
#[cfg(feature = "spikes")]
const SPIKE_USAGE: &str = "
Temporary checks of the systemd client, in this build only:
  spike-units           list the units of the system manager and count its unit changes for 5 s (read only)
  spike-transient-unit  start a harmless transient unit on the user manager (writes)
";

#[derive(Debug, PartialEq, Eq)]
enum Command {
    Version,
    SelfTest,
    #[cfg(feature = "spikes")]
    SpikeUnits,
    #[cfg(feature = "spikes")]
    SpikeTransientUnit,
    Serve(serve::Args),
    Act(act::Args),
    Capture(Option<PathBuf>),
    Usage,
}

fn main() -> ExitCode {
    let code = match parse_args(std::env::args_os().skip(1)) {
        Command::Version => version(),
        Command::SelfTest => self_test(),
        #[cfg(feature = "spikes")]
        Command::SpikeUnits => spike(bus::spike_units()),
        #[cfg(feature = "spikes")]
        Command::SpikeTransientUnit => spike(bus::spike_transient_unit()),
        Command::Serve(args) => serve::run(args),
        Command::Act(args) => act::run(args),
        Command::Capture(root) => capture_to_stdout(root),
        Command::Usage => usage(),
    };
    ExitCode::from(code)
}

fn parse_args<I>(args: I) -> Command
where
    I: IntoIterator,
    I::Item: AsRef<OsStr>,
{
    let args: Vec<OsString> = args
        .into_iter()
        .map(|arg| arg.as_ref().to_owned())
        .collect();
    let Some((first, rest)) = args.split_first() else {
        return Command::Usage;
    };
    match (first.to_str(), rest) {
        (Some("--version"), []) => Command::Version,
        (Some("self-test"), []) => Command::SelfTest,
        (Some("serve"), rest) => serve::parse(rest).map_or(Command::Usage, Command::Serve),
        (Some("act"), rest) => act::parse(rest).map_or(Command::Usage, Command::Act),
        (Some("capture"), rest) => parse_capture(rest).map_or(Command::Usage, Command::Capture),
        #[cfg(feature = "spikes")]
        (Some("spike-units"), []) => Command::SpikeUnits,
        #[cfg(feature = "spikes")]
        (Some("spike-transient-unit"), []) => Command::SpikeTransientUnit,
        _ => Command::Usage,
    }
}

/// Parses `capture [--root=ABSOLUTE PATH]`: the root, if given
fn parse_capture(args: &[OsString]) -> Option<Option<PathBuf>> {
    match args {
        [] => Some(None),
        [option] => {
            let path = option.as_bytes().strip_prefix(b"--root=")?;
            serve::parse_absolute_path(path).map(Some)
        }
        _ => None,
    }
}

fn fail(message: &str) -> u8 {
    let _ = writeln!(io::stderr(), "kensa-helper: {message}");
    EXIT_FAILURE
}

fn capture_to_stdout(root: Option<PathBuf>) -> u8 {
    let mut stdout = io::stdout().lock();
    if stdout.is_terminal() {
        let _ = writeln!(
            io::stderr(),
            "kensa-helper: capture writes an archive to stdout: redirect it to a file"
        );
        return EXIT_USAGE;
    }
    let root = root.unwrap_or_else(|| PathBuf::from("/"));
    let mut write_error = None;
    let result = capture::capture(&root, Params::new(sys::effective_uid()), |chunk| {
        stdout.write_all(chunk).map_err(|error| {
            write_error = Some(error);
            Stopped
        })
    });
    match (result, write_error) {
        (_, Some(error)) => fail(&format!("cannot write the archive: {error}")),
        (Err(error), None) => fail(&error.to_string()),
        (Ok(_), None) => match stdout.flush() {
            Ok(()) => EXIT_OK,
            Err(error) => fail(&format!("cannot write the archive: {error}")),
        },
    }
}

fn version() -> u8 {
    match writeln!(io::stdout(), "{VERSION}") {
        Ok(()) => EXIT_OK,
        Err(_) => EXIT_FAILURE,
    }
}

fn usage() -> u8 {
    let _ = io::stderr().write_all(USAGE.as_bytes());
    #[cfg(feature = "spikes")]
    let _ = io::stderr().write_all(SPIKE_USAGE.as_bytes());
    EXIT_USAGE
}

#[cfg(feature = "spikes")]
fn spike(result: io::Result<String>) -> u8 {
    match result.and_then(|text| bus::print(&text)) {
        Ok(()) => EXIT_OK,
        Err(error) => {
            let _ = writeln!(io::stderr(), "kensa-helper: {error}");
            EXIT_FAILURE
        }
    }
}

fn self_test() -> u8 {
    let probes = [
        ("arch", Ok(std::env::consts::ARCH.to_owned())),
        ("kernel_release", kernel_release()),
        ("flatpak_sandbox", flatpak_sandbox()),
        ("visible_pids", visible_pids()),
        ("cgroup_v2", cgroup_v2()),
    ];
    let probes = probes.into_iter().chain(timing::probes(SCAN_RUNS));
    match write_report(&mut io::stdout().lock(), probes) {
        Ok(true) => EXIT_OK,
        Ok(false) | Err(_) => EXIT_FAILURE,
    }
}

fn write_report(
    out: &mut impl Write,
    probes: impl IntoIterator<Item = (&'static str, io::Result<String>)>,
) -> io::Result<bool> {
    let mut all_answered = true;
    for (key, value) in probes {
        match value {
            Ok(value) => writeln!(out, "{key}={value}")?,
            Err(error) => {
                all_answered = false;
                writeln!(out, "{key}=error: {error}")?;
            }
        }
    }
    Ok(all_answered)
}

fn kernel_release() -> io::Result<String> {
    let text = fs::read_to_string("/proc/sys/kernel/osrelease")?;
    match parse_kernel_release(&text) {
        Some(release) => Ok(release.to_owned()),
        None => Err(io::Error::from(io::ErrorKind::InvalidData)),
    }
}

fn parse_kernel_release(text: &str) -> Option<&str> {
    let release = text.strip_suffix('\n').unwrap_or(text);
    let one_line = !release.is_empty() && !release.chars().any(char::is_control);
    one_line.then_some(release)
}

fn flatpak_sandbox() -> io::Result<String> {
    fs::exists("/.flatpak-info").map(yes_no)
}

fn visible_pids() -> io::Result<String> {
    let mut count = 0_usize;
    for entry in fs::read_dir("/proc")? {
        if collect::proc::pid_of(&entry?.file_name()).is_some() {
            count += 1;
        }
    }
    Ok(count.to_string())
}

// Only the root of a cgroup v2 hierarchy has cgroup.controllers: v1 and hybrid hosts say no
fn cgroup_v2() -> io::Result<String> {
    let unified = fs::exists("/sys/fs/cgroup/cgroup.controllers")?;
    Ok(yes_no(unified))
}

fn yes_no(value: bool) -> String {
    String::from(if value { "yes" } else { "no" })
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::ffi::OsStrExt;

    #[test]
    fn parses_the_two_commands() {
        assert_eq!(parse_args(["--version"]), Command::Version);
        assert_eq!(parse_args(["self-test"]), Command::SelfTest);
    }

    #[test]
    #[cfg(feature = "spikes")]
    fn parses_the_two_spikes() {
        assert_eq!(parse_args(["spike-units"]), Command::SpikeUnits);
        assert_eq!(
            parse_args(["spike-transient-unit"]),
            Command::SpikeTransientUnit
        );
    }

    #[test]
    fn serve_and_act_take_their_own_arguments() {
        assert!(matches!(parse_args(["serve"]), Command::Serve(_)));
        assert!(matches!(
            parse_args(["serve", "--fd=3", "--sandboxed"]),
            Command::Serve(_)
        ));
        assert!(matches!(
            parse_args(["serve", "--root=/tmp/host"]),
            Command::Serve(_)
        ));
        assert!(matches!(
            parse_args(["act", "term", "5", "6"]),
            Command::Act(_)
        ));
    }

    #[test]
    fn capture_takes_an_absolute_root_or_nothing() {
        assert_eq!(parse_args(["capture"]), Command::Capture(None));
        assert_eq!(
            parse_args(["capture", "--root=/tmp/host"]),
            Command::Capture(Some(PathBuf::from("/tmp/host")))
        );
        let cases: [&[&str]; 7] = [
            &["capture", "--root=relative"],
            &["capture", "--root="],
            &["capture", "/tmp/host"],
            &["capture", "--fd=3"],
            &["capture", "--root=/a", "--root=/b"],
            &["capture", "--root=/a", "--sandboxed"],
            &["capture", ""],
        ];
        for args in cases {
            assert_eq!(parse_args(args), Command::Usage, "{args:?}");
        }
    }

    #[test]
    fn anything_else_is_usage() {
        let cases: [&[&str]; 12] = [
            &[],
            &[""],
            &["--help"],
            &["--Version"],
            &["self-test "],
            &["--version", "self-test"],
            &["self-test", "--verbose"],
            &["serve", "--root=relative"],
            &["serve", "--build=abc123"],
            &["act", "--root=/"],
            &["act"],
            &["act", "term", "5"],
        ];
        for args in cases {
            assert_eq!(parse_args(args), Command::Usage, "{args:?}");
        }
        let non_utf8 = OsStr::from_bytes(b"self-test\xff");
        assert_eq!(parse_args([non_utf8]), Command::Usage);
    }

    #[test]
    fn kernel_release_is_one_line_without_control_characters() {
        let cases = [
            ("6.17.7-300.fc45.x86_64\n", Some("6.17.7-300.fc45.x86_64")),
            ("6.12.48+deb13-arm64\n", Some("6.12.48+deb13-arm64")),
            ("6.6.58-0-lts", Some("6.6.58-0-lts")),
            ("", None),
            ("\n", None),
            ("6.1\n6.2\n", None),
            ("6.1\t\n", None),
        ];
        for (text, release) in cases {
            assert_eq!(parse_kernel_release(text), release, "{text:?}");
        }
    }

    #[test]
    fn report_has_one_line_per_probe_and_fails_on_an_error() {
        let probes = [
            ("arch", Ok("x86_64".to_owned())),
            ("cgroup_v2", Err(io::Error::other("unreadable"))),
            ("visible_pids", Ok("3".to_owned())),
        ];
        let mut out = Vec::new();
        assert!(matches!(write_report(&mut out, probes), Ok(false)));
        assert_eq!(
            String::from_utf8_lossy(&out),
            "arch=x86_64\ncgroup_v2=error: unreadable\nvisible_pids=3\n"
        );
    }

    #[test]
    fn report_succeeds_when_every_probe_answers() {
        let probes = [("flatpak_sandbox", Ok(yes_no(false)))];
        let mut out = Vec::new();
        assert!(matches!(write_report(&mut out, probes), Ok(true)));
        assert_eq!(String::from_utf8_lossy(&out), "flatpak_sandbox=no\n");
    }
}
