// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! The helper as the session helper starts it (`serve` on descriptor 3 with its own file on descriptor 4, run through `/proc/self/fd/4`), and the `act` mode on child processes of the test
//!
//! The descriptors are set up by `sh`, so the test needs no `unsafe`.

// The helpers below are not `#[test]` functions, which is all that clippy.toml covers
#![allow(clippy::unwrap_used, clippy::indexing_slicing)]

use std::fs;
use std::io::Write;
use std::os::unix::net::UnixStream;
use std::os::unix::process::{CommandExt, ExitStatusExt};
use std::process::{Child, Command, ExitStatus, Output, Stdio};
use std::time::{Duration, Instant};

use kensa_helper::frame::{MAX_FRAME_FROM_HELPER, MAX_FRAME_TO_HELPER, read_frame, write_frame};
use kensa_helper::v1::{self, envelope::Body};
use kensa_helper::{SCHEMA_ID, fnv1a64, limits};
use prost::Message;

const HELPER: &str = env!("CARGO_BIN_EXE_kensa-helper");
const WAIT: Duration = Duration::from_secs(10);
const MAX_HELLO: usize = 16 * 1024;

struct Serving {
    child: Child,
    stream: UnixStream,
}

impl Serving {
    fn start(options: &[&str], through_fd: bool) -> Serving {
        Serving::spawn(options, through_fd, false)
    }

    // The socket is the shell's stdin and becomes descriptor 3; descriptor 4 is the helper's file, and the helper is run through that link as the session helper does; with `own_group` the helper leads a process group of its own, as the one the session helper signals
    fn spawn(options: &[&str], through_fd: bool, own_group: bool) -> Serving {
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
        if own_group {
            command.process_group(0);
        }
        let child = command.spawn().unwrap();
        mine.set_read_timeout(Some(WAIT)).unwrap();
        Serving {
            child,
            stream: mine,
        }
    }

    fn recv(&mut self) -> Body {
        let envelope = read_frame(&mut self.stream, MAX_FRAME_FROM_HELPER).unwrap();
        envelope.unwrap().body.unwrap()
    }

    fn hello(&mut self) -> v1::Hello {
        match self.recv() {
            Body::Hello(hello) => hello,
            other => panic!("the first frame is not a hello: {other:?}"),
        }
    }

    fn sample(&mut self) -> v1::Sample {
        match self.recv() {
            Body::Sample(sample) => sample,
            other => panic!("not a sample: {other:?}"),
        }
    }

    fn reply(&mut self) -> v1::Reply {
        match self.recv() {
            Body::Reply(reply) => reply,
            other => panic!("not a reply: {other:?}"),
        }
    }

    fn send(&mut self, body: Body) {
        let envelope = v1::Envelope { body: Some(body) };
        write_frame(&mut self.stream, &envelope, MAX_FRAME_TO_HELPER).unwrap();
    }

    fn wait(&mut self) -> ExitStatus {
        let started = Instant::now();
        loop {
            if let Some(status) = self.child.try_wait().unwrap() {
                return status;
            }
            assert!(started.elapsed() < WAIT, "the helper did not exit");
            std::thread::sleep(Duration::from_millis(10));
        }
    }

    fn finish(mut self) -> ExitStatus {
        self.stream.shutdown(std::net::Shutdown::Both).unwrap();
        self.wait()
    }
}

fn capabilities(hello: &v1::Hello) -> &v1::Capabilities {
    hello.capabilities.as_ref().unwrap()
}

#[test]
fn the_fd_start_names_the_process_closes_its_file_and_checks_the_host_path() {
    let host_path = format!("--host-path={HELPER}");
    let mut helper = Serving::start(&[&host_path], true);
    let hello = helper.hello();
    assert_eq!(hello.helper_version, env!("CARGO_PKG_VERSION"));
    assert!(!capabilities(&hello).sandboxed);
    // An exec through the link leaves the name 4; the helper sets its own
    assert_eq!(hello.process_name, b"kensa-helper");
    assert_eq!(hello.own_file, v1::OwnFile::Closed as i32);
    assert_eq!(hello.host_path_check, v1::HostPathCheck::Same as i32);
    assert_eq!(hello.pid, helper.child.id());
    // No descriptor of the helper still leads to its own file
    let own_file = fs::canonicalize(HELPER).unwrap();
    for entry in fs::read_dir(format!("/proc/{}/fd", hello.pid)).unwrap() {
        let target = fs::read_link(entry.unwrap().path()).unwrap();
        assert_ne!(target, own_file);
    }
    assert!(helper.finish().success());
}

#[test]
fn the_fd_start_says_hello_in_a_frame_with_the_schema_id() {
    let mut helper = Serving::start(&[], true);
    let envelope = read_frame(&mut helper.stream, MAX_HELLO as u32)
        .unwrap()
        .unwrap();
    assert!(envelope.encoded_len() <= MAX_HELLO);
    let Some(Body::Hello(hello)) = envelope.body else {
        panic!("the first frame is not a hello: {envelope:?}");
    };
    assert_eq!((hello.version_major, hello.version_minor), (1, 0));
    // The constant the helper was built with is the hash of the file in the repository
    let proto = fs::read(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/../protocol/kensa.proto"
    ))
    .unwrap();
    assert_eq!(hello.schema_id, fnv1a64(&proto));
    assert_eq!(hello.schema_id, SCHEMA_ID);
    assert_eq!(hello.limits, Some(limits::announced()));
    let caps = capabilities(&hello);
    assert!(caps.user_hz > 0);
    assert!(!caps.kernel_release.is_empty() && caps.kernel_release.len() <= 256);
    assert!(!caps.own_scope_known);
    assert!(helper.finish().success());
}

#[test]
fn the_app_path_start_has_no_descriptor_4_and_a_different_file_is_noticed() {
    let other = format!("--host-path={}", env!("CARGO_MANIFEST_PATH"));
    let mut helper = Serving::start(&[&other, "--sandboxed"], false);
    let hello = helper.hello();
    assert!(capabilities(&hello).sandboxed);
    assert_eq!(hello.own_file, v1::OwnFile::Absent as i32);
    assert_eq!(hello.host_path_check, v1::HostPathCheck::Different as i32);
    assert_eq!(hello.process_name, b"kensa-helper");
    assert!(helper.finish().success());

    let mut helper = Serving::start(&["--host-path=/nonexistent/kensa-helper"], false);
    let hello = helper.hello();
    assert_eq!(hello.host_path_check, v1::HostPathCheck::Missing as i32);
    assert!(!capabilities(&hello).sandboxed);
    assert!(helper.finish().success());

    let mut helper = Serving::start(&[], false);
    let hello = helper.hello();
    assert_eq!(hello.host_path_check, v1::HostPathCheck::Unchecked as i32);
    assert!(helper.finish().success());
}

#[test]
fn the_helper_samples_until_acknowledged_and_refuses_the_rest() {
    let mut helper = Serving::start(&[], true);
    helper.hello();
    // A request of a kind that runs something, and one with no body at all
    let signal = v1::request::Body::SignalProcesses(v1::SignalProcesses {
        targets: vec![v1::ProcessKey {
            pid: 1,
            start_time: 1,
        }],
        signal: v1::Signal::Kill.into(),
    });
    for (id, body) in [(1, Some(signal)), (2, None)] {
        helper.send(Body::Request(v1::Request { id, body }));
        let reply = helper.reply();
        assert_eq!(reply.id, id);
        assert_eq!(reply.error, v1::Error::Unsupported as i32);
    }
    helper.send(Body::Configure(v1::Configure {
        interval_ms: limits::MIN_INTERVAL_MS,
        ..v1::Configure::default()
    }));
    let first = helper.sample();
    assert_eq!((first.seq, first.skipped), (1, 0));
    assert!(first.monotonic_ns > 0);
    helper.send(Body::Ack(v1::Ack { seq: first.seq }));
    assert_eq!(helper.sample().seq, 2);
    assert!(helper.finish().success());
}

#[test]
fn the_first_sample_carries_the_system_read_under_root() {
    // The degraded mode keeps the system-wide counters
    for sandboxed in [false, true] {
        first_sample_under_root(sandboxed);
    }
}

fn first_sample_under_root(sandboxed: bool) {
    let root = format!(
        "--root={}/../tests/fixtures/hosts/minimal",
        env!("CARGO_MANIFEST_DIR")
    );
    let options: &[&str] = if sandboxed {
        &[&root, "--sandboxed"]
    } else {
        &[&root]
    };
    let mut helper = Serving::start(options, true);
    helper.hello();
    helper.send(Body::Configure(v1::Configure {
        interval_ms: limits::MIN_INTERVAL_MS,
        ..v1::Configure::default()
    }));
    let sample = helper.sample();
    // The counters do not move between the priming scan and the sample, so every rate is 0
    let expected = v1::System {
        memory: Some(v1::Memory {
            total_kib: 16_318_464,
            free_kib: 2_097_152,
            available_kib: 12_582_912,
            buffers_kib: 262_144,
            cached_kib: 8_388_608,
            shmem_kib: 524_288,
            swap_total_kib: 8_388_608,
            swap_free_kib: 8_126_464,
            dirty_kib: 1024,
            writeback_kib: 0,
            committed_kib: 9_437_184,
            commit_limit_kib: 16_547_840,
            zswap_kib: 2048,
            zswapped_kib: 8192,
            zram_original_kib: 0,
            zram_used_kib: 0,
        }),
        load1_centi: 52,
        load5_centi: 58,
        load15_centi: 107,
        threads_running: 3,
        threads_total: 1234,
        processes: 3,
        file_handles: 4096,
        uptime_ms: 12_345_670,
        ..v1::System::default()
    };
    assert_eq!(sample.system, Some(expected));
    assert!(helper.finish().success());
}

#[test]
fn the_recorded_desktop_samples_as_it_was_captured() {
    let root = format!(
        "--root={}/../tests/fixtures/hosts/desktop-x86_64",
        env!("CARGO_MANIFEST_DIR")
    );
    let mut helper = Serving::start(&[&root], true);
    helper.hello();
    helper.send(Body::Configure(v1::Configure {
        interval_ms: limits::MIN_INTERVAL_MS,
        ..v1::Configure::default()
    }));
    let system = helper.sample().system.unwrap();
    assert_eq!(system.memory.unwrap().total_kib, 32_778_816);
    assert_eq!(system.processes, 518);
    assert_eq!((system.threads_running, system.threads_total), (3, 2295));
    assert_eq!(system.file_handles, 20_104);
    assert_eq!(system.load1_centi, 48);
    assert!(helper.finish().success());
}

#[test]
fn an_interrupt_of_the_process_group_ends_the_helper() {
    let mut helper = Serving::spawn(&[], true, true);
    let hello = helper.hello();
    // A runner that ignores SIGINT passes that on to its children, and the test would fail for a reason that is not the helper's
    let status = fs::read_to_string(format!("/proc/{}/status", hello.pid)).unwrap();
    for field in ["SigIgn:", "SigCgt:"] {
        let mask = status
            .lines()
            .find_map(|line| line.strip_prefix(field))
            .unwrap();
        let mask = u64::from_str_radix(mask.trim(), 16).unwrap();
        assert_eq!(
            mask & 0x2,
            0,
            "the helper inherited an ignored SIGINT or installed a handler ({field} {mask:x})"
        );
    }
    helper.send(Body::Configure(v1::Configure {
        interval_ms: limits::MIN_INTERVAL_MS,
        ..v1::Configure::default()
    }));
    helper.sample();
    // The helper has no handler for SIGINT, so the default action ends it, as `WATCH_BUS` of the session helper does; the shell's `kill` stands in for `libc::kill`, which only `sys` may use
    let signalled = Command::new("sh")
        .args(["-c", "kill -s INT -- \"-$0\""])
        .arg(helper.child.id().to_string())
        .status()
        .unwrap();
    assert!(signalled.success());
    assert_eq!(helper.wait().signal(), Some(2));
}

#[test]
fn a_frame_over_the_cap_ends_the_helper() {
    let mut helper = Serving::start(&[], true);
    helper.hello();
    helper
        .stream
        .write_all(&(MAX_FRAME_TO_HELPER + 1).to_le_bytes())
        .unwrap();
    assert_eq!(helper.wait().code(), Some(1));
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
        assert_eq!(status.signal(), Some(signal));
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

const MINIMAL_HOST: &str = concat!(
    env!("CARGO_MANIFEST_DIR"),
    "/../tests/fixtures/hosts/minimal"
);

// The files of the capture list that the minimal host has: the comm files of its processes are not on the list
const MINIMAL_MEMBERS: [&str; 5] = [
    "proc/stat",
    "proc/meminfo",
    "proc/loadavg",
    "proc/uptime",
    "proc/sys/fs/file-nr",
];

/// The members of a ustar archive as name and content, after checking that it ends with its two zero blocks
fn archive_members(archive: &[u8]) -> Vec<(String, Vec<u8>)> {
    assert_eq!(archive.len() % 512, 0);
    let mut members = Vec::new();
    let mut at = 0;
    loop {
        let header = &archive[at..at + 512];
        at += 512;
        if header.iter().all(|&b| b == 0) {
            let rest = &archive[at..];
            assert!(rest.len() == 512 && rest.iter().all(|&b| b == 0));
            return members;
        }
        assert_eq!(&header[257..263], b"ustar\0");
        let field = |from: usize, to: usize| {
            let bytes = header[from..to].split(|&b| b == 0).next().unwrap();
            String::from_utf8(bytes.to_vec()).unwrap()
        };
        let size = usize::from_str_radix(field(124, 135).trim(), 8).unwrap();
        members.push((field(0, 100), archive[at..at + size].to_vec()));
        at += size.div_ceil(512) * 512;
    }
}

fn capture_of_minimal_host() -> Output {
    Command::new(HELPER)
        .arg("capture")
        .arg(format!("--root={MINIMAL_HOST}"))
        .stdin(Stdio::null())
        .output()
        .unwrap()
}

#[test]
fn capture_writes_the_files_of_the_list_that_the_root_has() {
    let output = capture_of_minimal_host();
    assert_eq!(output.status.code(), Some(0));
    assert!(output.stderr.is_empty(), "{:?}", output.stderr);
    let members = archive_members(&output.stdout);
    let names: Vec<&str> = members.iter().map(|(name, _)| name.as_str()).collect();
    assert_eq!(names, MINIMAL_MEMBERS);
    // Nothing on the list is redacted in these files
    for (name, data) in &members {
        let original = fs::read(format!("{MINIMAL_HOST}/{name}")).unwrap();
        assert_eq!(data, &original, "{name}");
    }

    // A tar that is installed reads the archive too
    let Ok(mut tar) = Command::new("tar")
        .args(["-tf", "-"])
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
    else {
        return;
    };
    let mut input = tar.stdin.take().unwrap();
    let archive = output.stdout.clone();
    let feeder = std::thread::spawn(move || input.write_all(&archive));
    let listing = tar.wait_with_output().unwrap();
    let _ = feeder.join().unwrap();
    assert!(listing.status.success(), "{:?}", listing.stderr);
    let listed = String::from_utf8(listing.stdout).unwrap();
    assert_eq!(listed.lines().collect::<Vec<_>>(), MINIMAL_MEMBERS);
}

#[test]
fn capture_fails_with_one_line_and_refuses_a_bad_grammar() {
    let output = Command::new(HELPER)
        .args(["capture", "--root=/nonexistent/host"])
        .stdin(Stdio::null())
        .output()
        .unwrap();
    assert_eq!(output.status.code(), Some(1));
    assert!(output.stdout.is_empty());
    let message = String::from_utf8(output.stderr).unwrap();
    assert!(
        message.starts_with("kensa-helper: cannot resolve "),
        "{message}"
    );
    assert_eq!(message.lines().count(), 1);

    for arguments in [
        &["capture", "--root=relative"][..],
        &["capture", "--root="],
        &["capture", "/tmp"],
        &["capture", "--root=/tmp", "--root=/tmp"],
    ] {
        let output = Command::new(HELPER)
            .args(arguments)
            .stdin(Stdio::null())
            .output()
            .unwrap();
        assert_eq!(output.status.code(), Some(2), "{arguments:?}");
        assert!(output.stdout.is_empty());
    }
}

#[test]
fn a_capture_request_over_the_real_binary_sends_the_same_archive() {
    let cli = capture_of_minimal_host();
    assert_eq!(cli.status.code(), Some(0));

    let root = format!("--root={MINIMAL_HOST}");
    let mut helper = Serving::start(&[&root], true);
    helper.hello();
    helper.send(Body::Request(v1::Request {
        id: 1,
        body: Some(v1::request::Body::Capture(v1::Capture::default())),
    }));
    let mut data = Vec::new();
    let reply = loop {
        match helper.recv() {
            Body::Event(v1::Event {
                body: Some(v1::event::Body::CaptureChunk(chunk)),
            }) => {
                assert_eq!(chunk.request_id, 1);
                assert!(chunk.data.len() <= 1024 * 1024);
                data.extend_from_slice(&chunk.data);
            }
            Body::Reply(reply) => break reply,
            other => panic!("unexpected frame: {other:?}"),
        }
    };
    assert_eq!((reply.id, reply.error), (1, v1::Error::None as i32));
    let Some(v1::reply::Body::Capture(done)) = reply.body else {
        panic!("not a capture reply: {reply:?}");
    };
    assert_eq!(done.total_bytes, data.len() as u64);
    assert_eq!(data, cli.stdout);
    assert!(helper.finish().success());
}
