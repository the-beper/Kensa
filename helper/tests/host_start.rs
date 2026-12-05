// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! The helper as the session helper starts it (`serve` on descriptor 3 with its own file on descriptor 4, run through `/proc/self/fd/4`), and the `act` mode on child processes of the test
//!
//! The descriptors are set up by `sh`, so the test needs no `unsafe`.

// The helpers below are not `#[test]` functions, which is all that clippy.toml covers
#![allow(clippy::unwrap_used, clippy::indexing_slicing)]

use std::fs;
use std::io::{BufRead, BufReader, Write};
use std::os::unix::net::UnixStream;
use std::process::{Child, Command, Output, Stdio};
use std::time::{Duration, Instant};

const HELPER: &str = env!("CARGO_BIN_EXE_kensa-helper");

struct Serving {
    child: Child,
    reader: BufReader<UnixStream>,
    writer: UnixStream,
}

impl Serving {
    // The socket is the shell's stdin and becomes descriptor 3; descriptor 4 is the helper's file, and the helper is run through that link as the session helper does
    fn start(options: &[&str], through_fd: bool) -> Serving {
        let (mine, theirs) = UnixStream::pair().unwrap();
        let (program, script) = if through_fd {
            (
                "/proc/self/fd/4",
                "exec \"$0\" serve \"$@\" 3<&0 4<\"$HELPER\" 0</dev/null",
            )
        } else {
            (HELPER, "exec \"$0\" serve \"$@\" 3<&0 4<&- 0</dev/null")
        };
        let mut command = Command::new("sh");
        command
            .args(["-c", script])
            .arg(program)
            .args(options)
            .env("HELPER", HELPER)
            .stdin(Stdio::from(std::os::fd::OwnedFd::from(theirs)))
            .stdout(Stdio::null())
            .stderr(Stdio::inherit());
        let child = command.spawn().unwrap();
        let reader = BufReader::new(mine.try_clone().unwrap());
        Serving {
            child,
            reader,
            writer: mine,
        }
    }

    fn line(&mut self) -> String {
        self.reader
            .get_ref()
            .set_read_timeout(Some(Duration::from_secs(10)))
            .unwrap();
        let mut line = String::new();
        self.reader.read_line(&mut line).unwrap();
        line
    }

    fn send(&mut self, text: &str) {
        self.writer.write_all(text.as_bytes()).unwrap();
    }

    fn finish(mut self) -> std::process::ExitStatus {
        // The reader is a second descriptor of the same socket
        drop(self.writer);
        drop(self.reader);
        let started = Instant::now();
        loop {
            if let Some(status) = self.child.try_wait().unwrap() {
                return status;
            }
            assert!(
                started.elapsed() < Duration::from_secs(10),
                "the helper did not exit at the end of the socket"
            );
            std::thread::sleep(Duration::from_millis(10));
        }
    }
}

fn field<'a>(hello: &'a str, key: &str) -> &'a str {
    hello
        .trim_end()
        .split(' ')
        .find_map(|pair| pair.strip_prefix(key)?.strip_prefix('='))
        .unwrap_or_else(|| panic!("no {key} in {hello:?}"))
}

#[test]
fn the_fd_start_names_the_process_closes_its_file_and_checks_the_host_path() {
    let host_path = format!("--host-path={HELPER}");
    let mut helper = Serving::start(&["--build=test-build", &host_path], true);
    let hello = helper.line();
    assert!(hello.starts_with("hello "), "{hello:?}");
    assert_eq!(field(&hello, "version"), env!("CARGO_PKG_VERSION"));
    assert_eq!(field(&hello, "build"), "test-build");
    assert_eq!(field(&hello, "mode"), "host");
    // An exec through the link leaves the name 4; the helper sets its own
    assert_eq!(field(&hello, "comm"), "kensa-helper");
    assert_eq!(field(&hello, "fd4"), "closed");
    assert_eq!(field(&hello, "host_path"), "same");
    let pid = field(&hello, "pid");
    // No descriptor of the helper still leads to its own file
    let own_file = fs::canonicalize(HELPER).unwrap();
    for entry in fs::read_dir(format!("/proc/{pid}/fd")).unwrap() {
        let target = fs::read_link(entry.unwrap().path()).unwrap();
        assert_ne!(target, own_file);
    }
    assert!(helper.finish().success());
}

#[test]
fn the_app_path_start_has_no_descriptor_4_and_a_different_file_is_noticed() {
    let other = format!("--host-path={}", env!("CARGO_MANIFEST_PATH"));
    let mut helper = Serving::start(&[&other, "--sandboxed"], false);
    let hello = helper.line();
    assert_eq!(field(&hello, "mode"), "sandboxed");
    assert_eq!(field(&hello, "fd4"), "absent");
    assert_eq!(field(&hello, "host_path"), "different");
    assert_eq!(field(&hello, "comm"), "kensa-helper");
    assert!(helper.finish().success());

    let mut helper = Serving::start(&["--host-path=/nonexistent/kensa-helper"], false);
    assert_eq!(field(&helper.line(), "host_path"), "missing");
    assert!(helper.finish().success());

    let mut helper = Serving::start(&[], false);
    assert_eq!(field(&helper.line(), "host_path"), "unchecked");
    assert!(helper.finish().success());
}

#[test]
fn the_helper_samples_until_acknowledged_and_refuses_the_rest() {
    let mut helper = Serving::start(&[], true);
    assert!(helper.line().starts_with("hello "));
    // A request that runs something, and the echo of an earlier stand-in
    helper.send("exec sh\necho hi\n");
    assert_eq!(helper.line(), "error NotAllowed\n");
    assert_eq!(helper.line(), "error NotAllowed\n");
    helper.send("configure 20\n");
    assert_eq!(helper.line(), "sample 1\n");
    helper.send("ack 1\n");
    assert_eq!(helper.line(), "sample 2\n");
    assert!(helper.finish().success());
}

#[test]
fn a_line_over_the_cap_ends_the_helper() {
    let mut helper = Serving::start(&[], true);
    assert!(helper.line().starts_with("hello "));
    helper.send(&"x".repeat(10_000));
    let status = helper.child.wait().unwrap();
    assert!(status.success());
}

#[test]
fn serve_without_a_socket_fails_with_a_message() {
    let output = Command::new(HELPER)
        .args(["serve", "--fd=9"])
        .stdin(Stdio::null())
        .output()
        .unwrap();
    assert_eq!(output.status.code(), Some(1));
    assert!(
        String::from_utf8_lossy(&output.stderr).contains("cannot use descriptor 9"),
        "{:?}",
        output.stderr
    );
    // A regular file is not a socket either
    let status = Command::new("sh")
        .args(["-c", "exec \"$0\" serve --fd=3 3<\"$1\""])
        .arg(HELPER)
        .arg(env!("CARGO_MANIFEST_PATH"))
        .stdin(Stdio::null())
        .stderr(Stdio::null())
        .status()
        .unwrap();
    assert_eq!(status.code(), Some(1));
}

fn start_time(pid: u32) -> String {
    let stat = fs::read_to_string(format!("/proc/{pid}/stat")).unwrap();
    let after = stat.rsplit_once(") ").unwrap().1;
    after.split(' ').nth(19).unwrap().to_owned()
}

fn act(arguments: &[&str]) -> Output {
    Command::new(HELPER)
        .arg("act")
        .args(arguments)
        .env_clear()
        .output()
        .unwrap()
}

fn reply(output: &Output) -> String {
    String::from_utf8_lossy(&output.stdout)
        .trim_end()
        .to_owned()
}

fn sleeper() -> Child {
    Command::new("sleep").arg("600").spawn().unwrap()
}

#[test]
fn act_ends_the_process_it_names() {
    for (verb, signal) in [("term", 15), ("kill", 9)] {
        let mut target = sleeper();
        let output = act(&[verb, &target.id().to_string(), &start_time(target.id())]);
        assert_eq!(reply(&output), "ok", "{verb}");
        assert_eq!(output.status.code(), Some(0));
        let status = target.wait().unwrap();
        assert_eq!(
            std::os::unix::process::ExitStatusExt::signal(&status),
            Some(signal)
        );
    }
}

#[test]
fn act_refuses_a_start_time_that_is_not_the_process() {
    let mut target = sleeper();
    let pid = target.id().to_string();
    let wrong = (start_time(target.id()).parse::<u64>().unwrap() + 1).to_string();
    let output = act(&["term", &pid, &wrong]);
    assert_eq!(reply(&output), "error IdentityChanged");
    assert_eq!(output.status.code(), Some(11));
    // Still alive
    assert!(target.try_wait().unwrap().is_none());
    target.kill().unwrap();
    target.wait().unwrap();
}

#[test]
fn act_refuses_pid_1_pid_2_its_caller_and_a_process_that_is_gone() {
    for pid in ["1", "2", &std::process::id().to_string()] {
        let output = act(&["kill", pid, "0"]);
        assert_eq!(reply(&output), "error Protected", "{pid}");
        assert_eq!(output.status.code(), Some(12));
    }
    let mut target = sleeper();
    let (pid, start) = (target.id().to_string(), start_time(target.id()));
    target.kill().unwrap();
    target.wait().unwrap();
    let output = act(&["term", &pid, &start]);
    assert_eq!(reply(&output), "error NoSuchProcess");
    assert_eq!(output.status.code(), Some(10));
}

#[test]
fn act_with_a_bad_grammar_is_a_usage_error_with_no_reply() {
    for arguments in [
        &["term", "1x", "5"][..],
        &["term", "5"],
        &["stop", "5", "5"],
        &["term", "5", "5", "5"],
    ] {
        let output = act(arguments);
        assert_eq!(output.status.code(), Some(2), "{arguments:?}");
        assert!(output.stdout.is_empty());
    }
}
