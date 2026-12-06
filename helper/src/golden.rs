// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

//! Golden frames of `protocol/golden/`, which the C++ tests decode too: `KENSA_UPDATE_GOLDEN=1 cargo test golden` rewrites the frames built from code, and with `KENSA_RECORDED_DIR` set it also rebuilds the recorded ones from the folder's `t0` and `t1` files (see `load_recording`); without it the recorded frames are only verified. The text of a frame comes from a renderer that walks its bytes with the descriptor set of the schema, so a schema change needs no change here

use std::collections::{BTreeSet, HashMap};
use std::fmt::Write as _;
use std::fs;
use std::path::PathBuf;
use std::sync::OnceLock;

use prost::Message;
use prost_types::field_descriptor_proto::{Label, Type};
use prost_types::{DescriptorProto, EnumDescriptorProto, FileDescriptorSet};

use crate::frame::{MAX_FRAME_FROM_HELPER, encode_frame, read_frame};
use crate::sample::{
    ColumnSet, Config, Devices, Header, Mode, Process, SampleBuilder, Strings, Table, Text,
};
use crate::v1::{self, Envelope, envelope::Body};
use crate::{SCHEMA_ID, fnv1a64, limits};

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

pub fn config() -> Config {
    Config {
        mode: Mode::Foreground,
        columns: ColumnSet::ALL,
        own_uid: 1000,
    }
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
                pid: 1000 + i,
                start_time: 100 + id,
                ppid: if i == 0 { 0 } else { 1 },
                uid: if i % 7 == 0 { 0 } else { 1000 },
                kernel_thread: false,
                text: Text::Present(Strings::new(
                    cmdline,
                    format!("/usr/bin/{name}").into_bytes(),
                    format!("/user.slice/user-1000.slice/app-{i}.scope").into_bytes(),
                )),
                comm: name.into_bytes(),
                app_slot: 0,
                cpu_permille: if r % 10 < 3 {
                    ((r >> 8) % 300) as u32
                } else {
                    0
                },
                private_kib: 1000
                    + id * 13
                    + if r.is_multiple_of(5) {
                        (r >> 16) % 500
                    } else {
                        0
                    },
                swap_kib: 0,
                io: (i % 7 != 0).then_some((
                    if r.is_multiple_of(20) {
                        (r >> 24) % 100_000
                    } else {
                        0
                    },
                    0,
                )),
                threads: 1 + (id % 5) as u32,
                state: b'S',
                nice: 0,
                gpu_busy_permille: None,
            }
        })
        .collect();
    Table {
        system: Some(system(4)),
        users: vec![user(0, "root"), user(1000, "user1000")],
        apps: Vec::new(),
        processes,
        devices: Devices::default(),
    }
}

fn user(uid: u32, name: &str) -> v1::User {
    v1::User {
        uid,
        name: name.as_bytes().to_vec(),
    }
}

pub fn system(cores: u32) -> v1::System {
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
            ..v1::Memory::default()
        }),
        load1_centi: 150,
        load5_centi: 120,
        load15_centi: 90,
        threads_running: 2,
        threads_total: 410,
        cpu_core_khz: (0..cores).map(|c| 800_000 + c * 400_000).collect(),
        processes: 190,
        file_handles: 5120,
        uptime_ms: 3_600_000,
        ..v1::System::default()
    }
}

fn strings(cmdline: &[u8], exe: &[u8], cgroup: &[u8]) -> Text {
    Text::Present(Strings::new(
        cmdline.to_vec(),
        exe.to_vec(),
        cgroup.to_vec(),
    ))
}

#[allow(clippy::too_many_arguments)]
fn proc(
    pid: u32,
    name: &[u8],
    cmdline: &[u8],
    uid: u32,
    kernel_thread: bool,
    cpu: u32,
    state: u8,
) -> Process {
    let (exe, cgroup) = if kernel_thread {
        (Vec::new(), b"/".to_vec())
    } else {
        (
            [b"/usr/bin/".as_slice(), name].concat(),
            b"/user.slice/user-1000.slice/session-1.scope".to_vec(),
        )
    };
    Process {
        pid,
        start_time: 5000 + u64::from(pid),
        ppid: if kernel_thread { 2 } else { 1 },
        uid,
        kernel_thread,
        comm: name.to_vec(),
        text: strings(cmdline, &exe, &cgroup),
        app_slot: 0,
        cpu_permille: cpu,
        private_kib: 2000 + u64::from(pid),
        swap_kib: u64::from(pid % 3) * 100,
        io: (uid == 1000).then_some((u64::from(cpu) * 1024, 0)),
        threads: 1 + pid % 4,
        state,
        nice: if kernel_thread {
            -20
        } else {
            i32::from(uid == 1000) * 5 - 5
        },
        gpu_busy_permille: (name == b"player").then_some(250),
    }
}

fn app(slot: u32, id: &str, name: &str, icon_name: &str, icon_file: bool) -> v1::App {
    v1::App {
        slot,
        app_id: id.as_bytes().to_vec(),
        desktop_id: format!("{id}.desktop").into_bytes(),
        name: name.as_bytes().to_vec(),
        icon_name: icon_name.as_bytes().to_vec(),
        icon_file,
    }
}

/// Two consecutive tables with the awkward bytes of real hosts (NUL, quote, backslash, newline, invalid UTF-8): a slot freed and reused, a parent that changes, an exec that brings text, one that leaves it pending and one that makes it unavailable, text that arrives for a row sent as pending, and an app whose last process leaves
pub fn small_tables() -> (Table, Table) {
    let mut first = Table {
        system: Some(system(4)),
        users: vec![user(0, "root"), user(1000, "user1000")],
        apps: vec![
            app(
                1,
                "org.example.Editor",
                "Example \u{e8}ditor",
                "accessories-text-editor",
                false,
            ),
            app(2, "org.example.Player", "Player", "", true),
        ],
        processes: vec![
            proc(
                1,
                b"systemd",
                b"/usr/lib/systemd/systemd\0--user\0",
                0,
                false,
                3,
                b'S',
            ),
            proc(2, b"kthreadd", b"", 0, true, 0, b'S'),
            proc(
                300,
                b"we\"ird\\na\xffme",
                b"/usr/bin/we\"ird\0line\nbreak\0\xff\xfe\0",
                1000,
                false,
                120,
                b'R',
            ),
            proc(301, b"bash", b"-bash\0", 1000, false, 0, b'S'),
            proc(302, b"sleep", b"sleep\x00100\0", 1000, false, 0, b'D'),
            proc(303, b"player", b"player\0--loop\0", 1000, false, 90, b'S'),
            proc(304, b"worker", b"worker\0", 1000, false, 4, b'S'),
            proc(305, b"launcher", b"launcher\0", 1000, false, 0, b'S'),
            proc(306, b"wrapper", b"wrapper\0", 1000, false, 0, b'S'),
            proc(307, b"ghost", b"ghost\0", 1000, false, 0, b'S'),
            proc(308, b"child", b"child\0", 1000, false, 0, b'S'),
        ],
        devices: Devices::default(),
    };
    for (pid, app_slot) in [(300, 1), (302, 2), (303, 2)] {
        if let Some(p) = first.processes.iter_mut().find(|p| p.pid == pid) {
            p.app_slot = app_slot;
        }
    }
    if let Some(p) = first.processes.iter_mut().find(|p| p.pid == 304) {
        p.text = Text::Pending;
    }
    if let Some(p) = first.processes.iter_mut().find(|p| p.pid == 308) {
        p.ppid = 301;
    }

    let mut second = first.clone();
    if let Some(system) = second.system.as_mut() {
        system.cpu_total_permille = 480;
        system.load1_centi = 175;
    }
    second.apps.retain(|app| app.slot == 1);
    second
        .processes
        .retain(|p| ![300, 302, 303].contains(&p.pid));
    second.processes.push(proc(
        900,
        b"python3",
        b"python3\0script.py\0",
        1000,
        false,
        250,
        b'R',
    ));
    if let Some(p) = second.processes.last_mut() {
        p.app_slot = 1;
    }
    second
        .processes
        .push(proc(901, b"tail", b"tail\0-f\0log\0", 1000, false, 1, b'S'));
    for p in &mut second.processes {
        match p.pid {
            1 => {
                p.cpu_permille = 12;
                p.private_kib += 40;
            }
            // delivered text of a row that went out pending
            304 => {
                p.text = strings(
                    b"worker\0--queue\0",
                    b"/usr/bin/worker",
                    b"/user.slice/w.scope",
                )
            }
            // an exec that keeps the identity and brings its text
            305 => {
                p.comm = b"editor".to_vec();
                p.text = strings(
                    b"editor\0notes.txt\0",
                    b"/usr/bin/editor",
                    b"/user.slice/e.scope",
                );
            }
            // an exec whose text is not read yet
            306 => {
                p.comm = b"python3".to_vec();
                p.text = Text::Pending;
            }
            307 => p.text = Text::Unavailable,
            // reparented, text as it was
            308 => p.ppid = 1,
            _ => {}
        }
    }
    (first, second)
}

pub fn devices_first() -> Devices {
    Devices {
        cpu: Some(v1::CpuInfo {
            model_name: b"Example CPU 9000".to_vec(),
            online: vec![0, 1, 2, 3],
            sockets: 1,
            cores: 4,
            base_khz: 2_400_000,
            caches: vec![
                v1::Cache {
                    level: 1,
                    r#type: v1::CacheType::Data.into(),
                    size_kib: 128,
                },
                v1::Cache {
                    level: 3,
                    r#type: v1::CacheType::Unified.into(),
                    size_kib: 16_384,
                },
            ],
            virtualization: true,
            kvm: true,
        }),
        disks: vec![
            v1::DiskInfo {
                id: 1,
                name: b"nvme0n1".to_vec(),
                model: b"Example NVMe 1TB".to_vec(),
                capacity_bytes: 1_000_204_886_016,
                rotational: false,
                bus: v1::DiskBus::Nvme.into(),
                removable: false,
                has_swap: true,
            },
            v1::DiskInfo {
                id: 2,
                name: b"sda".to_vec(),
                model: b"Example Stick".to_vec(),
                capacity_bytes: 31_914_983_424,
                rotational: false,
                bus: v1::DiskBus::Usb.into(),
                removable: true,
                has_swap: false,
            },
        ],
        nets: vec![
            v1::NetInfo {
                id: 1,
                name: b"lo".to_vec(),
                kind: v1::NetKind::Loopback.into(),
                up: true,
                carrier: true,
                addresses: vec![v1::Address {
                    address: vec![127, 0, 0, 1],
                    prefix: 8,
                }],
                ..v1::NetInfo::default()
            },
            v1::NetInfo {
                id: 3,
                name: b"wlan0".to_vec(),
                kind: v1::NetKind::Wifi.into(),
                up: true,
                carrier: true,
                speed_mbps: 866,
                addresses: vec![
                    v1::Address {
                        address: vec![192, 0, 2, 7],
                        prefix: 24,
                    },
                    v1::Address {
                        address: vec![0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 7],
                        prefix: 64,
                    },
                ],
                bus: v1::HardwareBus::Pci.into(),
                vendor_id: 0x8086,
                product_id: 0x2725,
            },
        ],
        gpus: vec![v1::GpuInfo {
            id: 1,
            pci_address: b"0000:03:00.0".to_vec(),
            card: b"card1".to_vec(),
            driver: b"amdgpu".to_vec(),
            bus: v1::HardwareBus::Pci.into(),
            vendor_id: 0x1002,
            product_id: 0x73bf,
            vram_total_bytes: 17_163_091_968,
            gtt_total_bytes: 33_554_432_000,
        }],
    }
}

/// The devices of `devices_first` a moment later: the stick is gone, a network adapter went down and another appeared
pub fn devices_change() -> Devices {
    let mut devices = devices_first();
    devices.disks.retain(|d| d.id == 1);
    if let Some(wifi) = devices.nets.iter_mut().find(|n| n.id == 3) {
        wifi.up = false;
        wifi.carrier = false;
        wifi.addresses.clear();
    }
    devices.nets.push(v1::NetInfo {
        id: 4,
        name: b"tun0".to_vec(),
        kind: v1::NetKind::Tunnel.into(),
        up: true,
        carrier: true,
        ..v1::NetInfo::default()
    });
    devices
}

fn device_values(system: &mut v1::System, devices: &Devices) {
    system.disks = devices
        .disks
        .iter()
        .map(|d| v1::DiskValues {
            id: d.id,
            read_bps: 1_000_000 * u64::from(d.id),
            write_bps: 250_000,
            active_permille: 40 * d.id,
            response_us: 300,
        })
        .collect();
    system.nets = devices
        .nets
        .iter()
        .map(|n| v1::NetValues {
            id: n.id,
            rx_bps: 5000 * u64::from(n.id),
            tx_bps: 900,
        })
        .collect();
    system.gpus = devices
        .gpus
        .iter()
        .map(|g| v1::GpuValues {
            id: g.id,
            suspended: false,
            busy_permille: 130,
            vram_used_bytes: 2_147_483_648,
            gtt_used_bytes: 268_435_456,
            temperature_known: true,
            temperature_mc: 52_500,
        })
        .collect();
}

/// A table with no process and the devices of the moment
pub fn device_table(devices: Devices, cpu_total: u32) -> Table {
    let mut system = system(4);
    system.cpu_total_permille = cpu_total;
    device_values(&mut system, &devices);
    Table {
        system: Some(system),
        devices,
        ..Table::default()
    }
}

fn hello(sandboxed: bool) -> Envelope {
    Envelope {
        body: Some(Body::Hello(v1::Hello {
            version_major: 1,
            version_minor: 0,
            helper_version: "0.0.1".to_owned(),
            // fixed, so that an edit of the schema file does not change the frame
            schema_id: 0x0123_4567_89ab_cdef,
            limits: Some(limits::announced()),
            pid: 4242,
            process_name: b"kensa-helper".to_vec(),
            own_file: v1::OwnFile::Closed.into(),
            host_path_check: if sandboxed {
                v1::HostPathCheck::Unchecked
            } else {
                v1::HostPathCheck::Same
            }
            .into(),
            capabilities: Some(v1::Capabilities {
                sandboxed,
                euid: 1000,
                cgroup: v1::CgroupMode::Unified.into(),
                hidepid: false,
                pidfd: true,
                systemd: !sandboxed,
                system_bus: !sandboxed,
                user_bus: !sandboxed,
                userdb: !sandboxed,
                user_hz: 100,
                boot_time: 1_700_000_000,
                kernel_release: b"6.12.0-example".to_vec(),
                own_scope_known: !sandboxed,
            }),
        })),
    }
}

fn configure(paused: bool) -> Envelope {
    Envelope {
        body: Some(Body::Configure(v1::Configure {
            interval_ms: 1000,
            profile: v1::Profile::Foreground.into(),
            process_columns: vec![
                v1::Column::Cpu.into(),
                v1::Column::Memory.into(),
                v1::Column::Io.into(),
                v1::Column::State.into(),
            ],
            locale: "it_IT".to_owned(),
            paused,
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

fn request(id: u32, body: v1::request::Body) -> Envelope {
    Envelope {
        body: Some(Body::Request(v1::Request {
            id,
            body: Some(body),
        })),
    }
}

fn reply(id: u32, error: v1::Error, body: Option<v1::reply::Body>) -> Envelope {
    Envelope {
        body: Some(Body::Reply(v1::Reply {
            id,
            error: error.into(),
            body,
        })),
    }
}

fn event(body: v1::event::Body) -> Envelope {
    Envelope {
        body: Some(Body::Event(v1::Event { body: Some(body) })),
    }
}

fn unit(name: &str, description: &str, active: &str, sub: &str, main_pid: u32) -> v1::Unit {
    v1::Unit {
        name: name.as_bytes().to_vec(),
        description: description.as_bytes().to_vec(),
        load_state: b"loaded".to_vec(),
        active_state: active.as_bytes().to_vec(),
        sub_state: sub.as_bytes().to_vec(),
        main_pid,
    }
}

/// One frame of each request, reply and event the schema has
fn message_frames() -> Vec<(&'static str, Envelope)> {
    use v1::{Error, reply::Body as R, request::Body as Q};
    let key = |pid, start_time| v1::ProcessKey { pid, start_time };
    vec![
        (
            "request-signal-processes",
            request(
                1,
                Q::SignalProcesses(v1::SignalProcesses {
                    targets: vec![key(300, 5300), key(301, 5301)],
                    signal: v1::Signal::Term.into(),
                }),
            ),
        ),
        (
            "request-watch-units",
            request(
                2,
                Q::WatchUnits(v1::WatchUnits {
                    bus: v1::Bus::User.into(),
                    watch: true,
                }),
            ),
        ),
        (
            "request-unit-action",
            request(
                3,
                Q::UnitAction(v1::UnitAction {
                    bus: v1::Bus::User.into(),
                    unit: b"example.service".to_vec(),
                    verb: v1::UnitVerb::Restart.into(),
                }),
            ),
        ),
        (
            "request-list-mounts",
            request(
                4,
                Q::ListMounts(v1::ListMounts {
                    include_network: false,
                }),
            ),
        ),
        (
            "request-lookup-user",
            request(5, Q::LookupUser(v1::LookupUser { uid: 1001 })),
        ),
        ("request-capture", request(6, Q::Capture(v1::Capture {}))),
        (
            "request-get-icon",
            request(7, Q::GetIcon(v1::GetIcon { app_slot: 2 })),
        ),
        (
            "reply-signal-processes",
            reply(
                1,
                Error::None,
                Some(R::SignalProcesses(v1::SignalResult {
                    results: vec![
                        Error::None.into(),
                        Error::NoSuchProcess.into(),
                        Error::Protected.into(),
                    ],
                })),
            ),
        ),
        (
            "reply-signal-timeout",
            reply(
                8,
                Error::None,
                Some(R::SignalProcesses(v1::SignalResult {
                    results: vec![
                        Error::None.into(),
                        Error::None.into(),
                        Error::Timeout.into(),
                        Error::Timeout.into(),
                    ],
                })),
            ),
        ),
        ("reply-busy", reply(9, Error::Busy, None)),
        (
            "reply-mounts",
            reply(
                4,
                Error::None,
                Some(R::Mounts(v1::MountList {
                    mounts: vec![
                        v1::Mount {
                            disk_id: 1,
                            mount_point: b"/".to_vec(),
                            source: b"/dev/nvme0n1p2".to_vec(),
                            fs_type: b"btrfs".to_vec(),
                            size_bytes: 999_000_000_000,
                            free_bytes: 400_000_000_000,
                            available_bytes: 390_000_000_000,
                            ..v1::Mount::default()
                        },
                        v1::Mount {
                            mount_point: b"/mnt/share".to_vec(),
                            source: b"server:/share".to_vec(),
                            fs_type: b"nfs4".to_vec(),
                            network: true,
                            stat_skipped: true,
                            ..v1::Mount::default()
                        },
                    ],
                    truncated: true,
                })),
            ),
        ),
        (
            "reply-user",
            reply(
                5,
                Error::None,
                Some(R::User(v1::UserRecord {
                    uid: 1001,
                    json: br#"{"userName":"guest","uid":1001}"#.to_vec(),
                })),
            ),
        ),
        (
            "reply-capture",
            reply(
                6,
                Error::None,
                Some(R::Capture(v1::CaptureDone { total_bytes: 20480 })),
            ),
        ),
        (
            "reply-icon",
            reply(
                7,
                Error::None,
                Some(R::Icon(v1::IconData {
                    app_id: b"org.example.Player".to_vec(),
                    format: v1::IconFormat::Png.into(),
                    data: b"\x89PNG\r\n\x1a\n".to_vec(),
                })),
            ),
        ),
        (
            "event-units-reset-1",
            event(v1::event::Body::Units(v1::UnitsDelta {
                bus: v1::Bus::User.into(),
                reset: true,
                units: vec![
                    unit("a.service", "First", "active", "running", 700),
                    unit("b.service", "Second", "inactive", "dead", 0),
                ],
                removed: Vec::new(),
                complete: false,
            })),
        ),
        (
            "event-units-reset-2",
            event(v1::event::Body::Units(v1::UnitsDelta {
                bus: v1::Bus::User.into(),
                reset: false,
                units: vec![unit("c.service", "Third", "failed", "failed", 0)],
                removed: vec![b"gone.service".to_vec()],
                complete: true,
            })),
        ),
        (
            "event-capture-chunk",
            event(v1::event::Body::CaptureChunk(v1::CaptureChunk {
                request_id: 6,
                data: vec![b'x'; 512],
            })),
        ),
    ]
}

/// The frames whose bytes come from code
fn coded_frames() -> Vec<(&'static str, Envelope)> {
    let (first, second) = small_tables();
    let mut builder = SampleBuilder::default();
    let small_first = next(&mut builder, header(1), &first, &config());
    let small_steady = next(&mut builder, header(2), &second, &config());

    let mut devices = SampleBuilder::default();
    let columns = Config {
        columns: ColumnSet {
            cpu: true,
            memory: true,
            ..ColumnSet::default()
        },
        ..config()
    };
    let devices_one = next(
        &mut devices,
        header(1),
        &device_table(devices_first(), 120),
        &columns,
    );
    let devices_two = next(
        &mut devices,
        header(2),
        &device_table(devices_change(), 340),
        &columns,
    );
    let hidden = {
        let mut builder = SampleBuilder::default();
        let mut table = device_table(devices_first(), 77);
        table.processes = first.processes.clone();
        let config = Config {
            mode: Mode::Hidden,
            ..config()
        };
        next(&mut builder, header(3), &table, &config)
    };
    let heartbeat = {
        let mut builder = SampleBuilder::default();
        let config = Config {
            mode: Mode::Paused,
            ..config()
        };
        let mut header = header(4);
        header.skipped = 2;
        next(&mut builder, header, &second, &config)
    };

    let mut frames = vec![
        ("hello", hello(false)),
        ("hello-sandboxed", hello(true)),
        ("configure", configure(false)),
        ("configure-paused", configure(true)),
        ("ack", ack()),
        ("sample-small-first", sample(small_first)),
        ("sample-small-steady", sample(small_steady)),
        ("sample-hidden", sample(hidden)),
        ("sample-heartbeat", sample(heartbeat)),
        ("sample-devices-first", sample(devices_one)),
        ("sample-devices-change", sample(devices_two)),
    ];
    frames.extend(message_frames());
    frames
}

/// The sample for `table`, taken as sent
pub fn next(
    builder: &mut SampleBuilder,
    header: Header,
    table: &Table,
    config: &Config,
) -> v1::Sample {
    let built = builder.build(header, table, config);
    builder.commit(built)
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

/// Printable ASCII as it is, any other byte, the quote and the backslash as \xNN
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

struct Schema {
    messages: HashMap<String, DescriptorProto>,
    enums: HashMap<String, EnumDescriptorProto>,
}

fn schema() -> &'static Schema {
    static SCHEMA: OnceLock<Schema> = OnceLock::new();
    SCHEMA.get_or_init(|| {
        let bytes = include_bytes!(concat!(env!("OUT_DIR"), "/kensa.descriptor"));
        let set = FileDescriptorSet::decode(bytes.as_slice()).unwrap();
        let mut schema = Schema {
            messages: HashMap::new(),
            enums: HashMap::new(),
        };
        for file in set.file {
            let package = file.package().to_owned();
            for message in file.message_type {
                schema
                    .messages
                    .insert(format!(".{package}.{}", message.name()), message);
            }
            for e in file.enum_type {
                schema.enums.insert(format!(".{package}.{}", e.name()), e);
            }
        }
        schema
    })
}

enum Wire<'a> {
    Varint(u64),
    Fixed64(u64),
    Fixed32(u32),
    Len(&'a [u8]),
}

fn fields(mut bytes: &[u8]) -> Vec<(u32, Wire<'_>)> {
    let mut out = Vec::new();
    while !bytes.is_empty() {
        let tag = prost::encoding::decode_varint(&mut bytes).unwrap();
        let number = (tag >> 3) as u32;
        let wire = match tag & 7 {
            0 => Wire::Varint(prost::encoding::decode_varint(&mut bytes).unwrap()),
            1 => {
                let (head, rest) = bytes.split_at(8);
                bytes = rest;
                Wire::Fixed64(u64::from_le_bytes(head.try_into().unwrap()))
            }
            2 => {
                let len = prost::encoding::decode_varint(&mut bytes).unwrap() as usize;
                let (head, rest) = bytes.split_at(len);
                bytes = rest;
                Wire::Len(head)
            }
            5 => {
                let (head, rest) = bytes.split_at(4);
                bytes = rest;
                Wire::Fixed32(u32::from_le_bytes(head.try_into().unwrap()))
            }
            other => panic!("wire type {other}"),
        };
        out.push((number, wire));
    }
    out
}

fn scalar(kind: Type, type_name: &str, wire: &Wire<'_>) -> String {
    match (kind, wire) {
        (Type::Bytes | Type::String, Wire::Len(bytes)) => text(bytes),
        (Type::Bool, Wire::Varint(v)) => if *v == 0 { "false" } else { "true" }.to_owned(),
        (Type::Sint32, Wire::Varint(v)) => {
            let v = *v as u32;
            ((v >> 1) as i32 ^ -((v & 1) as i32)).to_string()
        }
        (Type::Sint64, Wire::Varint(v)) => ((*v >> 1) as i64 ^ -((*v & 1) as i64)).to_string(),
        (Type::Int32, Wire::Varint(v)) => (*v as i64 as i32).to_string(),
        (Type::Int64, Wire::Varint(v)) => (*v as i64).to_string(),
        (Type::Enum, Wire::Varint(v)) => schema()
            .enums
            .get(type_name)
            .and_then(|e| {
                e.value
                    .iter()
                    .find(|value| i64::from(value.number()) == *v as i64 as i32 as i64)
            })
            .map_or_else(|| v.to_string(), |value| value.name().to_owned()),
        (Type::Float, Wire::Fixed32(v)) => f32::from_bits(*v).to_string(),
        (Type::Double, Wire::Fixed64(v)) => f64::from_bits(*v).to_string(),
        (_, Wire::Varint(v) | Wire::Fixed64(v)) => v.to_string(),
        (_, Wire::Fixed32(v)) => v.to_string(),
        (_, Wire::Len(bytes)) => text(bytes),
    }
}

/// The elements of a repeated scalar field: a packed run or one element
fn elements(kind: Type, type_name: &str, wire: &Wire<'_>) -> Vec<String> {
    let &Wire::Len(mut bytes) = wire else {
        return vec![scalar(kind, type_name, wire)];
    };
    match kind {
        Type::Bytes | Type::String => vec![text(bytes)],
        Type::Fixed32 | Type::Sfixed32 | Type::Float => bytes
            .chunks(4)
            .map(|c| {
                scalar(
                    kind,
                    type_name,
                    &Wire::Fixed32(u32::from_le_bytes(c.try_into().unwrap())),
                )
            })
            .collect(),
        Type::Fixed64 | Type::Sfixed64 | Type::Double => bytes
            .chunks(8)
            .map(|c| {
                scalar(
                    kind,
                    type_name,
                    &Wire::Fixed64(u64::from_le_bytes(c.try_into().unwrap())),
                )
            })
            .collect(),
        _ => {
            let mut out = Vec::new();
            while !bytes.is_empty() {
                let v = prost::encoding::decode_varint(&mut bytes).unwrap();
                out.push(scalar(kind, type_name, &Wire::Varint(v)));
            }
            out
        }
    }
}

/// One message as lines: its scalar fields on the first line, in the order of the wire, a repeated scalar as a list, then each message field as a line of its own, indented
fn render_message(out: &mut String, type_name: &str, label: &str, bytes: &[u8], depth: usize) {
    let Some(message) = schema().messages.get(type_name) else {
        panic!("{type_name} is not in the schema")
    };
    let mut order = Vec::new();
    let mut by_number: HashMap<u32, Vec<Wire<'_>>> = HashMap::new();
    for (number, wire) in fields(bytes) {
        if !by_number.contains_key(&number) {
            order.push(number);
        }
        by_number.entry(number).or_default().push(wire);
    }
    let mut scalars = String::new();
    let mut children = Vec::new();
    for number in order {
        let Some(wires) = by_number.remove(&number) else {
            continue;
        };
        let Some(field) = message.field.iter().find(|f| f.number() as u32 == number) else {
            let _ = write!(scalars, " ?{number}={}", wires.len());
            continue;
        };
        let kind = field.r#type();
        if kind == Type::Message {
            for wire in wires {
                if let Wire::Len(body) = wire {
                    children.push((field.name().to_owned(), field.type_name().to_owned(), body));
                }
            }
        } else if field.label() == Label::Repeated {
            let all: Vec<String> = wires
                .iter()
                .flat_map(|wire| elements(kind, field.type_name(), wire))
                .collect();
            let _ = write!(scalars, " {}=[{}]", field.name(), all.join(","));
        } else if let Some(wire) = wires.last() {
            let _ = write!(
                scalars,
                " {}={}",
                field.name(),
                scalar(kind, field.type_name(), wire)
            );
        }
    }
    line!(out, "{}{label}{scalars}", "  ".repeat(depth));
    for (name, child_type, body) in children {
        render_message(out, &child_type, &name, body, depth + 1);
    }
}

/// The text of the frame whose envelope is `body`
pub fn render_bytes(body: &[u8]) -> String {
    let mut out = String::new();
    render_message(&mut out, ".kensa.v1.Envelope", "envelope", body, 0);
    out
}

pub fn render(envelope: &Envelope) -> String {
    render_bytes(&envelope.encode_to_vec())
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

/// A recording of a host, already redacted: `name.tsv` has one row per process, tab separated (the word row, slot, pid, start time, ppid, uid, kernel thread 0 or 1, CPU per mille, private and swap KiB (the recorded resident size stands in for the private one), I/O read and write bytes per second, threads, state character, nice, then comm, cmdline, exe and cgroup as hex; the I/O values count only for the user's own processes, uid 1000, which are the ones the scanner reads them for), and `name.sys` has the lines cpu (total and kernel per mille), cores (two comma lists), mem (eight KiB values in the order of the `Memory` fields) and load (three load averages times 100, running and total threads)
fn load_recording(dir: &std::path::Path, name: &str) -> Table {
    let rows = fs::read_to_string(dir.join(format!("{name}.tsv"))).unwrap();
    let mut processes = Vec::new();
    let mut uids = BTreeSet::new();
    for line in rows.lines().filter(|l| !l.is_empty()) {
        let f: Vec<&str> = line.split('\t').collect();
        assert_eq!(f.len(), 19, "{line}");
        let uid: u32 = f[5].parse().unwrap();
        let kernel_thread = f[6] == "1";
        uids.insert(uid);
        processes.push(Process {
            pid: f[2].parse().unwrap(),
            start_time: f[3].parse().unwrap(),
            ppid: f[4].parse().unwrap(),
            uid,
            kernel_thread,
            cpu_permille: f[7].parse().unwrap(),
            private_kib: f[8].parse().unwrap(),
            swap_kib: f[9].parse().unwrap(),
            io: (uid == 1000 && !kernel_thread)
                .then(|| (f[10].parse().unwrap(), f[11].parse().unwrap())),
            threads: f[12].parse().unwrap(),
            state: f[13].bytes().next().unwrap(),
            nice: f[14].parse().unwrap(),
            comm: unhex(f[15]),
            text: Text::Present(Strings::new(unhex(f[16]), unhex(f[17]), unhex(f[18]))),
            app_slot: 0,
            gpu_busy_permille: None,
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
                    ..v1::Memory::default()
                };
            }
            "load" => {
                system.load1_centi = f[1].parse().unwrap();
                system.load5_centi = f[2].parse().unwrap();
                system.load15_centi = f[3].parse().unwrap();
                system.threads_running = f[4].parse().unwrap();
                system.threads_total = f[5].parse().unwrap();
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
        devices: Devices::default(),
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
    let mut names = BTreeSet::new();
    for (name, envelope) in coded_frames() {
        names.insert(name);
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
    // no frame in the folder that nothing writes
    let mut on_disk: BTreeSet<String> = fs::read_dir(golden_dir())
        .unwrap()
        .filter_map(|entry| {
            let name = entry.unwrap().file_name().into_string().unwrap();
            let stem = name
                .strip_suffix(".bin")
                .or_else(|| name.strip_suffix(".txt"));
            stem.map(str::to_owned)
        })
        .collect();
    for name in names.iter().copied().chain(RECORDED) {
        on_disk.remove(name);
    }
    assert!(on_disk.is_empty(), "frames nothing writes: {on_disk:?}");
}

#[test]
fn recorded_golden_frames_decode_to_their_text_and_encode_back() {
    if let (true, Some(dir)) = (updating(), std::env::var_os("KENSA_RECORDED_DIR")) {
        let dir = PathBuf::from(dir);
        let first = load_recording(&dir, "t0");
        let second = load_recording(&dir, "t1");
        let mut builder = SampleBuilder::default();
        let columns = Config {
            columns: ColumnSet::ALL,
            ..config()
        };
        let one = next(&mut builder, header(1), &first, &columns);
        let two = next(&mut builder, header(2), &second, &columns);
        write_golden(RECORDED[0], &sample(one));
        write_golden(RECORDED[1], &sample(two));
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
fn schema_id_is_the_fnv_of_the_proto_file() {
    let file = fs::read(PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../protocol/kensa.proto"))
        .unwrap();
    assert_eq!(SCHEMA_ID, fnv1a64(&file));
    // the published values of the function
    assert_eq!(fnv1a64(b""), 0xcbf2_9ce4_8422_2325);
    assert_eq!(fnv1a64(b"a"), 0xaf63_dc4c_8601_ec8c);
    assert_eq!(fnv1a64(b"foobar"), 0x8594_4171_f739_67e8);
}

#[test]
fn the_renderer_names_fields_enums_lists_and_bytes() {
    let rendered = render(&ack());
    assert_eq!(rendered, "envelope\n  ack seq=2\n");
    let rendered = render(&configure(true));
    assert!(rendered.contains("process_columns=[COLUMN_CPU,COLUMN_MEMORY,COLUMN_IO,COLUMN_STATE]"));
    assert!(rendered.contains("locale=\"it_IT\""));
    assert!(rendered.contains("paused=true"));
    let rendered = render(&sample(v1::Sample {
        columns: Some(v1::Columns {
            slot: vec![1],
            nice: vec![-20],
            state: b"R\xc8".to_vec(),
            ..v1::Columns::default()
        }),
        ..v1::Sample::default()
    }));
    assert!(rendered.contains("nice=[-20]"), "{rendered}");
    assert!(rendered.contains("state=\"R\\xc8\""), "{rendered}");
}

#[test]
fn the_sizes_of_a_thousand_synthetic_processes() {
    let first = synthetic(1000, 0);
    let second = synthetic(1000, 1);
    let mut builder = SampleBuilder::default();
    let built = builder.build(header(1), &first, &config());
    let first_frame = builder.finish(built, MAX_FRAME_FROM_HELPER);
    let built = builder.build(header(2), &second, &config());
    let steady = builder.finish(built, MAX_FRAME_FROM_HELPER);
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
        for (index, user) in sample.users.iter().enumerate() {
            let user_name = String::from_utf8_lossy(&user.name);
            assert!(
                user_name == "root" || numbered(&user_name, "user", ""),
                "{name}: user {index} is not redacted"
            );
        }
        for p in &sample.added {
            let slot = p.slot;
            assert!(p.uid <= 1000, "{name}: slot {slot} has a high uid");
            let comm = String::from_utf8_lossy(&p.comm).into_owned();
            let own = format!("/usr/bin/{comm}");
            assert!(
                p.exe.is_empty() || p.exe == own.as_bytes(),
                "{name}: exe of slot {slot}"
            );
            let mut arguments = p.cmdline.split(|&b| b == 0);
            if !p.cmdline.is_empty() {
                assert_eq!(
                    arguments.next(),
                    Some(own.as_bytes()),
                    "{name}: argv0 of slot {slot}"
                );
                for argument in arguments.filter(|a| !a.is_empty()) {
                    assert!(
                        argument.iter().all(|&b| b == b'x'),
                        "{name}: an argument of slot {slot}"
                    );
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
                    "{name}: a cgroup component of slot {slot}"
                );
            }
        }
    }
}
