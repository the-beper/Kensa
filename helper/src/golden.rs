// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

//! Golden frames of `protocol/golden/`, which the C++ tests decode too: `KENSA_UPDATE_GOLDEN=1 cargo test golden` rewrites the frames built from code, and with `KENSA_RECORDED_DIR` set it also rebuilds the recorded ones from the folder's `t0` and `t1` files (see `load_recording`); without it the recorded frames are only verified

use std::fmt::Write as _;
use std::fs;
use std::path::PathBuf;

use crate::frame::{MAX_FRAME_FROM_HELPER, MAX_FRAME_TO_HELPER, encode_frame, read_frame};
use crate::sample::{Header, Process, Table, build_sample};
use crate::v1::{self, Envelope, envelope::Body};

pub fn header(seq: u64) -> Header {
    Header {
        seq,
        monotonic_ns: 1_000_000_000 * seq,
        skipped: 0,
    }
}

fn splitmix(mut x: u64) -> u64 {
    x = x.wrapping_add(0x9e37_79b9_7f4a_7c15);
    x = (x ^ (x >> 30)).wrapping_mul(0xbf58_476d_1ce4_e5b9);
    x = (x ^ (x >> 27)).wrapping_mul(0x94d0_49bb_1331_11eb);
    x ^ (x >> 31)
}

/// `n` processes in the shape of a desktop: the static fields never change, about a third of the CPU values and a fifth of the memory values change from one tick to the next
pub fn synthetic(n: u32, tick: u64) -> Table {
    let processes = (0..n)
        .map(|i| {
            let id = u64::from(i);
            let name = format!("proc{i}");
            let arg_len = 20 + splitmix(id) % 200;
            let mut cmdline = format!("/usr/bin/{name}").into_bytes();
            cmdline.push(0);
            cmdline.extend(std::iter::repeat_n(b'x', arg_len as usize));
            cmdline.push(0);
            let r = splitmix(id * 7919 + tick * 104_729);
            Process {
                slot: i,
                pid: 1000 + i,
                start_time: 100 + id,
                ppid: if i == 0 { 0 } else { 1 },
                uid: if i % 7 == 0 { 0 } else { 1000 },
                kernel_thread: false,
                exe: format!("/usr/bin/{name}").into_bytes(),
                comm: name.into_bytes(),
                cmdline,
                cgroup: format!("/user.slice/user-1000.slice/app-{i}.scope").into_bytes(),
                app_slot: 0,
                cpu_permille: if r % 10 < 3 {
                    ((r >> 8) % 300) as u32
                } else {
                    0
                },
                rss_kib: 1000
                    + id * 13
                    + if r.is_multiple_of(5) {
                        (r >> 16) % 500
                    } else {
                        0
                    },
                swap_kib: 0,
                io_read_bps: if r.is_multiple_of(20) {
                    (r >> 24) % 100_000
                } else {
                    0
                },
                io_write_bps: 0,
                threads: 1 + (id % 5) as u32,
                state: b'S',
                nice: 0,
                gpu_engine_ns: 0,
            }
        })
        .collect();
    Table {
        system: Some(system(4)),
        users: vec![user(0, "root"), user(1000, "user1000")],
        apps: Vec::new(),
        processes,
    }
}

fn user(uid: u32, name: &str) -> v1::User {
    v1::User {
        uid,
        name: name.as_bytes().to_vec(),
    }
}

fn system(cores: u32) -> v1::System {
    v1::System {
        cpu_total_permille: 312,
        cpu_kernel_permille: 40,
        cpu_core_permille: (0..cores).map(|c| 100 + c * 150).collect(),
        cpu_core_kernel_permille: (0..cores).map(|c| 10 + c * 5).collect(),
        memory: Some(v1::Memory {
            total_kib: 16_000_000,
            free_kib: 4_000_000,
            available_kib: 9_000_000,
            buffers_kib: 1000,
            cached_kib: 5_000_000,
            shmem_kib: 60_000,
            swap_total_kib: 8_000_000,
            swap_free_kib: 7_900_000,
        }),
        load1_centi: 150,
        load5_centi: 120,
        load15_centi: 90,
        tasks_running: 2,
        tasks_total: 410,
    }
}

#[allow(clippy::too_many_arguments)]
fn proc(
    slot: u32,
    pid: u32,
    name: &[u8],
    cmdline: &[u8],
    uid: u32,
    kernel_thread: bool,
    cpu: u32,
    state: u8,
) -> Process {
    Process {
        slot,
        pid,
        start_time: 5000 + u64::from(pid),
        ppid: if kernel_thread { 2 } else { 1 },
        uid,
        kernel_thread,
        comm: name.to_vec(),
        cmdline: cmdline.to_vec(),
        exe: if kernel_thread {
            Vec::new()
        } else {
            [b"/usr/bin/".as_slice(), name].concat()
        },
        cgroup: if kernel_thread {
            b"/".to_vec()
        } else {
            b"/user.slice/user-1000.slice/session-1.scope".to_vec()
        },
        app_slot: u32::from(uid == 1000 && !kernel_thread),
        cpu_permille: cpu,
        rss_kib: 2000 + u64::from(pid),
        swap_kib: u64::from(pid % 3) * 100,
        io_read_bps: u64::from(cpu) * 1024,
        io_write_bps: 0,
        threads: 1 + pid % 4,
        state,
        nice: if kernel_thread {
            -20
        } else {
            i32::from(uid == 1000) * 5 - 5
        },
        gpu_engine_ns: 0,
    }
}

/// Two consecutive tables with the awkward bytes of real hosts (NUL, quote, backslash, newline, invalid UTF-8) and a slot that is freed and reused
pub fn small_tables() -> (Table, Table) {
    let first = Table {
        system: Some(system(4)),
        users: vec![user(0, "root"), user(1000, "user1000")],
        apps: vec![v1::App {
            slot: 1,
            app_id: b"org.example.Editor".to_vec(),
            desktop_id: b"org.example.Editor.desktop".to_vec(),
            name: b"Example \xc3\xa8ditor".to_vec(),
            icon_name: b"accessories-text-editor".to_vec(),
        }],
        processes: vec![
            proc(
                0,
                1,
                b"systemd",
                b"/usr/lib/systemd/systemd\0--user\0",
                0,
                false,
                3,
                b'S',
            ),
            proc(1, 2, b"kthreadd", b"", 0, true, 0, b'S'),
            proc(
                2,
                300,
                b"we\"ird\\na\xffme",
                b"/usr/bin/we\"ird\0line\nbreak\0\xff\xfe\0",
                1000,
                false,
                120,
                b'R',
            ),
            proc(3, 301, b"bash", b"-bash\0", 1000, false, 0, b'S'),
            proc(4, 302, b"sleep", b"sleep\x00100\0", 1000, false, 0, b'D'),
        ],
    };
    let mut second = first.clone();
    if let Some(system) = second.system.as_mut() {
        system.cpu_total_permille = 480;
        system.load1_centi = 175;
    }
    second.processes.retain(|p| p.slot != 2 && p.slot != 4);
    second.processes.push(proc(
        2,
        900,
        b"python3",
        b"python3\0script.py\0",
        1000,
        false,
        250,
        b'R',
    ));
    second.processes.push(proc(
        5,
        901,
        b"tail",
        b"tail\0-f\0log\0",
        1000,
        false,
        1,
        b'S',
    ));
    for p in &mut second.processes {
        if p.slot == 0 {
            p.cpu_permille = 12;
            p.rss_kib += 40;
        }
    }
    (first, second)
}

fn hello() -> Envelope {
    Envelope {
        body: Some(Body::Hello(v1::Hello {
            version_major: 1,
            version_minor: 0,
            build: "0123456789abcdef".to_owned(),
            max_frame_to_helper: MAX_FRAME_TO_HELPER,
            max_frame_from_helper: MAX_FRAME_FROM_HELPER,
            pid: 4242,
            process_name: b"kensa-helper".to_vec(),
            fd4_closed: true,
            host_path_check: v1::HostPathCheck::Same.into(),
            version: "0.0.1".to_owned(),
            capabilities: Some(v1::Capabilities {
                sandboxed: false,
                euid: 1000,
                cgroup_v2: true,
                cgroup_user_subtree: b"/user.slice/user-1000.slice/user@1000.service".to_vec(),
                cgroup_controllers: vec![b"cpu".to_vec(), b"memory".to_vec(), b"pids".to_vec()],
                hidepid: false,
                pidfd: true,
                userdb: true,
                system_bus: true,
                user_bus: true,
                journalctl: true,
                udevadm: true,
                pkexec: false,
                page_size: 4096,
                user_hz: 100,
                cpus_possible: 16,
                cpus_online: 16,
                boot_time: 1_700_000_000,
                kernel_release: b"6.12.0-example".to_vec(),
            }),
        })),
    }
}

fn configure() -> Envelope {
    Envelope {
        body: Some(Body::Configure(v1::Configure {
            interval_ms: 1000,
            profile: v1::Profile::Foreground.into(),
            process_columns: vec![
                v1::Column::Cpu.into(),
                v1::Column::Memory.into(),
                v1::Column::State.into(),
            ],
            locale: "it".to_owned(),
        })),
    }
}

fn ack() -> Envelope {
    Envelope {
        body: Some(Body::Ack(v1::Ack { seq: 2 })),
    }
}

fn sample(sample: v1::Sample) -> Envelope {
    Envelope {
        body: Some(Body::Sample(sample)),
    }
}

/// The frames whose bytes come from code
fn coded_frames() -> Vec<(&'static str, Envelope)> {
    let (first, second) = small_tables();
    vec![
        ("hello", hello()),
        ("configure", configure()),
        ("ack", ack()),
        (
            "sample-small-first",
            sample(build_sample(header(1), &first, None)),
        ),
        (
            "sample-small-steady",
            sample(build_sample(header(2), &second, Some(&first))),
        ),
    ]
}

const RECORDED: [&str; 2] = ["sample-host-first", "sample-host-steady"];

fn golden_dir() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol/golden")
}

fn updating() -> bool {
    std::env::var_os("KENSA_UPDATE_GOLDEN").is_some_and(|value| !value.is_empty() && value != "0")
}

macro_rules! line {
    ($out:expr, $($arg:tt)*) => {{
        let _ = writeln!($out, $($arg)*);
    }};
}

fn text(bytes: &[u8]) -> String {
    let mut out = String::from("\"");
    for &b in bytes {
        match b {
            b' '..=b'~' if b != b'"' && b != b'\\' => out.push(char::from(b)),
            _ => {
                let _ = write!(out, "\\x{b:02x}");
            }
        }
    }
    out.push('"');
    out
}

fn list<T: std::fmt::Display>(items: &[T]) -> String {
    let parts: Vec<String> = items.iter().map(ToString::to_string).collect();
    format!("[{}]", parts.join(","))
}

/// The text rendering of an envelope; the C++ test of the golden frames renders the same way and compares
pub fn render(envelope: &Envelope) -> String {
    let mut out = String::new();
    match &envelope.body {
        None => line!(out, "empty"),
        Some(Body::Hello(h)) => {
            line!(
                out,
                "hello version={}.{} version_string={} build={} max_frame_to_helper={} max_frame_from_helper={} pid={} process_name={} fd4_closed={} host_path_check={}",
                h.version_major,
                h.version_minor,
                text(h.version.as_bytes()),
                text(h.build.as_bytes()),
                h.max_frame_to_helper,
                h.max_frame_from_helper,
                h.pid,
                text(&h.process_name),
                u8::from(h.fd4_closed),
                h.host_path_check
            );
            if let Some(c) = &h.capabilities {
                let controllers: Vec<String> =
                    c.cgroup_controllers.iter().map(|b| text(b)).collect();
                line!(
                    out,
                    "capabilities sandboxed={} euid={} cgroup_v2={} cgroup_user_subtree={} cgroup_controllers=[{}] hidepid={} pidfd={} userdb={} system_bus={} user_bus={} journalctl={} udevadm={} pkexec={} page_size={} user_hz={} cpus_possible={} cpus_online={} boot_time={} kernel_release={}",
                    u8::from(c.sandboxed),
                    c.euid,
                    u8::from(c.cgroup_v2),
                    text(&c.cgroup_user_subtree),
                    controllers.join(","),
                    u8::from(c.hidepid),
                    u8::from(c.pidfd),
                    u8::from(c.userdb),
                    u8::from(c.system_bus),
                    u8::from(c.user_bus),
                    u8::from(c.journalctl),
                    u8::from(c.udevadm),
                    u8::from(c.pkexec),
                    c.page_size,
                    c.user_hz,
                    c.cpus_possible,
                    c.cpus_online,
                    c.boot_time,
                    text(&c.kernel_release)
                );
            }
        }
        Some(Body::Configure(c)) => line!(
            out,
            "configure interval_ms={} profile={} process_columns={} locale={}",
            c.interval_ms,
            c.profile,
            list(&c.process_columns),
            text(c.locale.as_bytes())
        ),
        Some(Body::Ack(a)) => line!(out, "ack seq={}", a.seq),
        Some(Body::Sample(s)) => render_sample(&mut out, s),
    }
    out
}

fn render_sample(out: &mut String, s: &v1::Sample) {
    line!(
        out,
        "sample seq={} monotonic_ns={} skipped={}",
        s.seq,
        s.monotonic_ns,
        s.skipped
    );
    if let Some(sys) = &s.system {
        line!(
            out,
            "system cpu_total_permille={} cpu_kernel_permille={} cpu_core_permille={} cpu_core_kernel_permille={} load1_centi={} load5_centi={} load15_centi={} tasks_running={} tasks_total={}",
            sys.cpu_total_permille,
            sys.cpu_kernel_permille,
            list(&sys.cpu_core_permille),
            list(&sys.cpu_core_kernel_permille),
            sys.load1_centi,
            sys.load5_centi,
            sys.load15_centi,
            sys.tasks_running,
            sys.tasks_total
        );
        if let Some(m) = &sys.memory {
            line!(
                out,
                "memory total_kib={} free_kib={} available_kib={} buffers_kib={} cached_kib={} shmem_kib={} swap_total_kib={} swap_free_kib={}",
                m.total_kib,
                m.free_kib,
                m.available_kib,
                m.buffers_kib,
                m.cached_kib,
                m.shmem_kib,
                m.swap_total_kib,
                m.swap_free_kib
            );
        }
    }
    for u in &s.users {
        line!(out, "user uid={} name={}", u.uid, text(&u.name));
    }
    for a in &s.apps {
        line!(
            out,
            "app slot={} app_id={} desktop_id={} name={} icon_name={}",
            a.slot,
            text(&a.app_id),
            text(&a.desktop_id),
            text(&a.name),
            text(&a.icon_name)
        );
    }
    if !s.gone.is_empty() {
        line!(out, "gone slots={}", list(&s.gone));
    }
    for p in &s.new_processes {
        line!(
            out,
            "new slot={} pid={} start_time={} ppid={} uid={} kernel_thread={} app_slot={} comm={} cmdline={} exe={} cgroup={}",
            p.slot,
            p.pid,
            p.start_time,
            p.ppid,
            p.uid,
            u8::from(p.kernel_thread),
            p.app_slot,
            text(&p.comm),
            text(&p.cmdline),
            text(&p.exe),
            text(&p.cgroup)
        );
    }
    if let Some(c) = &s.columns {
        render_columns(out, c);
    }
}

fn render_columns(out: &mut String, c: &v1::Columns) {
    let rows = c.slot.len();
    line!(out, "columns rows={rows}");
    let lengths = [
        c.cpu_permille.len(),
        c.rss_kib.len(),
        c.swap_kib.len(),
        c.io_read_bps.len(),
        c.io_write_bps.len(),
        c.threads.len(),
        c.state.len(),
        c.nice.len(),
        c.gpu_engine_ns.len(),
    ];
    if lengths.iter().any(|&len| len != 0 && len != rows) {
        line!(out, "columns_invalid");
        return;
    }
    for i in 0..rows {
        let mut row = format!("row slot={}", c.slot[i]);
        if let Some(v) = c.cpu_permille.get(i) {
            let _ = write!(row, " cpu_permille={v}");
        }
        if let Some(v) = c.rss_kib.get(i) {
            let _ = write!(row, " rss_kib={v}");
        }
        if let Some(v) = c.swap_kib.get(i) {
            let _ = write!(row, " swap_kib={v}");
        }
        if let Some(v) = c.io_read_bps.get(i) {
            let _ = write!(row, " io_read_bps={v}");
        }
        if let Some(v) = c.io_write_bps.get(i) {
            let _ = write!(row, " io_write_bps={v}");
        }
        if let Some(v) = c.threads.get(i) {
            let _ = write!(row, " threads={v}");
        }
        if let Some(v) = c.state.get(i) {
            let _ = write!(row, " state={}", text(&[*v]));
        }
        if let Some(v) = c.nice.get(i) {
            let _ = write!(row, " nice={v}");
        }
        if let Some(v) = c.gpu_engine_ns.get(i) {
            let _ = write!(row, " gpu_engine_ns={v}");
        }
        line!(out, "{row}");
    }
}

fn unhex(s: &str) -> Vec<u8> {
    (0..s.len() / 2)
        .filter_map(|i| {
            s.get(2 * i..2 * i + 2)
                .and_then(|pair| u8::from_str_radix(pair, 16).ok())
        })
        .collect()
}

fn numbers<T: std::str::FromStr>(csv: &str) -> Vec<T> {
    csv.split(',').filter_map(|v| v.parse().ok()).collect()
}

/// A recording of a host, already redacted: `name.tsv` has one row per process, tab separated (the word row, slot, pid, start time, ppid, uid, kernel thread 0 or 1, CPU per mille, resident and swap KiB, I/O read and write bytes per second, threads, state character, nice, then comm, cmdline, exe and cgroup as hex), and `name.sys` has the lines cpu (total and kernel per mille), cores (two comma lists), mem (eight KiB values in the order of the `Memory` fields) and load (three load averages times 100, running and total tasks)
fn load_recording(dir: &std::path::Path, name: &str) -> Table {
    let rows = fs::read_to_string(dir.join(format!("{name}.tsv"))).unwrap();
    let mut processes = Vec::new();
    let mut uids = std::collections::BTreeSet::new();
    for line in rows.lines().filter(|l| !l.is_empty()) {
        let f: Vec<&str> = line.split('\t').collect();
        assert_eq!(f.len(), 19, "{line}");
        let uid: u32 = f[5].parse().unwrap();
        uids.insert(uid);
        processes.push(Process {
            slot: f[1].parse().unwrap(),
            pid: f[2].parse().unwrap(),
            start_time: f[3].parse().unwrap(),
            ppid: f[4].parse().unwrap(),
            uid,
            kernel_thread: f[6] == "1",
            cpu_permille: f[7].parse().unwrap(),
            rss_kib: f[8].parse().unwrap(),
            swap_kib: f[9].parse().unwrap(),
            io_read_bps: f[10].parse().unwrap(),
            io_write_bps: f[11].parse().unwrap(),
            threads: f[12].parse().unwrap(),
            state: f[13].bytes().next().unwrap(),
            nice: f[14].parse().unwrap(),
            comm: unhex(f[15]),
            cmdline: unhex(f[16]),
            exe: unhex(f[17]),
            cgroup: unhex(f[18]),
            app_slot: 0,
            gpu_engine_ns: 0,
        });
    }
    let sys = fs::read_to_string(dir.join(format!("{name}.sys"))).unwrap();
    let mut system = v1::System::default();
    let mut memory = v1::Memory::default();
    for line in sys.lines() {
        let f: Vec<&str> = line.split('\t').collect();
        match f[0] {
            "cpu" => {
                system.cpu_total_permille = f[1].parse().unwrap();
                system.cpu_kernel_permille = f[2].parse().unwrap();
            }
            "cores" => {
                system.cpu_core_permille = numbers(f[1]);
                system.cpu_core_kernel_permille = numbers(f[2]);
            }
            "mem" => {
                let m: Vec<u64> = f[1..].iter().map(|v| v.parse().unwrap()).collect();
                memory = v1::Memory {
                    total_kib: m[0],
                    free_kib: m[1],
                    available_kib: m[2],
                    buffers_kib: m[3],
                    cached_kib: m[4],
                    shmem_kib: m[5],
                    swap_total_kib: m[6],
                    swap_free_kib: m[7],
                };
            }
            "load" => {
                system.load1_centi = f[1].parse().unwrap();
                system.load5_centi = f[2].parse().unwrap();
                system.load15_centi = f[3].parse().unwrap();
                system.tasks_running = f[4].parse().unwrap();
                system.tasks_total = f[5].parse().unwrap();
            }
            other => panic!("unknown system line {other}"),
        }
    }
    system.memory = Some(memory);
    Table {
        system: Some(system),
        users: uids
            .into_iter()
            .map(|uid| {
                user(
                    uid,
                    &if uid == 0 {
                        "root".to_owned()
                    } else {
                        format!("user{uid}")
                    },
                )
            })
            .collect(),
        apps: Vec::new(),
        processes,
    }
}

fn write_golden(name: &str, envelope: &Envelope) {
    let dir = golden_dir();
    fs::create_dir_all(&dir).unwrap();
    fs::write(
        dir.join(format!("{name}.bin")),
        encode_frame(envelope, MAX_FRAME_FROM_HELPER).unwrap(),
    )
    .unwrap();
    fs::write(dir.join(format!("{name}.txt")), render(envelope)).unwrap();
}

fn read_golden(name: &str) -> (Vec<u8>, Envelope, String) {
    let dir = golden_dir();
    let bytes = fs::read(dir.join(format!("{name}.bin"))).unwrap();
    let envelope = read_frame(&mut bytes.as_slice(), MAX_FRAME_FROM_HELPER)
        .unwrap()
        .unwrap();
    let text = fs::read_to_string(dir.join(format!("{name}.txt"))).unwrap();
    (bytes, envelope, text)
}

#[test]
fn coded_golden_frames_match_the_code() {
    for (name, envelope) in coded_frames() {
        if updating() {
            write_golden(name, &envelope);
        }
        let (bytes, decoded, text) = read_golden(name);
        assert_eq!(
            bytes,
            encode_frame(&envelope, MAX_FRAME_FROM_HELPER).unwrap(),
            "{name}: bytes"
        );
        assert_eq!(decoded, envelope, "{name}: decoded");
        assert_eq!(text, render(&decoded), "{name}: text");
    }
}

#[test]
fn recorded_golden_frames_decode_to_their_text_and_encode_back() {
    if let (true, Some(dir)) = (updating(), std::env::var_os("KENSA_RECORDED_DIR")) {
        let dir = PathBuf::from(dir);
        let first = load_recording(&dir, "t0");
        let second = load_recording(&dir, "t1");
        write_golden(RECORDED[0], &sample(build_sample(header(1), &first, None)));
        write_golden(
            RECORDED[1],
            &sample(build_sample(header(2), &second, Some(&first))),
        );
    }
    for name in RECORDED {
        let (bytes, envelope, text) = read_golden(name);
        assert_eq!(text, render(&envelope), "{name}: text");
        assert_eq!(
            bytes,
            encode_frame(&envelope, MAX_FRAME_FROM_HELPER).unwrap(),
            "{name}: bytes"
        );
    }
}

#[test]
fn the_sizes_of_a_thousand_synthetic_processes() {
    let first = synthetic(1000, 0);
    let second = synthetic(1000, 1);
    let first_frame = encode_frame(
        &sample(build_sample(header(1), &first, None)),
        MAX_FRAME_FROM_HELPER,
    )
    .unwrap();
    let steady = encode_frame(
        &sample(build_sample(header(2), &second, Some(&first))),
        MAX_FRAME_FROM_HELPER,
    )
    .unwrap();
    eprintln!(
        "synthetic 1000 processes: first {} bytes, steady {} bytes",
        first_frame.len(),
        steady.len()
    );
    assert!(steady.len() < first_frame.len() / 4);
    assert!(first_frame.len() < MAX_FRAME_FROM_HELPER as usize);
}

#[test]
fn the_recorded_frames_keep_their_redaction() {
    const KEPT: [&str; 8] = [
        "-.slice",
        "system.slice",
        "user.slice",
        "app.slice",
        "session.slice",
        "background.slice",
        "init.scope",
        "machine.slice",
    ];
    let numbered = |text: &str, prefix: &str, suffix: &str| {
        text.strip_prefix(prefix)
            .and_then(|rest| rest.strip_suffix(suffix))
            .is_some_and(|number| !number.is_empty() && number.bytes().all(|b| b.is_ascii_digit()))
    };
    for name in RECORDED {
        let (_, envelope, _) = read_golden(name);
        let Some(Body::Sample(sample)) = envelope.body else {
            panic!("{name} is not a sample");
        };
        // The messages name a position, never the value: a user name that slipped through the redaction must not reach a log
        for (index, user) in sample.users.iter().enumerate() {
            let user_name = String::from_utf8_lossy(&user.name);
            assert!(
                user_name == "root" || numbered(&user_name, "user", ""),
                "{name}: user {index} is not redacted"
            );
        }
        for p in &sample.new_processes {
            assert!(
                p.uid <= 1000,
                "{name}: the uid of slot {} is above 1000",
                p.slot
            );
            let comm = String::from_utf8_lossy(&p.comm).into_owned();
            let own = format!("/usr/bin/{comm}");
            assert!(p.exe.is_empty() || p.exe == own.as_bytes(), "exe of {comm}");
            let mut arguments = p.cmdline.split(|&b| b == 0);
            if !p.cmdline.is_empty() {
                assert_eq!(arguments.next(), Some(own.as_bytes()), "argv0 of {comm}");
                for argument in arguments.filter(|a| !a.is_empty()) {
                    assert!(argument.iter().all(|&b| b == b'x'), "an argument of {comm}");
                }
            }
            let cgroup = String::from_utf8_lossy(&p.cgroup).into_owned();
            for component in cgroup.split('/').filter(|c| !c.is_empty()) {
                let unit = component
                    .rsplit_once('.')
                    .is_some_and(|(stem, _)| numbered(stem, "unit-", ""));
                assert!(
                    unit || KEPT.contains(&component)
                        || component == "user-1000.slice"
                        || component == "user@1000.service",
                    "cgroup component {component}"
                );
            }
        }
    }
}
