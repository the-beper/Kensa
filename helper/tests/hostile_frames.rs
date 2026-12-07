// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! The corpus of hostile frames in `tests/fixtures/hostile/frames/`, shared with the C++ tests: `.bin` files that are byte streams as the peer would write them, and `expect.tsv` with one row per file (name, direction, outcome, case)
//!
//! This file builds the corpus and feeds the frames toward the helper to the real binary. `KENSA_UPDATE_HOSTILE=1 cargo test --test hostile_frames` rewrites the files from the code; without it the test that builds the corpus checks that the committed files are the ones the code builds, so a change of the corpus is on purpose. The outcomes are `close` (the receiver ends the link: the helper exits 1 with one line on stderr, the app closes its client, also for a sample its store refuses), `refuse:<error>` (the link stays and the helper answers the request with that error, in a row toward the helper only), `ignore` (nothing happens and the link stays) and `accept`

// The helpers below are not `#[test]` functions, which is all that clippy.toml covers
#![allow(clippy::unwrap_used, clippy::indexing_slicing)]

use std::collections::BTreeSet;
use std::fs;
use std::io::{Read, Write};
use std::net::Shutdown;
use std::os::unix::net::UnixStream;
use std::path::PathBuf;
use std::process::{Child, Command, ExitStatus, Stdio};
use std::time::{Duration, Instant};

use kensa_helper::frame::{
    FrameError, MAX_FRAME_FROM_HELPER, MAX_FRAME_TO_HELPER, encode_frame, read_frame,
};
use kensa_helper::limits;
use kensa_helper::v1::{self, envelope::Body};

const HELPER: &str = env!("CARGO_BIN_EXE_kensa-helper");
const WAIT: Duration = Duration::from_secs(10);
/// How long a case that must stay silent is watched
const QUIET: Duration = Duration::from_millis(300);
/// The id of the request that proves the link is still up
const PROBE_ID: u32 = 1000;
/// The id of the request of every row that the helper refuses with a reply
const REFUSED_ID: u32 = 1;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Direction {
    ToHelper,
    FromHelper,
}

impl Direction {
    fn text(self) -> &'static str {
        match self {
            Self::ToHelper => "to-helper",
            Self::FromHelper => "from-helper",
        }
    }

    fn parse(text: &str) -> Self {
        match text {
            "to-helper" => Self::ToHelper,
            "from-helper" => Self::FromHelper,
            other => panic!("unknown direction {other:?}"),
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Outcome {
    Close,
    /// From the helper: the frame passes the wire, and the app ends the link at a sample its store refuses
    CloseByStore,
    /// The link stays and the request is answered with this error
    Refuse(v1::Error),
    Ignore,
    Accept,
}

impl Outcome {
    fn text(self) -> String {
        match self {
            Self::Close => String::from("close"),
            Self::CloseByStore => String::from("close:store"),
            Self::Refuse(error) => format!(
                "refuse:{}",
                error
                    .as_str_name()
                    .trim_start_matches("ERROR_")
                    .to_lowercase()
            ),
            Self::Ignore => String::from("ignore"),
            Self::Accept => String::from("accept"),
        }
    }

    fn parse(text: &str) -> Self {
        match text {
            "close" => Self::Close,
            "close:store" => Self::CloseByStore,
            "ignore" => Self::Ignore,
            "accept" => Self::Accept,
            other => {
                let name = other
                    .strip_prefix("refuse:")
                    .unwrap_or_else(|| panic!("unknown outcome {other:?}"));
                let error = v1::Error::from_str_name(&format!("ERROR_{}", name.to_uppercase()))
                    .unwrap_or_else(|| panic!("unknown error {name:?}"));
                Self::Refuse(error)
            }
        }
    }
}

struct Case {
    name: &'static str,
    direction: Direction,
    outcome: Outcome,
    text: &'static str,
    bytes: Vec<u8>,
}

fn corpus_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../tests/fixtures/hostile/frames")
}

fn updating() -> bool {
    std::env::var_os("KENSA_UPDATE_HOSTILE").is_some_and(|value| !value.is_empty() && value != "0")
}

// Bytes of the wire, by hand

fn varint(mut value: u64) -> Vec<u8> {
    let mut out = Vec::new();
    while value >= 0x80 {
        out.push((value & 0x7f) as u8 | 0x80);
        value >>= 7;
    }
    out.push(value as u8);
    out
}

/// A length-delimited field: key, length, payload
fn field(number: u32, payload: &[u8]) -> Vec<u8> {
    let mut out = varint((u64::from(number) << 3) | 2);
    out.extend(varint(payload.len() as u64));
    out.extend_from_slice(payload);
    out
}

/// The length prefix of a frame, then the body as it is
fn prefixed(body: &[u8]) -> Vec<u8> {
    let mut out = (body.len() as u32).to_le_bytes().to_vec();
    out.extend_from_slice(body);
    out
}

/// A varint of 11 bytes, one more than any value needs
fn long_varint() -> Vec<u8> {
    let mut out = vec![0xff; 10];
    out.push(0x01);
    out
}

// Frames from messages

fn frame(body: Body) -> Vec<u8> {
    encode_frame(&v1::Envelope { body: Some(body) }, u32::MAX).unwrap()
}

fn valid_configure() -> Vec<u8> {
    // Paused and slow: the helper reads nothing of the host and sends no sample while a case runs
    configure(v1::Configure {
        interval_ms: limits::MAX_INTERVAL_MS,
        paused: true,
        ..v1::Configure::default()
    })
}

fn configure(configure: v1::Configure) -> Vec<u8> {
    frame(Body::Configure(configure))
}

fn request(id: u32, body: Option<v1::request::Body>) -> Vec<u8> {
    frame(Body::Request(v1::Request { id, body }))
}

fn lookup(id: u32) -> Vec<u8> {
    request(
        id,
        Some(v1::request::Body::LookupUser(v1::LookupUser { uid: 1000 })),
    )
}

fn hello() -> Vec<u8> {
    hello_with(|_| {})
}

fn hello_with(edit: impl FnOnce(&mut v1::Hello)) -> Vec<u8> {
    let mut hello = v1::Hello {
        version_major: 1,
        version_minor: 0,
        helper_version: String::from("0.0.1"),
        schema_id: 0x0123_4567_89ab_cdef,
        limits: Some(limits::announced()),
        pid: 4242,
        process_name: b"kensa-helper".to_vec(),
        ..v1::Hello::default()
    };
    edit(&mut hello);
    frame(Body::Hello(hello))
}

fn sample(seq: u64, edit: impl FnOnce(&mut v1::Sample)) -> Vec<u8> {
    let mut sample = v1::Sample {
        seq,
        monotonic_ns: seq * 1_000_000_000,
        ..v1::Sample::default()
    };
    edit(&mut sample);
    frame(Body::Sample(sample))
}

fn process(slot: u32, pid: u32) -> v1::ProcessInfo {
    v1::ProcessInfo {
        slot,
        pid,
        start_time: u64::from(pid) * 10,
        ppid: 1,
        uid: 1000,
        comm: b"proc".to_vec(),
        ..v1::ProcessInfo::default()
    }
}

fn app(slot: u32) -> v1::App {
    v1::App {
        slot,
        app_id: b"org.example.App".to_vec(),
        ..v1::App::default()
    }
}

fn capture_chunk(data: &[u8]) -> Vec<u8> {
    frame(Body::Event(v1::Event {
        body: Some(v1::event::Body::CaptureChunk(v1::CaptureChunk {
            request_id: 1,
            data: data.to_vec(),
        })),
    }))
}

fn capture_done(total_bytes: u64) -> Vec<u8> {
    frame(Body::Reply(v1::Reply {
        id: 1,
        error: v1::Error::None.into(),
        body: Some(v1::reply::Body::Capture(v1::CaptureDone { total_bytes })),
    }))
}

// Cases

/// A stream toward the helper: the frames are the app's
fn to_helper(
    name: &'static str,
    outcome: Outcome,
    text: &'static str,
    parts: Vec<Vec<u8>>,
) -> Case {
    Case {
        name,
        direction: Direction::ToHelper,
        outcome,
        text,
        bytes: parts.concat(),
    }
}

/// A stream from the helper that begins with a valid `Hello`
fn from_helper(
    name: &'static str,
    outcome: Outcome,
    text: &'static str,
    mut parts: Vec<Vec<u8>>,
) -> Case {
    parts.insert(0, hello());
    from_helper_raw(name, outcome, text, parts)
}

fn from_helper_raw(
    name: &'static str,
    outcome: Outcome,
    text: &'static str,
    parts: Vec<Vec<u8>>,
) -> Case {
    Case {
        name,
        direction: Direction::FromHelper,
        outcome,
        text,
        bytes: parts.concat(),
    }
}

fn corpus() -> Vec<Case> {
    use Outcome::{Accept, Close, CloseByStore, Ignore, Refuse};
    let overrun = vec![0x7f, 0x08, 0x01];
    // The helper gives a new process the lowest free slot, so the first two rows are 0 and 1
    let first = || process(0, 100);
    let mut cases = Vec::new();

    // Framing, toward the helper
    cases.push(to_helper(
        "to_frame_over_cap",
        Close,
        "a length one above the cap of 64 KiB",
        vec![(MAX_FRAME_TO_HELPER + 1).to_le_bytes().to_vec()],
    ));
    cases.push(to_helper(
        "to_frame_u32_max",
        Close,
        "a length of u32::MAX",
        vec![u32::MAX.to_le_bytes().to_vec()],
    ));
    // An unknown field of 65532 bytes: 1 byte of key and 3 of length make the body exactly the cap
    let at_cap = field(15, &[0_u8; 65_532]);
    assert_eq!(at_cap.len(), MAX_FRAME_TO_HELPER as usize);
    cases.push(to_helper(
        "to_frame_at_cap",
        Ignore,
        "a frame of exactly 64 KiB with no body the helper knows",
        vec![prefixed(&at_cap)],
    ));
    let mut long = vec![0x08];
    long.extend(long_varint());
    cases.push(to_helper(
        "to_varint_11_bytes",
        Close,
        "a varint of 11 bytes in the interval of a Configure",
        vec![prefixed(&field(2, &long))],
    ));
    cases.push(to_helper(
        "to_length_overrun_in_envelope",
        Close,
        "a request that claims 127 bytes in a frame that holds 2 more",
        vec![prefixed(&[vec![0x2a], overrun.clone()].concat())],
    ));
    // The request holds a lookup_user that claims 127 bytes where 2 are left
    let nested = [vec![0x32], overrun.clone()].concat();
    cases.push(to_helper(
        "to_length_overrun_in_nested",
        Close,
        "a lookup that claims more bytes than the request around it holds",
        vec![prefixed(&field(5, &nested))],
    ));
    cases.push(to_helper(
        "to_zero_length_frame",
        Ignore,
        "a frame of 0 bytes, an envelope without a body",
        vec![prefixed(&[])],
    ));
    cases.push(to_helper(
        "to_unknown_oneof_member",
        Ignore,
        "an envelope with a body of field 8, which the schema does not have",
        vec![prefixed(&field(8, &[0x08, 0x01]))],
    ));

    // Sequencing, toward the helper
    cases.push(to_helper(
        "to_configure_valid",
        Accept,
        "a Configure at the minimum interval brings a sample after one interval",
        vec![configure(v1::Configure {
            interval_ms: limits::MIN_INTERVAL_MS,
            paused: true,
            ..v1::Configure::default()
        })],
    ));
    cases.push(to_helper(
        "to_configure_interval_0",
        Close,
        "a Configure with an interval of 0",
        vec![valid_configure(), configure(v1::Configure::default())],
    ));
    cases.push(to_helper(
        "to_configure_interval_above_max",
        Close,
        "a Configure with an interval of 10001 ms",
        vec![
            valid_configure(),
            configure(v1::Configure {
                interval_ms: limits::MAX_INTERVAL_MS + 1,
                ..v1::Configure::default()
            }),
        ],
    ));
    cases.push(to_helper(
        "to_configure_profile_unknown",
        Close,
        "a Configure with a profile the schema does not have",
        vec![
            valid_configure(),
            configure(v1::Configure {
                interval_ms: limits::MAX_INTERVAL_MS,
                profile: 7,
                ..v1::Configure::default()
            }),
        ],
    ));
    cases.push(to_helper(
        "to_configure_33_columns",
        Close,
        "a Configure with 33 columns",
        vec![
            valid_configure(),
            configure(v1::Configure {
                interval_ms: limits::MAX_INTERVAL_MS,
                process_columns: vec![v1::Column::Cpu.into(); 33],
                ..v1::Configure::default()
            }),
        ],
    ));
    cases.push(to_helper(
        "to_configure_locale_not_posix",
        Close,
        "a Configure with a locale that holds a space",
        vec![
            valid_configure(),
            configure(v1::Configure {
                interval_ms: limits::MAX_INTERVAL_MS,
                locale: String::from("it IT"),
                ..v1::Configure::default()
            }),
        ],
    ));
    cases.push(to_helper(
        "to_request_id_backwards",
        Close,
        "a request with id 3 after one with id 5",
        vec![valid_configure(), lookup(5), lookup(3)],
    ));
    cases.push(to_helper(
        "to_request_id_repeated",
        Close,
        "two requests with id 2",
        vec![valid_configure(), lookup(2), lookup(2)],
    ));
    cases.push(to_helper(
        "to_request_id_zero",
        Close,
        "a request with id 0",
        vec![valid_configure(), lookup(0)],
    ));
    cases.push(to_helper(
        "to_request_no_body",
        Refuse(v1::Error::Unsupported),
        "a request with no kind",
        vec![valid_configure(), request(REFUSED_ID, None)],
    ));
    // The request has id 1 (REFUSED_ID) and a field 9
    cases.push(to_helper(
        "to_request_unknown_kind",
        Refuse(v1::Error::Unsupported),
        "a request of field 9, a kind the schema does not have",
        vec![
            valid_configure(),
            prefixed(&field(5, &[0x08, 0x01, 0x4a, 0x00])),
        ],
    ));
    cases.push(to_helper(
        "to_hello_body",
        Ignore,
        "an envelope with a Hello, which only the helper sends",
        vec![valid_configure(), hello()],
    ));
    cases.push(to_helper(
        "to_other_helper_bodies",
        Ignore,
        "envelopes with a Sample, a Reply and an Event, which only the helper sends",
        vec![
            valid_configure(),
            frame(Body::Sample(v1::Sample::default())),
            frame(Body::Reply(v1::Reply::default())),
            frame(Body::Event(v1::Event::default())),
        ],
    ));
    cases.push(to_helper(
        "to_ack_for_no_sample",
        Ignore,
        "an Ack of a sequence that was never sent",
        vec![valid_configure(), frame(Body::Ack(v1::Ack { seq: 99 }))],
    ));

    // Framing, from the helper
    cases.push(from_helper(
        "from_frame_over_cap",
        Close,
        "a length one above the cap of 16 MiB",
        vec![(MAX_FRAME_FROM_HELPER + 1).to_le_bytes().to_vec()],
    ));
    cases.push(from_helper(
        "from_frame_u32_max",
        Close,
        "a length of u32::MAX",
        vec![u32::MAX.to_le_bytes().to_vec()],
    ));
    let mut long = vec![0x08];
    long.extend(long_varint());
    cases.push(from_helper(
        "from_varint_11_bytes",
        Close,
        "a varint of 11 bytes in the seq of a Sample",
        vec![prefixed(&field(3, &long))],
    ));
    cases.push(from_helper(
        "from_length_overrun_in_envelope",
        Close,
        "a sample that claims 127 bytes in a frame that holds 2 more",
        vec![prefixed(&[vec![0x1a], overrun].concat())],
    ));
    // The sample holds columns that claim 127 bytes where 2 are left
    let nested = [vec![0x4a], vec![0x7f, 0x08, 0x01]].concat();
    cases.push(from_helper(
        "from_length_overrun_in_nested",
        Close,
        "columns that claim more bytes than the sample around them holds",
        vec![prefixed(&field(3, &nested))],
    ));
    cases.push(from_helper(
        "from_zero_length_frame",
        Ignore,
        "a frame of 0 bytes, an envelope without a body",
        vec![prefixed(&[])],
    ));
    cases.push(from_helper(
        "from_unknown_oneof_member",
        Ignore,
        "an envelope with a body of field 8, which the schema does not have",
        vec![prefixed(&field(8, &[0x08, 0x01]))],
    ));

    // Samples
    cases.push(from_helper(
        "from_sample_valid",
        Accept,
        "two samples: two processes added, then their columns",
        vec![
            sample(1, |s| s.added = vec![first(), process(1, 200)]),
            sample(2, |s| {
                s.columns = Some(v1::Columns {
                    slot: vec![0, 1],
                    cpu_permille: vec![10, 20],
                    state: b"SR".to_vec(),
                    ..v1::Columns::default()
                });
            }),
        ],
    ));
    cases.push(from_helper_raw(
        "from_sample_before_hello",
        Close,
        "a Sample as the first frame",
        vec![sample(1, |_| {})],
    ));
    cases.push(from_helper(
        "from_sample_seq_gap",
        Close,
        "a first Sample with seq 2",
        vec![sample(2, |_| {})],
    ));
    cases.push(from_helper(
        "from_added_65537_rows",
        Close,
        "65537 added rows, each as small as an entry can be",
        vec![sample(1, |s| {
            s.added = vec![v1::ProcessInfo::default(); 65_537];
        })],
    ));
    cases.push(from_helper(
        "from_added_empty_entries",
        CloseByStore,
        "4096 empty added entries, all for slot 0, which the store refuses",
        vec![sample(1, |s| {
            s.added = vec![v1::ProcessInfo::default(); 4096];
        })],
    ));
    cases.push(from_helper(
        "from_users_4097_empty_entries",
        Close,
        "4097 empty users, one above their bound",
        vec![sample(1, |s| {
            s.users = vec![v1::User::default(); 4097];
        })],
    ));
    cases.push(from_helper(
        "from_gone_duplicate",
        CloseByStore,
        "a slot listed twice in gone, which the store refuses",
        vec![
            sample(1, |s| s.added = vec![first()]),
            sample(2, |s| s.gone = vec![0, 0]),
        ],
    ));
    cases.push(from_helper(
        "from_gone_not_live",
        CloseByStore,
        "a gone slot that no process holds, which the store refuses",
        vec![sample(1, |s| s.gone = vec![3])],
    ));
    cases.push(from_helper(
        "from_columns_unequal_length",
        CloseByStore,
        "two slots and one value of cpu_permille, which the store refuses",
        vec![
            sample(1, |s| s.added = vec![first(), process(1, 200)]),
            sample(2, |s| {
                s.columns = Some(v1::Columns {
                    slot: vec![0, 1],
                    cpu_permille: vec![5],
                    ..v1::Columns::default()
                });
            }),
        ],
    ));
    cases.push(from_helper(
        "from_state_byte_200",
        CloseByStore,
        "a state byte of 200, which the store refuses",
        vec![
            sample(1, |s| s.added = vec![first()]),
            sample(2, |s| {
                s.columns = Some(v1::Columns {
                    slot: vec![0],
                    state: vec![200],
                    ..v1::Columns::default()
                });
            }),
        ],
    ));
    cases.push(from_helper(
        "from_comm_1_mib",
        Accept,
        "a comm of 1 MiB, which the store cuts to 64 bytes",
        vec![sample(1, |s| {
            s.added = vec![v1::ProcessInfo {
                comm: vec![b'c'; 1024 * 1024],
                ..first()
            }];
        })],
    ));
    cases.push(from_helper(
        "from_changed_other_start_time",
        CloseByStore,
        "a changed record with another start time than the row, which the store refuses",
        vec![
            sample(1, |s| s.added = vec![first()]),
            sample(2, |s| {
                s.changed = vec![v1::ProcessInfo {
                    start_time: 1,
                    ..first()
                }];
            }),
        ],
    ));
    cases.push(from_helper(
        "from_added_text_unchanged",
        CloseByStore,
        "an added record with TEXT_STATE_UNCHANGED, which the store refuses",
        vec![sample(1, |s| {
            s.added = vec![v1::ProcessInfo {
                text: v1::TextState::Unchanged.into(),
                ..first()
            }];
        })],
    ));
    cases.push(from_helper(
        "from_process_app_gone",
        CloseByStore,
        "a process that stays names an app that apps_gone removes, which the store refuses",
        vec![
            sample(1, |s| {
                s.apps = vec![app(1)];
                s.added = vec![v1::ProcessInfo {
                    app_slot: 1,
                    ..first()
                }];
            }),
            sample(2, |s| s.apps_gone = vec![1]),
        ],
    ));
    cases.push(from_helper(
        "from_process_app_unknown",
        CloseByStore,
        "an added process that names an app slot nothing describes, which the store refuses",
        vec![sample(1, |s| {
            s.added = vec![v1::ProcessInfo {
                app_slot: 5,
                ..first()
            }];
        })],
    ));

    // Sequencing, from the helper
    cases.push(from_helper(
        "from_hello_twice",
        Close,
        "a second Hello",
        vec![hello()],
    ));
    cases.push(from_helper_raw(
        "from_hello_version_0",
        Close,
        "a Hello without a protocol version",
        vec![hello_with(|hello| hello.version_major = 0)],
    ));
    cases.push(from_helper_raw(
        "from_hello_limits_unusable",
        Close,
        "a Hello whose minimum interval is above its maximum",
        vec![hello_with(|hello| {
            hello.limits = Some(v1::Limits {
                min_interval_ms: limits::MAX_INTERVAL_MS + 1,
                ..limits::announced()
            });
        })],
    ));
    cases.push(from_helper(
        "from_configure_body",
        Close,
        "a Configure after a valid Hello, a body that only the app sends",
        vec![valid_configure()],
    ));
    cases.push(from_helper(
        "from_reply_unsent_id",
        Close,
        "a Reply for a request id that was never sent",
        vec![frame(Body::Reply(v1::Reply {
            id: 7,
            error: v1::Error::Unsupported.into(),
            body: None,
        }))],
    ));
    // The consumers ask for a capture before they write the stream of a case whose name begins with capture_, so that request 1 is pending
    cases.push(from_helper(
        "capture_chunk_after_reply",
        Close,
        "a capture chunk after the reply that ended its capture",
        vec![capture_chunk(b"x"), capture_done(1), capture_chunk(b"y")],
    ));
    cases.push(from_helper(
        "capture_done_wrong_total",
        Close,
        "a capture reply that counts 1 byte where 2 were sent",
        vec![capture_chunk(b"xy"), capture_done(1)],
    ));
    cases
}

fn table(cases: &[Case]) -> String {
    let mut out = String::from("name\tdirection\toutcome\tcase\n");
    for case in cases {
        out.push_str(&format!(
            "{}\t{}\t{}\t{}\n",
            case.name,
            case.direction.text(),
            case.outcome.text(),
            case.text
        ));
    }
    out
}

#[test]
fn the_hostile_corpus_is_the_one_the_code_builds() {
    let cases = corpus();
    let names: BTreeSet<&str> = cases.iter().map(|case| case.name).collect();
    assert_eq!(names.len(), cases.len(), "a name is used twice");
    for case in &cases {
        assert!(
            case.direction == Direction::ToHelper || !matches!(case.outcome, Outcome::Refuse(_)),
            "{}: only the helper answers a request with an error, so a stream from it ends in close, ignore or accept",
            case.name
        );
        assert!(
            case.direction == Direction::FromHelper
                || !matches!(case.outcome, Outcome::CloseByStore),
            "{}: only the app has a store",
            case.name
        );
    }
    let dir = corpus_dir();
    let expected = table(&cases);
    if updating() {
        fs::create_dir_all(&dir).unwrap();
        for entry in fs::read_dir(&dir).unwrap() {
            let path = entry.unwrap().path();
            let stale = path.extension().is_some_and(|ext| ext == "bin")
                && !path
                    .file_stem()
                    .and_then(|stem| stem.to_str())
                    .is_some_and(|stem| names.contains(stem));
            if stale {
                fs::remove_file(path).unwrap();
            }
        }
        for case in &cases {
            fs::write(dir.join(format!("{}.bin", case.name)), &case.bytes).unwrap();
        }
        fs::write(dir.join("expect.tsv"), expected).unwrap();
        return;
    }
    for case in &cases {
        let on_disk = fs::read(dir.join(format!("{}.bin", case.name))).unwrap_or_default();
        assert!(
            on_disk == case.bytes,
            "{}.bin is not what the code builds; run with KENSA_UPDATE_HOSTILE=1 if the change is on purpose",
            case.name
        );
    }
    let listed = fs::read_to_string(dir.join("expect.tsv")).unwrap_or_default();
    assert!(
        listed == expected,
        "expect.tsv is not what the code builds; run with KENSA_UPDATE_HOSTILE=1 if the change is on purpose"
    );
    for entry in fs::read_dir(&dir).unwrap() {
        let path = entry.unwrap().path();
        if path.extension().is_some_and(|ext| ext == "bin") {
            let stem = path.file_stem().and_then(|stem| stem.to_str()).unwrap();
            assert!(names.contains(stem), "{stem}.bin is not in the corpus");
        }
    }
}

// The consumer: the real binary on a socket pair

struct Row {
    name: String,
    direction: Direction,
    outcome: Outcome,
}

fn rows() -> Vec<Row> {
    let text = fs::read_to_string(corpus_dir().join("expect.tsv")).unwrap();
    let mut lines = text.lines();
    assert_eq!(lines.next(), Some("name\tdirection\toutcome\tcase"));
    lines
        .map(|line| {
            let columns: Vec<&str> = line.split('\t').collect();
            assert_eq!(columns.len(), 4, "{line}");
            Row {
                name: columns[0].to_string(),
                direction: Direction::parse(columns[1]),
                outcome: Outcome::parse(columns[2]),
            }
        })
        .collect()
}

struct Serving {
    child: Child,
    stream: UnixStream,
}

impl Drop for Serving {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}

impl Serving {
    // The socket is the shell's stdin and becomes descriptor 3, as in the host start of the app
    fn start() -> Serving {
        let (mine, theirs) = UnixStream::pair().unwrap();
        let child = Command::new("sh")
            .args(["-c", "exec \"$0\" serve 3<&0 4<&- 0</dev/null", HELPER])
            .stdin(Stdio::from(std::os::fd::OwnedFd::from(theirs)))
            .stdout(Stdio::null())
            .stderr(Stdio::piped())
            .spawn()
            .unwrap();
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

    fn hello(&mut self) {
        match self.recv() {
            Body::Hello(_) => {}
            other => panic!("the first frame is not a hello: {other:?}"),
        }
    }

    /// The next reply; a sample on the way is not one and is left unacknowledged
    fn reply(&mut self) -> v1::Reply {
        loop {
            match self.recv() {
                Body::Sample(_) => {}
                Body::Reply(reply) => return reply,
                other => panic!("not a reply: {other:?}"),
            }
        }
    }

    fn sample(&mut self) -> v1::Sample {
        match self.recv() {
            Body::Sample(sample) => sample,
            other => panic!("not a sample: {other:?}"),
        }
    }

    /// Writes bytes as they are; a helper that has already ended makes the write fail, which is no error of the test
    fn write(&mut self, bytes: &[u8]) {
        let _ = self.stream.write_all(bytes);
    }

    /// True when no frame arrives for `QUIET`
    fn silent(&mut self) -> bool {
        self.stream.set_read_timeout(Some(QUIET)).unwrap();
        let quiet = matches!(
            read_frame(&mut self.stream, MAX_FRAME_FROM_HELPER),
            Err(FrameError::Io(ref error))
                if matches!(
                    error.kind(),
                    std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut
                )
        );
        self.stream.set_read_timeout(Some(WAIT)).unwrap();
        quiet
    }

    /// A reply to a request shows that the link is up and the reader is at its place; its error is not checked, so that the rows hold when this kind of request is served
    fn probe(&mut self) {
        self.write(&lookup(PROBE_ID));
        assert_eq!(self.reply().id, PROBE_ID);
    }

    /// The lines the helper wrote on stderr, read to the end: call it once the helper has exited
    fn stderr_lines(&mut self) -> Vec<String> {
        let mut bytes = Vec::new();
        if let Some(mut stderr) = self.child.stderr.take() {
            stderr.read_to_end(&mut bytes).unwrap();
        }
        String::from_utf8_lossy(&bytes)
            .lines()
            .map(str::to_owned)
            .collect()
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
        self.stream.shutdown(Shutdown::Both).unwrap();
        self.wait()
    }
}

#[test]
fn frames_toward_the_helper_end_as_listed() {
    // The files are being rewritten by the test that builds them
    if updating() {
        return;
    }
    let rows: Vec<Row> = rows()
        .into_iter()
        .filter(|row| row.direction == Direction::ToHelper)
        .collect();
    assert!(!rows.is_empty());
    for row in rows {
        let bytes = fs::read(corpus_dir().join(format!("{}.bin", row.name))).unwrap();
        let mut helper = Serving::start();
        helper.hello();
        helper.write(&bytes);
        match row.outcome {
            Outcome::Close => {
                let status = helper.wait();
                assert_eq!(status.code(), Some(1), "{}: {status:?}", row.name);
                // A violation is told in one line of the helper, which is no crash
                let lines = helper.stderr_lines();
                assert!(
                    lines.len() == 1 && lines[0].starts_with("kensa-helper:"),
                    "{}: stderr is {lines:?}",
                    row.name
                );
            }
            Outcome::Refuse(error) => {
                let reply = helper.reply();
                assert_eq!(
                    (reply.id, reply.error),
                    (REFUSED_ID, error as i32),
                    "{}: {reply:?}",
                    row.name
                );
                helper.probe();
                let status = helper.finish();
                assert!(status.success(), "{}: {status:?}", row.name);
            }
            Outcome::Ignore => {
                assert!(helper.silent(), "{}: the helper answered", row.name);
                helper.probe();
                let status = helper.finish();
                assert!(status.success(), "{}: {status:?}", row.name);
            }
            Outcome::Accept => {
                let sample = helper.sample();
                assert_eq!(sample.seq, 1, "{}", row.name);
                let status = helper.finish();
                assert!(status.success(), "{}: {status:?}", row.name);
            }
            Outcome::CloseByStore => {
                unreachable!("{}: a store refusal toward the helper", row.name)
            }
        }
    }
}

#[test]
fn a_frame_cut_at_any_byte_ends_the_run_only_when_the_stream_ends_inside_it() {
    // A request that is answered `UNSUPPORTED` and does nothing else, with a body long enough to cut in many places
    let frame = request(
        1,
        Some(v1::request::Body::SignalProcesses(v1::SignalProcesses {
            targets: vec![
                v1::ProcessKey {
                    pid: u32::MAX,
                    start_time: 300,
                },
                v1::ProcessKey {
                    pid: u32::MAX - 1,
                    start_time: 70_000,
                },
            ],
            signal: v1::Signal::Term.into(),
        })),
    );
    for cut in 0..=frame.len() {
        let mut helper = Serving::start();
        helper.hello();
        helper.write(&frame[..cut]);
        helper.stream.shutdown(Shutdown::Write).unwrap();
        let status = helper.wait();
        let inside = cut != 0 && cut != frame.len();
        let expected = i32::from(inside);
        assert_eq!(
            status.code(),
            Some(expected),
            "cut at byte {cut} of {}: {status:?}",
            frame.len()
        );
    }
}
