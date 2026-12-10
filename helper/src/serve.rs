// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! `serve`: how the helper starts on the host or in the sandbox, and the frames it speaks on the socket
//!
//! Every frame is a 4-byte little-endian length and one `Envelope` (`kensa_helper::frame`). The helper writes `Hello` first, at once. The app then sends `Configure`, and the helper sends a `Sample` on its own timer one interval later and every interval after that, with one sample outstanding at a time: a tick that finds the previous sample unacknowledged sends nothing and counts in `skipped`. A sample carries the header and, unless paused, the `system` part read from `/proc` (under `--root` when given). The first `Configure` that is not paused makes one scan whose result is dropped, so that the counters that rates are taken from exist when the first sample is built; a pause does not prime again, and the first sample after it carries rates over the pause. Every request gets one `Reply`: a request of a kind that is not served yet is answered with `ERROR_UNSUPPORTED`, and one more request of a class than the class allows in flight (`max_actions_in_flight` actions, `max_reads_in_flight` reads, one `Capture`) with `ERROR_BUSY`, both at once. A violation (a frame over its cap, a body that does not decode, a `Configure` out of bounds, a request id that does not increase) ends the run with one line on stderr and exit code 1; the end of the stream between two frames ends it with 0
//!
//! Three kinds of thread keep the helper from blocking on its peer. The reader decodes frames, checks them, hands requests to the dispatcher and `Configure` and `Ack` to the sampler; it blocks when the queue of the writer is full, which is the backpressure on a peer that floods requests. The sampler (the calling thread) owns the timer, the credit and the sample builder. The writer is the only code that writes the socket and drains a queue of 8 frames plus one slot for the sample, so frames never interleave and a slow peer never stops the timer
//!
//! A `Capture` adds a worker and a deadline thread. The worker walks the files of `kensa_helper::capture` over the same root as the system part of the samples (also in the sandboxed mode, where that is the view of the sandbox) and queues each chunk of the archive as an event, then one reply with the total, or `ERROR_TOO_LARGE` past 64 MiB. The deadline thread queues `ERROR_TIMEOUT` after 60 s. The two share one lock per request: the worker holds it while it queues a chunk, and whichever of the two answers first holds it while it queues the reply and marks the request answered, so every event of a request precedes its reply and nothing of that id follows it. A chunk waits for room in the queue with the lock held, which is fine because the writer keeps draining it; a peer that stops reading stops the capture and its deadline reply with it. The slot of the class is given back before the reply is queued, so a request sent on that reply is never busy, except after a `TIMEOUT`: a worker that never returns keeps its slot, and later captures are `BUSY`, which is the design, since a stuck read is a bug to find and not to hide

use std::collections::VecDeque;
use std::ffi::{CStr, OsStr};
use std::fs;
use std::io::{self, Write};
use std::net::Shutdown;
use std::os::fd::RawFd;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::MetadataExt;
use std::os::unix::net::UnixStream;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::mpsc::{self, Receiver, RecvTimeoutError, SyncSender};
use std::sync::{Arc, Condvar, Mutex, MutexGuard, PoisonError};
use std::thread;
use std::time::{Duration, Instant};

use kensa_helper::SCHEMA_ID;
use kensa_helper::capture::{self, CaptureError, Params, Stopped};
use kensa_helper::frame::{
    FrameError, MAX_FRAME_FROM_HELPER, MAX_FRAME_TO_HELPER, encode_frame, read_frame,
};
use kensa_helper::limits::{self, MAX_INTERVAL_MS, MIN_INTERVAL_MS};
use kensa_helper::sample::{ColumnSet, Config, Header, Mode, SampleBuilder, Table};
use kensa_helper::v1::{self, envelope::Body};

use crate::collect::system::SystemSampler;
use crate::{probe, sys};

const DEFAULT_FD: RawFd = 3;
// The helper's own file, which the fd start leaves open
const OWN_FILE_FD: RawFd = 4;
const PROCESS_NAME: &CStr = c"kensa-helper";
const MAX_PATH: usize = 4096;
const VERSION_MAJOR: u32 = 1;
const VERSION_MINOR: u32 = 0;
/// The app reads the first frame before it knows any limit, under this one
const MAX_HELLO: u32 = 16 * 1024;
// The app refuses a Hello whose helper_version is longer
const _: () = assert!(env!("CARGO_PKG_VERSION").len() <= 32);
/// Frames the writer holds besides the sample
const QUEUE: usize = 8;
const MAX_COLUMNS: usize = 32;
const MAX_LOCALE: usize = 64;
const IDLE: Duration = Duration::from_secs(3600);
const CAPTURE_DEADLINE: Duration = Duration::from_secs(60);

#[derive(Debug, PartialEq, Eq)]
pub struct Args {
    fd: RawFd,
    host_path: Option<PathBuf>,
    root: Option<PathBuf>,
    sandboxed: bool,
}

/// Parses `serve [--fd=N] [--host-path=ABSOLUTE PATH] [--root=ABSOLUTE PATH] [--sandboxed]`, each option at most once
pub fn parse<S: AsRef<OsStr>>(args: &[S]) -> Option<Args> {
    let mut fd = None;
    let mut host_path = None;
    let mut root = None;
    let mut sandboxed = false;
    for arg in args {
        let arg = arg.as_ref().as_bytes();
        if arg == b"--sandboxed" {
            if std::mem::replace(&mut sandboxed, true) {
                return None;
            }
        } else if let Some(value) = arg.strip_prefix(b"--fd=") {
            set_once(&mut fd, parse_fd(value)?)?;
        } else if let Some(value) = arg.strip_prefix(b"--root=") {
            set_once(&mut root, parse_absolute_path(value)?)?;
        } else {
            let value = arg.strip_prefix(b"--host-path=")?;
            set_once(&mut host_path, parse_absolute_path(value)?)?;
        }
    }
    Some(Args {
        fd: fd.unwrap_or(DEFAULT_FD),
        host_path,
        root,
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

pub(crate) fn parse_absolute_path(text: &[u8]) -> Option<PathBuf> {
    let valid = text.first() == Some(&b'/') && text.len() <= MAX_PATH;
    valid.then(|| PathBuf::from(OsStr::from_bytes(text)))
}

/// Whether the file at `path`, which the interface read from `/.flatpak-info`, is the very file this process runs from: the same device and inode, so that a path left behind by an update is never trusted
fn host_path_status(path: Option<&Path>, exe: &Path) -> v1::HostPathCheck {
    let Some(path) = path else {
        return v1::HostPathCheck::Unchecked;
    };
    let Ok(wanted) = fs::metadata(path) else {
        return v1::HostPathCheck::Missing;
    };
    match fs::metadata(exe) {
        Ok(running) if (running.dev(), running.ino()) == (wanted.dev(), wanted.ino()) => {
            v1::HostPathCheck::Same
        }
        _ => v1::HostPathCheck::Different,
    }
}

/// The mode of a scan under these settings
fn mode_of(settings: &Settings, sandboxed: bool) -> Mode {
    if settings.paused {
        Mode::Paused
    } else if sandboxed || settings.hidden {
        Mode::Hidden
    } else {
        Mode::Foreground
    }
}

/// What a `Configure` that passed the checks asks for
struct Settings {
    interval: Duration,
    hidden: bool,
    paused: bool,
    columns: ColumnSet,
}

// The locale and the order of the columns have no consumer yet; they are checked all the same, since the bounds are part of the contract
fn check_configure(configure: &v1::Configure) -> Result<Settings, String> {
    if !(MIN_INTERVAL_MS..=MAX_INTERVAL_MS).contains(&configure.interval_ms) {
        return Err(format!(
            "configure: interval of {} ms is outside {MIN_INTERVAL_MS}..={MAX_INTERVAL_MS}",
            configure.interval_ms
        ));
    }
    let profile = v1::Profile::try_from(configure.profile)
        .map_err(|_| format!("configure: unknown profile {}", configure.profile))?;
    if configure.process_columns.len() > MAX_COLUMNS {
        return Err(format!(
            "configure: {} columns, at most {MAX_COLUMNS}",
            configure.process_columns.len()
        ));
    }
    let locale_ok = configure.locale.len() <= MAX_LOCALE
        && configure
            .locale
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'_' | b'.' | b'@' | b'-'));
    if !locale_ok {
        return Err(String::from(
            "configure: the locale is not a POSIX locale name",
        ));
    }
    Ok(Settings {
        interval: Duration::from_millis(u64::from(configure.interval_ms)),
        hidden: profile == v1::Profile::Hidden,
        paused: configure.paused,
        columns: ColumnSet::from_configure(&configure.process_columns),
    })
}

/// What the reader and the writer tell the sampler
enum Input {
    Configure(Settings),
    Ack(u64),
    /// The run is over: the peer closed the socket (`Ok`) or the reason it must end
    Ended(Result<(), String>),
}

#[derive(Default)]
struct Waiting {
    replies: VecDeque<Vec<u8>>,
    sample: Option<Vec<u8>>,
    closed: bool,
}

/// The frames that wait for the writer: up to `QUEUE` of them besides one slot for the sample, which the sampler fills without ever waiting
#[derive(Default)]
struct Outbox {
    waiting: Mutex<Waiting>,
    to_writer: Condvar,
    to_pushers: Condvar,
}

impl Outbox {
    // A poisoned lock cannot happen with panic = "abort"; the data is fine either way
    fn lock(&self) -> MutexGuard<'_, Waiting> {
        self.waiting.lock().unwrap_or_else(PoisonError::into_inner)
    }

    /// Queues a frame, waiting while `QUEUE` frames are queued; false once the outbox is closed
    fn push(&self, frame: Vec<u8>) -> bool {
        let mut waiting = self
            .to_pushers
            .wait_while(self.lock(), |w| w.replies.len() >= QUEUE && !w.closed)
            .unwrap_or_else(PoisonError::into_inner);
        if waiting.closed {
            return false;
        }
        waiting.replies.push_back(frame);
        self.to_writer.notify_one();
        true
    }

    /// Puts the sample in its slot, which the credit keeps free; false once the outbox is closed
    fn put_sample(&self, frame: Vec<u8>) -> bool {
        let mut waiting = self.lock();
        if waiting.closed {
            return false;
        }
        waiting.sample = Some(frame);
        self.to_writer.notify_one();
        true
    }

    /// The next frame for the writer, the sample first; `None` once the outbox is closed
    fn next(&self) -> Option<Vec<u8>> {
        let mut waiting = self.lock();
        loop {
            if waiting.closed {
                return None;
            }
            if let Some(frame) = waiting.sample.take() {
                return Some(frame);
            }
            if let Some(frame) = waiting.replies.pop_front() {
                self.to_pushers.notify_one();
                return Some(frame);
            }
            waiting = self
                .to_writer
                .wait(waiting)
                .unwrap_or_else(PoisonError::into_inner);
        }
    }

    fn close(&self) {
        self.lock().closed = true;
        self.to_writer.notify_all();
        self.to_pushers.notify_all();
    }
}

// A peer that has gone is the end of the run, not an error
fn gone(error: &io::Error) -> bool {
    matches!(
        error.kind(),
        io::ErrorKind::BrokenPipe | io::ErrorKind::ConnectionReset
    )
}

fn frame_of(body: Body) -> Result<Vec<u8>, String> {
    encode_frame(&v1::Envelope { body: Some(body) }, MAX_FRAME_FROM_HELPER)
        .map_err(|error| format!("cannot encode a frame: {error}"))
}

fn error_reply(id: u32, error: v1::Error) -> v1::Reply {
    v1::Reply {
        id,
        error: error.into(),
        ..v1::Reply::default()
    }
}

/// How many requests of one class are in flight
struct Slots {
    limit: u32,
    taken: Arc<AtomicU32>,
}

impl Slots {
    fn new(limit: u32) -> Self {
        Self {
            limit,
            taken: Arc::new(AtomicU32::new(0)),
        }
    }

    /// A slot of the class, or `None` when it is full
    fn enter(&self) -> Option<Slot> {
        self.taken
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |taken| {
                (taken < self.limit).then_some(taken + 1)
            })
            .ok()
            .map(|_| Slot(Arc::clone(&self.taken)))
    }
}

/// A place of a class, given back when dropped
struct Slot(Arc<AtomicU32>);

impl Drop for Slot {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::AcqRel);
    }
}

/// What a `Capture` runs on; the tests inject small bounds and a short deadline
struct Capturing {
    root: PathBuf,
    deadline: Duration,
    params: Params,
    /// Slows the worker by this much before each chunk, so that a test has a capture in flight
    #[cfg(test)]
    pause: Duration,
}

impl Capturing {
    fn new(root: PathBuf) -> Self {
        Self {
            root,
            deadline: CAPTURE_DEADLINE,
            // The helper's own UID comes with the hello, once the session knows it
            params: Params::new(0),
            #[cfg(test)]
            pause: Duration::ZERO,
        }
    }
}

/// What the dispatcher and the worker of one request share: whether its reply is on the queue; its lock orders every event of the request before the reply
#[derive(Default)]
struct Pending {
    answered: Mutex<bool>,
    changed: Condvar,
}

impl Pending {
    fn lock(&self) -> MutexGuard<'_, bool> {
        self.answered.lock().unwrap_or_else(PoisonError::into_inner)
    }

    /// Queues the reply unless the request is answered already; the slot, if any, is given back first, so that the app can send a request of the class as soon as it reads the reply; the queue may make this wait for room with the lock held, which the writer ends by draining it
    fn answer(&self, outbox: &Outbox, reply: v1::Reply, slot: Option<Slot>) {
        let mut answered = self.lock();
        if *answered {
            return;
        }
        *answered = true;
        drop(slot);
        match frame_of(Body::Reply(reply)) {
            Ok(frame) => {
                // A closed outbox means the run is over
                let _ = outbox.push(frame);
            }
            Err(reason) => complain(&reason),
        }
        self.changed.notify_all();
    }

    /// Waits for the answer up to `deadline`, then answers `ERROR_TIMEOUT` if there is none; the request keeps its slot, since its worker may still run
    fn watch(&self, outbox: &Outbox, id: u32, deadline: Duration) {
        let (answered, _) = self
            .changed
            .wait_timeout_while(self.lock(), deadline, |answered| !*answered)
            .unwrap_or_else(PoisonError::into_inner);
        let late = !*answered;
        drop(answered);
        if late {
            self.answer(outbox, error_reply(id, v1::Error::Timeout), None);
        }
    }
}

/// Counts the requests in flight per class and starts those that are served
struct Dispatcher {
    outbox: Arc<Outbox>,
    capturing: Arc<Capturing>,
    actions: Slots,
    reads: Slots,
    captures: Slots,
}

impl Dispatcher {
    fn new(outbox: Arc<Outbox>, capturing: Capturing) -> Self {
        Self {
            outbox,
            capturing: Arc::new(capturing),
            actions: Slots::new(limits::MAX_ACTIONS_IN_FLIGHT),
            reads: Slots::new(limits::MAX_READS_IN_FLIGHT),
            captures: Slots::new(1),
        }
    }

    /// Queues an error reply to the request; false once the outbox is closed
    fn refuse(&self, id: u32, error: v1::Error) -> Result<bool, String> {
        let frame = frame_of(Body::Reply(error_reply(id, error)))?;
        Ok(self.outbox.push(frame))
    }

    /// Takes a request: a refusal is queued from here and a served kind runs on a thread of its own; false once the outbox is closed
    fn dispatch(&self, request: v1::Request) -> Result<bool, String> {
        use v1::request::Body as Kind;
        let id = request.id;
        let class = match &request.body {
            Some(Kind::SignalProcesses(_) | Kind::UnitAction(_)) => &self.actions,
            Some(Kind::ListMounts(_) | Kind::LookupUser(_) | Kind::GetIcon(_)) => &self.reads,
            Some(Kind::Capture(_)) => &self.captures,
            // A watch is one per bus rather than one of a class, and is not served yet
            Some(Kind::WatchUnits(_)) | None => {
                return self.refuse(id, v1::Error::Unsupported);
            }
        };
        let Some(slot) = class.enter() else {
            return self.refuse(id, v1::Error::Busy);
        };
        match request.body {
            Some(Kind::Capture(_)) => self.start_capture(id, slot),
            // A served kind keeps its slot until its reply is queued; the kinds that are not built yet give it back at once
            _ => {
                drop(slot);
                self.refuse(id, v1::Error::Unsupported)
            }
        }
    }

    fn start_capture(&self, id: u32, slot: Slot) -> Result<bool, String> {
        let pending = Arc::new(Pending::default());
        let deadline = thread::Builder::new()
            .name(String::from("deadline"))
            .spawn({
                let (pending, outbox) = (Arc::clone(&pending), Arc::clone(&self.outbox));
                let limit = self.capturing.deadline;
                move || pending.watch(&outbox, id, limit)
            });
        if let Err(error) = deadline {
            complain(&thread_error(error));
            drop(slot);
            return self.refuse(id, v1::Error::Failed);
        }
        let worker = thread::Builder::new().name(String::from("capture")).spawn({
            let (pending, outbox) = (Arc::clone(&pending), Arc::clone(&self.outbox));
            let capturing = Arc::clone(&self.capturing);
            move || run_capture(id, slot, &capturing, &pending, &outbox)
        });
        if let Err(error) = worker {
            complain(&thread_error(error));
            // The slot went with the closure of the failed spawn
            pending.answer(&self.outbox, error_reply(id, v1::Error::Failed), None);
        }
        Ok(true)
    }
}

/// The capture worker: queues each chunk under the lock of the request unless the request is answered, then answers
fn run_capture(id: u32, slot: Slot, capturing: &Capturing, pending: &Pending, outbox: &Outbox) {
    let sink = |chunk: &[u8]| {
        #[cfg(test)]
        thread::sleep(capturing.pause);
        let answered = pending.lock();
        if *answered {
            return Err(Stopped);
        }
        let event = v1::Event {
            body: Some(v1::event::Body::CaptureChunk(v1::CaptureChunk {
                request_id: id,
                data: chunk.to_vec(),
            })),
        };
        let frame = frame_of(Body::Event(event)).map_err(|reason| {
            complain(&reason);
            Stopped
        })?;
        // The lock stays held while the frame waits for room in the queue, which is acceptable because the writer keeps draining it; the deadline's reply waits for the lock and so follows the chunk
        if outbox.push(frame) {
            Ok(())
        } else {
            Err(Stopped)
        }
    };
    let reply = match capture::capture(&capturing.root, capturing.params, sink) {
        Ok(total_bytes) => v1::Reply {
            id,
            body: Some(v1::reply::Body::Capture(v1::CaptureDone { total_bytes })),
            ..v1::Reply::default()
        },
        Err(CaptureError::TooLarge) => error_reply(id, v1::Error::TooLarge),
        // The request is answered already, or the outbox is closed and the reply goes nowhere
        Err(CaptureError::Stopped) => error_reply(id, v1::Error::Failed),
        Err(CaptureError::Io(reason)) => {
            complain(&format!("capture: {reason}"));
            error_reply(id, v1::Error::Failed)
        }
    };
    pending.answer(outbox, reply, Some(slot));
}

fn read_frames(
    mut stream: UnixStream,
    dispatcher: &Dispatcher,
    input: &SyncSender<Input>,
) -> Result<(), String> {
    let mut last_id = 0_u32;
    loop {
        let envelope = match read_frame(&mut stream, MAX_FRAME_TO_HELPER) {
            Ok(Some(envelope)) => envelope,
            Ok(None) => return Ok(()),
            Err(FrameError::Io(error)) if gone(&error) => return Ok(()),
            Err(FrameError::Io(error)) => return Err(format!("socket error: {error}")),
            Err(error) => return Err(error.to_string()),
        };
        match envelope.body {
            Some(Body::Configure(configure)) => {
                let settings = check_configure(&configure)?;
                if input.send(Input::Configure(settings)).is_err() {
                    return Ok(());
                }
            }
            Some(Body::Ack(ack)) => {
                if input.send(Input::Ack(ack.seq)).is_err() {
                    return Ok(());
                }
            }
            Some(Body::Request(request)) => {
                if request.id <= last_id {
                    return Err(format!(
                        "request id {} does not increase past {last_id}",
                        request.id
                    ));
                }
                last_id = request.id;
                if !dispatcher.dispatch(request)? {
                    return Ok(());
                }
            }
            // An envelope without a body, or with one that only the helper sends
            Some(Body::Hello(_) | Body::Sample(_) | Body::Reply(_) | Body::Event(_)) | None => {}
        }
    }
}

fn write_frames(mut stream: UnixStream, outbox: &Outbox, input: &SyncSender<Input>) {
    while let Some(frame) = outbox.next() {
        if let Err(error) = stream.write_all(&frame) {
            let end = if gone(&error) {
                Ok(())
            } else {
                Err(format!("socket error: {error}"))
            };
            // Told before the close, so that the reader that notices the close cannot report first
            let _ = input.send(Input::Ended(end));
            outbox.close();
            return;
        }
    }
}

fn thread_error(error: io::Error) -> String {
    format!("cannot start a thread: {error}")
}

/// Says hello, then answers requests and sends samples until the peer closes the socket or breaks the protocol; `scan` reads the host for a sample of the given mode and is not called while paused
fn session(
    stream: UnixStream,
    hello: v1::Hello,
    scan: impl FnMut(Mode) -> Table,
    mut capturing: Capturing,
) -> Result<(), String> {
    let (sandboxed, own_uid) = hello
        .capabilities
        .as_ref()
        .map_or((false, 0), |caps| (caps.sandboxed, caps.euid));
    capturing.params.own_uid = own_uid;
    let first = encode_frame(
        &v1::Envelope {
            body: Some(Body::Hello(hello)),
        },
        MAX_HELLO,
    )
    .map_err(|error| format!("cannot encode hello: {error}"))?;
    let clone = |stream: &UnixStream| {
        stream
            .try_clone()
            .map_err(|error| format!("cannot use the socket: {error}"))
    };
    let (for_writer, control) = (clone(&stream)?, clone(&stream)?);
    let outbox = Arc::new(Outbox::default());
    outbox.push(first);
    let (input, events) = mpsc::sync_channel(QUEUE);
    thread::Builder::new()
        .name(String::from("writer"))
        .spawn({
            let (outbox, input) = (Arc::clone(&outbox), input.clone());
            move || write_frames(for_writer, &outbox, &input)
        })
        .map_err(thread_error)?;
    thread::Builder::new()
        .name(String::from("reader"))
        .spawn({
            let dispatcher = Dispatcher::new(Arc::clone(&outbox), capturing);
            move || {
                let end = read_frames(stream, &dispatcher, &input);
                let _ = input.send(Input::Ended(end));
            }
        })
        .map_err(thread_error)?;
    let end = sample_loop(&events, &outbox, sandboxed, own_uid, scan);
    outbox.close();
    // Wakes the reader and the writer if they wait on the socket
    let _ = control.shutdown(Shutdown::Both);
    end
}

fn sample_loop(
    events: &Receiver<Input>,
    outbox: &Outbox,
    sandboxed: bool,
    own_uid: u32,
    mut scan: impl FnMut(Mode) -> Table,
) -> Result<(), String> {
    let mut builder = SampleBuilder::default();
    let mut settings: Option<Settings> = None;
    let mut next_tick: Option<Instant> = None;
    let mut seq = 0_u64;
    let mut unacked: Option<u64> = None;
    let mut skipped = 0_u32;
    let mut primed = false;
    loop {
        let wait = next_tick.map_or(IDLE, |at| at.saturating_duration_since(Instant::now()));
        match events.recv_timeout(wait) {
            Ok(Input::Configure(new)) => {
                // The scan only sets the counters that the first sample's rates are taken from, so the timer starts again after it
                let primes = !new.paused && !primed;
                if primes {
                    primed = true;
                    scan(mode_of(&new, sandboxed));
                }
                if primes || settings.as_ref().map(|old| old.interval) != Some(new.interval) {
                    next_tick = Some(Instant::now() + new.interval);
                }
                settings = Some(new);
            }
            Ok(Input::Ack(acked)) => {
                if unacked == Some(acked) {
                    unacked = None;
                }
            }
            Ok(Input::Ended(end)) => return end,
            Err(RecvTimeoutError::Disconnected) => return Ok(()),
            Err(RecvTimeoutError::Timeout) => {
                let Some(current) = &settings else {
                    continue;
                };
                let started = Instant::now();
                next_tick = Some(started + current.interval);
                if unacked.is_some() {
                    skipped = skipped.saturating_add(1);
                    continue;
                }
                let mode = mode_of(current, sandboxed);
                let monotonic_ns = sys::monotonic_ns()
                    .map_err(|error| format!("cannot read the clock: {error}"))?;
                let table = if mode == Mode::Paused {
                    Table::default()
                } else {
                    scan(mode)
                };
                seq += 1;
                let config = Config {
                    mode,
                    columns: current.columns,
                    own_uid,
                };
                let header = Header {
                    seq,
                    monotonic_ns,
                    skipped,
                };
                let built = builder.build(header, &table, &config);
                let frame = builder.finish(built, MAX_FRAME_FROM_HELPER);
                // A closed outbox means the writer has failed, which the next event reports
                if outbox.put_sample(frame) {
                    unacked = Some(seq);
                    skipped = 0;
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
        Ok(()) => v1::OwnFile::Closed,
        Err(error) if error.raw_os_error() == Some(sys::EBADF) => v1::OwnFile::Absent,
        Err(_) => v1::OwnFile::Failed,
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
    let hello = v1::Hello {
        version_major: VERSION_MAJOR,
        version_minor: VERSION_MINOR,
        helper_version: env!("CARGO_PKG_VERSION").to_owned(),
        schema_id: SCHEMA_ID,
        limits: Some(limits::announced()),
        // The probes describe where the helper itself runs, so they read the real /proc and /sys whatever `--root` says
        capabilities: Some(probe::capabilities(args.sandboxed)),
        pid: std::process::id(),
        process_name: probe::process_name(),
        own_file: own_file.into(),
        host_path_check: host_path_status(args.host_path.as_deref(), Path::new("/proc/self/exe"))
            .into(),
    };
    let root = args.root.unwrap_or_else(|| PathBuf::from("/"));
    let mut system = SystemSampler::new(root.clone());
    let scan = move |_: Mode| Table {
        system: Some(system.sample()),
        ..Table::default()
    };
    match session(stream, hello, scan, Capturing::new(root)) {
        Ok(()) => crate::EXIT_OK,
        Err(reason) => {
            complain(&reason);
            crate::EXIT_FAILURE
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::noise::{Noise, fuzz_rounds};
    use kensa_helper::frame::write_frame;
    use kensa_helper::sample::Process;
    use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};

    const WAIT: Duration = Duration::from_secs(10);
    const FAST: u32 = MIN_INTERVAL_MS;

    #[test]
    fn serve_options_parse_once_each() {
        let parsed = parse(&[
            "--fd=7",
            "--host-path=/home/u/helper",
            "--root=/tmp/host",
            "--sandboxed",
        ]);
        assert_eq!(
            parsed,
            Some(Args {
                fd: 7,
                host_path: Some(PathBuf::from("/home/u/helper")),
                root: Some(PathBuf::from("/tmp/host")),
                sandboxed: true,
            })
        );
        let defaults = parse::<&str>(&[]);
        assert_eq!(
            defaults,
            Some(Args {
                fd: 3,
                host_path: None,
                root: None,
                sandboxed: false,
            })
        );
    }

    #[test]
    fn serve_refuses_what_is_not_in_its_grammar() {
        let cases: [&[&str]; 20] = [
            &["--fd"],
            &["--fd="],
            &["--fd=2"],
            &["--fd=4"],
            &["--fd=+5"],
            &["--fd=5x"],
            &["--fd=99999999999"],
            &["--fd=5", "--fd=6"],
            &["--build"],
            &["--build=abc123"],
            &["--host-path=relative/helper"],
            &["--host-path="],
            &["--sandboxed", "--sandboxed"],
            &["--sandboxed=1"],
            &["serve"],
            &["--root=relative/host"],
            &["--root="],
            &["--root=/a", "--root=/b"],
            &["--root"],
            &["-fd=3"],
        ];
        for args in cases {
            assert_eq!(parse(args), None, "{args:?}");
        }
        let non_utf8 = OsStr::from_bytes(b"--host-path=/a\xff");
        assert!(parse(&[non_utf8]).is_some());
        // Both paths are bounded in length
        let longest = format!("--root=/{}", "a".repeat(MAX_PATH - 1));
        assert!(parse(&[longest.as_str()]).is_some());
        assert_eq!(parse(&[format!("{longest}a")]), None);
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
        assert_eq!(host_path_status(None, &one), v1::HostPathCheck::Unchecked);
        assert_eq!(host_path_status(Some(&one), &one), v1::HostPathCheck::Same);
        assert_eq!(host_path_status(Some(&link), &one), v1::HostPathCheck::Same);
        assert_eq!(
            host_path_status(Some(&two), &one),
            v1::HostPathCheck::Different
        );
        assert_eq!(
            host_path_status(Some(&dir.join("gone")), &one),
            v1::HostPathCheck::Missing
        );
        assert_eq!(
            host_path_status(Some(&one), &dir.join("gone")),
            v1::HostPathCheck::Different
        );
        fs::remove_dir_all(&dir).unwrap();
    }

    fn test_hello(sandboxed: bool) -> v1::Hello {
        v1::Hello {
            version_major: VERSION_MAJOR,
            version_minor: VERSION_MINOR,
            helper_version: String::from("0.0.1"),
            schema_id: SCHEMA_ID,
            limits: Some(limits::announced()),
            capabilities: Some(v1::Capabilities {
                sandboxed,
                euid: 1000,
                ..v1::Capabilities::default()
            }),
            pid: 4242,
            process_name: b"kensa-helper".to_vec(),
            own_file: v1::OwnFile::Closed.into(),
            host_path_check: v1::HostPathCheck::Unchecked.into(),
        }
    }

    fn configure(interval_ms: u32) -> v1::Configure {
        v1::Configure {
            interval_ms,
            ..v1::Configure::default()
        }
    }

    fn no_scan(_: Mode) -> Table {
        Table::default()
    }

    /// The app's end of a session over a socket pair
    struct Peer {
        stream: UnixStream,
    }

    impl Peer {
        fn send(&mut self, body: Body) {
            let envelope = v1::Envelope { body: Some(body) };
            write_frame(&mut self.stream, &envelope, MAX_FRAME_TO_HELPER).unwrap();
        }

        fn recv(&mut self) -> Body {
            let envelope = read_frame(&mut self.stream, MAX_FRAME_FROM_HELPER).unwrap();
            envelope.unwrap().body.unwrap()
        }

        fn reply(&mut self) -> v1::Reply {
            match self.recv() {
                Body::Reply(reply) => reply,
                other => panic!("not a reply: {other:?}"),
            }
        }

        fn sample(&mut self) -> v1::Sample {
            match self.recv() {
                Body::Sample(sample) => sample,
                other => panic!("not a sample: {other:?}"),
            }
        }

        /// The next frame of a session that has no `Configure`: a chunk of a capture or a reply
        fn seen(&mut self) -> Seen {
            match self.recv() {
                Body::Event(v1::Event {
                    body: Some(v1::event::Body::CaptureChunk(chunk)),
                }) => Seen::Chunk(chunk),
                Body::Reply(reply) => Seen::Reply(reply),
                other => panic!("neither a chunk nor a reply: {other:?}"),
            }
        }

        fn ack(&mut self, seq: u64) {
            self.send(Body::Ack(v1::Ack { seq }));
        }

        /// Whether nothing arrives within `wait`
        fn silent_for(&mut self, wait: Duration) -> bool {
            self.stream.set_read_timeout(Some(wait)).unwrap();
            let outcome = read_frame(&mut self.stream, MAX_FRAME_FROM_HELPER);
            self.stream.set_read_timeout(Some(WAIT)).unwrap();
            matches!(
                outcome,
                Err(FrameError::Io(ref error))
                    if matches!(error.kind(), io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut)
            )
        }
    }

    enum Seen {
        Chunk(v1::CaptureChunk),
        Reply(v1::Reply),
    }

    type Worker = thread::JoinHandle<Result<(), String>>;

    fn start(hello: v1::Hello, scan: impl FnMut(Mode) -> Table + Send + 'static) -> (Peer, Worker) {
        start_with(hello, scan, Capturing::new(PathBuf::from("/nonexistent")))
    }

    fn start_with(
        hello: v1::Hello,
        scan: impl FnMut(Mode) -> Table + Send + 'static,
        capturing: Capturing,
    ) -> (Peer, Worker) {
        let (mine, theirs) = UnixStream::pair().unwrap();
        mine.set_read_timeout(Some(WAIT)).unwrap();
        let worker = thread::spawn(move || session(theirs, hello, scan, capturing));
        (Peer { stream: mine }, worker)
    }

    /// Starts a session and reads its `Hello`
    fn start_ready(
        sandboxed: bool,
        scan: impl FnMut(Mode) -> Table + Send + 'static,
    ) -> (Peer, Worker) {
        let (mut peer, worker) = start(test_hello(sandboxed), scan);
        assert!(matches!(peer.recv(), Body::Hello(_)));
        (peer, worker)
    }

    fn start_capturing(sandboxed: bool, capturing: Capturing) -> (Peer, Worker) {
        let (mut peer, worker) = start_with(test_hello(sandboxed), no_scan, capturing);
        assert!(matches!(peer.recv(), Body::Hello(_)));
        (peer, worker)
    }

    fn end_clean(peer: Peer, worker: Worker) {
        drop(peer);
        assert_eq!(worker.join().unwrap(), Ok(()));
    }

    #[test]
    fn hello_is_first_and_under_its_bound() {
        let mut hello = test_hello(false);
        hello.helper_version = "v".repeat(32);
        hello.process_name = vec![b'n'; 16];
        if let Some(caps) = hello.capabilities.as_mut() {
            caps.kernel_release = vec![b'k'; 256];
        }
        let (mut peer, worker) = start(hello.clone(), no_scan);
        // Read under the bound the app applies to its first frame
        let first = read_frame(&mut peer.stream, MAX_HELLO).unwrap().unwrap();
        assert_eq!(first.body, Some(Body::Hello(hello)));
        assert!(peer.silent_for(Duration::from_millis(200)));
        end_clean(peer, worker);

        let mut too_big = test_hello(false);
        if let Some(caps) = too_big.capabilities.as_mut() {
            caps.kernel_release = vec![b'k'; MAX_HELLO as usize];
        }
        let (_peer, worker) = start(too_big, no_scan);
        assert!(worker.join().unwrap().is_err());
    }

    #[test]
    fn configure_out_of_bounds_ends_the_run() {
        let bad = [
            configure(FAST - 1),
            configure(MAX_INTERVAL_MS + 1),
            configure(0),
            v1::Configure {
                profile: 7,
                ..configure(1000)
            },
            v1::Configure {
                process_columns: vec![1; MAX_COLUMNS + 1],
                ..configure(1000)
            },
            v1::Configure {
                locale: "a".repeat(MAX_LOCALE + 1),
                ..configure(1000)
            },
            v1::Configure {
                locale: String::from("it IT"),
                ..configure(1000)
            },
            v1::Configure {
                locale: String::from("it_IT\n"),
                ..configure(1000)
            },
        ];
        for case in bad {
            let (mut peer, worker) = start_ready(false, no_scan);
            peer.send(Body::Configure(case.clone()));
            let reason = worker.join().unwrap().unwrap_err();
            assert!(reason.starts_with("configure: "), "{case:?}: {reason}");
        }
        // The edges of every bound are fine
        let (mut peer, worker) = start_ready(false, no_scan);
        peer.send(Body::Configure(v1::Configure {
            process_columns: vec![99; MAX_COLUMNS],
            locale: "it_IT.UTF-8@euro-".repeat(4)[..MAX_LOCALE].to_owned(),
            ..configure(MAX_INTERVAL_MS)
        }));
        peer.send(Body::Configure(configure(FAST)));
        assert_eq!(peer.sample().seq, 1);
        end_clean(peer, worker);
    }

    #[test]
    fn request_ids_must_increase() {
        let request = |id| Body::Request(v1::Request { id, body: None });
        let (mut peer, worker) = start_ready(false, no_scan);
        // Gaps are allowed
        for id in [1, 2, 7] {
            peer.send(request(id));
            assert_eq!(peer.reply().id, id);
        }
        peer.send(request(7));
        let reason = worker.join().unwrap().unwrap_err();
        assert!(reason.starts_with("request id 7 "), "{reason}");

        let (mut peer, worker) = start_ready(false, no_scan);
        peer.send(request(0));
        assert!(worker.join().unwrap().is_err());

        let (mut peer, worker) = start_ready(false, no_scan);
        peer.send(request(5));
        assert_eq!(peer.reply().id, 5);
        peer.send(request(4));
        assert!(worker.join().unwrap().is_err());
    }

    /// The kinds that are not served yet
    fn every_request() -> Vec<v1::request::Body> {
        use v1::request::Body as R;
        vec![
            R::SignalProcesses(v1::SignalProcesses::default()),
            R::WatchUnits(v1::WatchUnits::default()),
            R::UnitAction(v1::UnitAction::default()),
            R::ListMounts(v1::ListMounts::default()),
            R::LookupUser(v1::LookupUser { uid: 1000 }),
            R::GetIcon(v1::GetIcon { app_slot: 1 }),
        ]
    }

    /// Sends every kind of request that is not served, one without a body and some envelopes that the helper ignores, and checks that each request is answered with `UNSUPPORTED` and nothing else
    fn assert_requests_are_unsupported(peer: &mut Peer) {
        let mut id = 0;
        let bodies = every_request()
            .into_iter()
            .map(Some)
            .chain(std::iter::once(None));
        for body in bodies {
            id += 1;
            peer.send(Body::Request(v1::Request { id, body }));
            let reply = peer.reply();
            assert_eq!((reply.id, reply.error), (id, v1::Error::Unsupported as i32));
            assert_eq!(reply.body, None);
        }
        // The app never sends these, and an envelope without a body is nothing
        peer.send(Body::Hello(v1::Hello::default()));
        peer.send(Body::Sample(v1::Sample::default()));
        peer.send(Body::Reply(v1::Reply::default()));
        peer.send(Body::Event(v1::Event::default()));
        write_frame(
            &mut peer.stream,
            &v1::Envelope { body: None },
            MAX_FRAME_TO_HELPER,
        )
        .unwrap();
        peer.send(Body::Request(v1::Request {
            id: id + 1,
            body: None,
        }));
        assert_eq!(peer.reply().id, id + 1);
    }

    #[test]
    fn an_unknown_request_is_unsupported_and_the_link_stays() {
        let (mut peer, worker) = start_ready(false, no_scan);
        assert_requests_are_unsupported(&mut peer);
        // Sampling goes on after them
        peer.send(Body::Configure(configure(FAST)));
        assert_eq!(peer.sample().seq, 1);
        end_clean(peer, worker);
    }

    /// A root of a few small files, which makes an archive of 17 chunks of 512 bytes
    fn capture_root(tag: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("kensa-serve-{}-{tag}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(dir.join("proc")).unwrap();
        fs::write(dir.join("proc/stat"), "cpu  1 2 3 4\n".repeat(60)).unwrap();
        fs::write(dir.join("proc/meminfo"), "MemTotal: 1 kB\n".repeat(60)).unwrap();
        for pid in [10, 11, 12] {
            fs::create_dir_all(dir.join(format!("proc/{pid}"))).unwrap();
            let status = format!(
                "Name:\tp\nUid:\t1000\t1000\t1000\t1000\n{}",
                "Pad:\t1\n".repeat(120)
            );
            fs::write(dir.join(format!("proc/{pid}/status")), status).unwrap();
        }
        dir
    }

    fn capturing(root: &Path, pause_ms: u64) -> Capturing {
        let mut capturing = Capturing::new(root.to_path_buf());
        capturing.params.chunk = 512;
        capturing.pause = Duration::from_millis(pause_ms);
        capturing
    }

    fn capture_request(id: u32) -> Body {
        Body::Request(v1::Request {
            id,
            body: Some(v1::request::Body::Capture(v1::Capture::default())),
        })
    }

    /// The chunks of one capture, joined, and its reply
    fn whole_capture(peer: &mut Peer, id: u32) -> (Vec<u8>, v1::Reply) {
        let mut data = Vec::new();
        loop {
            match peer.seen() {
                Seen::Chunk(chunk) => {
                    assert_eq!(chunk.request_id, id);
                    assert!(!chunk.data.is_empty() && chunk.data.len() <= 512);
                    data.extend_from_slice(&chunk.data);
                }
                Seen::Reply(reply) => return (data, reply),
            }
        }
    }

    #[test]
    fn a_capture_sends_its_chunks_then_its_reply() {
        let root = capture_root("chunks");
        let (mut peer, worker) = start_capturing(false, capturing(&root, 0));
        let mut archives = Vec::new();
        // The second one is sent on the reply to the first, and is not busy
        for id in [7, 8] {
            peer.send(capture_request(id));
            let (data, reply) = whole_capture(&mut peer, id);
            assert_eq!((reply.id, reply.error), (id, v1::Error::None as i32));
            let Some(v1::reply::Body::Capture(done)) = reply.body else {
                panic!("not a capture reply: {reply:?}");
            };
            assert_eq!(done.total_bytes, data.len() as u64);
            archives.push(data);
        }
        assert_eq!(archives[0], archives[1]);
        let data = &archives[0];
        assert_eq!(data.len(), 17 * 512);
        assert!(data.starts_with(b"proc/stat\0"));
        assert!(data[data.len() - 1024..].iter().all(|&b| b == 0));
        assert!(data.windows(14).any(|window| window == b"proc/12/status"));
        assert!(peer.silent_for(Duration::from_millis(200)));
        end_clean(peer, worker);
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn a_capture_in_the_sandboxed_mode_reads_the_view_of_the_sandbox() {
        let root = capture_root("sandboxed");
        let (mut peer, worker) = start_capturing(true, capturing(&root, 0));
        peer.send(capture_request(1));
        let (data, reply) = whole_capture(&mut peer, 1);
        assert_eq!((reply.id, reply.error), (1, v1::Error::None as i32));
        assert!(data.starts_with(b"proc/stat\0"));
        // The processes of the sandbox are in the archive, whereas the samples of this mode have none
        assert!(data.windows(14).any(|window| window == b"proc/10/status"));
        end_clean(peer, worker);
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn a_capture_over_its_bound_ends_with_too_large_and_a_missing_root_with_failed() {
        let root = capture_root("large");
        let mut small = capturing(&root, 0);
        small.params.max_total = 2048;
        let (mut peer, worker) = start_capturing(false, small);
        peer.send(capture_request(1));
        let (data, reply) = whole_capture(&mut peer, 1);
        assert_eq!((reply.id, reply.error), (1, v1::Error::TooLarge as i32));
        assert_eq!(reply.body, None);
        assert!(data.len() <= 2048);
        end_clean(peer, worker);
        fs::remove_dir_all(&root).unwrap();

        let (mut peer, worker) = start_ready(false, no_scan);
        peer.send(capture_request(1));
        let reply = peer.reply();
        assert_eq!((reply.id, reply.error), (1, v1::Error::Failed as i32));
        end_clean(peer, worker);
    }

    #[test]
    fn no_chunk_follows_the_capture_reply() {
        let root = capture_root("deadline");
        // 17 chunks at 40 ms each, against a deadline of 150 ms
        let mut slow = capturing(&root, 40);
        slow.deadline = Duration::from_millis(150);
        let (mut peer, worker) = start_capturing(false, slow);
        peer.send(capture_request(1));
        let (data, reply) = whole_capture(&mut peer, 1);
        assert_eq!((reply.id, reply.error), (1, v1::Error::Timeout as i32));
        assert_eq!(reply.body, None);
        assert!(data.len() < 17 * 512);
        // The worker is still walking when the reply goes out, and stops at its next chunk
        assert!(peer.silent_for(Duration::from_millis(400)));
        end_clean(peer, worker);
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn a_second_capture_is_busy() {
        let root = capture_root("busy");
        // A pause per chunk long enough that the second request is read while the first runs, even on a loaded machine
        let (mut peer, worker) = start_capturing(false, capturing(&root, 60));
        peer.send(capture_request(1));
        peer.send(capture_request(2));
        let mut replies = Vec::new();
        while replies.len() < 2 {
            match peer.seen() {
                Seen::Chunk(chunk) => assert_eq!(chunk.request_id, 1),
                Seen::Reply(reply) => replies.push(reply),
            }
        }
        // The refusal is at once and the capture goes on to its own reply
        assert_eq!(
            (replies[0].id, replies[0].error),
            (2, v1::Error::Busy as i32)
        );
        assert_eq!(
            (replies[1].id, replies[1].error),
            (1, v1::Error::None as i32)
        );
        peer.send(capture_request(3));
        let (_, reply) = whole_capture(&mut peer, 3);
        assert_eq!((reply.id, reply.error), (3, v1::Error::None as i32));
        end_clean(peer, worker);
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn the_other_kinds_are_still_unsupported() {
        let root = capture_root("others");
        let (mut peer, worker) = start_capturing(false, capturing(&root, 10));
        peer.send(capture_request(1));
        let mut id = 1;
        let bodies = every_request()
            .into_iter()
            .map(Some)
            .chain(std::iter::once(None));
        for body in bodies {
            id += 1;
            peer.send(Body::Request(v1::Request { id, body }));
        }
        // With a capture in flight, they are not busy: the class of the capture is its own
        let mut unsupported = Vec::new();
        let mut captured = false;
        while !captured || unsupported.len() < 7 {
            match peer.seen() {
                Seen::Chunk(_) => {}
                Seen::Reply(reply) if reply.id == 1 => {
                    assert_eq!(reply.error, v1::Error::None as i32);
                    captured = true;
                }
                Seen::Reply(reply) => {
                    assert_eq!(reply.error, v1::Error::Unsupported as i32, "{reply:?}");
                    unsupported.push(reply.id);
                }
            }
        }
        assert_eq!(unsupported, (2..=id).collect::<Vec<_>>());
        end_clean(peer, worker);
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn the_request_past_its_class_limit_is_busy() {
        for limit in [
            1,
            limits::MAX_ACTIONS_IN_FLIGHT,
            limits::MAX_READS_IN_FLIGHT,
        ] {
            let slots = Slots::new(limit);
            let mut held: Vec<Slot> = (0..limit).map(|_| slots.enter().unwrap()).collect();
            assert!(slots.enter().is_none(), "{limit}");
            // A slot given back is taken again, once
            drop(held.pop());
            let again = slots.enter();
            assert!(again.is_some());
            assert!(slots.enter().is_none());
            drop(again);
        }
        let dispatcher = Dispatcher::new(Arc::default(), Capturing::new(PathBuf::from("/")));
        assert_eq!(dispatcher.actions.limit, limits::MAX_ACTIONS_IN_FLIGHT);
        assert_eq!(dispatcher.reads.limit, limits::MAX_READS_IN_FLIGHT);
        assert_eq!(dispatcher.captures.limit, 1);
    }

    #[test]
    fn a_sample_waits_for_its_ack() {
        let (mut peer, worker) = start_ready(false, no_scan);
        peer.send(Body::Configure(configure(FAST)));
        let first = peer.sample();
        assert_eq!((first.seq, first.skipped), (1, 0));
        // Eight ticks pass without a frame, and an ack of another seq changes nothing
        assert!(peer.silent_for(Duration::from_millis(u64::from(FAST) * 8)));
        peer.ack(99);
        assert!(peer.silent_for(Duration::from_millis(u64::from(FAST) * 3)));
        peer.ack(first.seq);
        let second = peer.sample();
        assert_eq!(second.seq, 2);
        assert!(second.skipped >= 3, "{}", second.skipped);
        assert!(second.monotonic_ns > first.monotonic_ns);
        peer.ack(second.seq);
        assert_eq!(peer.sample().seq, 3);
        end_clean(peer, worker);
    }

    #[test]
    fn a_new_interval_reschedules_the_next_sample() {
        let (mut peer, worker) = start_ready(false, no_scan);
        peer.send(Body::Configure(configure(MAX_INTERVAL_MS)));
        assert!(peer.silent_for(Duration::from_millis(u64::from(FAST) * 3)));
        peer.send(Body::Configure(configure(FAST)));
        assert_eq!(peer.sample().seq, 1);
        end_clean(peer, worker);
    }

    #[test]
    fn paused_sends_headers_and_reads_nothing() {
        let modes = Arc::new(Mutex::new(Vec::new()));
        let recorded = Arc::clone(&modes);
        let (mut peer, worker) = start_ready(false, move |mode| {
            recorded.lock().unwrap().push(mode);
            Table::default()
        });
        peer.send(Body::Configure(v1::Configure {
            paused: true,
            ..configure(FAST)
        }));
        for seq in 1..=3 {
            let sample = peer.sample();
            assert_eq!(sample.seq, seq);
            assert_eq!(
                v1::Sample {
                    seq: 0,
                    monotonic_ns: 0,
                    skipped: 0,
                    ..sample
                },
                v1::Sample::default()
            );
            peer.ack(seq);
        }
        assert!(modes.lock().unwrap().is_empty());
        peer.send(Body::Configure(configure(FAST)));
        for seq in 4..=8 {
            peer.sample();
            peer.ack(seq);
        }
        assert_eq!(modes.lock().unwrap().last(), Some(&Mode::Foreground));
        end_clean(peer, worker);
    }

    fn one_process() -> Table {
        Table {
            processes: vec![Process {
                pid: 5,
                start_time: 105,
                ppid: 1,
                uid: 1000,
                comm: b"x".to_vec(),
                ..Process::default()
            }],
            ..Table::default()
        }
    }

    #[test]
    fn the_hidden_profile_has_no_process_part() {
        let calls = Arc::new(AtomicUsize::new(0));
        let counted = Arc::clone(&calls);
        let (mut peer, worker) = start_ready(false, move |mode| {
            assert_eq!(mode, Mode::Hidden);
            counted.fetch_add(1, Ordering::SeqCst);
            one_process()
        });
        peer.send(Body::Configure(v1::Configure {
            profile: v1::Profile::Hidden.into(),
            ..configure(FAST)
        }));
        let sample = peer.sample();
        assert_eq!(
            sample.added.len() + sample.users.len() + sample.apps.len(),
            0
        );
        // The priming scan and the one of the sample
        assert_eq!(calls.load(Ordering::SeqCst), 2);
        end_clean(peer, worker);
    }

    fn numbered_system(call: u64) -> Table {
        Table {
            system: Some(v1::System {
                uptime_ms: call,
                ..v1::System::default()
            }),
            ..Table::default()
        }
    }

    #[test]
    fn the_first_unpaused_configure_primes_once_and_a_pause_does_not_prime_again() {
        let calls = Arc::new(AtomicU64::new(0));
        let counted = Arc::clone(&calls);
        let (mut peer, worker) = start_ready(false, move |_| {
            numbered_system(counted.fetch_add(1, Ordering::SeqCst) + 1)
        });
        peer.send(Body::Configure(v1::Configure {
            paused: true,
            ..configure(FAST)
        }));
        let paused = peer.sample();
        assert!(paused.system.is_none());
        assert_eq!(calls.load(Ordering::SeqCst), 0);
        peer.ack(paused.seq);

        // Scan 1 is the priming one and is dropped: the first sample carries scan 2
        peer.send(Body::Configure(configure(FAST)));
        let first = loop {
            let sample = peer.sample();
            if sample.system.is_some() {
                break sample;
            }
            peer.ack(sample.seq);
        };
        assert_eq!(first.system.map(|system| system.uptime_ms), Some(2));

        // The sample stays unacknowledged, so no scan runs while the pause comes and goes
        peer.send(Body::Configure(v1::Configure {
            paused: true,
            ..configure(FAST)
        }));
        peer.send(Body::Configure(configure(FAST)));
        peer.ack(first.seq);
        let next = peer.sample();
        assert_eq!(next.system.map(|system| system.uptime_ms), Some(3));
        end_clean(peer, worker);
    }

    #[test]
    fn sandboxed_mode_has_no_process_part_and_refuses_host_requests() {
        // The same host data goes through a foreground session as the control
        let (mut peer, worker) = start_ready(false, |_| one_process());
        peer.send(Body::Configure(configure(FAST)));
        assert_eq!(peer.sample().added.len(), 1);
        end_clean(peer, worker);

        let modes = Arc::new(Mutex::new(Vec::new()));
        let recorded = Arc::clone(&modes);
        let (mut peer, worker) = start_ready(true, move |mode| {
            recorded.lock().unwrap().push(mode);
            one_process()
        });
        assert_requests_are_unsupported(&mut peer);
        peer.send(Body::Configure(configure(FAST)));
        for seq in 1..=2 {
            let sample = peer.sample();
            assert_eq!(sample.seq, seq);
            assert_eq!(
                sample.added.len() + sample.users.len() + sample.apps.len(),
                0
            );
            peer.ack(seq);
        }
        assert!(
            modes
                .lock()
                .unwrap()
                .iter()
                .all(|&mode| mode == Mode::Hidden)
        );
        end_clean(peer, worker);
    }

    #[test]
    fn a_frame_over_the_cap_a_cut_frame_and_garbage_end_the_run() {
        let (mut peer, worker) = start_ready(false, no_scan);
        peer.stream
            .write_all(&(MAX_FRAME_TO_HELPER + 1).to_le_bytes())
            .unwrap();
        assert!(worker.join().unwrap().is_err());

        let (mut peer, worker) = start_ready(false, no_scan);
        peer.stream.write_all(&[9, 0, 0, 0, 0x2a]).unwrap();
        peer.stream.shutdown(Shutdown::Write).unwrap();
        assert!(worker.join().unwrap().is_err());

        // A field that claims more bytes than the frame holds
        let (mut peer, worker) = start_ready(false, no_scan);
        peer.stream.write_all(&[2, 0, 0, 0, 0x1a, 0x7f]).unwrap();
        assert!(worker.join().unwrap().is_err());
    }

    #[test]
    fn a_closed_peer_is_a_clean_end_even_with_a_sample_waiting() {
        let (mut peer, worker) = start_ready(false, no_scan);
        peer.send(Body::Configure(configure(FAST)));
        peer.sample();
        end_clean(peer, worker);
    }

    /// One frame of the app: a valid message with random fields, a valid frame with a few bytes flipped, random bytes under a right length, or a random prefix
    fn random_frame(noise: &mut Noise) -> Vec<u8> {
        let valid = |body: Body| {
            encode_frame(&v1::Envelope { body: Some(body) }, MAX_FRAME_TO_HELPER).unwrap()
        };
        let kind = noise.below(8);
        match kind {
            0 | 1 => {
                let interval_ms = match noise.below(5) {
                    0 => 0,
                    1 => FAST - 1,
                    2 => u32::MAX,
                    _ => FAST + noise.below(MAX_INTERVAL_MS as usize) as u32,
                };
                let locale_len = noise.below(MAX_LOCALE + 6);
                let locale = (0..locale_len)
                    .map(|_| {
                        let alphabet = b"abcXYZ019_.@- \n\x7f";
                        char::from(alphabet[noise.below(alphabet.len())])
                    })
                    .collect();
                let columns = noise.below(MAX_COLUMNS + 8);
                valid(Body::Configure(v1::Configure {
                    interval_ms,
                    profile: noise.below(4) as i32,
                    process_columns: (0..columns).map(|_| noise.below(12) as i32).collect(),
                    locale,
                    paused: noise.below(2) == 0,
                }))
            }
            2 => valid(Body::Ack(v1::Ack {
                seq: noise.below(4) as u64,
            })),
            3 | 4 => {
                use v1::request::Body as Kind;
                let mut bodies: Vec<Option<Kind>> = every_request().into_iter().map(Some).collect();
                bodies.push(Some(Kind::Capture(v1::Capture::default())));
                bodies.push(None);
                let body = bodies.swap_remove(noise.below(bodies.len()));
                valid(Body::Request(v1::Request {
                    id: noise.below(6) as u32,
                    body,
                }))
            }
            5 => {
                let mut frame = random_frame(noise);
                for _ in 0..=noise.below(3) {
                    let at = noise.below(frame.len());
                    frame[at] ^= 1 << noise.below(8);
                }
                frame
            }
            6 => {
                let body_len = noise.below(120);
                let mut frame = (body_len as u32).to_le_bytes().to_vec();
                frame.extend(noise.bytes(body_len));
                frame
            }
            _ => {
                // A claimed length from nothing to a little over the cap, with fewer bytes behind it
                let claimed = noise.below(MAX_FRAME_TO_HELPER as usize + 8) as u32;
                let mut frame = claimed.to_le_bytes().to_vec();
                let sent = noise.below(40);
                frame.extend(noise.bytes(sent));
                frame
            }
        }
    }

    #[test]
    fn random_frames_end_the_run_clean_or_with_a_violation() {
        const VIOLATIONS: [&str; 5] = [
            "configure: ",
            "request id ",
            "frame of ",
            "the stream ended inside a frame",
            "malformed envelope",
        ];
        let mut noise = Noise::seeded(0x2545_f491_4f6c_dd1d);
        for round in 0..fuzz_rounds(120) {
            let (mut peer, worker) = start_ready(false, no_scan);
            // Reads what the helper answers, so that no write of it can block
            let mut replies = peer.stream.try_clone().unwrap();
            let drain = thread::spawn(move || {
                let _ = io::copy(&mut replies, &mut io::sink());
            });
            for _ in 0..=noise.below(12) {
                let frame = random_frame(&mut noise);
                // A violation ends the run, and the writes after it fail
                if peer.stream.write_all(&frame).is_err() {
                    break;
                }
            }
            let _ = peer.stream.shutdown(Shutdown::Write);
            let deadline = Instant::now() + WAIT;
            while !worker.is_finished() {
                assert!(Instant::now() < deadline, "round {round}: the run hangs");
                thread::sleep(Duration::from_millis(1));
            }
            if let Err(reason) = worker.join().unwrap() {
                assert!(
                    VIOLATIONS.iter().any(|start| reason.starts_with(start)),
                    "round {round}: {reason}"
                );
            }
            drain.join().unwrap();
        }
    }
}
