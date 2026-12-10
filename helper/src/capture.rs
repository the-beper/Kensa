// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! The capture archive of the files the helper reads, redacted inside the helper before a byte leaves it: the `capture` command writes it to stdout and the `Capture` request sends it in chunks
//!
//! The archive is an uncompressed POSIX ustar file and the same bytes for the same host: mtime 0, owner 0, no names of owners, mode 0644 for a file and 0777 for a link, no directory entries, member names relative to the root (`proc/stat`) and under 100 bytes. The files are a fixed list under `<root>/proc` (the system-wide counters, `cpuinfo`, `swaps`, `self/mountinfo`) and, per process, `stat`, `status`, `cmdline`, `cgroup`, the `io` of the helper's own processes and the `exe` link. Each file is cut at 4 MiB for the system-wide files and 64 KiB for a process's. Besides, `net/dev` is read for the names of the network interfaces, which are replaced wherever a kernel thread's name holds one, and never archived. Nothing else is ever read: no `environ`, `maps`, `smaps` or `fd`, no file under `/etc`, no host name
//!
//! Every file is opened with `O_NOFOLLOW` on its last component and `O_NONBLOCK` after its parent directory is resolved and found inside the resolved `<root>/proc`, so a link planted in `/proc` cannot lead the walk out of it. The `exe` link is read with `readlink` and never opened. A vanished process or an unreadable file is skipped
//!
//! Names, command lines and mount sources are replaced by numbered stand-ins, the numbers being given in order of first sight within one capture

use std::collections::HashMap;
use std::ffi::OsStr;
use std::fmt;
use std::fs::{self, OpenOptions};
use std::io::Read;
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};

/// The most bytes of the archive that go to the sink at once
pub const CHUNK_BYTES: usize = 1024 * 1024;
/// The largest archive; one more byte is `TooLarge`
pub const MAX_ARCHIVE_BYTES: u64 = 64 * 1024 * 1024;

const MAX_FILE_BYTES: u64 = 64 * 1024;
// The system-wide files grow with the CPUs, disks and interrupts: `cpuinfo` takes about 1.6 KiB per CPU
const MAX_SYSTEM_FILE_BYTES: u64 = 4 * 1024 * 1024;
const BLOCK: usize = 512;
const MAX_NAME: usize = 100;
const MAX_ARGUMENT_MARKS: usize = 200;
// PF_KTHREAD of include/linux/sched.h: the flags of stat are the only way to tell a kernel thread without reading another file
const PF_KTHREAD: u64 = 0x0020_0000;

/// The components of a cgroup path that systemd names by itself and that the capture keeps; `user-<uid>.slice` and `user@<uid>.service` are kept as well
pub const KEPT_CGROUP_COMPONENTS: [&str; 8] = [
    "-.slice",
    "system.slice",
    "user.slice",
    "app.slice",
    "session.slice",
    "background.slice",
    "init.scope",
    "machine.slice",
];

// The types of unit that a redacted cgroup component keeps as its suffix; any other text after the last dot could be a name
const UNIT_SUFFIXES: [&str; 11] = [
    "service",
    "scope",
    "slice",
    "socket",
    "mount",
    "automount",
    "swap",
    "target",
    "timer",
    "path",
    "device",
];

const KEPT_MOUNT_POINTS: [&[u8]; 4] = [b"/", b"/boot", b"/home", b"/var"];
const GENERIC_MOUNT_OPTIONS: [&[u8]; 12] = [
    b"rw",
    b"ro",
    b"nosuid",
    b"nodev",
    b"noexec",
    b"relatime",
    b"noatime",
    b"nodiratime",
    b"strictatime",
    b"sync",
    b"dirsync",
    b"lazytime",
];
const PROC_SUPER_OPTIONS: [&[u8]; 2] = [b"hidepid=", b"subset="];
// A FUSE program names its own subtype (an AppImage mounts as `fuse.<its file name>`), so only these well-known ones stay
const KEPT_FUSE_SUBTYPES: [&[u8]; 7] = [
    b"portal",
    b"gvfsd-fuse",
    b"sshfs",
    b"rclone",
    b"ntfs-3g",
    b"lxcfs",
    b"squashfuse",
];
// The directories of the system's own programs: a process of root keeps its name only when its argv[0] is a program there
const SYSTEM_PROGRAM_DIRS: [&[u8]; 7] = [
    b"/usr/bin/",
    b"/usr/sbin/",
    b"/usr/lib/",
    b"/usr/libexec/",
    b"/bin/",
    b"/sbin/",
    b"/lib/",
];
// The kernel keeps 15 bytes of a process name
const COMM_BYTES: usize = 15;

/// The bounds of one capture and who runs it
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Params {
    /// The most bytes handed to the sink at once
    pub chunk: usize,
    /// The most bytes of the whole archive
    pub max_total: u64,
    /// The effective UID of the helper: only the processes of this user have their `io` read
    pub own_uid: u32,
}

impl Params {
    pub const fn new(own_uid: u32) -> Self {
        Self {
            chunk: CHUNK_BYTES,
            max_total: MAX_ARCHIVE_BYTES,
            own_uid,
        }
    }
}

/// What a sink says when it takes no more of the archive
#[derive(Debug, PartialEq, Eq)]
pub struct Stopped;

#[derive(Debug, PartialEq, Eq)]
pub enum CaptureError {
    /// The archive would pass `Params::max_total`
    TooLarge,
    /// The sink refused a chunk
    Stopped,
    /// The walk cannot go on, with the reason
    Io(String),
}

impl From<Stopped> for CaptureError {
    fn from(_: Stopped) -> Self {
        Self::Stopped
    }
}

impl fmt::Display for CaptureError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::TooLarge => write!(
                f,
                "the archive is larger than {} MiB",
                MAX_ARCHIVE_BYTES >> 20
            ),
            Self::Stopped => f.write_str("the archive was not taken to the end"),
            Self::Io(reason) => f.write_str(reason),
        }
    }
}

impl std::error::Error for CaptureError {}

/// Whether `text` is `prefix`, a decimal number and `suffix`
pub fn is_numbered(text: &str, prefix: &str, suffix: &str) -> bool {
    text.strip_prefix(prefix)
        .and_then(|rest| rest.strip_suffix(suffix))
        .is_some_and(|number| !number.is_empty() && number.bytes().all(|b| b.is_ascii_digit()))
}

/// Whether `component` is what a cgroup component that is not kept becomes: `unit-<n>`, with the type of the unit after a dot when it had one
pub fn is_unit_alias(component: &str) -> bool {
    match component.split_once('.') {
        Some((stem, suffix)) => {
            is_numbered(stem, "unit-", "") && suffix.bytes().all(|b| b.is_ascii_lowercase())
        }
        None => is_numbered(component, "unit-", ""),
    }
}

/// Walks the fixed list under `root`, which holds the `proc` directory, and gives the archive to `sink` in chunks of at most `params.chunk` bytes; returns the size of the archive
pub fn capture<F>(root: &Path, params: Params, sink: F) -> Result<u64, CaptureError>
where
    F: FnMut(&[u8]) -> Result<(), Stopped>,
{
    Walk::new(root, params, sink)?.run()
}

/// Numbers the distinct values it is asked about, from 1
#[derive(Default)]
struct Numbering(HashMap<Vec<u8>, usize>);

impl Numbering {
    fn of(&mut self, key: &[u8]) -> usize {
        if let Some(&number) = self.0.get(key) {
            return number;
        }
        let number = self.0.len() + 1;
        self.0.insert(key.to_vec(), number);
        number
    }
}

#[derive(Default)]
struct MountNames {
    points: Numbering,
    roots: Numbering,
    sources: Numbering,
    fuse_types: Numbering,
}

#[derive(Clone, Copy)]
enum Filter {
    None,
    Cpuinfo,
    Swaps,
    Mountinfo,
}

impl Filter {
    /// Whether the file is read by lines, so that a line the cut at 64 KiB splits is dropped
    fn by_lines(self) -> bool {
        !matches!(self, Self::None)
    }
}

/// The files outside the per-process directories, in the order of the archive: the directory under the root, the file and its redaction
const FIXED: [(&str, &str, Filter); 12] = [
    ("proc", "stat", Filter::None),
    ("proc", "meminfo", Filter::None),
    ("proc", "loadavg", Filter::None),
    ("proc", "uptime", Filter::None),
    ("proc/sys/fs", "file-nr", Filter::None),
    ("proc", "diskstats", Filter::None),
    ("proc/pressure", "cpu", Filter::None),
    ("proc/pressure", "memory", Filter::None),
    ("proc/pressure", "io", Filter::None),
    ("proc", "cpuinfo", Filter::Cpuinfo),
    ("proc", "swaps", Filter::Swaps),
    ("proc/self", "mountinfo", Filter::Mountinfo),
];

/// The ustar writer: members go into a buffer that leaves for the sink whenever it holds a chunk
struct Archive<F> {
    sink: F,
    buffer: Vec<u8>,
    total: u64,
    params: Params,
}

impl<F: FnMut(&[u8]) -> Result<(), Stopped>> Archive<F> {
    fn push(&mut self, bytes: &[u8]) -> Result<(), CaptureError> {
        self.total = self.total.saturating_add(bytes.len() as u64);
        if self.total > self.params.max_total {
            return Err(CaptureError::TooLarge);
        }
        self.buffer.extend_from_slice(bytes);
        let chunk = self.params.chunk.max(1);
        while self.buffer.len() >= chunk {
            let rest = self.buffer.split_off(chunk);
            let full = std::mem::replace(&mut self.buffer, rest);
            (self.sink)(&full)?;
        }
        Ok(())
    }

    /// A regular file; a name that does not fit the header is left out
    fn file(&mut self, name: &str, data: &[u8]) -> Result<(), CaptureError> {
        let Some(header) = header(name, data.len() as u64, b'0', 0o644, b"") else {
            return Ok(());
        };
        self.push(&header)?;
        self.push(data)?;
        self.push(&vec![0_u8; (BLOCK - data.len() % BLOCK) % BLOCK])
    }

    fn symlink(&mut self, name: &str, target: &[u8]) -> Result<(), CaptureError> {
        match header(name, 0, b'2', 0o777, target) {
            Some(header) => self.push(&header),
            None => Ok(()),
        }
    }

    /// The two zero blocks that end the archive, then what is left in the buffer
    fn finish(&mut self) -> Result<u64, CaptureError> {
        self.push(&[0_u8; 2 * BLOCK])?;
        if !self.buffer.is_empty() {
            let last = std::mem::take(&mut self.buffer);
            (self.sink)(&last)?;
        }
        Ok(self.total)
    }
}

fn put(block: &mut [u8; BLOCK], at: usize, bytes: &[u8]) {
    if let Some(field) = block.get_mut(at..at + bytes.len()) {
        field.copy_from_slice(bytes);
    }
}

/// An octal number in `width - 1` digits; the NUL after them is already there
fn octal(block: &mut [u8; BLOCK], at: usize, width: usize, value: u64) {
    let digits = width - 1;
    put(block, at, format!("{value:0digits$o}").as_bytes());
}

/// The header block of a member, or `None` when the name or the link target does not fit its field
fn header(name: &str, size: u64, kind: u8, mode: u64, link: &[u8]) -> Option<[u8; BLOCK]> {
    if name.len() > MAX_NAME || link.len() > MAX_NAME || link.contains(&0) {
        return None;
    }
    let mut block = [0_u8; BLOCK];
    put(&mut block, 0, name.as_bytes());
    octal(&mut block, 100, 8, mode);
    octal(&mut block, 108, 8, 0);
    octal(&mut block, 116, 8, 0);
    octal(&mut block, 124, 12, size);
    octal(&mut block, 136, 12, 0);
    // The checksum counts its own field as spaces
    put(&mut block, 148, b"        ");
    put(&mut block, 156, &[kind]);
    put(&mut block, 157, link);
    put(&mut block, 257, b"ustar\0");
    put(&mut block, 263, b"00");
    octal(&mut block, 329, 8, 0);
    octal(&mut block, 337, 8, 0);
    let sum: u32 = block.iter().map(|&b| u32::from(b)).sum();
    put(&mut block, 148, format!("{sum:06o}\0 ").as_bytes());
    Some(block)
}

struct Walk<F> {
    root: PathBuf,
    // The resolved `<root>/proc`: no file is read unless its resolved parent is inside it
    proc_dir: PathBuf,
    archive: Archive<F>,
    comms: Numbering,
    interfaces: Numbering,
    // The names of the network interfaces of `<root>/proc/net/dev`, longest first: a user may choose them, and the kernel puts them into the names of its threads
    interface_names: Vec<Vec<u8>>,
    units: Numbering,
    swaps: Numbering,
    mounts: MountNames,
    #[cfg(test)]
    opened: Vec<PathBuf>,
}

impl<F: FnMut(&[u8]) -> Result<(), Stopped>> Walk<F> {
    fn new(root: &Path, params: Params, sink: F) -> Result<Self, CaptureError> {
        let proc_dir = fs::canonicalize(root.join("proc")).map_err(|error| {
            CaptureError::Io(format!(
                "cannot resolve {}: {error}",
                root.join("proc").display()
            ))
        })?;
        Ok(Self {
            root: root.to_path_buf(),
            proc_dir,
            archive: Archive {
                sink,
                buffer: Vec::new(),
                total: 0,
                params,
            },
            comms: Numbering::default(),
            interfaces: Numbering::default(),
            interface_names: Vec::new(),
            units: Numbering::default(),
            swaps: Numbering::default(),
            mounts: MountNames::default(),
            #[cfg(test)]
            opened: Vec::new(),
        })
    }

    fn run(&mut self) -> Result<u64, CaptureError> {
        if let Some(net) = self.resolve(&self.proc_dir.join("net")) {
            let dev = self.read_in(&net, "dev", true, MAX_SYSTEM_FILE_BYTES);
            self.interface_names = interface_names(&dev.unwrap_or_default());
        }
        for (dir, file, filter) in FIXED {
            self.fixed(dir, file, filter)?;
        }
        for pid in self.pids()? {
            self.process(pid)?;
        }
        self.archive.finish()
    }

    fn pids(&self) -> Result<Vec<u32>, CaptureError> {
        let entries = fs::read_dir(&self.proc_dir).map_err(|error| {
            CaptureError::Io(format!("cannot list {}: {error}", self.proc_dir.display()))
        })?;
        let mut pids: Vec<u32> = entries
            .filter_map(Result::ok)
            .filter_map(|entry| pid_of(&entry.file_name()))
            .collect();
        pids.sort_unstable();
        Ok(pids)
    }

    /// The directory with its links resolved, when it is inside `<root>/proc`
    fn resolve(&self, dir: &Path) -> Option<PathBuf> {
        let resolved = fs::canonicalize(dir).ok()?;
        resolved.starts_with(&self.proc_dir).then_some(resolved)
    }

    /// The regular file `name` of a resolved directory, at most `max` bytes: never through a link on its last component, never blocking, and never a device or a FIFO that a hostile root put there
    fn read_in(&mut self, dir: &Path, name: &str, by_lines: bool, max: u64) -> Option<Vec<u8>> {
        let path = dir.join(name);
        #[cfg(test)]
        self.opened.push(path.clone());
        let file = OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_NOFOLLOW | libc::O_NONBLOCK | libc::O_CLOEXEC)
            .open(&path)
            .ok()?;
        if !file.metadata().ok()?.is_file() {
            return None;
        }
        let mut data = Vec::new();
        file.take(max).read_to_end(&mut data).ok()?;
        if by_lines {
            data = whole_lines(data, max);
        }
        Some(data)
    }

    /// Whether the link `name` of a resolved directory can be read; its target is never used, only that the process has one
    fn has_link(&mut self, dir: &Path, name: &str) -> bool {
        let path = dir.join(name);
        #[cfg(test)]
        self.opened.push(path.clone());
        fs::read_link(path).is_ok()
    }

    fn fixed(&mut self, dir: &str, file: &str, filter: Filter) -> Result<(), CaptureError> {
        let Some(resolved) = self.resolve(&self.root.join(dir)) else {
            return Ok(());
        };
        let Some(data) = self.read_in(&resolved, file, filter.by_lines(), MAX_SYSTEM_FILE_BYTES)
        else {
            return Ok(());
        };
        let data = match filter {
            Filter::None => data,
            Filter::Cpuinfo => redact_cpuinfo(&data),
            Filter::Swaps => redact_swaps(&data, &mut self.swaps),
            Filter::Mountinfo => redact_mountinfo(&data, &mut self.mounts),
        };
        self.archive.file(&format!("{dir}/{file}"), &data)
    }

    fn process(&mut self, pid: u32) -> Result<(), CaptureError> {
        let Some(dir) = self.resolve(&self.proc_dir.join(pid.to_string())) else {
            return Ok(());
        };
        let stat = self.read_in(&dir, "stat", false, MAX_FILE_BYTES);
        let status = self.read_in(&dir, "status", false, MAX_FILE_BYTES);
        if stat.is_none() && status.is_none() {
            return Ok(());
        }
        let parts = stat.as_deref().and_then(split_stat);
        let (uid, name) = status.as_deref().map_or((None, None), status_fields);
        let comm: &[u8] = parts
            .as_ref()
            .map(|parts| parts.comm)
            .or(name)
            .unwrap_or_default();
        let kernel_thread = parts.as_ref().is_some_and(|parts| parts.kernel_thread);
        let cmdline = self.read_in(&dir, "cmdline", false, MAX_FILE_BYTES);
        let cgroup = self.read_in(&dir, "cgroup", true, MAX_FILE_BYTES);
        // A kernel thread keeps its name but for a network interface in it; a process of root keeps its name only when both files agree on it and it is a system service's program, so that `sudo ./taxes.sh` and a rootful container's processes do not; a stand-in `proc<n>` is never kept, so that the capture of a capture numbers the names as the first did
        let shown = if kernel_thread {
            redact_kernel_thread(comm, &self.interface_names, &mut self.interfaces)
        } else if uid == Some(0)
            && name == Some(comm)
            && is_system_program(cmdline.as_deref().unwrap_or_default(), comm)
            && is_system_service(cgroup.as_deref().unwrap_or_default())
            && !is_comm_stand_in(comm)
        {
            comm.to_vec()
        } else {
            format!("proc{}", self.comms.of(comm)).into_bytes()
        };
        let base = format!("proc/{pid}");
        if let Some(parts) = &parts {
            let data = [parts.head, shown.as_slice(), parts.tail].concat();
            self.archive.file(&format!("{base}/stat"), &data)?;
        }
        if let Some(status) = &status {
            self.archive
                .file(&format!("{base}/status"), &redact_status(status, &shown))?;
        }
        if let Some(cmdline) = &cmdline {
            let data = redact_cmdline(cmdline, &shown);
            self.archive.file(&format!("{base}/cmdline"), &data)?;
        }
        if let Some(cgroup) = &cgroup {
            let data = redact_cgroup(cgroup, &mut self.units);
            self.archive.file(&format!("{base}/cgroup"), &data)?;
        }
        // The files of other users are unreadable anyway
        if uid == Some(self.archive.params.own_uid)
            && let Some(io) = self.read_in(&dir, "io", false, MAX_FILE_BYTES)
        {
            self.archive.file(&format!("{base}/io"), &io)?;
        }
        if self.has_link(&dir, "exe") {
            let target = [b"/usr/bin/".as_slice(), shown.as_slice()].concat();
            self.archive.symlink(&format!("{base}/exe"), &target)?;
        }
        Ok(())
    }
}

/// Whether `comm` is a name that this capture gave to a process: `proc<n>`
fn is_comm_stand_in(comm: &[u8]) -> bool {
    comm.strip_prefix(b"proc")
        .is_some_and(|digits| !digits.is_empty() && digits.iter().all(u8::is_ascii_digit))
}

/// Whether argv[0] is an absolute path in a directory of the system's programs whose file name, cut as the kernel cuts names, is `comm`
fn is_system_program(cmdline: &[u8], comm: &[u8]) -> bool {
    let argv0 = cmdline.split(|&b| b == 0).next().unwrap_or_default();
    let in_system_dir = SYSTEM_PROGRAM_DIRS.iter().any(|dir| argv0.starts_with(dir))
        && !argv0.windows(2).any(|pair| pair == b"..");
    let file_name = argv0.rsplit(|&b| b == b'/').next().unwrap_or_default();
    let cut = file_name.get(..COMM_BYTES).unwrap_or(file_name);
    in_system_dir && !comm.is_empty() && cut == comm
}

/// Whether the unified cgroup line puts the process in the root, `init.scope` or a service of `system.slice`, where the system's own services run
fn is_system_service(cgroup: &[u8]) -> bool {
    cgroup.split(|&b| b == b'\n').any(|line| {
        line.strip_prefix(b"0::").is_some_and(|path| {
            path == b"/"
                || path == b"/init.scope"
                || path
                    .strip_prefix(b"/system.slice/")
                    .is_some_and(|unit| unit.ends_with(b".service") && !unit.contains(&b'/'))
        })
    })
}

/// The interface names of `/proc/net/dev`, the part before the colon of each line after the two headers, longest first so that a name inside another is replaced after it; `lo` is the kernel's own and a part of many words
fn interface_names(dev: &[u8]) -> Vec<Vec<u8>> {
    let mut names: Vec<Vec<u8>> = dev
        .split(|&b| b == b'\n')
        .skip(2)
        .filter_map(|line| line.split(|&b| b == b':').next())
        .map(|name| name.trim_ascii().to_vec())
        .filter(|name| !name.is_empty() && name != b"lo")
        .collect();
    names.sort_by(|a, b| b.len().cmp(&a.len()).then_with(|| a.cmp(b)));
    names.dedup();
    names
}

/// Where a kernel thread's name holds the name of a network interface (`napi/<if>-N`, `wg-crypt-<if>`, `kworker/R-wg-crypt-<if>`, `irq/N-<if>-TxRx-0`), the name becomes `if<n>`; a name counts only between the start or the end and one of `/ - : + _ . @` or a space, so that it is never a part of another word
fn redact_kernel_thread(comm: &[u8], names: &[Vec<u8>], interfaces: &mut Numbering) -> Vec<u8> {
    let mut out = comm.to_vec();
    for name in names {
        if out
            .windows(name.len())
            .any(|window| window == name.as_slice())
        {
            out = replace_word(&out, name, |stand_in| {
                format!("if{}", interfaces.of(stand_in)).into_bytes()
            });
        }
    }
    // An interface that is gone by now, renamed since or in another network namespace still names these threads
    if let Some(rest) = out.strip_prefix(b"napi/")
        && !is_stand_in(rest)
    {
        let at = rest.iter().rposition(|&b| b == b'-').unwrap_or(rest.len());
        let (interface, tail) = rest.split_at(at);
        return [
            b"napi/if".as_slice(),
            interfaces.of(interface).to_string().as_bytes(),
            tail,
        ]
        .concat();
    }
    for marker in [b"wg-crypt-".as_slice(), b"wg-kex-".as_slice()] {
        if let Some(at) = out
            .windows(marker.len())
            .position(|window| window == marker)
        {
            let (head, interface) = out.split_at(at + marker.len());
            if !is_stand_in(interface) {
                out = [head, format!("if{}", interfaces.of(interface)).as_bytes()].concat();
            }
        }
    }
    out
}

/// Whether `text` begins with a stand-in `if<n>` that ends at `-` or at the end, so that an interface really named `ifhome` is not taken for one
fn is_stand_in(text: &[u8]) -> bool {
    let Some(digits) = text.strip_prefix(b"if") else {
        return false;
    };
    let end = digits
        .iter()
        .position(|&b| b == b'-')
        .unwrap_or(digits.len());
    let number = digits.get(..end).unwrap_or_default();
    !number.is_empty() && number.iter().all(u8::is_ascii_digit)
}

fn is_word_boundary(byte: Option<&u8>) -> bool {
    byte.is_none_or(|b| matches!(b, b'/' | b'-' | b':' | b'+' | b'_' | b' ' | b'.' | b'@'))
}

/// `text` with each whole-word occurrence of `word` replaced by what `stand_in` gives for it
fn replace_word(text: &[u8], word: &[u8], mut stand_in: impl FnMut(&[u8]) -> Vec<u8>) -> Vec<u8> {
    let mut out = Vec::with_capacity(text.len());
    let mut at = 0;
    while at < text.len() {
        let rest = text.get(at..).unwrap_or_default();
        let before = at.checked_sub(1).and_then(|i| text.get(i));
        let after = text.get(at + word.len());
        if !word.is_empty()
            && rest.starts_with(word)
            && is_word_boundary(before)
            && is_word_boundary(after)
        {
            out.extend(stand_in(word));
            at += word.len();
        } else {
            out.extend(text.get(at));
            at += 1;
        }
    }
    out
}

fn pid_of(name: &OsStr) -> Option<u32> {
    let name = name.to_str()?;
    // u32::from_str alone would also accept a leading +
    if !name.is_empty() && name.bytes().all(|byte| byte.is_ascii_digit()) {
        name.parse::<u32>().ok().filter(|&pid| pid > 0)
    } else {
        None
    }
}

/// The text up to the last line the cut at the size bound left whole
fn whole_lines(mut text: Vec<u8>, max: u64) -> Vec<u8> {
    if text.len() as u64 >= max {
        let end = text
            .iter()
            .rposition(|&b| b == b'\n')
            .map_or(0, |at| at + 1);
        text.truncate(end);
    }
    text
}

fn decimal(text: &[u8]) -> Option<u64> {
    if text.is_empty() || !text.iter().all(u8::is_ascii_digit) {
        return None;
    }
    std::str::from_utf8(text).ok()?.parse().ok()
}

fn made_of(text: &[u8], allowed: impl Fn(u8) -> bool) -> bool {
    !text.is_empty() && text.iter().all(|&b| allowed(b))
}

/// `stat` split around its command name, which may hold spaces and parentheses, so it ends at the last closing one
struct StatParts<'a> {
    /// The text up to and including the opening parenthesis
    head: &'a [u8],
    comm: &'a [u8],
    /// The text from the closing parenthesis
    tail: &'a [u8],
    kernel_thread: bool,
}

fn split_stat(text: &[u8]) -> Option<StatParts<'_>> {
    let open = text.iter().position(|&b| b == b'(')?;
    let close = text.iter().rposition(|&b| b == b')')?;
    let tail = text.get(close..)?;
    // After `) `: state, ppid, pgrp, session, tty, tpgid, flags
    let flags = tail
        .get(2..)
        .and_then(|fields| fields.split(|&b| b == b' ').nth(6))
        .and_then(decimal);
    Some(StatParts {
        head: text.get(..=open)?,
        comm: text.get(open + 1..close)?,
        tail,
        kernel_thread: flags.is_some_and(|flags| flags & PF_KTHREAD != 0),
    })
}

/// The real UID and the `Name` of a `status` file, the first of each
fn status_fields(text: &[u8]) -> (Option<u32>, Option<&[u8]>) {
    let (mut uid, mut name) = (None, None);
    for line in text.split(|&b| b == b'\n') {
        if name.is_none()
            && let Some(value) = line.strip_prefix(b"Name:")
        {
            name = Some(value.trim_ascii());
        }
        if uid.is_none()
            && let Some(value) = line.strip_prefix(b"Uid:")
        {
            uid = value
                .split(|b| b.is_ascii_whitespace())
                .find(|field| !field.is_empty())
                .and_then(decimal)
                .and_then(|uid| u32::try_from(uid).ok());
        }
    }
    (uid, name)
}

fn redact_status(text: &[u8], shown: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(text.len());
    for line in text.split_inclusive(|&b| b == b'\n') {
        if line.starts_with(b"Name:") {
            out.extend_from_slice(b"Name:\t");
            out.extend_from_slice(shown);
            if line.ends_with(b"\n") {
                out.push(b'\n');
            }
        } else {
            out.extend_from_slice(line);
        }
    }
    out
}

/// The first argument becomes `/usr/bin/<shown>` and every other one a run of `x` as long as it was, at most 200; the separators and the end stay as they were
fn redact_cmdline(text: &[u8], shown: &[u8]) -> Vec<u8> {
    if text.is_empty() {
        return Vec::new();
    }
    let terminated = text.ends_with(&[0_u8]);
    let body = text.strip_suffix(&[0_u8]).unwrap_or(text);
    let mut out = [b"/usr/bin/".as_slice(), shown].concat();
    for argument in body.split(|&b| b == 0).skip(1) {
        out.push(0);
        out.extend(std::iter::repeat_n(
            b'x',
            argument.len().min(MAX_ARGUMENT_MARKS),
        ));
    }
    if terminated {
        out.push(0);
    }
    out
}

fn redact_cgroup(text: &[u8], units: &mut Numbering) -> Vec<u8> {
    let mut out = Vec::new();
    for line in text.split(|&b| b == b'\n') {
        // `hierarchy:controllers:path`; a line of another shape is dropped
        let mut parts = line.splitn(3, |&b| b == b':');
        let (Some(id), Some(controllers), Some(path)) = (parts.next(), parts.next(), parts.next())
        else {
            continue;
        };
        if !made_of(id, |b| b.is_ascii_digit())
            || !controllers
                .iter()
                .all(|&b| b.is_ascii_alphanumeric() || matches!(b, b'_' | b'=' | b',' | b'-'))
        {
            continue;
        }
        out.extend_from_slice(id);
        out.push(b':');
        out.extend_from_slice(controllers);
        out.push(b':');
        for (index, component) in path.split(|&b| b == b'/').enumerate() {
            if index > 0 {
                out.push(b'/');
            }
            out.extend_from_slice(&redact_component(component, units));
        }
        out.push(b'\n');
    }
    out
}

fn redact_component(component: &[u8], units: &mut Numbering) -> Vec<u8> {
    if component.is_empty() {
        return Vec::new();
    }
    if let Ok(text) = std::str::from_utf8(component) {
        let kept = KEPT_CGROUP_COMPONENTS.contains(&text)
            || is_numbered(text, "user-", ".slice")
            || is_numbered(text, "user@", ".service");
        if kept {
            return component.to_vec();
        }
    }
    let number = units.of(component);
    let suffix = component
        .iter()
        .rposition(|&b| b == b'.')
        .and_then(|dot| component.get(dot + 1..))
        .filter(|suffix| {
            UNIT_SUFFIXES
                .iter()
                .any(|known| known.as_bytes() == *suffix)
        });
    match suffix {
        Some(suffix) => [format!("unit-{number}.").as_bytes(), suffix].concat(),
        None => format!("unit-{number}").into_bytes(),
    }
}

fn redact_cpuinfo(text: &[u8]) -> Vec<u8> {
    text.split_inclusive(|&b| b == b'\n')
        .filter(|line| {
            let key = line.split(|&b| b == b':').next().unwrap_or_default();
            !key.trim_ascii()
                .get(..6)
                .is_some_and(|start| start.eq_ignore_ascii_case(b"serial"))
        })
        .flatten()
        .copied()
        .collect()
}

/// A swap file outside `/dev` becomes `/swap<n>`; the header line and the other columns stay
fn redact_swaps(text: &[u8], files: &mut Numbering) -> Vec<u8> {
    let mut out = Vec::with_capacity(text.len());
    for line in text.split_inclusive(|&b| b == b'\n') {
        let end = line
            .iter()
            .position(u8::is_ascii_whitespace)
            .unwrap_or(line.len());
        let (name, rest) = line.split_at(end);
        // A device directly under `/dev` is the kernel's name; `/dev/mapper/<name>` and a file in `/dev/shm` are a user's
        let in_dev = name.strip_prefix(b"/dev/").is_some_and(|device| {
            !device.is_empty()
                && made_of(device, |b| {
                    b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_')
                })
        });
        if name.is_empty() || name == b"Filename" || in_dev {
            out.extend_from_slice(line);
        } else {
            out.extend_from_slice(format!("/swap{}", files.of(name)).as_bytes());
            out.extend_from_slice(rest);
        }
    }
    out
}

fn redact_mountinfo(text: &[u8], names: &mut MountNames) -> Vec<u8> {
    let mut out = Vec::new();
    for line in text.split(|&b| b == b'\n') {
        if let Some(redacted) = redact_mount_line(line, names) {
            out.extend_from_slice(&redacted);
            out.push(b'\n');
        }
    }
    out
}

fn keep_tokens(list: &[u8], keep: impl Fn(&[u8]) -> bool) -> Vec<u8> {
    let mut out = Vec::new();
    for token in list.split(|&b| b == b',').filter(|token| keep(token)) {
        if !out.is_empty() {
            out.push(b',');
        }
        out.extend_from_slice(token);
    }
    out
}

fn is_proc_option(token: &[u8]) -> bool {
    PROC_SUPER_OPTIONS.iter().any(|prefix| {
        token
            .strip_prefix(*prefix)
            .is_some_and(|value| made_of(value, |b| b.is_ascii_alphanumeric() || b == b'_'))
    })
}

// A mountinfo line is `id parent major:minor root mount-point options [optional fields] - fstype source super-options`; a line of another shape is dropped
fn redact_mount_line(line: &[u8], names: &mut MountNames) -> Option<Vec<u8>> {
    let fields: Vec<&[u8]> = line.split(|&b| b == b' ').collect();
    let dash = 6 + fields.get(6..)?.iter().position(|&field| field == b"-")?;
    let (id, parent, device) = (*fields.first()?, *fields.get(1)?, *fields.get(2)?);
    let (root, point, options) = (*fields.get(3)?, *fields.get(4)?, *fields.get(5)?);
    let optional = fields.get(6..dash)?;
    let fs_type = *fields.get(dash + 1)?;
    let (source, super_options) = (*fields.get(dash + 2)?, *fields.get(dash + 3)?);
    let sane = made_of(id, |b| b.is_ascii_digit())
        && made_of(parent, |b| b.is_ascii_digit())
        && made_of(device, |b| b.is_ascii_digit() || b == b':')
        && made_of(fs_type, |b| {
            b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b'-')
        });
    if !sane {
        return None;
    }
    let options = keep_tokens(options, |token| GENERIC_MOUNT_OPTIONS.contains(&token));
    let super_options = keep_tokens(super_options, |token| {
        token == b"rw" || token == b"ro" || (fs_type == b"proc" && is_proc_option(token))
    });
    if options.is_empty() || super_options.is_empty() {
        return None;
    }
    let root = if root == b"/" {
        root.to_vec()
    } else {
        format!("/{}", names.roots.of(root)).into_bytes()
    };
    let point = if KEPT_MOUNT_POINTS.contains(&point) {
        point.to_vec()
    } else {
        format!("/mnt/{}", names.points.of(point)).into_bytes()
    };
    let source = if source == fs_type || source == b"none" {
        source.to_vec()
    } else {
        format!("dev{}", names.sources.of(source)).into_bytes()
    };
    // The part after the first dot (`fuse.<subtype>`, `fuseblk.<subtype>`) is the FUSE program's own word
    let fs_type = match fs_type.iter().position(|&b| b == b'.') {
        Some(dot) => {
            let (kind, subtype) = fs_type.split_at(dot);
            let subtype = subtype.get(1..).unwrap_or_default();
            if KEPT_FUSE_SUBTYPES.contains(&subtype) {
                fs_type.to_vec()
            } else {
                [
                    kind,
                    format!(".{}", names.fuse_types.of(subtype)).as_bytes(),
                ]
                .concat()
            }
        }
        None => fs_type.to_vec(),
    };
    let mut out = vec![
        id.to_vec(),
        parent.to_vec(),
        device.to_vec(),
        root,
        point,
        options,
    ];
    // The kernel's own words, such as `shared:7`, `master:2` and `unbindable`
    out.extend(
        optional
            .iter()
            .filter(|token| {
                made_of(token, |b| {
                    b.is_ascii_lowercase() || b.is_ascii_digit() || matches!(b, b'_' | b':')
                })
            })
            .map(|token| token.to_vec()),
    );
    out.extend([b"-".to_vec(), fs_type, source, super_options]);
    Some(out.join(&b' '))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::noise::{Noise, assemble, fuzz_rounds};
    use std::collections::{BTreeMap, BTreeSet};
    use std::os::unix::fs::symlink;

    const OWN: u32 = 5000;

    fn temp_dir(tag: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("kensa-capture-{}-{tag}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn put_file(root: &Path, rel: &str, data: &[u8]) {
        let path = root.join(rel);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, data).unwrap();
    }

    struct Member {
        name: String,
        kind: u8,
        mode: u32,
        link: String,
        data: Vec<u8>,
    }

    /// The reader of a test: checks every header the way tar does, then the two zero blocks at the end
    fn read_archive(bytes: &[u8]) -> Vec<Member> {
        assert_eq!(bytes.len() % BLOCK, 0);
        let mut members = Vec::new();
        let mut at = 0;
        loop {
            let header = &bytes[at..at + BLOCK];
            at += BLOCK;
            if header.iter().all(|&b| b == 0) {
                let rest = &bytes[at..];
                assert!(rest.len() == BLOCK && rest.iter().all(|&b| b == 0));
                return members;
            }
            let text = |from: usize, to: usize| {
                let field = header[from..to].split(|&b| b == 0).next().unwrap();
                String::from_utf8_lossy(field).into_owned()
            };
            let number =
                |from: usize, to: usize| u64::from_str_radix(text(from, to).trim(), 8).unwrap();
            let sum: u64 = header
                .iter()
                .enumerate()
                .map(|(index, &b)| {
                    if (148..156).contains(&index) {
                        32
                    } else {
                        u64::from(b)
                    }
                })
                .sum();
            assert_eq!(number(148, 154), sum, "checksum of {}", text(0, 100));
            assert_eq!(&header[148 + 6..148 + 8], b"\0 ");
            assert_eq!(&header[257..265], b"ustar\x0000");
            assert_eq!(
                (number(108, 115), number(116, 123), number(136, 147)),
                (0, 0, 0)
            );
            assert!(header[265..329].iter().all(|&b| b == 0), "owner names");
            let size = number(124, 135) as usize;
            let data = bytes[at..at + size].to_vec();
            at += size.div_ceil(BLOCK) * BLOCK;
            members.push(Member {
                name: text(0, 100),
                kind: header[156],
                mode: number(100, 107) as u32,
                link: text(157, 257),
                data,
            });
        }
    }

    fn archive_of(root: &Path, params: Params) -> Vec<u8> {
        let mut out = Vec::new();
        let total = capture(root, params, |chunk| {
            out.extend_from_slice(chunk);
            Ok(())
        })
        .unwrap();
        assert_eq!(total, out.len() as u64);
        out
    }

    fn find<'a>(members: &'a [Member], name: &str) -> &'a Member {
        members
            .iter()
            .find(|member| member.name == name)
            .unwrap_or_else(|| panic!("no member {name}"))
    }

    fn contains(haystack: &[u8], needle: &[u8]) -> bool {
        haystack
            .windows(needle.len())
            .any(|window| window == needle)
    }

    // The mountinfo of a host that mounts what a user's files could name
    const MOUNTINFO: &[u8] = b"\
24 1 8:2 / / rw,relatime shared:1 - ext4 /dev/sda2 rw,errors=remount-ro
25 24 8:1 /secret-dir /boot/efi rw,noatime - vfat /dev/sda1 rw
26 24 0:50 / /home/someone/data rw,relatime,uid=1000 shared:3 - nfs4 192.0.2.7:/export/alice rw,vers=4.2,addr=192.0.2.7,clientaddr=192.0.2.9
27 24 0:51 /@home /home rw,relatime master:2 - btrfs /dev/mapper/cryptroot rw,subvol=/@home/alice
28 24 0:5 / /proc rw,nosuid,nodev,noexec,relatime - proc proc rw,hidepid=invisible
29 24 0:20 / /run/user/1000 rw,nosuid,nodev,relatime - tmpfs tmpfs rw,size=1638400k,mode=700,uid=1000,gid=1000
30 24 0:60 / /tmp/.mount_TaxRet rw,nosuid,nodev,relatime - fuse.TaxReturn.AppImage TaxReturn.AppImage ro,user_id=1000
";

    const STAT_TAIL: &str =
        "0 0 0 20 0 1 0 5 1000 20 18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0\n";

    fn stat_of(pid: u32, comm: &[u8], flags: u64) -> Vec<u8> {
        [
            format!("{pid} (").as_bytes(),
            comm,
            format!(") S 1 {pid} {pid} 0 -1 {flags} 0 0 0 0 {STAT_TAIL}").as_bytes(),
        ]
        .concat()
    }

    fn process(root: &Path, pid: u32, stat: &[u8], uid: Option<u32>, name: &[u8]) {
        let dir = format!("proc/{pid}");
        put_file(root, &format!("{dir}/stat"), stat);
        if let Some(uid) = uid {
            let status = [
                b"Name:\t".as_slice(),
                name,
                format!("\nUmask:\t0022\nTgid:\t{pid}\nUid:\t{uid}\t{uid}\t{uid}\t{uid}\nGid:\t{uid}\t{uid}\t{uid}\t{uid}\n").as_bytes(),
            ]
            .concat();
            put_file(root, &format!("{dir}/status"), &status);
        }
        // The files that must never be read
        put_file(root, &format!("{dir}/environ"), b"SECRET_ENV=zz-env\0");
        put_file(
            root,
            &format!("{dir}/maps"),
            b"55d0-55d1 r-xp 0 08:02 1 /home/alice/ENVMAPS\n",
        );
        put_file(root, &format!("{dir}/smaps"), b"ENVMAPS\n");
        put_file(root, &format!("{dir}/fd/3"), b"FDTARGET-secret");
        put_file(root, &format!("{dir}/io"), b"rchar: 777777777\nwchar: 1\n");
    }

    /// A root with processes of root, of another user, of the helper's own user and a kernel thread, all with text that must not survive
    fn hostile_root(tag: &str) -> PathBuf {
        let root = temp_dir(tag);
        for (name, data) in [
            ("proc/stat", "cpu  1 2 3 4\nbtime 1765000000\n"),
            ("proc/meminfo", "MemTotal:       16318464 kB\n"),
            ("proc/loadavg", "0.52 0.58 1.07 3/1234 5678\n"),
            ("proc/uptime", "12345.67 54321.00\n"),
            ("proc/sys/fs/file-nr", "4096\t0\t9223372036854775807\n"),
            (
                "proc/diskstats",
                "   8       0 sda 1 2 3 4 5 6 7 8 9 10 11\n",
            ),
            (
                "proc/pressure/cpu",
                "some avg10=0.00 avg60=0.00 avg300=0.00 total=1\n",
            ),
            (
                "proc/pressure/memory",
                "some avg10=0.00 avg60=0.00 avg300=0.00 total=2\n",
            ),
            (
                "proc/pressure/io",
                "some avg10=0.00 avg60=0.00 avg300=0.00 total=3\n",
            ),
            (
                "proc/cpuinfo",
                "processor\t: 0\nmodel name\t: Fake CPU\nSerial\t\t: 10000000deadbeef\n\nprocessor\t: 1\nserial number: deadbeef\n",
            ),
            (
                "proc/swaps",
                "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n/dev/zram0\tpartition\t4194300\t0\t100\n/home/alice/swapfile\tfile\t1048572\t0\t-2\n/dev/mapper/cryptswap-x\tpartition\t1048572\t0\t-3\n",
            ),
            // Things the list does not name
            ("proc/net/tcp", "0: 0100007F:0035 deadbeef\n"),
            ("proc/sys/kernel/hostname", "alice-laptop\n"),
            ("etc/passwd", "alice:x:1000:1000::/home/alice:/bin/sh\n"),
            ("etc/hostname", "alice-laptop\n"),
        ] {
            put_file(&root, name, data.as_bytes());
        }
        put_file(&root, "proc/self/mountinfo", MOUNTINFO);

        let started = 4_194_560;
        process(
            &root,
            1,
            &stat_of(1, b"systemd", started),
            Some(0),
            b"systemd",
        );
        put_file(
            &root,
            "proc/1/cmdline",
            b"/usr/lib/systemd/systemd\0--user\0--secret-flag=hunter2\0",
        );
        put_file(&root, "proc/1/cgroup", b"0::/init.scope\n");
        symlink("/usr/lib/systemd/systemd", root.join("proc/1/exe")).unwrap();

        process(
            &root,
            2,
            &stat_of(2, b"kthreadd", 2_129_984),
            Some(0),
            b"kthreadd",
        );
        put_file(&root, "proc/2/cmdline", b"");
        put_file(&root, "proc/2/cgroup", b"0::/\n");

        // A kernel thread with no status: the flags of stat say what it is
        process(&root, 3, &stat_of(3, b"ksoftirqd/0", 2_129_984), None, b"");

        // Another user's process, with a name that has parentheses and a byte that is not text
        let odd = b"secret) (zz\xff";
        process(&root, 1234, &stat_of(1234, odd, 4_194_304), Some(4711), odd);
        put_file(
            &root,
            "proc/1234/cmdline",
            b"/home/alice/bin/alice-editor\0/home/alice/notes/passwords.txt\0--token=s3cr3t\0",
        );
        put_file(&root, "proc/1234/cgroup", b"0::/user.slice/user-4711.slice/user@4711.service/app.slice/app-org.example.SecretApp-1234.scope\n");
        symlink("/home/alice/bin/alice-editor", root.join("proc/1234/exe")).unwrap();

        // The helper's own user: its io is read
        process(
            &root,
            1300,
            &stat_of(1300, b"mine-proc", 4_194_304),
            Some(OWN),
            b"mine-proc",
        );
        put_file(&root, "proc/1300/cmdline", b"/home/alice/bin/mine\0-v");
        put_file(
            &root,
            "proc/1300/cgroup",
            b"0::/user.slice/user-5000.slice/session-3.scope\n",
        );
        put_file(&root, "proc/1300/io", b"rchar: 12\nwchar: 34\n");

        // Root's processes with names a person chose: a script run through sudo, and a program from a home folder
        process(
            &root,
            1400,
            &stat_of(1400, b"taxes.sh", 4_194_304),
            Some(0),
            b"taxes.sh",
        );
        put_file(&root, "proc/1400/cmdline", b"/bin/bash\0./taxes.sh\0");
        process(
            &root,
            1401,
            &stat_of(1401, b"tool", 4_194_304),
            Some(0),
            b"tool",
        );
        put_file(&root, "proc/1401/cmdline", b"/opt/taxtool/tool\0");
        // Kernel threads named after a network interface, which a user may rename, and one that /proc/net/dev names
        put_file(
            &root,
            "proc/net/dev",
            b"Inter-|   Receive\n face |bytes\n    lo: 1\n homelan: 2\n",
        );
        process(
            &root,
            1502,
            &stat_of(1502, b"irq/77-homelan-0", 2_129_984),
            Some(0),
            b"irq/77-homelan-0",
        );
        process(
            &root,
            1500,
            &stat_of(1500, b"napi/homewifi-5", 2_129_984),
            Some(0),
            b"napi/homewifi-5",
        );
        process(
            &root,
            1501,
            &stat_of(1501, b"wg-crypt-wgoffice", 2_129_984),
            Some(0),
            b"wg-crypt-wgoffice",
        );
        root
    }

    const PLANTED: [&[u8]; 25] = [
        b"homelan",
        b"TaxReturn",
        b"cryptswap",
        b"taxes",
        b"taxtool",
        b"homewifi",
        b"wgoffice",
        b"alice",
        b"hunter2",
        b"s3cr3t",
        b"passwords",
        b"SecretApp",
        b"secret) (zz",
        b"\xff",
        b"zz-env",
        b"someone",
        b"192.0.2",
        b"subvol",
        b"cryptroot",
        b"deadbeef",
        b"ENVMAPS",
        b"FDTARGET",
        b"777777777",
        b"secret-dir",
        b"export",
    ];

    fn on_the_list(name: &str) -> bool {
        if FIXED
            .iter()
            .any(|(dir, file, _)| name == format!("{dir}/{file}"))
        {
            return true;
        }
        let mut parts = name.split('/');
        let (proc, pid, file, none) = (parts.next(), parts.next(), parts.next(), parts.next());
        proc == Some("proc")
            && pid.is_some_and(|pid| !pid.is_empty() && pid.bytes().all(|b| b.is_ascii_digit()))
            && matches!(
                file,
                Some("stat" | "status" | "cmdline" | "cgroup" | "io" | "exe")
            )
            && none.is_none()
    }

    #[test]
    fn the_archive_holds_only_the_fixed_list_redacted() {
        let root = hostile_root("list");
        let bytes = archive_of(&root, Params::new(OWN));
        let members = read_archive(&bytes);
        for member in &members {
            assert!(on_the_list(&member.name), "{}", member.name);
            assert!(member.name.len() <= MAX_NAME);
            assert!(member.kind == b'0' || member.kind == b'2');
            assert_eq!(member.mode, if member.kind == b'2' { 0o777 } else { 0o644 });
            for planted in PLANTED {
                assert!(
                    !contains(&member.data, planted) && !contains(member.link.as_bytes(), planted),
                    "{} holds {}",
                    member.name,
                    String::from_utf8_lossy(planted)
                );
            }
        }
        // The names are in the order of the list, then by PID
        let names: Vec<&str> = members.iter().map(|m| m.name.as_str()).collect();
        assert_eq!(
            &names[..11],
            [
                "proc/stat",
                "proc/meminfo",
                "proc/loadavg",
                "proc/uptime",
                "proc/sys/fs/file-nr",
                "proc/diskstats",
                "proc/pressure/cpu",
                "proc/pressure/memory",
                "proc/pressure/io",
                "proc/cpuinfo",
                "proc/swaps",
            ]
        );
        assert_eq!(names[11], "proc/self/mountinfo");
        // Nothing outside the list
        for absent in [
            "proc/net/tcp",
            "proc/sys/kernel/hostname",
            "etc/passwd",
            "etc/hostname",
            "proc/1/environ",
            "proc/1/maps",
        ] {
            assert!(!names.contains(&absent), "{absent}");
        }
        assert_eq!(
            find(&members, "proc/stat").data,
            b"cpu  1 2 3 4\nbtime 1765000000\n"
        );

        // Root's processes and the kernel threads keep their names
        assert!(
            find(&members, "proc/1/stat")
                .data
                .starts_with(b"1 (systemd) S 1 ")
        );
        assert!(
            find(&members, "proc/2/stat")
                .data
                .starts_with(b"2 (kthreadd) S ")
        );
        assert!(
            find(&members, "proc/3/stat")
                .data
                .starts_with(b"3 (ksoftirqd/0) S ")
        );
        assert!(!names.contains(&"proc/3/status"));
        assert!(contains(
            &find(&members, "proc/1/status").data,
            b"Name:\tsystemd\n"
        ));
        let exe = find(&members, "proc/1/exe");
        assert_eq!(
            (exe.kind, exe.link.as_str(), exe.data.len()),
            (b'2', "/usr/bin/systemd", 0)
        );
        assert!(!names.contains(&"proc/2/exe"));
        let x = |count: usize| "x".repeat(count);
        assert_eq!(
            find(&members, "proc/1/cmdline").data,
            format!("/usr/bin/systemd\0{}\0{}\0", x(6), x(21)).as_bytes()
        );
        assert_eq!(find(&members, "proc/1/cgroup").data, b"0::/init.scope\n");
        assert_eq!(find(&members, "proc/2/cmdline").data, b"");

        // Another user's process is numbered
        assert!(
            find(&members, "proc/1234/stat")
                .data
                .starts_with(b"1234 (proc1) S 1 1234 1234 0 -1 4194304 ")
        );
        assert!(contains(
            &find(&members, "proc/1234/status").data,
            b"Name:\tproc1\n"
        ));
        assert!(contains(
            &find(&members, "proc/1234/status").data,
            b"Uid:\t4711\t"
        ));
        assert_eq!(find(&members, "proc/1234/exe").link, "/usr/bin/proc1");
        assert_eq!(
            find(&members, "proc/1234/cmdline").data,
            format!("/usr/bin/proc1\0{}\0{}\0", x(31), x(14)).as_bytes()
        );
        assert_eq!(
            find(&members, "proc/1234/cgroup").data,
            b"0::/user.slice/user-4711.slice/user@4711.service/app.slice/unit-1.scope\n"
        );
        assert_eq!(
            find(&members, "proc/1300/cgroup").data,
            b"0::/user.slice/user-5000.slice/unit-2.scope\n"
        );
        assert_eq!(
            find(&members, "proc/1300/cmdline").data,
            format!("/usr/bin/proc2\0{}", x(2)).as_bytes()
        );

        // Only the helper's own user has its io read
        assert_eq!(
            find(&members, "proc/1300/io").data,
            b"rchar: 12\nwchar: 34\n"
        );
        for pid in [1, 2, 3, 1234] {
            assert!(!names.contains(&format!("proc/{pid}/io").as_str()), "{pid}");
        }

        // The serial lines are gone and the rest of cpuinfo stays
        assert_eq!(
            find(&members, "proc/cpuinfo").data,
            b"processor\t: 0\nmodel name\t: Fake CPU\n\nprocessor\t: 1\n"
        );
        assert_eq!(
            find(&members, "proc/swaps").data,
            b"Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n/dev/zram0\tpartition\t4194300\t0\t100\n/swap1\tfile\t1048572\t0\t-2\n/swap2\tpartition\t1048572\t0\t-3\n"
        );
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn the_redaction_rules_in_detail() {
        let mut names = MountNames::default();
        assert_eq!(
            String::from_utf8(redact_mountinfo(MOUNTINFO, &mut names)).unwrap(),
            "\
24 1 8:2 / / rw,relatime shared:1 - ext4 dev1 rw
25 24 8:1 /1 /mnt/1 rw,noatime - vfat dev2 rw
26 24 0:50 / /mnt/2 rw,relatime shared:3 - nfs4 dev3 rw
27 24 0:51 /2 /home rw,relatime master:2 - btrfs dev4 rw
28 24 0:5 / /mnt/3 rw,nosuid,nodev,noexec,relatime - proc proc rw,hidepid=invisible
29 24 0:20 / /mnt/4 rw,nosuid,nodev,relatime - tmpfs tmpfs rw
30 24 0:60 / /mnt/5 rw,nosuid,nodev,relatime - fuse.1 dev5 ro
"
        );
        // A line of another shape, an option list with nothing generic and a stand-in name that came back
        let lines = b"short line\n1 2 3:4 / /var - ext4 /dev/x rw\n5 6 7:8 / /var xyz - ext4 /dev/x rw\n9 10 0:1 / /var rw - fuse.sshfs me@host:/ rw,user_id=1000\n11 12 0:2 / /var rw - fuse.Taxes.AppImage Taxes.AppImage ro\n";
        assert_eq!(
            String::from_utf8(redact_mountinfo(lines, &mut names)).unwrap(),
            "9 10 0:1 / /var rw - fuse.sshfs dev6 rw\n11 12 0:2 / /var rw - fuse.2 dev7 ro\n"
        );

        let mut units = Numbering::default();
        let cgroup = b"12:cpu,cpuacct:/user.slice/foo.service\n0::/user.slice/user-1000.slice/user@1000.service/app.slice/app-x.scope\n0::/weird\n0::/a.b\nx:y:/z\nnonsense\n1:name=systemd:/foo.service (deleted)\n";
        assert_eq!(
            String::from_utf8(redact_cgroup(cgroup, &mut units)).unwrap(),
            "\
12:cpu,cpuacct:/user.slice/unit-1.service
0::/user.slice/user-1000.slice/user@1000.service/app.slice/unit-2.scope
0::/unit-3
0::/unit-4
1:name=systemd:/unit-5
"
        );
        // The same component has the same number again
        assert_eq!(
            redact_component(b"foo.service", &mut units),
            b"unit-1.service"
        );
        for kept in KEPT_CGROUP_COMPONENTS {
            assert_eq!(
                redact_component(kept.as_bytes(), &mut units),
                kept.as_bytes()
            );
        }
        assert!(
            is_unit_alias("unit-12.scope")
                && is_unit_alias("unit-3")
                && is_unit_alias("unit-95.unit")
        );
        assert!(
            !is_unit_alias("unit-.scope")
                && !is_unit_alias("unit-1.Scope")
                && !is_unit_alias("user.slice")
        );

        assert_eq!(
            redact_cmdline(b"/bin/sh\0-c\0echo hi\0", b"proc1"),
            b"/usr/bin/proc1\0xx\0xxxxxxx\0"
        );
        assert_eq!(
            redact_cmdline(b"sshd: me [priv]", b"sshd"),
            b"/usr/bin/sshd"
        );
        assert_eq!(redact_cmdline(b"a\0\0bb", b"p"), b"/usr/bin/p\0\0xx");
        assert_eq!(redact_cmdline(b"", b"p"), b"");
        let long = [b"a\0".as_slice(), [b'q'; 300].as_slice()].concat();
        let redacted = redact_cmdline(&long, b"p");
        assert_eq!(redacted.len(), "/usr/bin/p\0".len() + MAX_ARGUMENT_MARKS);

        let stat = split_stat(b"7 (a) b) S 1 7 7 0 -1 4194304 0\n").unwrap();
        assert_eq!((stat.comm, stat.kernel_thread), (b"a) b".as_slice(), false));
        assert!(split_stat(b"7 comm S 1\n").is_none());
        assert_eq!(
            redact_status(b"Name:\tx\nUid:\t1\t1\t1\t1\nName:\ty", b"proc9"),
            b"Name:\tproc9\nUid:\t1\t1\t1\t1\nName:\tproc9"
        );
        assert_eq!(
            status_fields(b"Name:\t x y \nUid:\t42\t0\t0\t0\nUid:\t7\n"),
            (Some(42), Some(b"x y".as_slice()))
        );
        assert_eq!(status_fields(b"Uid:\t+5\n").0, None);

        let mut files = Numbering::default();
        let swaps = b"Filename Type Size\n/dev/zram0 partition 1 0 5\n/dev/../home/x file 1 0 -2\n/swapfile file 1 0 -2\n/swapfile file 1 0 -3\n/dev/mapper/swap partition 1 0 -4\n/dev/shm/s file 1 0 -5\n";
        assert_eq!(
            String::from_utf8(redact_swaps(swaps, &mut files)).unwrap(),
            "Filename Type Size\n/dev/zram0 partition 1 0 5\n/swap1 file 1 0 -2\n/swap2 file 1 0 -2\n/swap2 file 1 0 -3\n/swap3 partition 1 0 -4\n/swap4 file 1 0 -5\n"
        );

        // An interface no longer in /proc/net/dev, and one that is
        let mut interfaces = Numbering::default();
        assert_eq!(
            redact_kernel_thread(b"napi/wlan0-12", &[], &mut interfaces),
            b"napi/if1-12"
        );
        assert_eq!(
            redact_kernel_thread(b"wg-crypt-wlan0", &[], &mut interfaces),
            b"wg-crypt-if1"
        );
        assert_eq!(
            redact_kernel_thread(b"kworker/0:1", &[], &mut interfaces),
            b"kworker/0:1"
        );
        let names = interface_names(
            b"Inter-|   Receive\n face |bytes\n    lo: 1 2\n  mullvad-se4: 1 2\n enp5s0: 3 4\nmullvad-se4: 5\n",
        );
        assert_eq!(names, vec![b"mullvad-se4".to_vec(), b"enp5s0".to_vec()]);
        for (thread, redacted) in [
            (
                b"kworker/R-wg-crypt-mullvad-se4".as_slice(),
                b"kworker/R-wg-crypt-if2".as_slice(),
            ),
            (
                b"kworker/u64:3-wg-kex-mullvad-se4",
                b"kworker/u64:3-wg-kex-if2",
            ),
            (b"irq/130-enp5s0-TxRx-0", b"irq/130-if3-TxRx-0"),
            (b"napi/enp5s0-7", b"napi/if3-7"),
            (b"kblockd", b"kblockd"),
            (b"xenp5s0", b"xenp5s0"),
            (b"kworker/R-wg-crypt-gone0", b"kworker/R-wg-crypt-if4"),
            (b"kworker/u64:1-wg-kex-gone0", b"kworker/u64:1-wg-kex-if4"),
            (b"napi/ifhome-3", b"napi/if5-3"),
        ] {
            assert_eq!(
                redact_kernel_thread(thread, &names, &mut interfaces),
                redacted
            );
        }
        assert!(is_system_service(
            b"0::/system.slice/NetworkManager.service\n"
        ));
        assert!(is_system_service(b"0::/init.scope\n") && is_system_service(b"0::/\n"));
        assert!(!is_system_service(
            b"0::/machine.slice/libpod-abc.scope/container\n"
        ));
        assert!(!is_system_service(b"0::/system.slice/docker-abc.scope\n"));
        assert!(!is_system_service(
            b"0::/user.slice/user-0.slice/session-1.scope\n"
        ));
        assert!(!is_system_service(b""));
        let mut names = MountNames::default();
        assert_eq!(
            redact_mountinfo(
                b"1 2 0:3 / /var rw - fuseblk.mytool dev rw\n4 5 0:6 / /var rw - fuseblk dev rw\n",
                &mut names
            ),
            b"1 2 0:3 / /var rw - fuseblk.1 dev1 rw\n4 5 0:6 / /var rw - fuseblk dev1 rw\n"
        );
        assert!(is_system_program(
            b"/usr/lib/systemd/systemd\0--user",
            b"systemd"
        ));
        assert!(is_system_program(
            b"/usr/libexec/flatpak-system-helper\0",
            b"flatpak-system-"
        ));
        assert!(!is_system_program(b"/bin/bash\0./taxes.sh", b"taxes.sh"));
        assert!(!is_system_program(b"/usr/local/bin/tool\0", b"tool"));
        assert!(!is_system_program(b"/usr/bin/../../home/a/tool\0", b"tool"));
        assert!(!is_system_program(b"tool\0", b"tool"));
        assert!(!is_system_program(b"", b""));
        assert_eq!(
            redact_cpuinfo(b"Serial : 1\nserial number : 2\nprocessor : 0\n"),
            b"processor : 0\n"
        );
    }

    #[test]
    fn a_fifo_or_a_directory_in_place_of_a_file_is_skipped_without_blocking() {
        let root = hostile_root("fifo");
        fs::remove_file(root.join("proc/meminfo")).unwrap();
        let made = std::process::Command::new("mkfifo")
            .arg(root.join("proc/meminfo"))
            .status();
        if !made.is_ok_and(|status| status.success()) {
            fs::remove_dir_all(&root).unwrap();
            return;
        }
        fs::remove_file(root.join("proc/loadavg")).unwrap();
        fs::create_dir(root.join("proc/loadavg")).unwrap();
        let members = read_archive(&archive_of(&root, Params::new(OWN)));
        let names: Vec<&str> = members.iter().map(|member| member.name.as_str()).collect();
        assert!(!names.contains(&"proc/meminfo") && !names.contains(&"proc/loadavg"));
        assert!(names.contains(&"proc/stat"));
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn the_system_tar_reads_the_archive_with_its_links() {
        let root = hostile_root("tar");
        let path = root.join("archive.tar");
        fs::write(&path, archive_of(&root, Params::new(OWN))).unwrap();
        let Ok(output) = std::process::Command::new("tar")
            .arg("-tvf")
            .arg(&path)
            .output()
        else {
            fs::remove_dir_all(&root).unwrap();
            return;
        };
        assert!(
            output.status.success(),
            "{}",
            String::from_utf8_lossy(&output.stderr)
        );
        let listing = String::from_utf8_lossy(&output.stdout);
        assert!(
            listing.contains("proc/1234/exe -> /usr/bin/proc1"),
            "{listing}"
        );
        assert!(listing.contains("proc/stat"), "{listing}");
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn no_environ_maps_or_fd_targets_are_opened() {
        let root = hostile_root("opened");
        let mut walk = Walk::new(&root, Params::new(OWN), |_: &[u8]| Ok(())).unwrap();
        walk.run().unwrap();
        let proc_dir = walk.proc_dir.clone();
        assert!(!walk.opened.is_empty());
        let allowed = [
            "stat",
            "meminfo",
            "loadavg",
            "uptime",
            "file-nr",
            "diskstats",
            "cpu",
            "memory",
            "io",
            "cpuinfo",
            "swaps",
            "mountinfo",
            // Read for the interface names only, never archived
            "dev",
            "status",
            "cmdline",
            "cgroup",
            "exe",
        ];
        for path in &walk.opened {
            let file = path.file_name().unwrap().to_str().unwrap();
            assert!(allowed.contains(&file), "{}", path.display());
            assert!(path.starts_with(&proc_dir), "{}", path.display());
            assert!(
                path.components().all(|part| part.as_os_str() != "fd"),
                "{}",
                path.display()
            );
            // io is opened for the helper's own user alone
            if file == "io" && path.parent() != Some(proc_dir.join("pressure").as_path()) {
                assert_eq!(path.parent(), Some(proc_dir.join("1300").as_path()));
            }
        }
        // The link is read, not opened as a file of the process
        assert!(walk.opened.iter().any(|path| path.ends_with("1234/exe")));
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn a_link_out_of_proc_is_refused() {
        let base = temp_dir("links");
        let root = base.join("root");
        let outside = base.join("outside");
        put_file(&root, "proc/stat", b"cpu  1 2 3 4\n");
        put_file(&outside, "file", b"Uid:\t0\t0\t0\t0\nOUTSIDE-FILE\n");
        put_file(&outside, "dir6/stat", b"6 (OUTSIDE-DIR) S 1 6 6 0 -1 0 0\n");
        put_file(
            &outside,
            "dir6/status",
            b"Name:\tOUTSIDE-DIR\nUid:\t0\t0\t0\t0\n",
        );
        put_file(
            &outside,
            "self/mountinfo",
            b"1 1 0:1 / /OUTSIDE-SELF rw - tmpfs tmpfs rw\n",
        );
        put_file(&outside, "pressure/cpu", b"OUTSIDE-PRESSURE\n");
        put_file(&outside, "meminfo", b"OUTSIDE-MEMINFO\n");

        // A file of a process that is a link out, a process directory that is, and the directories of the fixed list
        put_file(&root, "proc/5/stat", b"5 (x) S 1 5 5 0 -1 0 0\n");
        symlink(outside.join("file"), root.join("proc/5/status")).unwrap();
        symlink(outside.join("dir6"), root.join("proc/6")).unwrap();
        symlink(outside.join("self"), root.join("proc/self")).unwrap();
        symlink(outside.join("pressure"), root.join("proc/pressure")).unwrap();
        // The last component of a fixed file is a link out too
        symlink(outside.join("meminfo"), root.join("proc/meminfo")).unwrap();

        let mut walk = Walk::new(&root, Params::new(OWN), |_: &[u8]| Ok(())).unwrap();
        walk.run().unwrap();
        let outside_real = fs::canonicalize(&outside).unwrap();
        assert!(
            walk.opened
                .iter()
                .all(|path| !path.starts_with(&outside_real)),
            "{:?}",
            walk.opened
        );
        let bytes = archive_of(&root, Params::new(OWN));
        assert!(!contains(&bytes, b"OUTSIDE"));
        let members = read_archive(&bytes);
        let names: Vec<&str> = members.iter().map(|m| m.name.as_str()).collect();
        assert_eq!(names, ["proc/stat", "proc/5/stat"]);
        // The status that is a link was not read, so the process of unknown owner is numbered
        assert!(
            find(&members, "proc/5/stat")
                .data
                .starts_with(b"5 (proc1) S ")
        );
        fs::remove_dir_all(&base).unwrap();
    }

    #[test]
    fn the_archive_is_the_same_for_the_same_host_in_any_chunks() {
        let root = hostile_root("chunks");
        let whole = archive_of(&root, Params::new(OWN));
        assert_eq!(whole, archive_of(&root, Params::new(OWN)));
        assert!(whole.len() > 3000);
        for chunk in [1, 511, 512, 1000, 4096] {
            let params = Params {
                chunk,
                ..Params::new(OWN)
            };
            let mut chunks: Vec<Vec<u8>> = Vec::new();
            let total = capture(&root, params, |bytes| {
                chunks.push(bytes.to_vec());
                Ok(())
            })
            .unwrap();
            assert_eq!(total, whole.len() as u64);
            assert_eq!(chunks.concat(), whole, "chunk {chunk}");
            // Every chunk is full but the last
            let (last, full) = chunks.split_last().unwrap();
            assert!(full.iter().all(|bytes| bytes.len() == chunk));
            assert!(!last.is_empty() && last.len() <= chunk);
        }
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn an_archive_over_the_bound_is_too_large_and_the_bound_itself_is_not() {
        let root = hostile_root("bound");
        let size = archive_of(&root, Params::new(OWN)).len() as u64;
        let at = Params {
            max_total: size,
            ..Params::new(OWN)
        };
        assert_eq!(capture(&root, at, |_| Ok(())), Ok(size));
        let under = Params {
            max_total: size - 1,
            ..at
        };
        assert_eq!(
            capture(&root, under, |_| Ok(())),
            Err(CaptureError::TooLarge)
        );
        let tiny = Params {
            max_total: 700,
            chunk: 100,
            ..at
        };
        let mut sent = 0;
        let result = capture(&root, tiny, |bytes| {
            sent += bytes.len();
            Ok(())
        });
        assert_eq!(result, Err(CaptureError::TooLarge));
        assert!(sent <= 700);
        // The bounds of a real capture
        assert_eq!((CHUNK_BYTES, MAX_ARCHIVE_BYTES), (1 << 20, 64 << 20));
        fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn a_sink_that_stops_ends_the_walk_and_a_missing_proc_is_an_error() {
        let root = hostile_root("stop");
        let params = Params {
            chunk: 512,
            ..Params::new(OWN)
        };
        let mut calls = 0;
        let result = capture(&root, params, |_| {
            calls += 1;
            Err(Stopped)
        });
        assert_eq!((result, calls), (Err(CaptureError::Stopped), 1));
        fs::remove_dir_all(&root).unwrap();

        let empty = temp_dir("noproc");
        let result = capture(&empty, Params::new(OWN), |_| Ok(()));
        assert!(matches!(result, Err(CaptureError::Io(_))), "{result:?}");
        // An empty proc is an archive of two zero blocks
        fs::create_dir_all(empty.join("proc")).unwrap();
        assert_eq!(archive_of(&empty, Params::new(OWN)), vec![0_u8; 1024]);
        fs::remove_dir_all(&empty).unwrap();
    }

    #[test]
    fn a_name_that_does_not_fit_is_left_out() {
        assert!(header(&"n".repeat(MAX_NAME), 0, b'0', 0o644, b"").is_some());
        assert!(header(&"n".repeat(MAX_NAME + 1), 0, b'0', 0o644, b"").is_none());
        assert!(header("a", 0, b'2', 0o777, &[b'l'; MAX_NAME + 1]).is_none());
        assert!(header("a", 0, b'2', 0o777, b"a\0b").is_none());
    }

    #[test]
    fn the_real_proc_gives_a_valid_archive() {
        let bytes = archive_of(Path::new("/"), Params::new(0));
        let members = read_archive(&bytes);
        assert!(members.iter().all(|member| on_the_list(&member.name)));
        assert!(members.iter().any(|member| member.name == "proc/stat"));
        assert!(
            members
                .iter()
                .any(|member| member.name == "proc/self/mountinfo")
        );
    }

    // The one directory of tests/fixtures/hosts that no capture wrote
    const HAND_WRITTEN: &str = "minimal";

    /// The members of a tree or of an archive by name: a file as `b'0'` and its bytes, a link as `b'2'` and its target
    type Tree = BTreeMap<String, (u8, Vec<u8>)>;

    /// The files and links under `root/proc`; a link is read, never followed
    fn tree_of(root: &Path) -> Tree {
        fn walk(dir: &Path, name: &str, out: &mut Tree) {
            use std::os::unix::ffi::OsStringExt;

            for entry in fs::read_dir(dir).unwrap() {
                let entry = entry.unwrap();
                let name = format!("{name}/{}", entry.file_name().to_str().unwrap());
                let kind = entry.file_type().unwrap();
                if kind.is_dir() {
                    walk(&entry.path(), &name, out);
                } else if kind.is_symlink() {
                    let target = fs::read_link(entry.path()).unwrap().into_os_string();
                    out.insert(name, (b'2', target.into_vec()));
                } else {
                    assert!(
                        kind.is_file(),
                        "{name} is not a file, a link or a directory"
                    );
                    out.insert(name, (b'0', fs::read(entry.path()).unwrap()));
                }
            }
        }

        let mut out = Tree::new();
        walk(&root.join("proc"), "proc", &mut out);
        out
    }

    fn tree_of_archive(bytes: &[u8]) -> Tree {
        let mut out = Tree::new();
        for member in read_archive(bytes) {
            let held = if member.kind == b'2' {
                member.link.into_bytes()
            } else {
                member.data
            };
            let twice = out.insert(member.name.clone(), (member.kind, held));
            assert!(twice.is_none(), "{} twice in the archive", member.name);
        }
        out
    }

    /// The names that are in only one of the trees or whose kind or bytes differ; never the bytes
    fn differing(left: &Tree, right: &Tree) -> Vec<String> {
        left.keys()
            .chain(right.keys())
            .filter(|name| left.get(*name) != right.get(*name))
            .cloned()
            .collect::<BTreeSet<_>>()
            .into_iter()
            .collect()
    }

    /// Writes the members of an archive as files and links under `root`
    fn write_members(root: &Path, bytes: &[u8]) {
        for member in read_archive(bytes) {
            if member.kind == b'2' {
                let path = root.join(&member.name);
                fs::create_dir_all(path.parent().unwrap()).unwrap();
                symlink(&member.link, path).unwrap();
            } else {
                put_file(root, &member.name, &member.data);
            }
        }
    }

    /// The real UID of the processes of a recorded tree that have an `io` file, which are the helper's own user's
    fn own_uid_of(fixture: &str, root: &Path) -> u32 {
        let mut uids = BTreeSet::new();
        for entry in fs::read_dir(root.join("proc")).unwrap() {
            let entry = entry.unwrap();
            // proc/pressure has an io file too, so only the PID folders count
            if !entry
                .file_name()
                .to_string_lossy()
                .bytes()
                .all(|b| b.is_ascii_digit())
            {
                continue;
            }
            let dir = entry.path();
            if dir.join("io").is_file() {
                let status = fs::read(dir.join("status")).unwrap();
                uids.insert(status_fields(&status).0);
            }
        }
        match uids.into_iter().collect::<Vec<_>>().as_slice() {
            [] => u32::MAX,
            [Some(uid)] => *uid,
            _ => panic!("{fixture}: the processes with an io file are not of one user"),
        }
    }

    /// Two processes after the others: one of root in a system service, whose name the capture does not keep, and a user's one after it that gets the next number
    fn add_late_processes(root: &Path) {
        let started = 4_194_304;
        let daemon = stat_of(1600, b"daemon-x", started);
        process(root, 1600, &daemon, Some(0), b"daemon-x");
        put_file(root, "proc/1600/cmdline", b"daemon-x: priv\0");
        put_file(
            root,
            "proc/1600/cgroup",
            b"0::/system.slice/daemon.service\n",
        );
        let late = stat_of(1601, b"late", started);
        process(root, 1601, &late, Some(4711), b"late");
        put_file(root, "proc/1601/cmdline", b"/home/alice/late\0");
        let scope = b"0::/user.slice/user-4711.slice/session-2.scope\n";
        put_file(root, "proc/1601/cgroup", scope);
    }

    #[test]
    fn only_proc_and_a_number_is_a_stand_in() {
        for (comm, stand_in) in [
            (&b"proc"[..], false),
            (b"proc12", true),
            (b"proc1x", false),
            (b"Proc1", false),
            (b"procd", false),
            (b"xproc1", false),
        ] {
            assert_eq!(is_comm_stand_in(comm), stand_in, "{comm:?}");
        }
    }

    #[test]
    fn every_recorded_host_captures_to_itself() {
        let hosts = Path::new(env!("CARGO_MANIFEST_DIR")).join("../tests/fixtures/hosts");
        let mut checked = 0;
        for entry in fs::read_dir(hosts).unwrap() {
            let entry = entry.unwrap();
            let fixture = entry.file_name().into_string().unwrap();
            if !entry.path().is_dir() || fixture == HAND_WRITTEN {
                continue;
            }
            checked += 1;
            let root = entry.path();
            let params = Params {
                own_uid: own_uid_of(&fixture, &root),
                ..Params::new(0)
            };
            let mut bytes = Vec::new();
            capture(&root, params, |chunk| {
                bytes.extend_from_slice(chunk);
                Ok(())
            })
            .unwrap_or_else(|error| panic!("{fixture}: {error}"));
            let differ = differing(&tree_of(&root), &tree_of_archive(&bytes));
            assert!(
                differ.is_empty(),
                "{fixture}: the capture of the tree differs from it at {} members, the first {:?}",
                differ.len(),
                &differ[..differ.len().min(10)]
            );
        }
        assert!(checked > 0, "no recorded host in tests/fixtures/hosts");
    }

    #[test]
    fn an_extracted_capture_captures_to_itself() {
        let root = hostile_root("again");
        add_late_processes(&root);
        let first = archive_of(&root, Params::new(OWN));
        let copy = temp_dir("again-copy");
        write_members(&copy, &first);
        let second = archive_of(&copy, Params::new(OWN));
        let differ = differing(&tree_of_archive(&first), &tree_of_archive(&second));
        assert!(
            differ.is_empty(),
            "the capture of an extracted capture differs at {differ:?}"
        );
        assert!(first == second, "the two archives differ in their bytes");
        fs::remove_dir_all(&root).unwrap();
        fs::remove_dir_all(&copy).unwrap();
    }

    #[test]
    fn a_name_planted_in_an_extracted_capture_is_redacted_again() {
        let root = hostile_root("planted");
        let copy = temp_dir("planted-copy");
        write_members(&copy, &archive_of(&root, Params::new(OWN)));
        let clean = tree_of_archive(&archive_of(&copy, Params::new(OWN)));
        assert!(differing(&tree_of(&copy), &clean).is_empty());

        // The process of the helper's own user, named `proc2` by the first capture
        for (member, from, to) in [
            ("proc/1300/status", "Name:\tproc2\n", "Name:\talice\n"),
            ("proc/1300/stat", "(proc2)", "(alice)"),
        ] {
            let path = copy.join(member);
            let text = fs::read_to_string(&path).unwrap();
            assert!(text.contains(from), "{member}");
            fs::write(&path, text.replace(from, to)).unwrap();
        }
        let again = tree_of_archive(&archive_of(&copy, Params::new(OWN)));
        assert_eq!(
            differing(&tree_of(&copy), &again),
            ["proc/1300/stat", "proc/1300/status"]
        );
        for (name, (_, held)) in &again {
            assert!(!contains(held, b"alice"), "{name} holds the planted name");
        }
        fs::remove_dir_all(&root).unwrap();
        fs::remove_dir_all(&copy).unwrap();
    }

    /// One mountinfo line whose fields come from short lists, each now and then replaced by noise
    fn mount_line(noise: &mut Noise) -> Vec<u8> {
        const IDS: &[&[u8]] = &[b"36", b"35", b"0", b"7x", b""];
        const DEVICES: &[&[u8]] = &[b"98:0", b"0:21", b"8:1", b"a:b", b"98"];
        const ROOTS: &[&[u8]] = &[b"/", b"/Secret", b"/a/b"];
        const POINTS: &[&[u8]] = &[b"/", b"/home", b"/boot", b"/mnt/Secret", b"/run/user/1000"];
        const OPTIONS: &[&[u8]] = &[
            b"rw",
            b"rw,nosuid,nodev,relatime",
            b"ro,Secret",
            b"Secret",
            b"",
            b"noatime,,rw",
        ];
        const OPTIONAL: &[&[u8]] = &[b"shared:7", b"master:2", b"unbindable", b"Secret", b""];
        const TYPES: &[&[u8]] = &[
            b"ext4",
            b"proc",
            b"tmpfs",
            b"fuse.sshfs",
            b"fuse.Secret",
            b"fuseblk.Secret",
            b"fuse.",
            b"a b",
        ];
        const SOURCES: &[&[u8]] = &[b"/dev/sda1", b"none", b"tmpfs", b"Secret", b"//host/Secret"];
        const SUPERS: &[&[u8]] = &[
            b"rw",
            b"ro,Secret",
            b"rw,hidepid=2,subset=pid",
            b"hidepid=Se cret",
            b"Secret",
            b"",
        ];

        fn field(fields: &mut Vec<Vec<u8>>, noise: &mut Noise, list: &[&[u8]]) {
            if noise.below(10) == 0 {
                let len = noise.below(6);
                let mut junk = noise.bytes(len);
                // A lone dash would move the separator that the line is read around
                if junk == b"-" {
                    junk.push(0xff);
                }
                fields.push(junk);
            } else {
                fields.push(noise.pick(list).to_vec());
            }
        }

        let mut fields: Vec<Vec<u8>> = Vec::new();
        field(&mut fields, noise, IDS);
        field(&mut fields, noise, IDS);
        field(&mut fields, noise, DEVICES);
        field(&mut fields, noise, ROOTS);
        field(&mut fields, noise, POINTS);
        field(&mut fields, noise, OPTIONS);
        for _ in 0..noise.below(3) {
            field(&mut fields, noise, OPTIONAL);
        }
        fields.push(if noise.below(12) == 0 {
            Vec::new()
        } else {
            b"-".to_vec()
        });
        field(&mut fields, noise, TYPES);
        field(&mut fields, noise, SOURCES);
        field(&mut fields, noise, SUPERS);
        fields.join(&b' ')
    }

    fn lines_of(text: &[u8]) -> impl Iterator<Item = &[u8]> {
        text.split(|&b| b == b'\n').filter(|line| !line.is_empty())
    }

    #[test]
    fn random_bytes_never_panic_the_capture_parsers() {
        const STAT: &[&[u8]] = &[
            b"1234 ",
            b"(",
            b")",
            b"(a b)",
            b"(bash)",
            b") S 1 1 1 0 -1 4194304 0 0 ",
            b") S 1 1 1 0 -1 0 0 ",
            b" 2097152 ",
            b"18446744073709551615 ",
            b"99999999999999999999 ",
            b" ",
            b"\n",
            b"\0",
        ];
        const STATUS: &[&[u8]] = &[
            b"Name:",
            b"Name:\t",
            b"Uid:\t",
            b"1000",
            b"4294967296",
            b"\t",
            b" ",
            b"bash",
            b"Pid:\t1\n",
            b"\n",
            b"\n",
            b"\0",
        ];
        const CMDLINE: &[&[u8]] = &[
            b"/usr/bin/bash",
            b"/home/Secret/tool",
            b"-c",
            b"--token=Secret",
            b"\0",
            b"\0",
            b"\0\0",
            b" ",
        ];
        const CGROUP: &[&[u8]] = &[
            b"0::",
            b"12:cpu,cpuacct:",
            b"1:name=systemd:",
            b"x:y:z",
            b"/",
            b"/",
            b"system.slice",
            b"user.slice",
            b"user-1000.slice",
            b"user-.slice",
            b"user@1000.service",
            b"app.slice",
            b"init.scope",
            b"-.slice",
            b"Secret.service",
            b"a.b.scope",
            b"Secret.",
            b"..",
            b":",
            b"\n",
            b"\n",
        ];
        const SWAPS: &[&[u8]] = &[
            b"Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n",
            b"/dev/sda2",
            b"/dev/zram0",
            b"/dev/mapper/Secret",
            b"/dev/",
            b"/swapfile",
            b"/home/Secret/swap",
            b"\t\tpartition\t",
            b"8388604\t0\t-2\n",
            b" ",
            b"\n",
            b"\n",
        ];
        const CPUINFO: &[&[u8]] = &[
            b"processor\t: 0\n",
            b"model name\t: Some CPU\n",
            b"Serial\t\t: 00000000deadbeef\n",
            b"serial number : 1\n",
            b"  SERIAL: x\n",
            b"serial",
            b"seria",
            b":",
            b"\n",
            b"\n",
        ];
        const DEV: &[&[u8]] = &[
            b"  eth0: 1 2 3\n",
            b"wlan0:0\n",
            b"    lo: 4 5\n",
            b"enp3s0 : 1\n",
            b"if1: 1\n",
            b"  : 1\n",
            b"a:b:c\n",
            b" ",
            b":",
            b"\n",
        ];
        const THREAD: &[&[u8]] = &[
            b"napi/",
            b"wg-crypt-",
            b"wg-kex-",
            b"kworker/R-",
            b"irq/12-",
            b"-TxRx-0",
            b"-",
            b"/",
            b"eth0",
            b"wlan0",
            b"enp3s0",
            b"if1",
            b"if2-",
            b"if",
            b"ifhome",
            b"a",
            b"-5",
            b"lo",
        ];
        const PROGRAMS: &[&[u8]] = &[
            b"/usr/bin/",
            b"/usr/lib/systemd/",
            b"/usr/",
            b"/home/",
            b"..",
            b"/",
            b"systemd-journald",
            b"systemd-journal",
            b"\0",
            b"x",
        ];
        const SHOWN: &[&[u8]] = &[b"", b"bash", b"systemd", b"a\tb", b"if1"];
        let long = [b'y'; 300];
        let cmdline_pieces: Vec<&[u8]> = CMDLINE.iter().copied().chain([long.as_slice()]).collect();
        let mut noise = Noise::seeded(0x1d87_2b41_5f0c_e6a3);
        for round in 0..fuzz_rounds(6000) {
            let stat = assemble(&mut noise, STAT, 14);
            if let Some(parts) = split_stat(&stat) {
                assert_eq!([parts.head, parts.comm, parts.tail].concat(), stat);
                assert!(parts.head.ends_with(b"(") && parts.tail.starts_with(b")"));
            }

            let status = assemble(&mut noise, STATUS, 14);
            let shown = noise.pick(SHOWN);
            if let (_, Some(name)) = status_fields(&status) {
                assert_eq!(name, name.trim_ascii(), "round {round}");
            }
            let redacted = redact_status(&status, shown);
            let name_line = [b"Name:\t".as_slice(), shown].concat();
            let before = status.split(|&b| b == b'\n');
            let after = redacted.split(|&b| b == b'\n');
            assert_eq!(before.clone().count(), after.clone().count());
            for (before, after) in before.zip(after) {
                if before.starts_with(b"Name:") {
                    assert_eq!(after, name_line);
                } else {
                    assert_eq!(after, before);
                }
            }

            let cmdline = assemble(&mut noise, &cmdline_pieces, 12);
            let redacted = redact_cmdline(&cmdline, shown);
            if cmdline.is_empty() {
                assert!(redacted.is_empty());
            } else {
                let arguments = cmdline.split(|&b| b == 0).count();
                assert!(
                    redacted.len() <= 9 + shown.len() + arguments * (1 + MAX_ARGUMENT_MARKS) + 1,
                    "round {round}: {} bytes for {arguments} arguments",
                    redacted.len()
                );
                let first = [b"/usr/bin/".as_slice(), shown].concat();
                let mut parts = redacted.split(|&b| b == 0);
                assert_eq!(parts.next(), Some(first.as_slice()));
                assert!(parts.all(|part| {
                    part.len() <= MAX_ARGUMENT_MARKS && part.iter().all(|&b| b == b'x')
                }));
            }

            let cgroup = assemble(&mut noise, CGROUP, 16);
            let redacted = redact_cgroup(&cgroup, &mut Numbering::default());
            for line in lines_of(&redacted) {
                let mut parts = line.splitn(3, |&b| b == b':');
                let (Some(id), Some(controllers), Some(path)) =
                    (parts.next(), parts.next(), parts.next())
                else {
                    panic!("round {round}: a line of another shape: {line:?}");
                };
                assert!(made_of(id, |b| b.is_ascii_digit()));
                assert!(controllers.iter().all(|&b| {
                    b.is_ascii_alphanumeric() || matches!(b, b'_' | b'=' | b',' | b'-')
                }));
                for component in path.split(|&b| b == b'/') {
                    let kept = std::str::from_utf8(component).is_ok_and(|text| {
                        KEPT_CGROUP_COMPONENTS.contains(&text)
                            || is_numbered(text, "user-", ".slice")
                            || is_numbered(text, "user@", ".service")
                    });
                    let stand_in = component.strip_prefix(b"unit-").is_some_and(|rest| {
                        made_of(rest, |b| b.is_ascii_alphanumeric() || b == b'.')
                    });
                    assert!(
                        component.is_empty() || kept || stand_in,
                        "round {round}: {component:?}"
                    );
                }
            }
            assert!(!redacted.windows(6).any(|window| window == b"Secret"));
            assert_eq!(redacted, redact_cgroup(&cgroup, &mut Numbering::default()));
            let _ = is_system_service(&cgroup);

            let swaps = assemble(&mut noise, SWAPS, 12);
            let redacted = redact_swaps(&swaps, &mut Numbering::default());
            let newlines = |text: &[u8]| text.iter().filter(|&&b| b == b'\n').count();
            assert_eq!(newlines(&redacted), newlines(&swaps));
            for line in redacted.split_inclusive(|&b| b == b'\n') {
                let name = line
                    .split(u8::is_ascii_whitespace)
                    .next()
                    .unwrap_or_default();
                assert!(
                    name.is_empty()
                        || name == b"Filename"
                        || name.starts_with(b"/dev/")
                        || name.starts_with(b"/swap"),
                    "round {round}: {name:?}"
                );
            }

            let cpuinfo = assemble(&mut noise, CPUINFO, 12);
            let redacted = redact_cpuinfo(&cpuinfo);
            assert!(redacted.len() <= cpuinfo.len());
            let before: Vec<&[u8]> = cpuinfo.split_inclusive(|&b| b == b'\n').collect();
            for line in redacted.split_inclusive(|&b| b == b'\n') {
                assert!(before.contains(&line));
                let key = line
                    .split(|&b| b == b':')
                    .next()
                    .unwrap_or_default()
                    .trim_ascii();
                assert!(
                    !key.get(..6)
                        .is_some_and(|start| start.eq_ignore_ascii_case(b"serial"))
                );
            }

            let mut mountinfo = Vec::new();
            for _ in 0..noise.below(5) {
                mountinfo.extend(mount_line(&mut noise));
                mountinfo.push(b'\n');
            }
            let redacted = redact_mountinfo(&mountinfo, &mut MountNames::default());
            assert!(
                !redacted.windows(6).any(|window| window == b"Secret"),
                "round {round}"
            );
            let numbered = |text: &[u8], prefix: &[u8]| {
                text.strip_prefix(prefix)
                    .is_some_and(|rest| made_of(rest, |b| b.is_ascii_digit()))
            };
            for line in lines_of(&redacted) {
                let fields: Vec<&[u8]> = line.split(|&b| b == b' ').collect();
                assert!(fields.len() >= 10, "round {round}: {line:?}");
                assert!(fields.iter().skip(6).any(|&field| field == b"-"));
                assert!(fields[3] == b"/" || numbered(fields[3], b"/"), "{line:?}");
                assert!(
                    KEPT_MOUNT_POINTS.contains(&fields[4]) || numbered(fields[4], b"/mnt/"),
                    "{line:?}"
                );
            }

            let mut dev = b"Inter-|   Receive\n face |bytes\n".to_vec();
            dev.extend(assemble(&mut noise, DEV, 8));
            let names = interface_names(&dev);
            assert!(names.iter().all(|name| {
                !name.is_empty()
                    && name != b"lo"
                    && *name == name.trim_ascii()
                    && !name.contains(&b':')
                    && !name.contains(&b'\n')
            }));
            assert!(names.windows(2).all(|pair| {
                pair[0].len() > pair[1].len()
                    || (pair[0].len() == pair[1].len() && pair[0] < pair[1])
            }));

            let comm = assemble(&mut noise, THREAD, 6);
            let redacted = redact_kernel_thread(&comm, &names, &mut Numbering::default());
            assert!(
                redacted.len() <= comm.len() * 6 + 64,
                "round {round}: {comm:?} gives {redacted:?}"
            );
            assert_eq!(
                redacted,
                redact_kernel_thread(&comm, &names, &mut Numbering::default())
            );
            let _ = redact_kernel_thread(&comm, &[], &mut Numbering::default());

            let program = assemble(&mut noise, PROGRAMS, 6);
            let comm = noise.pick(PROGRAMS);
            if is_system_program(&program, comm) {
                assert!(!comm.is_empty());
            }

            let len = noise.below(300);
            let any = noise.bytes(len);
            let max = noise.below(64) as u64;
            let whole = whole_lines(any.clone(), max);
            assert!(any.starts_with(&whole));
            if any.len() as u64 >= max {
                assert!(whole.is_empty() || whole.ends_with(b"\n"));
            } else {
                assert_eq!(whole, any);
            }
            let _ = (
                split_stat(&any),
                status_fields(&any),
                redact_cmdline(&any, shown),
            );
            let _ = redact_cgroup(&any, &mut Numbering::default());
            let _ = redact_swaps(&any, &mut Numbering::default());
            let _ = (redact_cpuinfo(&any), interface_names(&any));
            let _ = redact_mountinfo(&any, &mut MountNames::default());
            let _ = (is_system_program(&any, shown), is_system_service(&any));
        }
    }
}
