// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

use std::collections::HashMap;
use std::ffi::OsStr;
use std::fs::{self, File};
use std::io::{self, Read};
use std::path::{Path, PathBuf};

// The caps of the protocol, so that the scanner never reads more than a sample can carry
use kensa_helper::sample::{MAX_CMDLINE, MAX_PATH};

// PF_KTHREAD of include/linux/sched.h: the flags of stat are the only way to tell a kernel thread without reading another file
const PF_KTHREAD: u64 = 0x0020_0000;
const FILE_MAX: usize = 64 * 1024;
const FIRST_READ: usize = 4096;

/// What a scan reads of a process: stat always, status and (for the scanner's own user) io for every process but kernel threads, cmdline and cgroup the first time a (PID, start time, comm) is seen, nothing else
#[derive(Debug, Default, PartialEq, Eq)]
pub struct RawProcess {
    pub pid: u32,
    pub start_time: u64,
    pub ppid: u32,
    pub state: u8,
    pub kernel_thread: bool,
    pub comm: Vec<u8>,
    // Clock ticks (USER_HZ)
    pub utime: u64,
    pub stime: u64,
    pub nice: i64,
    pub threads: u64,
    pub vsize: u64,
    // Pages of the host's page size
    pub rss_pages: u64,
    pub status: Option<Status>,
    pub io: Option<Io>,
    pub text: Option<Text>,
}

#[derive(Debug, Default, PartialEq, Eq)]
pub struct Status {
    pub uid: u32,
    pub rss_kb: u64,
    pub rss_anon_kb: u64,
    pub rss_file_kb: u64,
    pub rss_shmem_kb: u64,
    pub swap_kb: u64,
    pub voluntary_ctxt_switches: u64,
    pub nonvoluntary_ctxt_switches: u64,
}

#[derive(Debug, Default, PartialEq, Eq)]
pub struct Io {
    pub rchar: u64,
    pub wchar: u64,
    pub read_bytes: u64,
    pub write_bytes: u64,
}

/// Text that other users' processes write: bytes, untrusted, with the NUL separators of the arguments kept
#[derive(Debug, Default, PartialEq, Eq)]
pub struct Text {
    pub cmdline: Vec<u8>,
    pub cgroup: Vec<u8>,
}

#[derive(Debug, Default)]
pub struct Scan {
    pub processes: Vec<RawProcess>,
    // File reads attempted, failed ones included
    pub reads: usize,
    // Directories whose stat or status was gone or unparsable when read
    pub vanished: usize,
}

pub struct Scanner {
    reader: Reader,
    uid: u32,
    seen: HashMap<u32, Seen>,
    generation: u64,
}

struct Seen {
    start_time: u64,
    comm: Vec<u8>,
    generation: u64,
}

impl Scanner {
    /// `uid` is the real user ID whose processes get their io read
    pub fn new(root: &Path, uid: u32) -> Self {
        Self {
            reader: Reader::new(root),
            uid,
            seen: HashMap::new(),
            generation: 0,
        }
    }

    pub fn host() -> io::Result<Self> {
        let root = Path::new("/proc");
        let mut reader = Reader::new(root);
        let status = reader
            .file(OsStr::new("self"), "status", FILE_MAX)
            .and_then(parse_status);
        match status {
            Some(status) => Ok(Self::new(root, status.uid)),
            None => Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "no Uid in /proc/self/status",
            )),
        }
    }

    pub fn scan(&mut self) -> io::Result<Scan> {
        self.generation += 1;
        let generation = self.generation;
        self.reader.reads = 0;
        let mut scan = Scan::default();
        for entry in fs::read_dir(&self.reader.root)? {
            let Ok(entry) = entry else {
                scan.vanished += 1;
                continue;
            };
            let name = entry.file_name();
            let Some(pid) = pid_of(&name) else { continue };
            match self.read_process(&name, pid) {
                Some(process) => scan.processes.push(process),
                None => scan.vanished += 1,
            }
        }
        scan.reads = self.reader.reads;
        self.seen.retain(|_, seen| seen.generation == generation);
        Ok(scan)
    }

    fn read_process(&mut self, dir: &OsStr, pid: u32) -> Option<RawProcess> {
        let stat = parse_stat(self.reader.file(dir, "stat", FILE_MAX)?)?;
        let kernel_thread = stat.flags & PF_KTHREAD != 0;
        let mut process = RawProcess {
            pid,
            start_time: stat.start_time,
            ppid: stat.ppid,
            state: stat.state,
            kernel_thread,
            comm: stat.comm,
            utime: stat.utime,
            stime: stat.stime,
            nice: stat.nice,
            threads: stat.threads,
            vsize: stat.vsize,
            rss_pages: stat.rss_pages,
            ..RawProcess::default()
        };
        if kernel_thread {
            return Some(process);
        }
        let status = parse_status(self.reader.file(dir, "status", FILE_MAX)?)?;
        if status.uid == self.uid {
            process.io = self.reader.file(dir, "io", FILE_MAX).map(parse_io);
        }
        process.status = Some(status);

        // A command line changes at exec, which keeps the start time and changes comm
        match self.seen.get_mut(&pid) {
            Some(seen) if seen.start_time == process.start_time && seen.comm == process.comm => {
                seen.generation = self.generation;
            }
            _ => {
                process.text = Some(self.read_text(dir));
                let seen = Seen {
                    start_time: process.start_time,
                    comm: process.comm.clone(),
                    generation: self.generation,
                };
                self.seen.insert(pid, seen);
            }
        }
        Some(process)
    }

    fn read_text(&mut self, dir: &OsStr) -> Text {
        let cmdline = self
            .reader
            .file(dir, "cmdline", MAX_CMDLINE)
            .map(trim_nul)
            .map(<[u8]>::to_vec)
            .unwrap_or_default();
        let cgroup = self
            .reader
            .file(dir, "cgroup", FILE_MAX)
            .map(|text| {
                let mut path = parse_cgroup(text);
                path.truncate(MAX_PATH);
                path
            })
            .unwrap_or_default();
        Text { cmdline, cgroup }
    }
}

struct Reader {
    root: PathBuf,
    path: PathBuf,
    buf: Vec<u8>,
    reads: usize,
}

impl Reader {
    fn new(root: &Path) -> Self {
        Self {
            root: root.to_path_buf(),
            path: PathBuf::new(),
            buf: Vec::new(),
            reads: 0,
        }
    }

    fn file(&mut self, dir: &OsStr, name: &str, max: usize) -> Option<&[u8]> {
        self.reads += 1;
        self.path.clear();
        self.path.push(&self.root);
        self.path.push(dir);
        self.path.push(name);
        let len = read_into(&self.path, &mut self.buf, max).ok()?;
        self.buf.get(..len)
    }
}

// A plain read loop into one reused buffer: File::read_to_end asks for the size of each file first (two more system calls), and a /proc file has none. The data stops at `max` bytes
fn read_into(path: &Path, buf: &mut Vec<u8>, max: usize) -> io::Result<usize> {
    let mut file = File::open(path)?;
    let mut len = 0;
    loop {
        if len >= max {
            return Ok(len);
        }
        if len == buf.len() {
            buf.resize((len * 2).max(FIRST_READ).min(max), 0);
        }
        // The buffer may be longer than `max` from an earlier, larger file
        let end = buf.len().min(max);
        let Some(spare) = buf.get_mut(len..end) else {
            return Ok(len);
        };
        match file.read(spare) {
            Ok(0) => return Ok(len),
            Ok(read) => len += read,
            Err(error) if error.kind() == io::ErrorKind::Interrupted => {}
            Err(error) => return Err(error),
        }
    }
}

pub fn pid_of(name: &OsStr) -> Option<u32> {
    let name = name.to_str()?;
    // u32::from_str alone would also accept a leading +
    if name.bytes().all(|byte| byte.is_ascii_digit()) {
        name.parse::<u32>().ok().filter(|&pid| pid > 0)
    } else {
        None
    }
}

struct Stat {
    comm: Vec<u8>,
    state: u8,
    ppid: u32,
    flags: u64,
    utime: u64,
    stime: u64,
    nice: i64,
    threads: u64,
    start_time: u64,
    vsize: u64,
    rss_pages: u64,
}

// The command name may hold spaces and parentheses, so it ends at the last closing one
fn parse_stat(text: &[u8]) -> Option<Stat> {
    let open = text.iter().position(|&byte| byte == b'(')?;
    let close = text.iter().rposition(|&byte| byte == b')')?;
    let comm = text.get(open + 1..close)?;
    let mut fields = text.get(close + 2..)?.split(|&byte| byte == b' ');
    let state = *fields.next()?.first()?;
    // The argument is the number of fields to skip first, from the numbering of proc_pid_stat(5)
    let mut field = |skip: usize| fields.nth(skip);
    let ppid = field(0).and_then(parse_u32)?;
    let flags = field(4).and_then(parse_u64)?;
    let utime = field(4).and_then(parse_u64)?;
    let stime = field(0).and_then(parse_u64)?;
    let nice = field(3).and_then(parse_i64)?;
    let threads = field(0).and_then(parse_u64)?;
    let start_time = field(1).and_then(parse_u64)?;
    let vsize = field(0).and_then(parse_u64)?;
    // The counters behind rss can lag and read slightly negative
    let rss = field(0).and_then(parse_i64)?;
    Some(Stat {
        comm: comm.to_vec(),
        state,
        ppid,
        flags,
        utime,
        stime,
        nice,
        threads,
        start_time,
        vsize,
        rss_pages: u64::try_from(rss).unwrap_or(0),
    })
}

fn parse_status(text: &[u8]) -> Option<Status> {
    let mut status = Status::default();
    // The first Uid line counts: a field that comes later must not replace it
    let mut uid: Option<Option<u32>> = None;
    for line in text.split(|&byte| byte == b'\n') {
        let Some((key, value)) = split_line(line) else {
            continue;
        };
        let number = parse_u64(value);
        let count = number.unwrap_or(0);
        match key {
            b"Uid" if uid.is_none() => {
                uid = Some(number.and_then(|value| u32::try_from(value).ok()))
            }
            b"VmRSS" => status.rss_kb = count,
            b"RssAnon" => status.rss_anon_kb = count,
            b"RssFile" => status.rss_file_kb = count,
            b"RssShmem" => status.rss_shmem_kb = count,
            b"VmSwap" => status.swap_kb = count,
            b"voluntary_ctxt_switches" => status.voluntary_ctxt_switches = count,
            b"nonvoluntary_ctxt_switches" => status.nonvoluntary_ctxt_switches = count,
            _ => {}
        }
    }
    status.uid = uid.flatten()?;
    Some(status)
}

fn parse_io(text: &[u8]) -> Io {
    let mut io = Io::default();
    for line in text.split(|&byte| byte == b'\n') {
        let Some((key, value)) = split_line(line) else {
            continue;
        };
        let count = parse_u64(value).unwrap_or(0);
        match key {
            b"rchar" => io.rchar = count,
            b"wchar" => io.wchar = count,
            b"read_bytes" => io.read_bytes = count,
            b"write_bytes" => io.write_bytes = count,
            _ => {}
        }
    }
    io
}

// The path of the cgroup v2 line (`0::`); a cgroup v1 line has no path to show
fn parse_cgroup(text: &[u8]) -> Vec<u8> {
    text.split(|&byte| byte == b'\n')
        .find_map(|line| line.strip_prefix(b"0::"))
        .map(<[u8]>::to_vec)
        .unwrap_or_default()
}

// Every argument ends with a NUL, so only the last one goes: an empty last argument stays visible as a trailing NUL
fn trim_nul(text: &[u8]) -> &[u8] {
    text.strip_suffix(&[0]).unwrap_or(text)
}

fn split_line(line: &[u8]) -> Option<(&[u8], &[u8])> {
    let colon = line.iter().position(|&byte| byte == b':')?;
    let (key, rest) = line.split_at_checked(colon)?;
    Some((key, rest.get(1..)?))
}

// The leading digits after any white space: "1024 kB" and "1000\t1000" give the first number
fn parse_u64(text: &[u8]) -> Option<u64> {
    let text = text.trim_ascii_start();
    let digits = text.get(..text.iter().take_while(|byte| byte.is_ascii_digit()).count())?;
    if digits.is_empty() {
        return None;
    }
    digits.iter().try_fold(0_u64, |value, &digit| {
        value.checked_mul(10)?.checked_add(u64::from(digit - b'0'))
    })
}

fn parse_u32(text: &[u8]) -> Option<u32> {
    parse_u64(text).and_then(|value| u32::try_from(value).ok())
}

fn parse_i64(text: &[u8]) -> Option<i64> {
    let text = text.trim_ascii_start();
    match text.strip_prefix(b"-") {
        Some(rest) => parse_u64(rest)
            .and_then(|value| i64::try_from(value).ok())
            .map(|value| -value),
        None => parse_u64(text).and_then(|value| i64::try_from(value).ok()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::ffi::OsStrExt;

    fn fixtures() -> &'static Path {
        Path::new(concat!(env!("CARGO_MANIFEST_DIR"), "/tests/fixtures/proc"))
    }

    struct TempTree(PathBuf);

    impl TempTree {
        fn copy_of_fixtures(test: &str) -> io::Result<Self> {
            let path =
                std::env::temp_dir().join(format!("kensa-proc-{test}-{}", std::process::id()));
            let _ = fs::remove_dir_all(&path);
            copy_dir(fixtures(), &path)?;
            Ok(Self(path))
        }

        fn rewrite(&self, file: &str, from: &str, to: &str) -> io::Result<()> {
            let path = self.0.join(file);
            let text = fs::read_to_string(&path)?;
            assert!(text.contains(from), "{file} has no {from:?}");
            fs::write(path, text.replace(from, to))
        }
    }

    impl Drop for TempTree {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    fn copy_dir(from: &Path, to: &Path) -> io::Result<()> {
        fs::create_dir_all(to)?;
        for entry in fs::read_dir(from)? {
            let entry = entry?;
            let target = to.join(entry.file_name());
            if entry.file_type()?.is_dir() {
                copy_dir(&entry.path(), &target)?;
            } else {
                fs::copy(entry.path(), target)?;
            }
        }
        Ok(())
    }

    fn pids(scan: &Scan) -> Vec<u32> {
        let mut pids: Vec<u32> = scan.processes.iter().map(|process| process.pid).collect();
        pids.sort_unstable();
        pids
    }

    fn process(scan: &Scan, pid: u32) -> &RawProcess {
        let Some(process) = scan.processes.iter().find(|process| process.pid == pid) else {
            panic!("no process {pid} in {:?}", pids(scan));
        };
        process
    }

    fn text(cmdline: &[u8], cgroup: &[u8]) -> Option<Text> {
        Some(Text {
            cmdline: cmdline.to_vec(),
            cgroup: cgroup.to_vec(),
        })
    }

    fn cmdline_of(process: &RawProcess) -> Option<&[u8]> {
        process.text.as_ref().map(|text| text.cmdline.as_slice())
    }

    #[test]
    fn a_scan_reads_each_process_as_the_plan_says() -> io::Result<()> {
        let mut scanner = Scanner::new(fixtures(), 1000);
        let scan = scanner.scan()?;
        assert_eq!(pids(&scan), [1, 2, 3, 1000, 1001, 1002]);
        // 1003 has no stat and 1004 no status
        assert_eq!(scan.vanished, 2);
        // 1: stat, status, cmdline, cgroup. 2 and 3: stat. 1000, 1001, 1002: those four and io. 1003: stat. 1004: stat and the missing status
        assert_eq!(scan.reads, 4 + 1 + 1 + 3 * 5 + 1 + 2);

        assert_eq!(
            process(&scan, 1000),
            &RawProcess {
                pid: 1000,
                start_time: 4500,
                ppid: 1,
                state: b'S',
                comm: b"bash".to_vec(),
                utime: 30,
                stime: 12,
                threads: 1,
                vsize: 24_000_000,
                rss_pages: 1500,
                status: Some(Status {
                    uid: 1000,
                    rss_kb: 6000,
                    rss_anon_kb: 2000,
                    rss_file_kb: 4000,
                    rss_shmem_kb: 16,
                    swap_kb: 8,
                    voluntary_ctxt_switches: 120,
                    nonvoluntary_ctxt_switches: 3,
                }),
                io: Some(Io {
                    rchar: 2716,
                    wchar: 1024,
                    read_bytes: 8192,
                    write_bytes: 4096,
                }),
                text: text(
                    b"/usr/bin/bash\0--login",
                    b"/user.slice/user-1000.slice/session-3.scope"
                ),
                ..RawProcess::default()
            }
        );

        // The name holds ") (", the nice is negative, and an empty argument is told from the final NUL
        let odd = process(&scan, 1001);
        assert_eq!(odd.comm, b"odd) (name x");
        assert_eq!((odd.ppid, odd.nice, odd.threads), (1000, -5, 4));
        assert_eq!(
            (odd.utime, odd.stime, odd.vsize, odd.rss_pages),
            (5000, 250, 800_000_000, 20_000)
        );
        assert_eq!(cmdline_of(odd), Some(&b"odd\0\0two words"[..]));
        assert_eq!(
            odd.io,
            Some(Io {
                rchar: 1,
                wchar: 2,
                read_bytes: 3,
                write_bytes: 4
            })
        );

        // Another user's process has no io, and a zombie has no memory lines and no command line
        let init = process(&scan, 1);
        assert_eq!(init.io, None);
        assert_eq!(
            init.status
                .as_ref()
                .map(|status| (status.uid, status.rss_kb)),
            Some((0, 12_000))
        );
        assert_eq!(init.text, text(b"/sbin/init\0splash", b"/init.scope"));
        let zombie = process(&scan, 1002);
        assert_eq!(zombie.state, b'Z');
        assert_eq!(
            zombie.status,
            Some(Status {
                uid: 1000,
                voluntary_ctxt_switches: 5,
                ..Status::default()
            })
        );
        assert_eq!(
            zombie.text,
            text(b"", b"/user.slice/user-1000.slice/session-3.scope")
        );

        // A kernel thread is its stat alone, although its other files exist
        assert_eq!(
            process(&scan, 2),
            &RawProcess {
                pid: 2,
                start_time: 12,
                state: b'S',
                kernel_thread: true,
                comm: b"kthreadd".to_vec(),
                stime: 7,
                threads: 1,
                ..RawProcess::default()
            }
        );
        assert!(process(&scan, 3).kernel_thread);
        assert_eq!(process(&scan, 3).comm, b"pool_workqueue_release");
        Ok(())
    }

    #[test]
    fn the_next_scan_skips_the_text_of_known_processes() -> io::Result<()> {
        let mut scanner = Scanner::new(fixtures(), 1000);
        let first = scanner.scan()?;
        let second = scanner.scan()?;
        // 1: stat, status. 2 and 3: stat. 1000, 1001, 1002: stat, status, io. 1003: stat. 1004: stat and status
        assert_eq!(second.reads, 2 + 1 + 1 + 3 * 3 + 1 + 2);
        assert_eq!(pids(&second), pids(&first));
        for old in &first.processes {
            let new = process(&second, old.pid);
            assert_eq!(new.text, None);
            assert_eq!(
                (old.start_time, &old.comm, &old.status, &old.io),
                (new.start_time, &new.comm, &new.status, &new.io)
            );
        }
        Ok(())
    }

    #[test]
    fn io_is_read_for_the_scanners_user_only() -> io::Result<()> {
        let scan = Scanner::new(fixtures(), 0).scan()?;
        assert_eq!(
            process(&scan, 1).io.as_ref().map(|io| io.rchar),
            Some(5_000_000)
        );
        assert_eq!(process(&scan, 1000).io, None);
        assert_eq!(process(&scan, 1001).io, None);
        Ok(())
    }

    #[test]
    fn text_is_read_again_for_a_reused_pid_and_after_an_exec() -> io::Result<()> {
        let tree = TempTree::copy_of_fixtures("reuse")?;
        let mut scanner = Scanner::new(&tree.0, 1000);
        assert!(process(&scanner.scan()?, 1000).text.is_some());
        assert!(process(&scanner.scan()?, 1000).text.is_none());

        tree.rewrite("1000/stat", " 4500 24000000 ", " 9999 24000000 ")?;
        fs::write(tree.0.join("1000/cmdline"), b"/usr/bin/fish\0")?;
        let reused = scanner.scan()?;
        assert_eq!(process(&reused, 1000).start_time, 9999);
        assert_eq!(
            cmdline_of(process(&reused, 1000)),
            Some(&b"/usr/bin/fish"[..])
        );
        assert!(process(&scanner.scan()?, 1000).text.is_none());

        tree.rewrite("1000/stat", "(bash)", "(zsh)")?;
        fs::write(tree.0.join("1000/cmdline"), b"/usr/bin/zsh\0-l\0")?;
        let exec = scanner.scan()?;
        assert_eq!(process(&exec, 1000).comm, b"zsh");
        assert_eq!(process(&exec, 1000).start_time, 9999);
        assert_eq!(
            cmdline_of(process(&exec, 1000)),
            Some(&b"/usr/bin/zsh\0-l"[..])
        );
        assert!(process(&scanner.scan()?, 1000).text.is_none());
        Ok(())
    }

    #[test]
    fn a_process_that_exited_is_forgotten() -> io::Result<()> {
        let tree = TempTree::copy_of_fixtures("exit")?;
        let mut scanner = Scanner::new(&tree.0, 1000);
        scanner.scan()?;
        assert_eq!(scanner.seen.len(), 4);

        fs::rename(tree.0.join("1000"), tree.0.join("1000.away"))?;
        let scan = scanner.scan()?;
        assert!(!pids(&scan).contains(&1000));
        assert_eq!(scanner.seen.len(), 3);

        fs::rename(tree.0.join("1000.away"), tree.0.join("1000"))?;
        assert!(process(&scanner.scan()?, 1000).text.is_some());
        Ok(())
    }

    #[test]
    fn long_files_are_read_whole_and_a_long_command_line_is_cut() -> io::Result<()> {
        let tree = TempTree::copy_of_fixtures("long")?;
        let padding = "Pad:\tx\n".repeat(5000);
        fs::write(
            tree.0.join("1000/status"),
            format!("Uid:\t1000\t1000\t1000\t1000\n{padding}VmRSS:\t   777 kB\n"),
        )?;
        fs::write(tree.0.join("1000/cmdline"), vec![b'a'; 100_000])?;
        fs::write(
            tree.0.join("1000/cgroup"),
            format!("0::/{}\n", "g".repeat(10_000)),
        )?;
        let scan = Scanner::new(&tree.0, 1000).scan()?;
        let bash = process(&scan, 1000);
        assert_eq!(bash.status.as_ref().map(|status| status.rss_kb), Some(777));
        assert_eq!(cmdline_of(bash).map(<[u8]>::len), Some(MAX_CMDLINE));
        assert_eq!(
            bash.text.as_ref().map(|text| text.cgroup.len()),
            Some(MAX_PATH)
        );
        Ok(())
    }

    #[test]
    fn the_real_proc_lists_this_process() -> io::Result<()> {
        let mut scanner = Scanner::host()?;
        let scan = scanner.scan()?;
        let me = process(&scan, std::process::id());
        assert!(me.start_time > 0 && !me.comm.is_empty() && !me.kernel_thread);
        assert!(me.status.as_ref().is_some_and(|status| status.rss_kb > 0));
        // The scanner reads its own io only if it found its own user ID
        assert!(me.io.is_some());
        assert!(cmdline_of(me).is_some_and(|cmdline| !cmdline.is_empty()));
        Ok(())
    }

    #[test]
    fn only_decimal_pids_count() {
        assert_eq!(pid_of(OsStr::new("1")), Some(1));
        assert_eq!(pid_of(OsStr::new("4194304")), Some(4_194_304));
        for name in [
            "",
            "0",
            "+1",
            " 1",
            "1a",
            "self",
            "thread-self",
            "4294967296",
        ] {
            assert_eq!(pid_of(OsStr::new(name)), None, "{name:?}");
        }
        assert_eq!(pid_of(OsStr::from_bytes(b"1\xff")), None);
    }

    #[test]
    fn numbers_stop_at_the_first_character_that_is_not_a_digit() {
        assert_eq!(parse_u64(b"1024 kB"), Some(1024));
        assert_eq!(parse_u64(b"\t 7\t8"), Some(7));
        assert_eq!(parse_u64(b"18446744073709551615"), Some(u64::MAX));
        for text in [&b""[..], b"x", b"-1", b" ", b"18446744073709551616"] {
            assert_eq!(parse_u64(text), None, "{text:?}");
        }
        assert_eq!(parse_i64(b"-4"), Some(-4));
        assert_eq!(parse_i64(b"19"), Some(19));
        for text in [&b"-"[..], b"", b"--1", b"9223372036854775808"] {
            assert_eq!(parse_i64(text), None, "{text:?}");
        }
        assert_eq!(parse_u32(b"4294967295"), Some(u32::MAX));
        assert_eq!(parse_u32(b"4294967296"), None);
    }

    #[test]
    fn a_stat_that_is_cut_or_wrong_is_refused() {
        let good = "7 (x) S 1 7 7 0 -1 4194304 0 0 0 0 1 2 0 0 20 0 1 0 55 4096 9 0\n";
        assert!(parse_stat(good.as_bytes()).is_some());
        let bad = [
            "",
            "garbage",
            "7 x S 1",
            "7 )x( S 1",
            "7 (x)",
            "7 (x) ",
            "7 (x) S 1 7 7 0 -1 4194304 0 0 0 0 1 2 0 0 20 0 1 0 55",
            "7 (x) S one 7 7 0 -1 4194304 0 0 0 0 1 2 0 0 20 0 1 0 55 4096 9",
            "7 (x) S 1 7 7 0 -1 4194304 0 0 0 0 1 2 0 0 20 nice 1 0 55 4096 9",
        ];
        for text in bad {
            assert!(parse_stat(text.as_bytes()).is_none(), "{text:?}");
        }
        let negative =
            parse_stat(b"7 (x) S 1 7 7 0 -1 4194304 0 0 0 0 1 2 0 0 20 0 1 0 55 4096 -2\n");
        assert_eq!(negative.map(|stat| stat.rss_pages), Some(0));
    }

    #[test]
    fn a_status_needs_a_user_and_keeps_the_first_user_id() {
        assert_eq!(parse_status(b"Name:\tx\nVmRSS:\t5 kB\n"), None);
        assert_eq!(parse_status(b"Uid:\tnone\n"), None);
        let status =
            parse_status(b"Uid:\t1000\t0\t0\t0\nVmRSS:\t   5 kB\nVmSwap:\t1 kB\nbroken line\n");
        assert_eq!(
            status,
            Some(Status {
                uid: 1000,
                rss_kb: 5,
                swap_kb: 1,
                ..Status::default()
            })
        );
    }

    #[test]
    fn the_cgroup_is_the_path_of_the_v2_line() {
        assert_eq!(
            parse_cgroup(b"0::/user.slice/x.scope\n"),
            b"/user.slice/x.scope"
        );
        assert_eq!(
            parse_cgroup(b"12:cpu,cpuacct:/a\n0::/b/c\n1:name=systemd:/d\n"),
            b"/b/c"
        );
        assert_eq!(parse_cgroup(b"1:name=systemd:/d\n"), b"");
        assert_eq!(parse_cgroup(b""), b"");
    }

    #[test]
    fn one_trailing_nul_is_dropped_and_the_others_kept() {
        assert_eq!(trim_nul(b"a\0b\0"), b"a\0b");
        assert_eq!(trim_nul(b"a\0\0"), b"a\0");
        assert_eq!(trim_nul(b"\0"), b"");
        assert_eq!(trim_nul(b""), b"");
        assert_eq!(trim_nul(b"a"), b"a");
    }

    #[test]
    fn a_hostile_command_name_cannot_move_the_fields_or_split_the_line() {
        let tail = " S 1 7 7 0 -1 4194304 0 0 0 0 1 2 0 0 20 -3 4 0 55 4096 9 0\n";
        for comm in ["a\nb", "x) S 1 2 3 (y", "(", ")", "\n9 (z) R 5", "  "] {
            let text = format!("7 ({comm}){tail}");
            let stat = parse_stat(text.as_bytes());
            assert_eq!(
                stat.as_ref().map(|stat| stat.comm.as_slice()),
                Some(comm.as_bytes()),
                "{comm:?}"
            );
            assert_eq!(
                stat.map(|stat| (
                    stat.ppid,
                    stat.nice,
                    stat.threads,
                    stat.start_time,
                    stat.rss_pages
                )),
                Some((1, -3, 4, 55, 9)),
                "{comm:?}"
            );
        }
    }

    #[test]
    fn a_repeated_uid_line_does_not_replace_the_first() {
        assert_eq!(
            parse_status(b"Uid:\t1000\t1\t1\t1\nUid:\t0\t0\t0\t0\n").map(|status| status.uid),
            Some(1000)
        );
        // An unreadable first line is not made good by a later one
        assert_eq!(parse_status(b"Uid:\tx\nUid:\t0\n"), None);
    }

    #[test]
    fn a_cap_below_the_first_read_does_not_panic() -> io::Result<()> {
        let tree = TempTree::copy_of_fixtures("cap")?;
        let mut buf = Vec::new();
        for max in [0, 1, 10, FIRST_READ - 1, FIRST_READ] {
            let len = read_into(&tree.0.join("1000/status"), &mut buf, max)?;
            assert_eq!(
                len,
                max.min(fs::metadata(tree.0.join("1000/status"))?.len() as usize),
                "{max}"
            );
        }
        Ok(())
    }
}
