// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

//! Builds the `Sample` of protocol v1 from the collector's tables: the app already holds the rows it was told about, so a sample carries the difference, and every record is counted against the frame budget before it is added

use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::io::{self, Write as _};

use crate::frame::{Budget, FRAME_BUDGET, encode_frame, record_len, varint_len};
use crate::limits::{MAX_ADDRESSES, MAX_APPS, MAX_CPUS, MAX_DEVICES, MAX_PROCESSES, MAX_USERS};
use crate::v1::{self, envelope::Body};
use crate::{FNV_OFFSET, fnv1a64_extend, frame};

/// Text is cut to these lengths before it is sent; the app cuts at the same lengths when it stores it
pub const MAX_COMM: usize = 64;
pub const MAX_PATH: usize = 4096;
pub const MAX_CMDLINE: usize = 32 * 1024;
pub const MAX_NAME: usize = 256;
pub const MAX_APP_TEXT: usize = 1024;
const MAX_CPU_MODEL: usize = 256;
const MAX_CACHES: usize = 16;
const MAX_DEVICE_NAME: usize = 32;
const MAX_DISK_MODEL: usize = 128;
const MAX_NET_NAME: usize = 16;

/// What one sample may carry of command lines, paths, cgroups and app texts together
pub const TEXT_BUDGET: usize = 4 * 1024 * 1024;
/// The part of the text budget kept for app records: the text of rows, delivered or new, never takes it, so a backlog of deliveries cannot hold back a new app and the rows that name it
const APP_RESERVE_DIVISOR: usize = 4;
/// An identity gets at most one changed record in this time, except for the text that follows a pending record
const MIN_CHANGE_INTERVAL_NS: u64 = 5_000_000_000;
/// The bytes kept back for the key and length prefix of the three column messages and their packed arrays
const COLUMNS_RESERVE: usize = 256;

// The field numbers of the records a sample counts against its budget: Sample.system, users, apps, added, changed and devices, and the texts of ProcessInfo
const TAG_SYSTEM: u32 = 4;
const TAG_USERS: u32 = 5;
const TAG_APPS: u32 = 6;
const TAG_ADDED: u32 = 7;
const TAG_CHANGED: u32 = 10;
const TAG_DEVICES: u32 = 14;
const TAG_CMDLINE: u32 = 8;
const TAG_EXE: u32 = 9;
const TAG_CGROUP: u32 = 10;

/// The text fields of a process that cost real bytes, with the hash of the text as it is sent, computed when the text was read so that no scan hashes it again
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Strings {
    pub cmdline: Vec<u8>,
    pub exe: Vec<u8>,
    pub cgroup: Vec<u8>,
    hash: u64,
}

impl Strings {
    pub fn new(cmdline: Vec<u8>, exe: Vec<u8>, cgroup: Vec<u8>) -> Self {
        let hash = text_hash(&cmdline, &exe, &cgroup);
        Self {
            cmdline,
            exe,
            cgroup,
            hash,
        }
    }
}

/// What the collector knows of a process's `cmdline`, `exe` and `cgroup`
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub enum Text {
    /// Not read yet, or an exec was seen and the new text is not read
    #[default]
    Pending,
    Present(Strings),
    /// Unreadable, or skipped for good after a read missed its deadline
    Unavailable,
}

/// One process as the collector sees it, by (PID, start time): the static fields travel when they change, the values every sample; the slot is the builder's to give
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Process {
    pub pid: u32,
    pub start_time: u64,
    pub ppid: u32,
    pub uid: u32,
    pub kernel_thread: bool,
    pub comm: Vec<u8>,
    pub text: Text,
    pub app_slot: u32,
    pub cpu_permille: u32,
    pub private_kib: u64,
    pub swap_kib: u64,
    pub threads: u32,
    pub state: u8,
    pub nice: i32,
    /// Read and write bytes per second, when `/proc/<pid>/io` was readable
    pub io: Option<(u64, u64)>,
    /// The busiest engine, for a process with a DRM client
    pub gpu_busy_permille: Option<u32>,
}

/// The device info the collector holds, by id; the values travel in `System`
#[derive(Clone, Debug, Default)]
pub struct Devices {
    pub cpu: Option<v1::CpuInfo>,
    pub disks: Vec<v1::DiskInfo>,
    pub nets: Vec<v1::NetInfo>,
    pub gpus: Vec<v1::GpuInfo>,
}

#[derive(Clone, Debug, Default)]
pub struct Table {
    pub system: Option<v1::System>,
    pub users: Vec<v1::User>,
    pub apps: Vec<v1::App>,
    pub processes: Vec<Process>,
    pub devices: Devices,
}

#[derive(Clone, Copy, Debug, Default)]
pub struct Header {
    pub seq: u64,
    pub monotonic_ns: u64,
    pub skipped: u32,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Mode {
    /// Everything
    #[default]
    Foreground,
    /// The header, `system` and `devices`
    Hidden,
    /// The header only
    Paused,
}

/// The process columns the app listed in `Configure`: a column not listed is not sent
#[derive(Clone, Copy, Debug, Default)]
pub struct ColumnSet {
    pub cpu: bool,
    pub memory: bool,
    pub swap: bool,
    pub io: bool,
    pub threads: bool,
    pub state: bool,
    pub nice: bool,
    pub gpu: bool,
}

impl ColumnSet {
    pub const ALL: Self = Self {
        cpu: true,
        memory: true,
        swap: true,
        io: true,
        threads: true,
        state: true,
        nice: true,
        gpu: true,
    };

    /// The set of `Configure.process_columns`; unknown values and repeats change nothing
    pub fn from_configure(columns: &[i32]) -> Self {
        let mut set = Self::default();
        for &value in columns {
            match v1::Column::try_from(value) {
                Ok(v1::Column::Cpu) => set.cpu = true,
                Ok(v1::Column::Memory) => set.memory = true,
                Ok(v1::Column::Swap) => set.swap = true,
                Ok(v1::Column::Io) => set.io = true,
                Ok(v1::Column::Threads) => set.threads = true,
                Ok(v1::Column::State) => set.state = true,
                Ok(v1::Column::Nice) => set.nice = true,
                Ok(v1::Column::Gpu) => set.gpu = true,
                Ok(v1::Column::Unspecified) | Err(_) => {}
            }
        }
        set
    }
}

#[derive(Clone, Copy, Debug, Default)]
pub struct Config {
    pub mode: Mode,
    pub columns: ColumnSet,
    /// The helper's own user, whose processes go out first
    pub own_uid: u32,
}

fn cut(text: &[u8], max: usize) -> &[u8] {
    text.get(..max).unwrap_or(text)
}

fn cut_vec(text: &[u8], max: usize) -> Vec<u8> {
    cut(text, max).to_vec()
}

fn zigzag32(value: i32) -> u64 {
    u64::from(((value << 1) ^ (value >> 31)) as u32)
}

/// A hash of the three texts as they are sent, so that unchanged text is not sent again
fn text_hash(cmdline: &[u8], exe: &[u8], cgroup: &[u8]) -> u64 {
    [(cmdline, MAX_CMDLINE), (exe, MAX_PATH), (cgroup, MAX_PATH)]
        .into_iter()
        .fold(FNV_OFFSET, |hash, (text, max)| {
            let text = cut(text, max);
            fnv1a64_extend(
                fnv1a64_extend(hash, &(text.len() as u32).to_le_bytes()),
                text,
            )
        })
}

/// The bytes the three texts take in a record
fn text_len(strings: &Strings) -> usize {
    [
        (TAG_CMDLINE, &strings.cmdline, MAX_CMDLINE),
        (TAG_EXE, &strings.exe, MAX_PATH),
        (TAG_CGROUP, &strings.cgroup, MAX_PATH),
    ]
    .into_iter()
    .map(|(tag, text, max)| {
        let text = cut(text, max);
        if text.is_empty() {
            0
        } else {
            prost::encoding::key_len(tag) + varint_len(text.len() as u64) + text.len()
        }
    })
    .sum()
}

fn app_len(app: &v1::App) -> usize {
    record_len(TAG_APPS, app)
}

fn cut_app(app: &v1::App) -> v1::App {
    v1::App {
        slot: app.slot,
        app_id: cut_vec(&app.app_id, MAX_APP_TEXT),
        desktop_id: cut_vec(&app.desktop_id, MAX_APP_TEXT),
        name: cut_vec(&app.name, MAX_APP_TEXT),
        icon_name: cut_vec(&app.icon_name, MAX_APP_TEXT),
        icon_file: app.icon_file,
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
enum SentText {
    Pending,
    Present(u64),
    Unavailable,
}

/// What the app was told of a process
#[derive(Clone, Debug)]
struct SentRow {
    pid: u32,
    start_time: u64,
    ppid: u32,
    uid: u32,
    app_slot: u32,
    comm: Vec<u8>,
    text: SentText,
    /// When the last changed record went out, not counting the text that followed a pending record
    changed_at: Option<u64>,
}

#[derive(Default)]
struct SentDevices {
    cpu: Option<v1::CpuInfo>,
    disks: BTreeMap<u32, v1::DiskInfo>,
    nets: BTreeMap<u32, v1::NetInfo>,
    gpus: BTreeMap<u32, v1::GpuInfo>,
}

/// What a sample changes in the builder's table once it is on the wire
#[derive(Default)]
struct Delta {
    gone: Vec<u32>,
    rows: Vec<(u32, SentRow)>,
    users: Vec<(u32, Vec<u8>)>,
    apps: Vec<v1::App>,
    apps_gone: Vec<u32>,
    devices: Option<v1::Devices>,
    rows_len: usize,
}

/// A sample and what sending it changes; the table of the builder moves on only when the sample goes out
pub struct Built {
    pub sample: v1::Sample,
    delta: Delta,
}

/// The packed columns of the rows of one sample, and the sparse blocks
struct Cols {
    set: ColumnSet,
    slot: Vec<u32>,
    cpu: Vec<u32>,
    private: Vec<u64>,
    swap: Vec<u64>,
    threads: Vec<u32>,
    state: Vec<u8>,
    nice: Vec<i32>,
    io_slot: Vec<u32>,
    io_read: Vec<u64>,
    io_write: Vec<u64>,
    gpu_slot: Vec<u32>,
    gpu_busy: Vec<u32>,
}

impl Cols {
    fn new(set: ColumnSet) -> Self {
        Self {
            set,
            slot: Vec::new(),
            cpu: Vec::new(),
            private: Vec::new(),
            swap: Vec::new(),
            threads: Vec::new(),
            state: Vec::new(),
            nice: Vec::new(),
            io_slot: Vec::new(),
            io_read: Vec::new(),
            io_write: Vec::new(),
            gpu_slot: Vec::new(),
            gpu_busy: Vec::new(),
        }
    }

    fn cost(&self, p: &Process, slot: u32) -> usize {
        let slot = varint_len(u64::from(slot));
        let mut bytes = slot;
        let set = self.set;
        if set.cpu {
            bytes += varint_len(u64::from(p.cpu_permille));
        }
        if set.memory {
            bytes += varint_len(p.private_kib);
        }
        if set.swap {
            bytes += varint_len(p.swap_kib);
        }
        if set.threads {
            bytes += varint_len(u64::from(p.threads));
        }
        if set.state {
            bytes += 1;
        }
        if set.nice {
            bytes += varint_len(zigzag32(p.nice));
        }
        if let (true, Some((read, write))) = (set.io, p.io) {
            bytes += slot + varint_len(read) + varint_len(write);
        }
        if let (true, Some(busy)) = (set.gpu, p.gpu_busy_permille) {
            bytes += slot + varint_len(u64::from(busy));
        }
        bytes
    }

    fn push(&mut self, p: &Process, slot: u32) {
        let set = self.set;
        self.slot.push(slot);
        if set.cpu {
            self.cpu.push(p.cpu_permille);
        }
        if set.memory {
            self.private.push(p.private_kib);
        }
        if set.swap {
            self.swap.push(p.swap_kib);
        }
        if set.threads {
            self.threads.push(p.threads);
        }
        if set.state {
            // one ASCII byte per row
            self.state
                .push(if p.state.is_ascii() { p.state } else { b'?' });
        }
        if set.nice {
            self.nice.push(p.nice);
        }
        if let (true, Some((read, write))) = (set.io, p.io) {
            self.io_slot.push(slot);
            self.io_read.push(read);
            self.io_write.push(write);
        }
        if let (true, Some(busy)) = (set.gpu, p.gpu_busy_permille) {
            self.gpu_slot.push(slot);
            self.gpu_busy.push(busy);
        }
    }

    fn finish(
        self,
    ) -> (
        Option<v1::Columns>,
        Option<v1::IoColumns>,
        Option<v1::GpuColumns>,
    ) {
        let columns = (!self.slot.is_empty()).then_some(v1::Columns {
            slot: self.slot,
            cpu_permille: self.cpu,
            private_kib: self.private,
            swap_kib: self.swap,
            threads: self.threads,
            state: self.state,
            nice: self.nice,
        });
        // An empty block still says that no row has the value
        let io = self.set.io.then_some(v1::IoColumns {
            slot: self.io_slot,
            read_bps: self.io_read,
            write_bps: self.io_write,
        });
        let gpu = self.set.gpu.then_some(v1::GpuColumns {
            slot: self.gpu_slot,
            busy_permille: self.gpu_busy,
        });
        (columns, io, gpu)
    }
}

fn process_info(
    p: &Process,
    slot: u32,
    app: u32,
    strings: Option<&Strings>,
    state: v1::TextState,
) -> v1::ProcessInfo {
    let (cmdline, exe, cgroup) = strings.map_or_else(Default::default, |s| {
        (
            cut_vec(&s.cmdline, MAX_CMDLINE),
            cut_vec(&s.exe, MAX_PATH),
            cut_vec(&s.cgroup, MAX_PATH),
        )
    });
    v1::ProcessInfo {
        slot,
        pid: p.pid,
        start_time: p.start_time,
        ppid: p.ppid,
        uid: p.uid,
        kernel_thread: p.kernel_thread,
        comm: cut_vec(&p.comm, MAX_COMM),
        cmdline,
        exe,
        cgroup,
        app_slot: app,
        text: state.into(),
    }
}

fn sent_row(p: &Process, app: u32, text: SentText, changed_at: Option<u64>) -> SentRow {
    SentRow {
        pid: p.pid,
        start_time: p.start_time,
        ppid: p.ppid,
        uid: p.uid,
        app_slot: app,
        comm: cut_vec(&p.comm, MAX_COMM),
        text,
        changed_at,
    }
}

fn cut_system(system: &v1::System) -> v1::System {
    let mut system = system.clone();
    system.cpu_core_permille.truncate(MAX_CPUS);
    system.cpu_core_kernel_permille.truncate(MAX_CPUS);
    system.cpu_core_khz.truncate(MAX_CPUS);
    system.disks.truncate(MAX_DEVICES);
    system.nets.truncate(MAX_DEVICES);
    system.gpus.truncate(MAX_DEVICES);
    system
}

fn cut_cpu(cpu: &v1::CpuInfo) -> v1::CpuInfo {
    let mut cpu = cpu.clone();
    cpu.model_name.truncate(MAX_CPU_MODEL);
    cpu.online.truncate(MAX_CPUS);
    cpu.caches.truncate(MAX_CACHES);
    cpu
}

fn cut_disk(disk: &v1::DiskInfo) -> v1::DiskInfo {
    let mut disk = disk.clone();
    disk.name.truncate(MAX_DEVICE_NAME);
    disk.model.truncate(MAX_DISK_MODEL);
    disk
}

fn cut_net(net: &v1::NetInfo) -> v1::NetInfo {
    let mut net = net.clone();
    net.name.truncate(MAX_NET_NAME);
    net.addresses.truncate(MAX_ADDRESSES);
    for address in &mut net.addresses {
        address.address.truncate(16);
    }
    net
}

fn cut_gpu(gpu: &v1::GpuInfo) -> v1::GpuInfo {
    let mut gpu = gpu.clone();
    gpu.pci_address.truncate(MAX_DEVICE_NAME);
    gpu.card.truncate(MAX_DEVICE_NAME);
    gpu.driver.truncate(MAX_DEVICE_NAME);
    gpu
}

/// The first `MAX_DEVICES` devices by id; id 0 is not a device
fn keyed<T>(items: &[T], id: fn(&T) -> u32, cut: fn(&T) -> T) -> BTreeMap<u32, T> {
    items
        .iter()
        .filter(|item| id(item) != 0)
        .map(|item| (id(item), cut(item)))
        .collect::<BTreeMap<_, _>>()
        .into_iter()
        .take(MAX_DEVICES)
        .collect()
}

/// The records that are new or differ from `sent`, and the ids of `sent` that are not in `current`
fn diff<T: Clone + PartialEq>(
    current: &BTreeMap<u32, T>,
    sent: &BTreeMap<u32, T>,
) -> (Vec<T>, Vec<u32>) {
    let info = current
        .iter()
        .filter(|(id, item)| sent.get(id) != Some(item))
        .map(|(_, item)| item.clone())
        .collect();
    let gone = sent
        .keys()
        .copied()
        .filter(|id| !current.contains_key(id))
        .collect();
    (info, gone)
}

/// What a delivery of text does when the text budget cannot hold it
enum Miss {
    /// A pending record
    Pending,
    /// A record that leaves the text as it is
    Keep(SentText),
    /// No record at all
    Skip,
}

/// What a changed record is for
#[derive(Clone, Copy)]
enum Change {
    /// A change of the process, with or without a change of its text
    Static(bool),
    /// Text that was read after the row went out, or read again after an exec
    Delivery,
}

/// What a record of a process says about its text
enum Intent<'a> {
    /// The text itself, when it fits, else what `Miss` says
    Deliver(&'a Strings, Miss),
    Pending,
    Unavailable,
    /// The app keeps what it has
    Keep(SentText),
}

/// The working state of one sample's process part
struct Work<'a> {
    budget: Budget,
    text: Budget,
    cols: Cols,
    live_apps: BTreeMap<u32, v1::App>,
    /// The app records this sample carries
    sent_apps: BTreeMap<u32, v1::App>,
    /// How this sample changes the number of rows naming each app
    refs: HashMap<u32, isize>,
    known_apps: &'a BTreeMap<u32, v1::App>,
    /// What the text of rows leaves of the text budget for app records
    app_reserve: usize,
}

impl Work<'_> {
    /// Takes the room for a record of `p` (and `extra` bytes with it, and its app when the app is new) from both budgets, or takes nothing
    fn record(
        &mut self,
        tag: u32,
        p: &Process,
        slot: u32,
        app: u32,
        intent: Intent<'_>,
        extra: usize,
    ) -> Option<(v1::ProcessInfo, SentText)> {
        // A row never goes out naming an app whose record is out of date: the new record goes with it
        let live = self.live_apps.get(&app);
        let have = self
            .sent_apps
            .get(&app)
            .or_else(|| self.known_apps.get(&app));
        let new_app = if app != 0 && have != live { live } else { None };
        let app_cost = new_app.map_or(0, app_len);
        let mut budget = self.budget;
        let mut text = self.text;
        if app_cost > text.left() || !budget.try_spend(app_cost) {
            return None;
        }
        text.spend(app_cost);
        let (info, sent) = match intent {
            Intent::Deliver(strings, _)
                if text_len(strings) <= text.left().saturating_sub(self.app_reserve)
                    && budget.fits(text_len(strings)) =>
            {
                text.spend(text_len(strings));
                (
                    process_info(p, slot, app, Some(strings), v1::TextState::Present),
                    SentText::Present(strings.hash),
                )
            }
            Intent::Deliver(_, Miss::Skip) => return None,
            Intent::Deliver(_, Miss::Keep(sent)) | Intent::Keep(sent) => (
                process_info(p, slot, app, None, v1::TextState::Unchanged),
                sent,
            ),
            Intent::Deliver(_, Miss::Pending) | Intent::Pending => (
                process_info(p, slot, app, None, v1::TextState::Pending),
                SentText::Pending,
            ),
            Intent::Unavailable => (
                process_info(p, slot, app, None, v1::TextState::Unavailable),
                SentText::Unavailable,
            ),
        };
        if !budget.try_spend(record_len(tag, &info) + extra) {
            return None;
        }
        self.budget = budget;
        self.text = text;
        if let Some(app) = new_app {
            self.sent_apps.insert(app.slot, app.clone());
        }
        if app != 0 {
            *self.refs.entry(app).or_default() += 1;
        }
        Some((info, sent))
    }
}

fn intent_of(text: &Text, miss: Miss) -> Intent<'_> {
    match text {
        Text::Present(strings) => Intent::Deliver(strings, miss),
        Text::Pending => Intent::Pending,
        Text::Unavailable => Intent::Unavailable,
    }
}

/// What the helper has told the app, and the builder of the next sample against it
pub struct SampleBuilder {
    rows: BTreeMap<u32, SentRow>,
    /// The length of the app's row table, which never shrinks
    rows_len: usize,
    /// The slots below it that are not live, from which a new process takes the lowest
    free: BTreeSet<u32>,
    ids: HashMap<(u32, u64), u32>,
    users: HashMap<u32, Vec<u8>>,
    apps: BTreeMap<u32, v1::App>,
    app_refs: HashMap<u32, usize>,
    devices: SentDevices,
    /// The sample at which a new process was first seen and not yet sent, to send the oldest first
    waiting: HashMap<(u32, u64), u64>,
    /// The sample at which a text delivery was first due
    stale: HashMap<u32, u64>,
    frame_budget: usize,
    text_budget: usize,
}

impl Default for SampleBuilder {
    fn default() -> Self {
        Self::with_budgets(FRAME_BUDGET, TEXT_BUDGET)
    }
}

impl SampleBuilder {
    pub fn with_budgets(frame_budget: usize, text_budget: usize) -> Self {
        Self {
            rows: BTreeMap::new(),
            rows_len: 0,
            free: BTreeSet::new(),
            ids: HashMap::new(),
            users: HashMap::new(),
            apps: BTreeMap::new(),
            app_refs: HashMap::new(),
            devices: SentDevices::default(),
            waiting: HashMap::new(),
            stale: HashMap::new(),
            frame_budget,
            text_budget,
        }
    }

    /// The processes the app holds
    pub fn held(&self) -> usize {
        self.rows.len()
    }

    /// The sample for `table`, filled in the order of the frame budget: the header, `system` and devices; what leaves and the values of the rows the app holds, which always fit; the text that follows a pending record, oldest first; new rows, the user's own first and then the oldest first, with their text while the text budget lasts; the other changed records; apps; users
    pub fn build(&mut self, header: Header, table: &Table, config: &Config) -> Built {
        let mut built = Built {
            sample: v1::Sample {
                seq: header.seq,
                monotonic_ns: header.monotonic_ns,
                skipped: header.skipped,
                ..v1::Sample::default()
            },
            delta: Delta::default(),
        };
        if config.mode == Mode::Paused {
            return built;
        }
        let mut budget = Budget::new(self.frame_budget);
        built.sample.system = table.system.as_ref().map(cut_system);
        if let Some(system) = &built.sample.system {
            budget.spend(record_len(TAG_SYSTEM, system));
        }
        built.sample.devices = self.devices_diff(&table.devices);
        if let Some(devices) = &built.sample.devices {
            budget.spend(record_len(TAG_DEVICES, devices));
            built.delta.devices = Some(devices.clone());
        }
        if config.mode == Mode::Foreground {
            self.process_part(header, table, config, budget, &mut built);
        }
        built
    }

    fn devices_diff(&self, table: &Devices) -> Option<v1::Devices> {
        let cpu = table
            .cpu
            .as_ref()
            .map(cut_cpu)
            .filter(|cpu| self.devices.cpu.as_ref() != Some(cpu));
        let (disks, disks_gone) = diff(
            &keyed(&table.disks, |d| d.id, cut_disk),
            &self.devices.disks,
        );
        let (nets, nets_gone) = diff(&keyed(&table.nets, |n| n.id, cut_net), &self.devices.nets);
        let (gpus, gpus_gone) = diff(&keyed(&table.gpus, |g| g.id, cut_gpu), &self.devices.gpus);
        let devices = v1::Devices {
            cpu,
            disks,
            disks_gone,
            nets,
            nets_gone,
            gpus,
            gpus_gone,
        };
        (devices != v1::Devices::default()).then_some(devices)
    }

    fn process_part(
        &mut self,
        header: Header,
        table: &Table,
        config: &Config,
        budget: Budget,
        built: &mut Built,
    ) {
        let by_identity: HashMap<(u32, u64), &Process> = table
            .processes
            .iter()
            .map(|p| ((p.pid, p.start_time), p))
            .collect();
        let live_apps: BTreeMap<u32, v1::App> = table
            .apps
            .iter()
            .filter(|app| app.slot >= 1 && (app.slot as usize) < MAX_APPS)
            .map(|app| (app.slot, cut_app(app)))
            .collect();
        // A process that names an app the table does not have names none
        let app_of = |p: &Process| {
            if live_apps.contains_key(&p.app_slot) {
                p.app_slot
            } else {
                0
            }
        };
        let mut work = Work {
            budget,
            text: Budget::new(self.text_budget),
            cols: Cols::new(config.columns),
            live_apps: live_apps.clone(),
            sent_apps: BTreeMap::new(),
            refs: HashMap::new(),
            known_apps: &self.apps,
            app_reserve: self.text_budget / APP_RESERVE_DIVISOR,
        };
        work.budget.spend(COLUMNS_RESERVE);

        // What leaves, and the values of the rows that stay
        let mut held = Vec::new();
        let mut free = self.free.clone();
        for (&slot, row) in &self.rows {
            match by_identity.get(&(row.pid, row.start_time)) {
                Some(p) => held.push((slot, *p)),
                None => {
                    built.delta.gone.push(slot);
                    free.insert(slot);
                    *work.refs.entry(row.app_slot).or_default() -= 1;
                }
            }
        }
        work.budget.spend(
            frame::PACKED_PREFIX
                + built
                    .delta
                    .gone
                    .iter()
                    .map(|&slot| varint_len(u64::from(slot)))
                    .sum::<usize>(),
        );
        for &(slot, p) in &held {
            work.budget.spend(work.cols.cost(p, slot));
            work.cols.push(p, slot);
        }

        // What changed in the rows the app holds, planned before any record is written
        let mut statics = Vec::new();
        let mut to_pending = Vec::new();
        let mut redeliveries = Vec::new();
        let mut stale = HashMap::new();
        for &(slot, p) in &held {
            let Some(sent) = self.rows.get(&slot) else {
                continue;
            };
            let app = app_of(p);
            let static_diff = sent.ppid != p.ppid
                || sent.uid != p.uid
                || sent.app_slot != app
                || sent.comm != cut(&p.comm, MAX_COMM);
            let hash = match &p.text {
                Text::Present(strings) => Some(strings.hash),
                Text::Pending | Text::Unavailable => None,
            };
            let text_diff = match (&sent.text, &p.text) {
                (SentText::Present(held), Text::Present(_)) => Some(*held) != hash,
                (SentText::Pending, Text::Pending) | (SentText::Unavailable, Text::Unavailable) => {
                    false
                }
                _ => true,
            };
            if !static_diff && !text_diff {
                continue;
            }
            if text_diff && hash.is_some() {
                let since = self.stale.get(&slot).copied().unwrap_or(header.seq);
                stale.insert(slot, since);
            }
            // The text that follows a pending record is no change of the process, so the limit does not hold it back
            let delivery_to_pending =
                !static_diff && sent.text == SentText::Pending && hash.is_some();
            let limited = !delivery_to_pending
                && sent.changed_at.is_some_and(|at| {
                    header.monotonic_ns.saturating_sub(at) < MIN_CHANGE_INTERVAL_NS
                });
            if limited {
                continue;
            }
            if static_diff || hash.is_none() {
                statics.push((slot, p, app, text_diff));
            } else if delivery_to_pending {
                to_pending.push((slot, p));
            } else {
                redeliveries.push((slot, p));
            }
        }
        let oldest = |slot: &u32| (stale.get(slot).copied().unwrap_or(0), *slot);
        to_pending.sort_by_key(|(slot, _)| oldest(slot));
        redeliveries.sort_by_key(|(slot, _)| oldest(slot));

        let mut changed = Vec::new();
        // Text that waits goes first, oldest first, so that new rows cannot starve it of the text budget
        for &(slot, p) in &to_pending {
            let app = app_of(p);
            self.emit(
                &mut work,
                header,
                built,
                &mut changed,
                (slot, p, app),
                Change::Delivery,
            );
        }

        // New rows: the user's own first, then the oldest, then in the order of the table; each takes the lowest free slot, so the slots in use never pass the rows the app holds plus the new ones
        let mut candidates: Vec<(usize, &Process)> = table
            .processes
            .iter()
            .enumerate()
            .filter(|(_, p)| !self.ids.contains_key(&(p.pid, p.start_time)))
            .collect();
        let waiting: HashMap<(u32, u64), u64> = candidates
            .iter()
            .map(|(_, p)| {
                let identity = (p.pid, p.start_time);
                (
                    identity,
                    self.waiting.get(&identity).copied().unwrap_or(header.seq),
                )
            })
            .collect();
        candidates.sort_by_key(|(index, p)| {
            let since = waiting.get(&(p.pid, p.start_time)).copied().unwrap_or(0);
            (p.uid != config.own_uid, since, *index)
        });
        let mut added = Vec::new();
        let mut rows_len = self.rows_len;
        for (_, p) in candidates {
            let slot = match free.first() {
                Some(&slot) => slot,
                None if rows_len < MAX_PROCESSES => rows_len as u32,
                None => break,
            };
            let app = app_of(p);
            let extra = work.cols.cost(p, slot);
            let intent = intent_of(&p.text, Miss::Pending);
            let Some((info, sent)) = work.record(TAG_ADDED, p, slot, app, intent, extra) else {
                continue;
            };
            if !free.remove(&slot) {
                rows_len += 1;
            }
            work.cols.push(p, slot);
            built.delta.rows.push((slot, sent_row(p, app, sent, None)));
            added.push(info);
        }

        // Changed records: static changes, then the other text deliveries, oldest first
        for (slot, p, app, text_diff) in statics {
            let kind = Change::Static(text_diff);
            self.emit(&mut work, header, built, &mut changed, (slot, p, app), kind);
        }
        for &(slot, p) in &redeliveries {
            let app = app_of(p);
            self.emit(
                &mut work,
                header,
                built,
                &mut changed,
                (slot, p, app),
                Change::Delivery,
            );
        }

        // Apps: those that are new or whose texts changed, then those that nothing names any longer
        for (&slot, app) in &live_apps {
            let known = work.sent_apps.get(&slot).or_else(|| self.apps.get(&slot));
            let len = app_len(app);
            if known != Some(app) && len <= work.text.left() && work.budget.try_spend(len) {
                work.text.spend(len);
                work.sent_apps.insert(slot, app.clone());
            }
        }
        let apps_gone: Vec<u32> = self
            .apps
            .keys()
            .copied()
            .filter(|slot| !live_apps.contains_key(slot))
            .filter(|slot| {
                let held = self.app_refs.get(slot).copied().unwrap_or(0) as isize;
                held + work.refs.get(slot).copied().unwrap_or(0) <= 0
            })
            .collect();
        work.budget.spend(
            frame::PACKED_PREFIX
                + apps_gone
                    .iter()
                    .map(|&slot| varint_len(u64::from(slot)))
                    .sum::<usize>(),
        );

        // Users go last, and past max_users the app shows numbers
        let mut users = Vec::new();
        let mut known = self.users.len();
        let mut listed = BTreeSet::new();
        for user in &table.users {
            let name = cut(&user.name, MAX_NAME);
            let held_name = self.users.get(&user.uid);
            if held_name.is_some_and(|held| held == name) || !listed.insert(user.uid) {
                continue;
            }
            if held_name.is_none() && known >= MAX_USERS {
                continue;
            }
            let record = v1::User {
                uid: user.uid,
                name: name.to_vec(),
            };
            if work.budget.try_spend(record_len(TAG_USERS, &record)) {
                known += usize::from(held_name.is_none());
                built.delta.users.push((user.uid, record.name.clone()));
                users.push(record);
            }
        }

        let sent_apps: Vec<v1::App> = work.sent_apps.values().cloned().collect();
        let (columns, io, gpu) = work.cols.finish();
        self.waiting = waiting;
        self.stale = stale;
        built.delta.apps = sent_apps.clone();
        built.delta.apps_gone.clone_from(&apps_gone);
        built.delta.rows_len = rows_len;
        built.sample.users = users;
        built.sample.apps = sent_apps;
        built.sample.added = added;
        built.sample.gone.clone_from(&built.delta.gone);
        built.sample.columns = columns;
        built.sample.changed = changed;
        built.sample.apps_gone = apps_gone;
        built.sample.io = io;
        built.sample.gpu = gpu;
    }

    /// Writes the changed record of a row the app holds, when it fits: the row's new state goes into the delta
    fn emit(
        &self,
        work: &mut Work<'_>,
        header: Header,
        built: &mut Built,
        changed: &mut Vec<v1::ProcessInfo>,
        (slot, p, app): (u32, &Process, u32),
        kind: Change,
    ) {
        let Some(sent) = self.rows.get(&slot) else {
            return;
        };
        let waiting_text = sent.text == SentText::Pending;
        // What a record says when the text does not fit: nothing new for a row that already waits for it
        let static_miss = if waiting_text {
            Miss::Keep(SentText::Pending)
        } else {
            Miss::Pending
        };
        let delivery = matches!(kind, Change::Delivery);
        let intent = match (kind, &p.text) {
            (Change::Static(false), _) => Intent::Keep(sent.text.clone()),
            (Change::Static(true), Text::Present(strings)) => Intent::Deliver(strings, static_miss),
            (Change::Static(true), Text::Pending) => Intent::Pending,
            (Change::Static(true), Text::Unavailable) => Intent::Unavailable,
            (Change::Delivery, Text::Present(strings)) => {
                let miss = if waiting_text {
                    Miss::Skip
                } else {
                    Miss::Pending
                };
                Intent::Deliver(strings, miss)
            }
            (Change::Delivery, _) => return,
        };
        let Some((info, text)) = work.record(TAG_CHANGED, p, slot, app, intent, 0) else {
            return;
        };
        *work.refs.entry(sent.app_slot).or_default() -= 1;
        let changed_at = if delivery && waiting_text {
            sent.changed_at
        } else {
            Some(header.monotonic_ns)
        };
        built
            .delta
            .rows
            .push((slot, sent_row(p, app, text, changed_at)));
        changed.push(info);
    }

    /// Takes a sample as sent: the builder's table moves on, and the sample is returned; only `finish` commits in production, so a frame that does not go out leaves the table alone
    #[cfg(test)]
    pub fn commit(&mut self, built: Built) -> v1::Sample {
        let Built { sample, delta } = built;
        self.apply(delta);
        sample
    }

    fn apply(&mut self, delta: Delta) {
        for slot in delta.gone {
            if let Some(row) = self.rows.remove(&slot) {
                self.ids.remove(&(row.pid, row.start_time));
                self.free.insert(slot);
                self.unref(row.app_slot);
            }
        }
        for (slot, row) in delta.rows {
            let app = row.app_slot;
            self.ids.insert((row.pid, row.start_time), slot);
            self.free.remove(&slot);
            if let Some(old) = self.rows.insert(slot, row) {
                self.unref(old.app_slot);
            }
            if app != 0 {
                *self.app_refs.entry(app).or_default() += 1;
            }
        }
        self.rows_len = self.rows_len.max(delta.rows_len);
        for (uid, name) in delta.users {
            self.users.insert(uid, name);
        }
        for slot in delta.apps_gone {
            self.apps.remove(&slot);
            self.app_refs.remove(&slot);
        }
        for app in delta.apps {
            self.apps.insert(app.slot, app);
        }
        if let Some(devices) = delta.devices {
            let sent = &mut self.devices;
            sent.cpu = devices.cpu.or(sent.cpu.take());
            for id in devices.disks_gone {
                sent.disks.remove(&id);
            }
            sent.disks
                .extend(devices.disks.into_iter().map(|d| (d.id, d)));
            for id in devices.nets_gone {
                sent.nets.remove(&id);
            }
            sent.nets
                .extend(devices.nets.into_iter().map(|n| (n.id, n)));
            for id in devices.gpus_gone {
                sent.gpus.remove(&id);
            }
            sent.gpus
                .extend(devices.gpus.into_iter().map(|g| (g.id, g)));
        }
    }

    fn unref(&mut self, app: u32) {
        if let Some(count) = self.app_refs.get_mut(&app) {
            *count = count.saturating_sub(1);
        }
    }

    /// The frame of a built sample, and the table moves on only when it fits `cap`; a sample over the cap is a bug of the budget, logged, and a header with `skipped` raised takes its place
    pub fn finish(&mut self, built: Built, cap: u32) -> Vec<u8> {
        let Built { sample, delta } = built;
        let envelope = v1::Envelope {
            body: Some(Body::Sample(sample)),
        };
        match encode_frame(&envelope, cap) {
            Ok(frame) => {
                self.apply(delta);
                frame
            }
            Err(error) => {
                let Some(Body::Sample(sample)) = envelope.body else {
                    return Vec::new();
                };
                let _ = writeln!(
                    io::stderr(),
                    "kensa-helper: sample {} is over the frame cap ({error}); sending its header",
                    sample.seq
                );
                let header = v1::Envelope {
                    body: Some(Body::Sample(v1::Sample {
                        seq: sample.seq,
                        monotonic_ns: sample.monotonic_ns,
                        skipped: sample.skipped.saturating_add(1),
                        ..v1::Sample::default()
                    })),
                };
                encode_frame(&header, cap).unwrap_or_default()
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::frame::{MAX_FRAME_FROM_HELPER, encode_frame};
    use crate::golden::{
        config, device_table, devices_change, devices_first, header, next, small_tables, system,
    };
    use prost::Message as _;

    fn strings(cmdline: &[u8]) -> Text {
        Text::Present(Strings::new(
            cmdline.to_vec(),
            b"/usr/bin/x".to_vec(),
            b"/user.slice".to_vec(),
        ))
    }

    fn process(pid: u32) -> Process {
        Process {
            pid,
            start_time: u64::from(pid) + 100,
            ppid: 1,
            uid: 1000,
            comm: format!("p{pid}").into_bytes(),
            text: strings(b"x"),
            threads: 1,
            state: b'S',
            ..Process::default()
        }
    }

    fn table(pids: impl IntoIterator<Item = u32>) -> Table {
        Table {
            processes: pids.into_iter().map(process).collect(),
            ..Table::default()
        }
    }

    fn at(seq: u64, seconds: u64) -> Header {
        Header {
            seq,
            monotonic_ns: seconds * 1_000_000_000,
            skipped: 0,
        }
    }

    fn pids(infos: &[v1::ProcessInfo]) -> Vec<u32> {
        infos.iter().map(|info| info.pid).collect()
    }

    fn text_bytes(infos: &[v1::ProcessInfo]) -> usize {
        infos
            .iter()
            .map(|i| i.cmdline.len() + i.exe.len() + i.cgroup.len())
            .sum()
    }

    fn app(slot: u32, text_len: usize) -> v1::App {
        v1::App {
            slot,
            app_id: vec![b'a'; text_len],
            desktop_id: vec![b'd'; text_len],
            name: vec![b'n'; text_len],
            ..v1::App::default()
        }
    }

    #[test]
    fn the_first_sample_carries_every_row_and_text_and_no_gone() {
        let (first, _) = small_tables();
        let mut builder = SampleBuilder::default();
        let sample = next(&mut builder, header(1), &first, &config());
        assert_eq!(sample.added.len(), first.processes.len());
        assert!(sample.gone.is_empty() && sample.changed.is_empty());
        assert_eq!(sample.users.len(), first.users.len());
        assert_eq!(sample.apps.len(), first.apps.len());
        assert_eq!(
            sample.columns.map(|c| c.slot.len()),
            Some(first.processes.len())
        );
        // the user's own processes first, in the lowest slots
        let own: Vec<u32> = sample
            .added
            .iter()
            .filter(|p| p.uid == 1000)
            .map(|p| p.slot)
            .collect();
        assert_eq!(own, (0..own.len() as u32).collect::<Vec<_>>());
    }

    #[test]
    fn a_steady_sample_has_no_strings_and_the_values_of_every_row() {
        let first = crate::golden::synthetic(1000, 0);
        let second = crate::golden::synthetic(1000, 1);
        let mut builder = SampleBuilder::default();
        next(&mut builder, header(1), &first, &config());
        let sample = next(&mut builder, header(2), &second, &config());
        assert!(sample.added.is_empty() && sample.gone.is_empty() && sample.users.is_empty());
        assert!(sample.changed.is_empty());
        assert_eq!(sample.columns.map(|c| c.slot.len()), Some(1000));
    }

    #[test]
    fn rows_the_app_holds_always_get_their_values() {
        let mut first = table(0..65_536);
        for p in &mut first.processes {
            p.text = Text::Pending;
            p.io = Some((u64::from(p.pid) * 1_000_003, 9_999_999));
            p.gpu_busy_permille = Some(999);
            p.private_kib = 1 << 40;
            p.swap_kib = 1 << 40;
            p.cpu_permille = 100_000;
            p.nice = -20;
        }
        first.devices = big_devices(0);
        first.system = Some(system(4));
        let mut builder = SampleBuilder::default();
        let sample = next(&mut builder, header(1), &first, &config());
        assert_eq!(sample.added.len(), 65_536);
        let mut second = first.clone();
        for p in &mut second.processes {
            p.private_kib += 1;
            p.cpu_permille += 1;
            p.io = p.io.map(|(read, write)| (read + 1, write + 1));
        }
        second.devices = big_devices(1);
        let built = builder.build(header(2), &second, &config());
        let sample = &built.sample;
        assert!(sample.added.is_empty() && sample.gone.is_empty());
        assert_eq!(sample.columns.as_ref().map(|c| c.slot.len()), Some(65_536));
        assert_eq!(sample.io.as_ref().map(|c| c.slot.len()), Some(65_536));
        assert_eq!(sample.gpu.as_ref().map(|c| c.slot.len()), Some(65_536));
        let devices = sample.devices.as_ref().unwrap();
        assert_eq!(
            (devices.disks.len(), devices.nets.len(), devices.gpus.len()),
            (1024, 1024, 1024)
        );
        let frame = builder.finish(built, MAX_FRAME_FROM_HELPER);
        assert!(frame.len() <= FRAME_BUDGET, "{}", frame.len());
        assert!(frame.len() > 2_000_000, "{}", frame.len());
    }

    /// 1,024 devices of each family with every text and 16 addresses, which change with `round`
    fn big_devices(round: u32) -> Devices {
        let id = |i: u32| i + 1;
        Devices {
            cpu: None,
            disks: (0..1024)
                .map(|i| v1::DiskInfo {
                    id: id(i),
                    name: vec![b'n'; 32],
                    model: vec![b'm'; 128],
                    capacity_bytes: u64::from(round) + (1 << 40),
                    ..v1::DiskInfo::default()
                })
                .collect(),
            nets: (0..1024)
                .map(|i| v1::NetInfo {
                    id: id(i),
                    name: vec![b'e'; 16],
                    speed_mbps: round,
                    addresses: vec![
                        v1::Address {
                            address: vec![0xff; 16],
                            prefix: 128,
                        };
                        16
                    ],
                    ..v1::NetInfo::default()
                })
                .collect(),
            gpus: (0..1024)
                .map(|i| v1::GpuInfo {
                    id: id(i),
                    pci_address: vec![b'p'; 32],
                    card: vec![b'c'; 32],
                    driver: vec![b'd'; 32],
                    vram_total_bytes: u64::from(round) + (1 << 40),
                    ..v1::GpuInfo::default()
                })
                .collect(),
        }
    }

    #[test]
    fn a_first_sample_of_65536_hostile_processes_stays_under_the_budget() {
        let mut first = table(0..65_536);
        for p in &mut first.processes {
            p.comm = vec![b'c'; 100];
            p.text = Text::Present(Strings::new(
                vec![b'a'; 700],
                vec![b'e'; 300],
                vec![b'g'; 300],
            ));
            p.io = Some((u64::MAX, u64::MAX));
            p.gpu_busy_permille = Some(u32::MAX);
            p.private_kib = u64::MAX;
            p.swap_kib = u64::MAX;
            p.cpu_permille = u32::MAX;
            p.nice = i32::MIN;
        }
        first.devices = big_devices(0);
        let mut builder = SampleBuilder::default();
        let built = builder.build(header(1), &first, &config());
        let text = text_bytes(&built.sample.added);
        assert!(text <= TEXT_BUDGET, "{text}");
        let pending = built
            .sample
            .added
            .iter()
            .filter(|p| p.text == i32::from(v1::TextState::Pending))
            .count();
        assert!(pending > 60_000, "{pending}");
        let frame = builder.finish(built, MAX_FRAME_FROM_HELPER);
        assert!(frame.len() <= FRAME_BUDGET + 64 * 1024, "{}", frame.len());
        assert_eq!(builder.held(), 65_536);
    }

    #[test]
    fn rows_that_do_not_fit_wait_and_the_oldest_go_first() {
        let mut builder = SampleBuilder::with_budgets(20_000, TEXT_BUDGET);
        // the newest batch is first in the table, so that the order of the table is not the order of age
        let mut batches: Vec<Vec<u32>> = vec![(0..1000).collect()];
        let mut waiting: Vec<u32> = (0..1000).collect();
        let mut sent = Vec::new();
        let mut last_seq = 0;
        for seq in 1..=40 {
            if seq > 1 {
                let batch: Vec<u32> = (0..10).map(|i| 10_000 + seq as u32 * 10 + i).collect();
                waiting.extend(batch.iter().copied());
                batches.push(batch);
            }
            let all = table(batches.iter().rev().flatten().copied());
            let sample = next(&mut builder, header(seq), &all, &config());
            let order = pids(&sample.added);
            let expected: Vec<u32> = waiting.iter().copied().take(order.len()).collect();
            assert_eq!(order, expected, "sample {seq}");
            waiting.retain(|pid| !order.contains(pid));
            sent.extend(order);
            last_seq = seq;
            if waiting.is_empty() {
                break;
            }
        }
        assert!(last_seq > 2, "the budget bound nothing");
        assert_eq!(builder.held(), sent.len());
        assert!(waiting.len() < 20);
    }

    #[test]
    fn the_users_own_processes_go_first_whatever_the_table_order() {
        let mut builder = SampleBuilder::with_budgets(3_000, TEXT_BUDGET);
        let mut t = table(0..300);
        for p in t.processes.iter_mut().take(200) {
            p.uid = 0;
        }
        let sample = next(&mut builder, header(1), &t, &config());
        assert!(!sample.added.is_empty() && sample.added.len() < 300);
        // once a row of another user goes out, no row of the user's own follows it
        let own = sample.added.iter().take_while(|p| p.uid == 1000).count();
        assert!(own > 20);
        assert!(sample.added.iter().skip(own).all(|p| p.uid != 1000));
    }

    #[test]
    fn the_bytes_counted_for_a_row_are_the_bytes_it_takes() {
        let mut t = table(0..200);
        for (i, p) in t.processes.iter_mut().enumerate() {
            p.cpu_permille = (i as u32) * 997;
            p.private_kib = (i as u64) << (i % 50);
            p.swap_kib = (i as u64) << (i % 60);
            p.threads = i as u32 * 31;
            p.nice = i as i32 - 100;
            p.io = (i % 3 == 0).then_some((u64::MAX >> (i % 60), i as u64));
            p.gpu_busy_permille = (i % 5 == 0).then_some(i as u32 * 1000);
        }
        let mut cols = Cols::new(ColumnSet::ALL);
        let mut counted = 0;
        for (slot, p) in t.processes.iter().enumerate() {
            counted += cols.cost(p, slot as u32);
            cols.push(p, slot as u32);
        }
        let (columns, io, gpu) = cols.finish();
        let on_the_wire = columns.as_ref().map_or(0, |c| c.encoded_len())
            + io.as_ref().map_or(0, |c| c.encoded_len())
            + gpu.as_ref().map_or(0, |c| c.encoded_len());
        // each non-empty packed array adds its key and its length prefix to what the rows cost
        let prefix = |payload: usize| match payload {
            0 => 0,
            _ => 1 + varint_len(payload as u64),
        };
        let varints = |values: &mut dyn Iterator<Item = u64>| prefix(values.map(varint_len).sum());
        let mut prefixes = 0;
        if let Some(c) = &columns {
            prefixes += varints(&mut c.slot.iter().map(|&v| u64::from(v)));
            prefixes += varints(&mut c.cpu_permille.iter().map(|&v| u64::from(v)));
            prefixes += varints(&mut c.private_kib.iter().copied());
            prefixes += varints(&mut c.swap_kib.iter().copied());
            prefixes += varints(&mut c.threads.iter().map(|&v| u64::from(v)));
            prefixes += prefix(c.state.len());
            prefixes += varints(&mut c.nice.iter().map(|&v| zigzag32(v)));
        }
        if let Some(c) = &io {
            prefixes += varints(&mut c.slot.iter().map(|&v| u64::from(v)));
            prefixes += varints(&mut c.read_bps.iter().copied());
            prefixes += varints(&mut c.write_bps.iter().copied());
        }
        if let Some(c) = &gpu {
            prefixes += varints(&mut c.slot.iter().map(|&v| u64::from(v)));
            prefixes += varints(&mut c.busy_permille.iter().map(|&v| u64::from(v)));
        }
        assert_eq!(on_the_wire, counted + prefixes);
        // and the reserve covers the prefixes of every array of the three messages
        assert!(prefixes <= COLUMNS_RESERVE);
    }

    #[test]
    fn a_frame_under_a_binding_budget_stays_within_it() {
        let budget = 50_000;
        let mut builder = SampleBuilder::with_budgets(budget, TEXT_BUDGET);
        let mut t = table(0..2000);
        t.apps = vec![app(1, 100), app(2, 100)];
        t.users = vec![
            v1::User {
                uid: 1000,
                name: b"user".to_vec(),
            },
            v1::User {
                uid: 0,
                name: b"root".to_vec(),
            },
        ];
        t.system = Some(system(4));
        for (i, p) in t.processes.iter_mut().enumerate() {
            p.app_slot = 1 + (i as u32 % 2);
            p.io = Some((i as u64 * 1000, 7));
            p.gpu_busy_permille = Some(5);
        }
        for seq in 1..=4 {
            let built = builder.build(header(seq), &t, &config());
            let frame = builder.finish(built, MAX_FRAME_FROM_HELPER);
            assert!(frame.len() <= budget + 64, "{}", frame.len());
            // and the budget binds: a row more would not have fitted
            if builder.held() < 2000 {
                assert!(frame.len() + 2_000 > budget, "{}", frame.len());
            }
        }
        assert!(builder.held() > 100 && builder.held() < 2000);
    }

    #[test]
    fn a_pending_row_renaming_itself_every_tick_gets_one_record_per_5_s() {
        let mut builder = SampleBuilder::default();
        let mut t = table([7]);
        t.processes[0].text = Text::Pending;
        next(&mut builder, at(1, 1), &t, &config());
        let mut at_seconds = Vec::new();
        for seconds in 2..=21_u64 {
            t.processes[0].comm = format!("n{seconds}").into_bytes();
            let sample = next(&mut builder, at(seconds, seconds), &t, &config());
            if !sample.changed.is_empty() {
                at_seconds.push(seconds);
            }
        }
        assert_eq!(at_seconds, [2, 7, 12, 17]);
    }

    #[test]
    fn text_that_does_not_fit_sends_no_record_for_a_row_that_already_waits() {
        let mut builder = SampleBuilder::with_budgets(FRAME_BUDGET, 1000);
        let mut t = table([7]);
        t.processes[0].text = Text::Present(Strings::new(vec![b'a'; 5000], Vec::new(), Vec::new()));
        let sample = next(&mut builder, at(1, 1), &t, &config());
        assert_eq!(sample.added[0].text, i32::from(v1::TextState::Pending));
        for seq in 2..6 {
            let sample = next(&mut builder, at(seq, seq), &t, &config());
            assert!(sample.changed.is_empty(), "sample {seq}");
        }
        // a change of the process keeps the waiting text as it is
        t.processes[0].ppid = 9;
        let sample = next(&mut builder, at(10, 10), &t, &config());
        assert_eq!(sample.changed.len(), 1);
        assert_eq!(sample.changed[0].text, i32::from(v1::TextState::Unchanged));
        // while a row with text on the app's side gets a pending record, which clears the stale text
        let mut builder = SampleBuilder::with_budgets(FRAME_BUDGET, 1000);
        let mut t = table([7]);
        next(&mut builder, at(1, 1), &t, &config());
        t.processes[0].text = Text::Present(Strings::new(vec![b'a'; 5000], Vec::new(), Vec::new()));
        let sample = next(&mut builder, at(7, 7), &t, &config());
        assert_eq!(sample.changed[0].text, i32::from(v1::TextState::Pending));
    }

    #[test]
    fn new_rows_cannot_starve_pending_text_of_the_text_budget() {
        let mut builder = SampleBuilder::default();
        let long = |pid: u32| {
            let mut p = process(pid);
            p.text = Text::Present(Strings::new(
                vec![b'a'; MAX_CMDLINE],
                Vec::new(),
                Vec::new(),
            ));
            p
        };
        let mut t = Table {
            processes: (0..130).map(long).collect(),
            ..Table::default()
        };
        let first = next(&mut builder, at(1, 1), &t, &config());
        let waiting: Vec<u32> = first
            .added
            .iter()
            .filter(|p| p.text == i32::from(v1::TextState::Pending))
            .map(|p| p.pid)
            .collect();
        assert!(!waiting.is_empty());
        // a user starts as many processes with long command lines in every tick
        t.processes.extend((1000..1130).map(long));
        let second = next(&mut builder, at(2, 2), &t, &config());
        let delivered = pids(&second.changed);
        for pid in &waiting {
            assert!(delivered.contains(pid), "{pid} still waits");
        }
        assert!(text_bytes(&second.added) + text_bytes(&second.changed) <= TEXT_BUDGET);
    }

    #[test]
    fn a_row_never_goes_out_naming_an_app_whose_new_record_waits() {
        let mut builder = SampleBuilder::with_budgets(FRAME_BUDGET, 2000);
        let mut t = table([1]);
        t.apps = vec![app(1, 10)];
        t.processes[0].app_slot = 1;
        next(&mut builder, at(1, 1), &t, &config());
        // the app's texts change and no longer fit, and a new process names it
        t.apps = vec![app(1, 900)];
        t.processes.push(process(2));
        t.processes[1].app_slot = 1;
        let sample = next(&mut builder, at(2, 2), &t, &config());
        assert!(sample.added.is_empty() && sample.apps.is_empty());
        // with room, the record and the row come together
        let mut builder = SampleBuilder::default();
        let mut t = table([1]);
        t.apps = vec![app(1, 10)];
        t.processes[0].app_slot = 1;
        next(&mut builder, at(1, 1), &t, &config());
        t.apps = vec![app(1, 900)];
        t.processes.push(process(2));
        t.processes[1].app_slot = 1;
        let sample = next(&mut builder, at(2, 2), &t, &config());
        assert_eq!(sample.added.len(), 1);
        assert_eq!(sample.apps.len(), 1);
        assert_eq!(sample.apps[0].name.len(), 900);
    }

    #[test]
    fn text_beyond_the_budget_is_pending_and_follows_in_changed() {
        let mut first = table(0..200);
        for p in &mut first.processes {
            p.text = Text::Present(Strings::new(
                vec![b'a'; MAX_CMDLINE],
                Vec::new(),
                Vec::new(),
            ));
        }
        let mut builder = SampleBuilder::default();
        let sample = next(&mut builder, header(1), &first, &config());
        assert_eq!(sample.added.len(), 200);
        assert!(text_bytes(&sample.added) <= TEXT_BUDGET);
        let pending: Vec<u32> = sample
            .added
            .iter()
            .filter(|p| p.text == i32::from(v1::TextState::Pending))
            .map(|p| p.pid)
            .collect();
        assert!(!pending.is_empty() && pending.len() < 200);
        // the deliveries come as changed records, the oldest first, within the budget
        let mut delivered = Vec::new();
        for seq in 2..10 {
            let sample = next(&mut builder, header(seq), &first, &config());
            assert!(sample.added.is_empty());
            assert!(text_bytes(&sample.changed) <= TEXT_BUDGET);
            delivered.extend(pids(&sample.changed));
            if sample.changed.is_empty() {
                break;
            }
        }
        assert_eq!(delivered, pending);
    }

    #[test]
    fn an_app_goes_out_no_later_than_its_first_row() {
        let mut builder = SampleBuilder::with_budgets(FRAME_BUDGET, 2000);
        let mut t = table([1, 2, 3]);
        // each app takes about 1,200 bytes of the 2,000, so the second does not fit
        t.apps = vec![app(1, 400), app(2, 400)];
        for (p, slot) in t.processes.iter_mut().zip([1, 2, 0]) {
            p.app_slot = slot;
            p.text = Text::Pending;
        }
        let sample = next(&mut builder, header(1), &t, &config());
        let names: Vec<u32> = sample.apps.iter().map(|a| a.slot).collect();
        assert_eq!(names, [1]);
        assert_eq!(pids(&sample.added), [1, 3]);
        for info in &sample.added {
            assert!(info.app_slot == 0 || names.contains(&info.app_slot));
        }
        // the row that waited comes with its app in the next sample
        let sample = next(&mut builder, header(2), &t, &config());
        assert_eq!(pids(&sample.added), [2]);
        assert_eq!(sample.apps.iter().map(|a| a.slot).collect::<Vec<_>>(), [2]);
    }

    #[test]
    fn an_exec_under_the_same_identity_is_a_changed_record() {
        let mut builder = SampleBuilder::default();
        let mut t = table([7]);
        let first = next(&mut builder, at(1, 1), &t, &config());
        t.processes[0].comm = b"newname".to_vec();
        t.processes[0].text = strings(b"newname\0arg");
        let sample = next(&mut builder, at(2, 2), &t, &config());
        assert!(sample.added.is_empty() && sample.gone.is_empty());
        assert_eq!(sample.changed.len(), 1);
        let record = &sample.changed[0];
        assert_eq!(record.slot, first.added[0].slot);
        assert_eq!(record.comm, b"newname");
        assert_eq!(record.cmdline, b"newname\0arg");
        assert_eq!(record.text, i32::from(v1::TextState::Present));
    }

    #[test]
    fn a_rename_alone_keeps_the_text() {
        let mut builder = SampleBuilder::default();
        let mut t = table([7]);
        next(&mut builder, at(1, 1), &t, &config());
        t.processes[0].ppid = 42;
        t.processes[0].comm = b"renamed".to_vec();
        let sample = next(&mut builder, at(2, 2), &t, &config());
        let record = &sample.changed[0];
        assert_eq!(record.text, i32::from(v1::TextState::Unchanged));
        assert!(record.cmdline.is_empty() && record.exe.is_empty() && record.cgroup.is_empty());
        assert_eq!(
            (record.ppid, record.comm.as_slice()),
            (42, b"renamed".as_slice())
        );
    }

    #[test]
    fn unchanged_text_is_not_resent() {
        let mut builder = SampleBuilder::default();
        let t = table([7, 8]);
        next(&mut builder, at(1, 1), &t, &config());
        for seq in 2..6 {
            let sample = next(&mut builder, at(seq, seq), &table([7, 8]), &config());
            assert!(sample.changed.is_empty() && sample.added.is_empty());
        }
    }

    #[test]
    fn each_text_state_does_what_it_says() {
        let (first, second) = small_tables();
        let mut builder = SampleBuilder::default();
        next(&mut builder, header(1), &first, &config());
        let sample = next(&mut builder, header(2), &second, &config());
        let states: Vec<(u32, i32)> = sample.changed.iter().map(|c| (c.pid, c.text)).collect();
        let (present, pending, unavailable, unchanged) = (
            i32::from(v1::TextState::Present),
            i32::from(v1::TextState::Pending),
            i32::from(v1::TextState::Unavailable),
            i32::from(v1::TextState::Unchanged),
        );
        assert!(states.contains(&(305, present)));
        assert!(states.contains(&(306, pending)));
        assert!(states.contains(&(307, unavailable)));
        assert!(states.contains(&(308, unchanged)));
        // the text of a row that went out pending is delivered
        assert!(states.contains(&(304, present)));
    }

    #[test]
    fn a_process_renaming_itself_every_tick_gets_one_record_per_5_s() {
        let mut builder = SampleBuilder::default();
        let mut t = table([7]);
        next(&mut builder, at(1, 1), &t, &config());
        let mut at_seconds = Vec::new();
        let mut last = Vec::new();
        for seconds in 2..=21_u64 {
            t.processes[0].comm = format!("n{seconds}").into_bytes();
            let sample = next(&mut builder, at(seconds, seconds), &t, &config());
            if let Some(record) = sample.changed.first() {
                at_seconds.push(seconds);
                last = record.comm.clone();
            }
        }
        assert_eq!(at_seconds, [2, 7, 12, 17]);
        assert_eq!(last, b"n17");
    }

    #[test]
    fn the_text_that_follows_a_pending_record_is_not_held_back_and_does_not_reset_the_limit() {
        let mut builder = SampleBuilder::default();
        let mut t = table([7]);
        t.processes[0].text = Text::Pending;
        next(&mut builder, at(1, 1), &t, &config());
        t.processes[0].comm = b"renamed".to_vec();
        let sample = next(&mut builder, at(2, 2), &t, &config());
        assert_eq!(sample.changed.len(), 1);
        // the text arrives 1 s after the change and goes out at once
        t.processes[0].text = strings(b"x");
        let sample = next(&mut builder, at(3, 3), &t, &config());
        assert_eq!(sample.changed.len(), 1);
        assert_eq!(sample.changed[0].text, i32::from(v1::TextState::Present));
        // the delivery did not count as a change: the next one is due 5 s after the change at t=2
        let mut at_seconds = Vec::new();
        for seconds in 4..=8_u64 {
            t.processes[0].comm = format!("n{seconds}").into_bytes();
            let sample = next(&mut builder, at(seconds, seconds), &t, &config());
            if !sample.changed.is_empty() {
                at_seconds.push(seconds);
            }
        }
        assert_eq!(at_seconds, [7]);
    }

    #[test]
    fn a_static_change_that_comes_with_the_text_of_a_pending_row_is_still_limited() {
        let mut builder = SampleBuilder::default();
        let mut t = table([7]);
        t.processes[0].text = Text::Pending;
        next(&mut builder, at(1, 1), &t, &config());
        t.processes[0].comm = b"first".to_vec();
        let sample = next(&mut builder, at(2, 2), &t, &config());
        assert_eq!(sample.changed.len(), 1);
        t.processes[0].comm = b"second".to_vec();
        t.processes[0].text = strings(b"x");
        let mut at_seconds = Vec::new();
        for seconds in 3..=7_u64 {
            let sample = next(&mut builder, at(seconds, seconds), &t, &config());
            if !sample.changed.is_empty() {
                at_seconds.push(seconds);
            }
        }
        assert_eq!(at_seconds, [7]);
    }

    #[test]
    fn an_exec_of_a_row_with_text_is_limited_like_any_change() {
        // an exec that renames the process, and one that only rewrites its command line
        for renames in [true, false] {
            let mut builder = SampleBuilder::default();
            let mut t = table([7]);
            next(&mut builder, at(1, 1), &t, &config());
            t.processes[0].comm = b"renamed".to_vec();
            let sample = next(&mut builder, at(2, 2), &t, &config());
            assert_eq!(sample.changed.len(), 1);
            // the exec comes 1 s later and waits until 5 s after the change, with the latest text
            let mut at_seconds = Vec::new();
            let mut last = Vec::new();
            for seconds in 3..=7_u64 {
                if renames {
                    t.processes[0].comm = format!("exec{seconds}").into_bytes();
                }
                t.processes[0].text = strings(format!("exec{seconds}").as_bytes());
                let sample = next(&mut builder, at(seconds, seconds), &t, &config());
                if let Some(record) = sample.changed.first() {
                    at_seconds.push(seconds);
                    last = record.cmdline.clone();
                }
            }
            assert_eq!(at_seconds, [7], "renames: {renames}");
            assert_eq!(last, b"exec7");
        }
    }

    #[test]
    fn a_backlog_of_text_deliveries_does_not_hold_back_a_new_app_and_its_row() {
        let text_budget = 100_000;
        let mut builder = SampleBuilder::with_budgets(FRAME_BUDGET, text_budget);
        // each text takes 24,990 bytes, so without a reserve four deliveries leave 40 bytes, less than an app record
        let long = |pid: u32| {
            let mut p = process(pid);
            p.text = Text::Present(Strings::new(vec![b'a'; 24_986], Vec::new(), Vec::new()));
            p
        };
        let mut t = Table {
            processes: (0..20).map(long).collect(),
            ..Table::default()
        };
        next(&mut builder, at(1, 1), &t, &config());
        for seq in 2..=4_u32 {
            let mut p = process(1000 + seq);
            p.text = Text::Pending;
            p.app_slot = seq - 1;
            t.processes.push(p);
            t.apps.push(app(seq - 1, 100));
            let sample = next(
                &mut builder,
                at(u64::from(seq), u64::from(seq)),
                &t,
                &config(),
            );
            assert!(!sample.changed.is_empty(), "sample {seq} has no backlog");
            assert_eq!(pids(&sample.added), [1000 + seq], "sample {seq}");
            assert_eq!(sample.apps.len(), 1, "sample {seq}");
            assert!(text_bytes(&sample.changed) <= text_budget - text_budget / APP_RESERVE_DIVISOR);
        }
    }

    #[test]
    fn an_app_is_gone_with_its_last_process_and_its_slot_reused() {
        let mut builder = SampleBuilder::default();
        let mut t = table([1, 2]);
        t.apps = vec![app(1, 4)];
        t.processes[0].app_slot = 1;
        t.processes[1].app_slot = 1;
        next(&mut builder, header(1), &t, &config());
        // one process leaves: the app stays
        t.processes.remove(0);
        let sample = next(&mut builder, header(2), &t, &config());
        assert_eq!(sample.gone.len(), 1);
        assert!(sample.apps_gone.is_empty());
        // the last one leaves, and another app takes the slot with a new process
        let mut t = table([3]);
        t.apps = vec![v1::App {
            app_id: b"other".to_vec(),
            ..app(1, 4)
        }];
        t.processes[0].app_slot = 1;
        let sample = next(&mut builder, header(3), &t, &config());
        assert_eq!(sample.gone.len(), 1);
        assert_eq!(sample.added.len(), 1);
        assert_eq!(sample.apps.iter().map(|a| a.slot).collect::<Vec<_>>(), [1]);
        // and an app nothing names is gone in the sample of the last gone
        let mut t = table([]);
        t.apps = Vec::new();
        let sample = next(&mut builder, header(4), &t, &config());
        assert_eq!(sample.gone.len(), 1);
        assert_eq!(sample.apps_gone, [1]);
    }

    #[test]
    fn an_app_a_held_row_still_names_is_not_gone() {
        let mut builder = SampleBuilder::default();
        let mut t = table([1]);
        t.apps = vec![app(1, 4)];
        t.processes[0].app_slot = 1;
        next(&mut builder, at(1, 1), &t, &config());
        // the app leaves the table while the row still names it and its change is rate limited
        t.processes[0].comm = b"a".to_vec();
        next(&mut builder, at(2, 2), &t, &config());
        t.apps.clear();
        t.processes[0].comm = b"b".to_vec();
        let sample = next(&mut builder, at(3, 3), &t, &config());
        assert!(sample.apps_gone.is_empty() && sample.changed.is_empty());
        // once the row moves, the app goes
        let sample = next(&mut builder, at(8, 8), &t, &config());
        assert_eq!(sample.changed.len(), 1);
        assert_eq!(sample.changed[0].app_slot, 0);
        assert_eq!(sample.apps_gone, [1]);
    }

    #[test]
    fn a_new_process_takes_the_lowest_free_slot_even_in_the_sample_that_freed_it() {
        let mut builder = SampleBuilder::default();
        let first = next(&mut builder, at(1, 1), &table([1, 2, 3]), &config());
        let slot_of = |pid| first.added.iter().find(|p| p.pid == pid).map(|p| p.slot);
        let freed = slot_of(2).unwrap();
        let sample = next(&mut builder, at(2, 2), &table([1, 3, 9, 10]), &config());
        assert_eq!(sample.gone, [freed]);
        let slots: Vec<u32> = sample.added.iter().map(|p| p.slot).collect();
        assert_eq!(slots, [freed, 3]);
    }

    #[test]
    fn io_and_gpu_blocks_hold_only_the_rows_that_have_the_values() {
        let mut t = table([1, 2, 3]);
        t.processes[1].io = Some((5, 6));
        t.processes[2].gpu_busy_permille = Some(70);
        let mut builder = SampleBuilder::default();
        let sample = next(&mut builder, at(1, 1), &t, &config());
        let io = sample.io.unwrap();
        assert_eq!(
            (io.slot.len(), io.read_bps, io.write_bps),
            (1, vec![5], vec![6])
        );
        assert_eq!(sample.gpu.unwrap().busy_permille, [70]);
        // a column the app did not list is neither read nor sent
        let only_cpu = Config {
            columns: ColumnSet::from_configure(&[v1::Column::Cpu.into(), 99, 1]),
            ..config()
        };
        let mut builder = SampleBuilder::default();
        let sample = next(&mut builder, at(1, 1), &t, &only_cpu);
        let columns = sample.columns.unwrap();
        assert_eq!(columns.cpu_permille.len(), 3);
        assert!(columns.private_kib.is_empty() && columns.state.is_empty());
        assert!(sample.io.is_none() && sample.gpu.is_none());
    }

    #[test]
    fn hidden_and_paused_samples_carry_less_and_resume_with_a_diff() {
        let (first, second) = small_tables();
        let mut builder = SampleBuilder::default();
        next(&mut builder, header(1), &first, &config());
        let hidden = Config {
            mode: Mode::Hidden,
            ..config()
        };
        let sample = next(&mut builder, header(2), &second, &hidden);
        assert!(sample.system.is_some());
        assert!(sample.added.is_empty() && sample.gone.is_empty() && sample.columns.is_none());
        assert!(sample.users.is_empty() && sample.apps.is_empty() && sample.io.is_none());
        assert_eq!(builder.held(), first.processes.len());
        let paused = Config {
            mode: Mode::Paused,
            ..config()
        };
        let sample = next(&mut builder, header(3), &second, &paused);
        assert!(sample.system.is_none() && sample.devices.is_none());
        assert_eq!(sample.seq, 3);
        // leaving the hidden state is an ordinary diff against the last table sent
        let sample = next(&mut builder, header(4), &second, &config());
        assert_eq!(sample.gone.len(), 3);
        assert_eq!(sample.added.len(), 2);
    }

    #[test]
    fn devices_come_when_new_or_changed_and_go_by_id() {
        let mut builder = SampleBuilder::default();
        let first = next(
            &mut builder,
            at(1, 1),
            &device_table(devices_first(), 1),
            &config(),
        );
        let devices = first.devices.unwrap();
        assert!(devices.cpu.is_some());
        assert_eq!(
            (devices.disks.len(), devices.nets.len(), devices.gpus.len()),
            (2, 2, 1)
        );
        let same = next(
            &mut builder,
            at(2, 2),
            &device_table(devices_first(), 2),
            &config(),
        );
        assert!(same.devices.is_none());
        let change = next(
            &mut builder,
            at(3, 3),
            &device_table(devices_change(), 3),
            &config(),
        );
        let devices = change.devices.unwrap();
        assert!(devices.cpu.is_none() && devices.gpus.is_empty());
        assert_eq!(devices.disks_gone, [2]);
        assert_eq!(
            devices.nets.iter().map(|n| n.id).collect::<Vec<_>>(),
            [3, 4]
        );
        // a device is never gone and described in the same sample
        assert!(
            devices
                .disks
                .iter()
                .all(|d| !devices.disks_gone.contains(&d.id))
        );
    }

    #[test]
    fn text_users_and_apps_are_cut_to_the_caps() {
        let mut t = table([1, 2]);
        t.processes[0].comm = vec![b'c'; 100];
        t.processes[0].text = Text::Present(Strings::new(
            vec![b'a'; 40_000],
            vec![b'e'; 5000],
            vec![b'g'; 5000],
        ));
        t.processes[1].state = 0xc8;
        t.users = vec![v1::User {
            uid: 1,
            name: vec![b'u'; 300],
        }];
        t.apps = vec![app(1, 2000)];
        let mut builder = SampleBuilder::default();
        let sample = next(&mut builder, header(1), &t, &config());
        let first = &sample.added[0];
        assert_eq!(first.comm.len(), MAX_COMM);
        assert_eq!(first.cmdline.len(), MAX_CMDLINE);
        assert_eq!((first.exe.len(), first.cgroup.len()), (MAX_PATH, MAX_PATH));
        assert_eq!(sample.users[0].name.len(), MAX_NAME);
        assert_eq!(sample.apps[0].name.len(), MAX_APP_TEXT);
        assert_eq!(sample.columns.unwrap().state, [b'S', b'?']);
    }

    #[test]
    fn users_past_the_limit_are_not_sent() {
        let mut t = table([]);
        t.users = (0..MAX_USERS as u32 + 100)
            .map(|uid| v1::User {
                uid,
                name: b"u".to_vec(),
            })
            .collect();
        let mut builder = SampleBuilder::default();
        let sample = next(&mut builder, header(1), &t, &config());
        assert_eq!(sample.users.len(), MAX_USERS);
        // a renamed user is a record, not a new user
        t.users[0].name = b"renamed".to_vec();
        let sample = next(&mut builder, header(2), &t, &config());
        assert_eq!(sample.users.len(), 1);
    }

    #[test]
    fn a_sample_over_the_cap_is_replaced_by_a_header_and_not_committed() {
        let mut builder = SampleBuilder::default();
        let t = table(0..100);
        let built = builder.build(header(5), &t, &config());
        let frame = builder.finish(built, 100);
        assert_eq!(builder.held(), 0);
        let envelope = crate::frame::read_frame(&mut frame.as_slice(), 100)
            .unwrap()
            .unwrap();
        let Some(Body::Sample(sample)) = envelope.body else {
            panic!("not a sample");
        };
        assert_eq!((sample.seq, sample.skipped), (5, 1));
        assert!(sample.added.is_empty() && sample.system.is_none());
        // the next one starts from nothing held
        let sample = next(&mut builder, header(6), &t, &config());
        assert_eq!(sample.added.len(), 100);
        assert!(
            encode_frame(
                &v1::Envelope {
                    body: Some(Body::Sample(sample))
                },
                MAX_FRAME_FROM_HELPER
            )
            .is_ok()
        );
    }
}
