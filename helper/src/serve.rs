// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! `serve`: how the helper starts on the host or in the sandbox, and the line protocol it speaks until the protobuf frames replace it
//!
//! The helper speaks first with one `hello` line of `key=value` pairs. The interface then configures a sample interval, and the helper sends `sample <n>` lines on its own timer, skipping a tick while the previous one is unacknowledged. Any other request is refused with `error NotAllowed`.

use std::ffi::{CStr, OsStr};
use std::fs;
use std::io::{self, BufRead, BufReader, Read, Write};
use std::ops::RangeInclusive;
use std::os::fd::RawFd;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::MetadataExt;
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::sync::mpsc;
use std::thread;
use std::time::{Duration, Instant};

use crate::sys;

const DEFAULT_FD: RawFd = 3;
// The helper's own file, which the fd start leaves open
const OWN_FILE_FD: RawFd = 4;
const PROCESS_NAME: &CStr = c"kensa-helper";
const MAX_LINE: usize = 4096;
const MAX_PATH: usize = 4096;
const MAX_BUILD: usize = 64;
const QUEUE: usize = 8;
const INTERVAL_MS: RangeInclusive<u64> = 10..=60_000;

#[derive(Debug, PartialEq, Eq)]
pub struct Args {
    fd: RawFd,
    build: String,
    host_path: Option<PathBuf>,
    sandboxed: bool,
}

/// Parses `serve [--fd=N] [--build=TEXT] [--host-path=ABSOLUTE PATH] [--sandboxed]`, each option at most once
pub fn parse<S: AsRef<OsStr>>(args: &[S]) -> Option<Args> {
    let mut fd = None;
    let mut build = None;
    let mut host_path = None;
    let mut sandboxed = false;
    for arg in args {
        let arg = arg.as_ref().as_bytes();
        if arg == b"--sandboxed" {
            if std::mem::replace(&mut sandboxed, true) {
                return None;
            }
        } else if let Some(value) = arg.strip_prefix(b"--fd=") {
            set_once(&mut fd, parse_fd(value)?)?;
        } else if let Some(value) = arg.strip_prefix(b"--build=") {
            set_once(&mut build, parse_build(value)?)?;
        } else {
            let value = arg.strip_prefix(b"--host-path=")?;
            set_once(&mut host_path, parse_host_path(value)?)?;
        }
    }
    Some(Args {
        fd: fd.unwrap_or(DEFAULT_FD),
        build: build.unwrap_or_else(|| String::from("unknown")),
        host_path,
        sandboxed,
    })
}

fn set_once<T>(slot: &mut Option<T>, value: T) -> Option<()> {
    match slot {
        Some(_) => None,
        None => {
            *slot = Some(value);
            Some(())
        }
    }
}

fn number(text: &[u8]) -> Option<u64> {
    // u64::from_str alone would also accept a leading +
    if text.is_empty() || !text.iter().all(u8::is_ascii_digit) {
        return None;
    }
    std::str::from_utf8(text).ok()?.parse().ok()
}

// The helper's own file is closed first, so it can never be the socket
fn parse_fd(text: &[u8]) -> Option<RawFd> {
    let fd = RawFd::try_from(number(text)?).ok()?;
    (fd >= DEFAULT_FD && fd != OWN_FILE_FD).then_some(fd)
}

fn parse_build(text: &[u8]) -> Option<String> {
    let valid = !text.is_empty()
        && text.len() <= MAX_BUILD
        && text
            .iter()
            .all(|&b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b'+' | b'-'));
    if valid {
        String::from_utf8(text.to_vec()).ok()
    } else {
        None
    }
}

fn parse_host_path(text: &[u8]) -> Option<PathBuf> {
    let valid = text.first() == Some(&b'/') && text.len() <= MAX_PATH;
    valid.then(|| PathBuf::from(OsStr::from_bytes(text)))
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum OwnFile {
    Closed,
    Absent,
    Failed,
}

impl OwnFile {
    fn name(self) -> &'static str {
        match self {
            Self::Closed => "closed",
            Self::Absent => "absent",
            Self::Failed => "failed",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum HostPath {
    Unchecked,
    Same,
    Different,
    Missing,
}

impl HostPath {
    fn name(self) -> &'static str {
        match self {
            Self::Unchecked => "unchecked",
            Self::Same => "same",
            Self::Different => "different",
            Self::Missing => "missing",
        }
    }
}

/// Whether the file at `path`, which the interface read from `/.flatpak-info`, is the very file this process runs from: the same device and inode, so that a path left behind by an update is never trusted
fn host_path_status(path: Option<&Path>, exe: &Path) -> HostPath {
    let Some(path) = path else {
        return HostPath::Unchecked;
    };
    let Ok(wanted) = fs::metadata(path) else {
        return HostPath::Missing;
    };
    match fs::metadata(exe) {
        Ok(running) if (running.dev(), running.ino()) == (wanted.dev(), wanted.ino()) => {
            HostPath::Same
        }
        _ => HostPath::Different,
    }
}

struct Hello<'a> {
    version: &'a str,
    build: &'a str,
    sandboxed: bool,
    pid: u32,
    comm: String,
    own_file: OwnFile,
    host_path: HostPath,
}

// The name comes back from the kernel, so a failed rename shows as it is; anything that would split the line becomes a question mark
fn token(text: &str) -> String {
    text.chars()
        .map(|c| {
            if c.is_ascii_alphanumeric() || matches!(c, '.' | '_' | '+' | '-') {
                c
            } else {
                '?'
            }
        })
        .collect()
}

fn format_hello(hello: &Hello) -> String {
    format!(
        "hello version={} build={} mode={} pid={} comm={} fd4={} host_path={}\n",
        token(hello.version),
        token(hello.build),
        if hello.sandboxed { "sandboxed" } else { "host" },
        hello.pid,
        token(&hello.comm),
        hello.own_file.name(),
        hello.host_path.name(),
    )
}

#[derive(Debug, PartialEq, Eq)]
enum Request {
    Configure(Duration),
    Ack(u64),
    NotAllowed,
}

fn parse_request(line: &[u8]) -> Request {
    let line = line.strip_suffix(b"\n").unwrap_or(line);
    let (verb, rest) = line.split_at(line.iter().position(|&b| b == b' ').unwrap_or(line.len()));
    let rest = rest.strip_prefix(b" ").unwrap_or(rest);
    match verb {
        b"configure" => match number(rest) {
            Some(ms) if INTERVAL_MS.contains(&ms) => Request::Configure(Duration::from_millis(ms)),
            _ => Request::NotAllowed,
        },
        b"ack" => number(rest).map_or(Request::NotAllowed, Request::Ack),
        _ => Request::NotAllowed,
    }
}

enum Event {
    Line(Vec<u8>),
    Closed,
}

enum Line {
    Complete,
    Eof,
    TooLong,
}

// Reads one line of at most MAX_LINE bytes, so that a peer cannot make the helper allocate without bound
fn read_line(reader: &mut impl BufRead, line: &mut Vec<u8>) -> io::Result<Line> {
    line.clear();
    let read = reader
        .by_ref()
        .take(MAX_LINE as u64 + 1)
        .read_until(b'\n', line)?;
    Ok(if read == 0 {
        Line::Eof
    } else if line.ends_with(b"\n") {
        Line::Complete
    } else if line.len() > MAX_LINE {
        Line::TooLong
    } else {
        Line::Eof
    })
}

fn read_requests(stream: UnixStream, events: mpsc::SyncSender<Event>) {
    let mut reader = BufReader::new(stream);
    let mut line = Vec::new();
    loop {
        let event = match read_line(&mut reader, &mut line) {
            Ok(Line::Complete) => Event::Line(std::mem::take(&mut line)),
            Ok(Line::TooLong) => {
                complain("a request line is over the cap");
                Event::Closed
            }
            Ok(Line::Eof) | Err(_) => Event::Closed,
        };
        let closed = matches!(event, Event::Closed);
        if events.send(event).is_err() || closed {
            return;
        }
    }
}

// A peer that has gone is the end of the run, not an error
fn gone(error: &io::Error) -> bool {
    matches!(
        error.kind(),
        io::ErrorKind::BrokenPipe | io::ErrorKind::ConnectionReset
    )
}

/// Says hello, then answers requests and sends samples until the peer closes the socket
fn session(stream: UnixStream, hello: &str) -> io::Result<()> {
    let mut out = stream.try_clone()?;
    // A full queue stops the reader, so a peer that floods requests while the helper is blocked on a write fills its own socket buffer and nothing grows here
    let (events, requests) = mpsc::sync_channel(QUEUE);
    thread::Builder::new()
        .name(String::from("reader"))
        .spawn(move || read_requests(stream, events))?;
    out.write_all(hello.as_bytes())?;
    let mut interval = None;
    let mut next_sample = None;
    let mut sequence = 0_u64;
    let mut unacked = None;
    loop {
        let wait = next_sample.map_or(Duration::from_secs(3600), |at: Instant| {
            at.saturating_duration_since(Instant::now())
        });
        match requests.recv_timeout(wait) {
            Ok(Event::Line(line)) => match parse_request(&line) {
                Request::Configure(every) => {
                    interval = Some(every);
                    next_sample = Some(Instant::now() + every);
                }
                Request::Ack(number) => {
                    if unacked == Some(number) {
                        unacked = None;
                    }
                }
                Request::NotAllowed => out.write_all(b"error NotAllowed\n")?,
            },
            Ok(Event::Closed) | Err(mpsc::RecvTimeoutError::Disconnected) => return Ok(()),
            Err(mpsc::RecvTimeoutError::Timeout) => {
                if let Some(every) = interval {
                    if unacked.is_none() {
                        sequence += 1;
                        writeln!(out, "sample {sequence}")?;
                        unacked = Some(sequence);
                    }
                    next_sample = Some(Instant::now() + every);
                }
            }
        }
    }
}

fn complain(message: &str) {
    let _ = writeln!(io::stderr(), "kensa-helper: {message}");
}

pub fn run(args: Args) -> u8 {
    let own_file = match sys::close_inherited(OWN_FILE_FD) {
        Ok(()) => OwnFile::Closed,
        Err(error) if error.raw_os_error() == Some(sys::EBADF) => OwnFile::Absent,
        Err(_) => OwnFile::Failed,
    };
    // The name is checked through the hello, which reads it back
    let _ = sys::set_process_name(PROCESS_NAME);
    let stream = match sys::take_socket(args.fd) {
        Ok(stream) => stream,
        Err(error) => {
            complain(&format!("cannot use descriptor {}: {error}", args.fd));
            return crate::EXIT_FAILURE;
        }
    };
    let hello = format_hello(&Hello {
        version: env!("CARGO_PKG_VERSION"),
        build: &args.build,
        sandboxed: args.sandboxed,
        pid: std::process::id(),
        comm: fs::read_to_string("/proc/self/comm")
            .map(|name| name.trim_end().to_owned())
            .unwrap_or_else(|_| String::from("unknown")),
        own_file,
        host_path: host_path_status(args.host_path.as_deref(), Path::new("/proc/self/exe")),
    });
    match session(stream, &hello) {
        Ok(()) => crate::EXIT_OK,
        Err(error) if gone(&error) => crate::EXIT_OK,
        Err(error) => {
            complain(&format!("socket error: {error}"));
            crate::EXIT_FAILURE
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    // The same line is in tests/test_host_launcher.cpp: the two sides of the contract parse and print this one text
    const GOLDEN_HELLO: &str = "hello version=0.0.1 build=abc123 mode=host pid=4242 comm=kensa-helper fd4=closed host_path=same\n";

    #[test]
    fn the_hello_line_is_the_golden_one() {
        let hello = Hello {
            version: "0.0.1",
            build: "abc123",
            sandboxed: false,
            pid: 4242,
            comm: String::from("kensa-helper"),
            own_file: OwnFile::Closed,
            host_path: HostPath::Same,
        };
        assert_eq!(format_hello(&hello), GOLDEN_HELLO);
    }

    #[test]
    fn a_name_cannot_split_the_hello_line() {
        let hello = Hello {
            version: "0.0.1",
            build: "a b",
            sandboxed: true,
            pid: 1,
            comm: String::from("x\ny=z"),
            own_file: OwnFile::Absent,
            host_path: HostPath::Missing,
        };
        assert_eq!(
            format_hello(&hello),
            "hello version=0.0.1 build=a?b mode=sandboxed pid=1 comm=x?y?z fd4=absent host_path=missing\n"
        );
    }

    #[test]
    fn serve_options_parse_once_each() {
        let parsed = parse(&[
            "--fd=7",
            "--build=1a2b-3c",
            "--host-path=/home/u/helper",
            "--sandboxed",
        ]);
        assert_eq!(
            parsed,
            Some(Args {
                fd: 7,
                build: String::from("1a2b-3c"),
                host_path: Some(PathBuf::from("/home/u/helper")),
                sandboxed: true,
            })
        );
        let defaults = parse::<&str>(&[]);
        assert_eq!(
            defaults,
            Some(Args {
                fd: 3,
                build: String::from("unknown"),
                host_path: None,
                sandboxed: false,
            })
        );
    }

    #[test]
    fn serve_refuses_what_is_not_in_its_grammar() {
        let cases: [&[&str]; 18] = [
            &["--fd"],
            &["--fd="],
            &["--fd=2"],
            &["--fd=4"],
            &["--fd=+5"],
            &["--fd=5x"],
            &["--fd=99999999999"],
            &["--fd=5", "--fd=6"],
            &["--build="],
            &["--build=a b"],
            &["--build=a/b"],
            &["--host-path=relative/helper"],
            &["--host-path="],
            &["--sandboxed", "--sandboxed"],
            &["--sandboxed=1"],
            &["serve"],
            &["--root=/"],
            &["-fd=3"],
        ];
        for args in cases {
            assert_eq!(parse(args), None, "{args:?}");
        }
        let long_build = format!("--build={}", "a".repeat(MAX_BUILD + 1));
        assert_eq!(parse(&[long_build]), None);
        let non_utf8 = OsStr::from_bytes(b"--host-path=/a\xff");
        assert!(parse(&[non_utf8]).is_some());
    }

    #[test]
    fn requests_are_a_closed_set() {
        assert_eq!(
            parse_request(b"configure 250\n"),
            Request::Configure(Duration::from_millis(250))
        );
        assert_eq!(parse_request(b"ack 7\n"), Request::Ack(7));
        let refused: [&[u8]; 11] = [
            b"",
            b"\n",
            b"configure\n",
            b"configure 9\n",
            b"configure 60001\n",
            b"configure +100\n",
            b"configure 100 200\n",
            b"ack x\n",
            b"exec sh\n",
            b"echo a\n",
            b" ack 1\n",
        ];
        for line in refused {
            assert_eq!(parse_request(line), Request::NotAllowed, "{line:?}");
        }
    }

    #[test]
    fn a_line_is_read_within_its_cap() {
        let mut line = Vec::new();
        let mut reader = io::Cursor::new(b"one\ntwo".to_vec());
        assert!(matches!(
            read_line(&mut reader, &mut line),
            Ok(Line::Complete)
        ));
        assert_eq!(line, b"one\n");
        // A last line without its newline is the end of the stream
        assert!(matches!(read_line(&mut reader, &mut line), Ok(Line::Eof)));

        let mut longest = vec![b'a'; MAX_LINE];
        longest.push(b'\n');
        let mut reader = io::Cursor::new(longest);
        assert!(matches!(
            read_line(&mut reader, &mut line),
            Ok(Line::Complete)
        ));
        let mut reader = io::Cursor::new(vec![b'a'; MAX_LINE * 3]);
        assert!(matches!(
            read_line(&mut reader, &mut line),
            Ok(Line::TooLong)
        ));
        assert!(line.len() <= MAX_LINE + 1);
    }

    #[test]
    fn the_host_path_must_be_the_running_file() {
        let dir = std::env::temp_dir().join(format!("kensa-hostpath-{}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        let (one, two, link) = (dir.join("one"), dir.join("two"), dir.join("link"));
        fs::write(&one, b"x").unwrap();
        fs::write(&two, b"x").unwrap();
        let _ = fs::remove_file(&link);
        fs::hard_link(&one, &link).unwrap();
        assert_eq!(host_path_status(None, &one), HostPath::Unchecked);
        assert_eq!(host_path_status(Some(&one), &one), HostPath::Same);
        assert_eq!(host_path_status(Some(&link), &one), HostPath::Same);
        assert_eq!(host_path_status(Some(&two), &one), HostPath::Different);
        assert_eq!(
            host_path_status(Some(&dir.join("gone")), &one),
            HostPath::Missing
        );
        assert_eq!(
            host_path_status(Some(&one), &dir.join("gone")),
            HostPath::Different
        );
        fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn a_session_samples_until_acknowledged_and_ends_with_the_socket() {
        let (mine, theirs) = UnixStream::pair().unwrap();
        let worker = thread::spawn(move || session(theirs, "hello test\n"));
        let mut reader = BufReader::new(mine.try_clone().unwrap());
        let mut writer = mine;
        let next = |reader: &mut BufReader<UnixStream>| {
            let mut line = String::new();
            reader.read_line(&mut line).unwrap();
            line
        };
        assert_eq!(next(&mut reader), "hello test\n");
        writer.write_all(b"configure 20\nbogus\n").unwrap();
        assert_eq!(next(&mut reader), "error NotAllowed\n");
        assert_eq!(next(&mut reader), "sample 1\n");
        // No acknowledgement: the helper skips its ticks and sends nothing more
        reader
            .get_ref()
            .set_read_timeout(Some(Duration::from_millis(200)))
            .unwrap();
        let mut silent = String::new();
        assert!(reader.read_line(&mut silent).is_err(), "{silent:?}");
        reader.get_ref().set_read_timeout(None).unwrap();
        writer.write_all(b"ack 1\n").unwrap();
        assert_eq!(next(&mut reader), "sample 2\n");
        drop(writer);
        drop(reader);
        assert!(worker.join().unwrap().is_ok());
    }
}
