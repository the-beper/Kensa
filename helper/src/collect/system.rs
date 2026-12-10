// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
//! The system-wide part of a sample, read from the files of `/proc` under a root directory: CPU rates from the first line of `stat`, memory, load, uptime, open file handles and the number of PIDs
//!
//! Every file is read under a hard byte bound and a missing, short or malformed value is 0, so a host with an odd `/proc` still gives a sample

use std::collections::HashSet;
use std::fs::{self, File};
use std::io::{self, BufRead, BufReader, Read, Write};
use std::path::{Path, PathBuf};
use std::str::FromStr;

use kensa_helper::v1;

use super::proc::pid_of;
use crate::probe::{read_bounded, whole_lines};

// The `cpu` line is under 200 bytes; the bound only keeps a file without newlines from being read whole
const STAT_LINE_MAX: u64 = 8 * 1024;
const MEMINFO_MAX: u64 = 16 * 1024;
const SMALL_MAX: u64 = 256;

/// The counters of the `cpu` line in clock ticks: user nice system idle iowait irq softirq steal
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct CpuTimes([u64; 8]);

impl CpuTimes {
    fn total(&self) -> u64 {
        self.0
            .iter()
            .fold(0_u64, |sum, &counter| sum.saturating_add(counter))
    }

    /// Everything but idle and iowait
    fn busy(&self) -> u64 {
        let [_, _, _, idle, iowait, _, _, _] = self.0;
        self.total().saturating_sub(idle.saturating_add(iowait))
    }

    /// system, irq and softirq
    fn kernel(&self) -> u64 {
        let [_, _, system, _, _, irq, softirq, _] = self.0;
        system.saturating_add(irq).saturating_add(softirq)
    }

    /// The ticks of each counter since `before`, each on its own: iowait may go backwards while the others go on, and a counter that does counts 0
    fn since(&self, before: &Self) -> Self {
        let mut delta = [0_u64; 8];
        for ((delta, now), then) in delta.iter_mut().zip(self.0).zip(before.0) {
            *delta = now.saturating_sub(then);
        }
        Self(delta)
    }
}

/// Reads the system-wide values under `root`, which holds the `proc` directory, and keeps the CPU counters of the previous call
pub struct SystemSampler {
    root: PathBuf,
    previous: Option<CpuTimes>,
    // The files already reported as unreadable, so stderr gets one line per file
    unreadable: HashSet<&'static str>,
}

impl SystemSampler {
    pub fn new(root: PathBuf) -> Self {
        Self {
            root,
            previous: None,
            unreadable: HashSet::new(),
        }
    }

    /// The `system` of one sample; the CPU rates are over the time since the previous call and 0 on the first
    pub fn sample(&mut self) -> v1::System {
        let mut system = v1::System::default();
        let stat = self.read("proc/stat", |path| read_first_line(path, STAT_LINE_MAX));
        if let Some(now) = parse_cpu(&stat) {
            let before = self.previous.replace(now);
            if let Some(before) = before {
                let delta = now.since(&before);
                system.cpu_total_permille = permille(delta.busy(), delta.total());
                system.cpu_kernel_permille = permille(delta.kernel(), delta.total());
            }
        }
        let meminfo = whole_lines(
            self.read("proc/meminfo", |path| read_bounded(path, MEMINFO_MAX)),
            MEMINFO_MAX,
        );
        // The zram devices are not read yet, so their two fields stay 0
        system.memory = Some(parse_meminfo(&meminfo));
        let loadavg = self.read("proc/loadavg", |path| read_bounded(path, SMALL_MAX));
        parse_loadavg(&loadavg, &mut system);
        let uptime = self.read("proc/uptime", |path| read_bounded(path, SMALL_MAX));
        system.uptime_ms = parse_uptime_ms(&uptime);
        let file_nr = self.read("proc/sys/fs/file-nr", |path| read_bounded(path, SMALL_MAX));
        system.file_handles = parse_file_handles(&file_nr);
        system.processes = count_pids(&self.root.join("proc"));
        system
    }

    /// The bytes of `name` under the root, empty when it cannot be read; the first failure of each file goes to stderr, and no value of it ever does
    fn read(&mut self, name: &'static str, read: impl Fn(&Path) -> io::Result<Vec<u8>>) -> Vec<u8> {
        let path = self.root.join(name);
        read(&path).unwrap_or_else(|error| {
            if self.unreadable.insert(name) {
                let _ = writeln!(io::stderr(), "kensa-helper: cannot read {name}: {error}");
            }
            Vec::new()
        })
    }
}

/// The first line of the file, newline included, within `max` bytes
fn read_first_line(path: &Path, max: u64) -> io::Result<Vec<u8>> {
    let mut line = Vec::new();
    BufReader::new(File::open(path)?.take(max)).read_until(b'\n', &mut line)?;
    Ok(line)
}

fn parse_num<T: FromStr + Default>(token: &[u8]) -> T {
    std::str::from_utf8(token)
        .ok()
        .and_then(|text| text.parse().ok())
        .unwrap_or_default()
}

fn tokens(text: &[u8]) -> impl Iterator<Item = &[u8]> {
    text.split(u8::is_ascii_whitespace)
        .filter(|token| !token.is_empty())
}

/// A decimal such as `12345.67` times 10^`decimals`, rounded half up; 0 when the token is not a plain decimal
fn scaled(token: &[u8], decimals: usize) -> u64 {
    let (whole, fraction) = match token.iter().position(|&byte| byte == b'.') {
        Some(dot) => (
            token.get(..dot).unwrap_or_default(),
            token.get(dot + 1..).unwrap_or_default(),
        ),
        None => (token, &[][..]),
    };
    let digits_only = whole.iter().chain(fraction).all(u8::is_ascii_digit);
    if !digits_only || (whole.is_empty() && fraction.is_empty()) {
        return 0;
    }
    let digit = |byte: &u8| u64::from(byte.saturating_sub(b'0'));
    let mut value = whole.iter().fold(0_u64, |value, byte| {
        value.saturating_mul(10).saturating_add(digit(byte))
    });
    for at in 0..decimals {
        let next = fraction.get(at).map_or(0, digit);
        value = value.saturating_mul(10).saturating_add(next);
    }
    if fraction.get(decimals).is_some_and(|&byte| byte >= b'5') {
        value = value.saturating_add(1);
    }
    value
}

/// Parts per thousand of `total`, at most 1000; 0 when the total is 0
fn permille(part: u64, total: u64) -> u32 {
    if total == 0 {
        return 0;
    }
    let value = u128::from(part) * 1000 / u128::from(total);
    u32::try_from(value.min(1000)).unwrap_or(1000)
}

/// The aggregate `cpu` line of `stat`: user nice system idle iowait irq softirq steal, then guest and guest_nice, which are already inside user and nice and so are left out
fn parse_cpu(line: &[u8]) -> Option<CpuTimes> {
    let mut fields = tokens(line);
    if fields.next()? != b"cpu" {
        return None;
    }
    let mut counters = [0_u64; 8];
    for (counter, field) in counters.iter_mut().zip(fields) {
        *counter = parse_num(field);
    }
    Some(CpuTimes(counters))
}

fn parse_meminfo(text: &[u8]) -> v1::Memory {
    let mut memory = v1::Memory::default();
    for line in text.split(|&byte| byte == b'\n') {
        let mut parts = line.splitn(2, |&byte| byte == b':');
        let (Some(key), Some(value)) = (parts.next(), parts.next()) else {
            continue;
        };
        let slot = match key {
            b"MemTotal" => &mut memory.total_kib,
            b"MemFree" => &mut memory.free_kib,
            b"MemAvailable" => &mut memory.available_kib,
            b"Buffers" => &mut memory.buffers_kib,
            b"Cached" => &mut memory.cached_kib,
            b"Shmem" => &mut memory.shmem_kib,
            b"SwapTotal" => &mut memory.swap_total_kib,
            b"SwapFree" => &mut memory.swap_free_kib,
            b"Dirty" => &mut memory.dirty_kib,
            b"Writeback" => &mut memory.writeback_kib,
            b"Committed_AS" => &mut memory.committed_kib,
            b"CommitLimit" => &mut memory.commit_limit_kib,
            b"Zswap" => &mut memory.zswap_kib,
            b"Zswapped" => &mut memory.zswapped_kib,
            _ => continue,
        };
        *slot = tokens(value).next().map_or(0, parse_num);
    }
    memory
}

/// `loadavg` is `1min 5min 15min running/total last-pid`
fn parse_loadavg(text: &[u8], system: &mut v1::System) {
    let centi = |token: Option<&[u8]>| {
        token.map_or(0, |token| {
            u32::try_from(scaled(token, 2)).unwrap_or(u32::MAX)
        })
    };
    let mut fields = tokens(text);
    system.load1_centi = centi(fields.next());
    system.load5_centi = centi(fields.next());
    system.load15_centi = centi(fields.next());
    let mut threads = fields
        .next()
        .unwrap_or_default()
        .splitn(2, |&byte| byte == b'/');
    system.threads_running = threads.next().map_or(0, parse_num);
    system.threads_total = threads.next().map_or(0, parse_num);
}

/// The first number of `uptime`, in seconds with two decimals, as milliseconds
fn parse_uptime_ms(text: &[u8]) -> u64 {
    tokens(text).next().map_or(0, |token| scaled(token, 3))
}

/// The first number of `file-nr`
fn parse_file_handles(text: &[u8]) -> u64 {
    tokens(text).next().map_or(0, parse_num)
}

/// The entries of the `proc` directory named by a PID
fn count_pids(proc_dir: &Path) -> u32 {
    let Ok(entries) = fs::read_dir(proc_dir) else {
        return 0;
    };
    let count = entries
        .flatten()
        .filter(|entry| pid_of(entry.file_name().as_os_str()).is_some())
        .count();
    u32::try_from(count).unwrap_or(u32::MAX)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::noise::{Noise, assemble, fuzz_rounds};

    fn cpu(line: &str) -> CpuTimes {
        parse_cpu(line.as_bytes()).unwrap()
    }

    #[test]
    fn an_iowait_that_goes_back_does_not_raise_the_rate() {
        let before = cpu("cpu 100 0 0 800 100 0 0 0\n");
        let after = cpu("cpu 200 0 0 1700 50 0 0 0\n");
        let delta = after.since(&before);
        // 100 busy ticks of 1000: the iowait that went back counts 0, not minus 50
        assert_eq!(permille(delta.busy(), delta.total()), 100);
    }

    #[test]
    fn cpu_times_leave_out_idle_and_the_guest_columns() {
        let times = cpu("cpu  10000 200 3000 80000 500 100 50 7 1000 20\n");
        // 10000 + 200 + 3000 + 80000 + 500 + 100 + 50 + 7
        assert_eq!(times.total(), 93_857);
        assert_eq!(times.busy(), 93_857 - 80_500);
        assert_eq!(times.kernel(), 3150);
    }

    #[test]
    fn the_cpu_line_is_the_aggregate_one_with_what_the_kernel_gives() {
        assert_eq!(parse_cpu(b"cpu0 1 2 3 4 5 6 7 8\n"), None);
        assert_eq!(parse_cpu(b"intr 1 2 3\n"), None);
        assert_eq!(parse_cpu(b""), None);
        assert_eq!(parse_cpu(b"\n"), None);
        // An old kernel without steal, a cut line and junk values
        assert_eq!(cpu("cpu 1 1 1 1 1 1 1\n").total(), 7);
        assert_eq!(cpu("cpu 5 6").total(), 11);
        assert_eq!(cpu("cpu x -1 3 99999999999999999999999 4\n").total(), 7);
        assert_eq!(cpu("cpu").total(), 0);
        let huge = u64::MAX.to_string();
        let sum = cpu(&format!("cpu {huge} {huge}\n"));
        assert_eq!(sum.total(), u64::MAX);
    }

    #[test]
    fn permille_is_clamped_and_never_divides_by_zero() {
        assert_eq!(permille(1, 4), 250);
        assert_eq!(permille(1, 3), 333);
        assert_eq!(permille(5, 5), 1000);
        assert_eq!(permille(9, 5), 1000);
        assert_eq!(permille(0, 5), 0);
        assert_eq!(permille(5, 0), 0);
        assert_eq!(permille(u64::MAX, 1), 1000);
        assert_eq!(permille(u64::MAX, u64::MAX), 1000);
    }

    fn sampler_over(stat: &str) -> (PathBuf, SystemSampler) {
        let root = std::env::temp_dir().join(format!("kensa-system-cpu-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        fs::create_dir_all(root.join("proc")).unwrap();
        fs::write(root.join("proc/stat"), stat).unwrap();
        (root.clone(), SystemSampler::new(root))
    }

    fn rates(sampler: &mut SystemSampler, stat: &str) -> (u32, u32) {
        fs::write(sampler.root.join("proc/stat"), stat).unwrap();
        let system = sampler.sample();
        (system.cpu_total_permille, system.cpu_kernel_permille)
    }

    #[test]
    fn cpu_rates_are_over_the_time_since_the_previous_call() {
        let (root, mut sampler) = sampler_over("cpu  100 0 100 800 0 0 0 0 0 0\ncpu0 1\n");
        // The first call has nothing to compare with
        assert_eq!(sampler.sample().cpu_total_permille, 0);
        // The total grows by 1000, idle by 800 and system by 100
        let busy = rates(&mut sampler, "cpu  200 0 200 1600 0 0 0 0 0 0\n");
        assert_eq!(busy, (200, 100));
        // iowait is idle, irq and softirq are kernel time, steal is busy
        let next = rates(&mut sampler, "cpu  200 0 200 2000 200 100 100 200 0 0\n");
        assert_eq!(next, (400, 200));
        // The counters did not move
        assert_eq!(
            rates(&mut sampler, "cpu  200 0 200 2000 200 100 100 200 0 0\n"),
            (0, 0)
        );
        // A counter that goes backwards, as after a CPU went offline, is 0 and does not wrap
        assert_eq!(
            rates(&mut sampler, "cpu  100 0 100 800 0 0 0 0 0 0\n"),
            (0, 0)
        );
        // The next call compares with that lower snapshot
        assert_eq!(
            rates(&mut sampler, "cpu  200 0 200 1600 0 0 0 0 0 0\n"),
            (200, 100)
        );
        // Only the busy time moves: everything is busy
        assert_eq!(
            rates(&mut sampler, "cpu  300 0 300 1600 0 0 0 0 0 0\n"),
            (1000, 500)
        );
        // An unreadable line leaves the previous counters in place
        assert_eq!(rates(&mut sampler, "garbage\n"), (0, 0));
        assert_eq!(
            rates(&mut sampler, "cpu  400 0 400 2400 0 0 0 0 0 0\n"),
            (200, 100)
        );
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn only_the_first_line_of_stat_is_read() {
        let root = std::env::temp_dir().join(format!("kensa-system-line-{}", std::process::id()));
        fs::create_dir_all(&root).unwrap();
        let path = root.join("stat");
        fs::write(&path, "cpu  1 2 3 4\ncpu0 5 6 7 8\nintr 1\n").unwrap();
        assert_eq!(read_first_line(&path, 8192).unwrap(), b"cpu  1 2 3 4\n");
        // A file with no newline stops at the bound
        fs::write(&path, vec![b'x'; 100]).unwrap();
        assert_eq!(read_first_line(&path, 10).unwrap().len(), 10);
        assert!(read_first_line(&root.join("gone"), 10).is_err());
        assert!(read_bounded(root.join("gone"), 10).is_err());
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn meminfo_gives_the_known_keys_and_ignores_the_rest() {
        let text = b"MemTotal:       16318464 kB\n\
            MemFree:         2097152 kB\n\
            MemAvailable:   12582912 kB\n\
            Buffers:          262144 kB\n\
            Cached:          8388608 kB\n\
            SwapCached:            1 kB\n\
            Shmem:            524288 kB\n\
            SwapTotal:       8388608 kB\n\
            SwapFree:        8126464 kB\n\
            Zswap:              2048 kB\n\
            Zswapped:           8192 kB\n\
            Dirty:              1024 kB\n\
            Writeback:             0 kB\n\
            CommitLimit:    16547840 kB\n\
            Committed_AS:    9437184 kB\n\
            HugePages_Total:       0\n";
        assert_eq!(
            parse_meminfo(text),
            v1::Memory {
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
            }
        );
    }

    #[test]
    fn meminfo_with_missing_keys_and_junk_lines_is_zero_where_it_cannot_say() {
        let text = b"garbage\n\
            \n\
            :\n\
            MemTotal: 100 kB\n\
            MemFree: lots kB\n\
            MemAvailable:\n\
            Buffers: -5 kB\n\
            Cached 7 kB\n\
            memtotal: 9 kB\n\
            MemTotalX: 9 kB\n\
            Shmem:3 kB\n\
            Dirty: 99999999999999999999999 kB\n\
            SwapFree: 8 kB: 9";
        let memory = parse_meminfo(text);
        assert_eq!(
            memory,
            v1::Memory {
                total_kib: 100,
                shmem_kib: 3,
                swap_free_kib: 8,
                ..v1::Memory::default()
            }
        );
        assert_eq!(parse_meminfo(b""), v1::Memory::default());
        assert_eq!(parse_meminfo(&[0xff, b':', 0xfe]), v1::Memory::default());
    }

    fn loadavg(text: &str) -> v1::System {
        let mut system = v1::System::default();
        parse_loadavg(text.as_bytes(), &mut system);
        system
    }

    #[test]
    fn loadavg_is_in_hundredths_and_splits_the_thread_counts() {
        let system = loadavg("0.52 0.58 1.07 3/1234 56789\n");
        assert_eq!(
            (system.load1_centi, system.load5_centi, system.load15_centi),
            (52, 58, 107)
        );
        assert_eq!((system.threads_running, system.threads_total), (3, 1234));
        // Rounded to the nearest hundredth, as the kernel prints two decimals anyway
        let system = loadavg("0.005 12.344 123.456 0/0 1");
        assert_eq!(
            (system.load1_centi, system.load5_centi, system.load15_centi),
            (1, 1234, 12_346)
        );
    }

    #[test]
    fn loadavg_with_odd_input_is_zero_where_it_cannot_say() {
        assert_eq!(loadavg(""), v1::System::default());
        assert_eq!(loadavg("\n"), v1::System::default());
        assert_eq!(loadavg("x y z a/b c"), v1::System::default());
        let odd = loadavg("-1.0 1e3 abc 5 7");
        assert_eq!(
            odd,
            v1::System {
                threads_running: 5,
                ..v1::System::default()
            }
        );
        let cut = loadavg("1.00 2.00");
        assert_eq!(
            (cut.load1_centi, cut.load5_centi, cut.load15_centi),
            (100, 200, 0)
        );
        let slashes = loadavg("0 0 0 7/8/9 1");
        assert_eq!((slashes.threads_running, slashes.threads_total), (7, 0));
        let no_slash = loadavg("0 0 0 4 1");
        assert_eq!((no_slash.threads_running, no_slash.threads_total), (4, 0));
        // More than a u32 holds is the largest value, not a wrapped one
        assert_eq!(loadavg("99999999999999.00 0 0 0/0 0").load1_centi, u32::MAX);
        assert_eq!(loadavg("1 2 3 99999999999/5 0").threads_running, 0);
    }

    #[test]
    fn uptime_is_the_first_number_in_milliseconds() {
        assert_eq!(parse_uptime_ms(b"12345.67 98765.43\n"), 12_345_670);
        assert_eq!(parse_uptime_ms(b"0.00 0.00\n"), 0);
        assert_eq!(parse_uptime_ms(b"5 6"), 5000);
        assert_eq!(parse_uptime_ms(b"1.2345 0"), 1235);
        assert_eq!(parse_uptime_ms(b"1.2344 0"), 1234);
        assert_eq!(parse_uptime_ms(b"  7.5\n"), 7500);
        assert_eq!(parse_uptime_ms(b""), 0);
        assert_eq!(parse_uptime_ms(b"up 5\n"), 0);
        assert_eq!(parse_uptime_ms(b"."), 0);
        assert_eq!(parse_uptime_ms(b"1.2.3"), 0);
        assert_eq!(parse_uptime_ms(b"99999999999999999999999.0"), u64::MAX);
    }

    #[test]
    fn file_handles_are_the_first_field_of_file_nr() {
        assert_eq!(parse_file_handles(b"4096\t0\t9223372036854775807\n"), 4096);
        assert_eq!(parse_file_handles(b"12"), 12);
        assert_eq!(parse_file_handles(b""), 0);
        assert_eq!(parse_file_handles(b"x 5"), 0);
        assert_eq!(parse_file_handles(b"-3 5"), 0);
    }

    #[test]
    fn pids_are_the_numeric_entries_of_proc() {
        let root = std::env::temp_dir().join(format!("kensa-system-pids-{}", std::process::id()));
        let proc_dir = root.join("proc");
        let _ = fs::remove_dir_all(&root);
        for name in [
            "1", "42", "4242", "self", "sys", "12a", "-1", "+5", "0", "x",
        ] {
            fs::create_dir_all(proc_dir.join(name)).unwrap();
        }
        fs::write(proc_dir.join("stat"), b"cpu 1\n").unwrap();
        // A numeric name counts whatever its type: the listing is the PID list
        fs::write(proc_dir.join("7"), b"").unwrap();
        assert_eq!(count_pids(&proc_dir), 4);
        assert_eq!(count_pids(&root.join("nothing")), 0);
        let system = SystemSampler::new(root.clone()).sample();
        assert_eq!(system.processes, 4);
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn a_root_without_proc_gives_a_system_of_zeros_with_an_empty_memory() {
        let root = std::env::temp_dir().join(format!("kensa-system-none-{}", std::process::id()));
        let system = SystemSampler::new(root).sample();
        assert_eq!(
            system,
            v1::System {
                memory: Some(v1::Memory::default()),
                ..v1::System::default()
            }
        );
    }

    /// What `scaled` must give for a token of at most 15 digits; `None` for a longer one, which saturates
    fn scaled_oracle(token: &[u8], decimals: usize) -> Option<u64> {
        let (whole, fraction) = match token.iter().position(|&b| b == b'.') {
            Some(dot) => (&token[..dot], &token[dot + 1..]),
            None => (token, &token[..0]),
        };
        let plain = whole.iter().chain(fraction).all(u8::is_ascii_digit)
            && !(whole.is_empty() && fraction.is_empty());
        if !plain {
            return Some(0);
        }
        if whole.len() + fraction.len() > 15 {
            return None;
        }
        let digit = |b: &u8| u64::from(b - b'0');
        let mut value = whole.iter().fold(0_u64, |value, b| value * 10 + digit(b));
        for at in 0..decimals {
            value = value * 10 + fraction.get(at).map_or(0, digit);
        }
        Some(value + u64::from(fraction.get(decimals).is_some_and(|&b| b >= b'5')))
    }

    #[test]
    fn random_bytes_never_panic_the_system_parsers() {
        const ANY: &[&[u8]] = &[
            b"cpu",
            b"cpu0",
            b"MemTotal:",
            b"MemAvailable:",
            b"Zswap:",
            b"kB",
            b"0",
            b"1",
            b"1234567890",
            b"99999999999999999999",
            b".",
            b"/",
            b":",
            b"-",
            b"+",
            b" ",
            b"  ",
            b"\t",
            b"\n",
            b"\n",
            b"\0",
        ];
        const HEADS: &[&[u8]] = &[b"cpu", b"cpu", b"cpu0", b"CPU", b"", b"cp", b"cpu1"];
        const SEPARATORS: &[&[u8]] = &[b" ", b"  ", b"\t"];
        let mut noise = Noise::seeded(0x3c6e_f372_fe94_f82b);
        for round in 0..fuzz_rounds(20_000) {
            // Plain and broken decimals against an independent computation
            let token = noise.token(b"00112233445566778899..+-x", 20);
            for decimals in [2, 3] {
                if let Some(expected) = scaled_oracle(&token, decimals) {
                    assert_eq!(
                        scaled(&token, decimals),
                        expected,
                        "round {round}: {token:?}"
                    );
                }
            }
            let _ = scaled(&token, 0);

            let (part, total) = (
                noise.draw() << noise.below(34),
                noise.draw() << noise.below(34),
            );
            let rate = permille(part, total);
            assert!(rate <= 1000);
            assert!(total != 0 || rate == 0);
            assert!(total == 0 || part < total || rate == 1000);

            // The `cpu` line: the first token decides, and the counters are what parses
            let head = noise.pick(HEADS);
            let mut line = head.to_vec();
            let mut counters = Vec::new();
            for _ in 0..noise.below(12) {
                let counter = noise.token(b"0123456789x", 22);
                line.extend_from_slice(noise.pick(SEPARATORS));
                line.extend_from_slice(&counter);
                counters.push(counter);
            }
            let first = line
                .split(u8::is_ascii_whitespace)
                .find(|token| !token.is_empty());
            match parse_cpu(&line) {
                None => assert_ne!(first, Some(b"cpu".as_slice()), "{line:?}"),
                Some(times) => {
                    assert_eq!(first, Some(b"cpu".as_slice()));
                    let wanted: Vec<u64> = counters
                        .iter()
                        .filter(|counter| !counter.is_empty())
                        .map(|counter| parse_num::<u64>(counter))
                        .chain(std::iter::repeat(0))
                        .take(8)
                        .collect();
                    assert_eq!(times.0.as_slice(), wanted.as_slice(), "{line:?}");
                    assert!(times.busy() <= times.total() && times.kernel() <= times.total());
                    let later = CpuTimes([noise.draw(); 8]);
                    let delta = later.since(&times);
                    assert!(
                        delta
                            .0
                            .iter()
                            .zip(later.0)
                            .all(|(delta, now)| *delta <= now)
                    );
                }
            }
            let _ = parse_cpu(&assemble(&mut noise, ANY, 12));

            // meminfo: the last line of a key decides
            let mut meminfo = assemble(&mut noise, ANY, 16);
            let total_kib = noise.draw() * noise.draw();
            meminfo.extend_from_slice(format!("\nMemTotal:   {total_kib} kB\n").as_bytes());
            assert_eq!(parse_meminfo(&meminfo).total_kib, total_kib);
            let _ = parse_meminfo(&assemble(&mut noise, ANY, 16));

            // loadavg and uptime in the form the kernel writes them
            let load = |noise: &mut Noise| (noise.below(100_000), noise.below(100));
            let (l1, l5, l15) = (load(&mut noise), load(&mut noise), load(&mut noise));
            let (running, threads) = (noise.below(1000), noise.below(100_000));
            let text = format!(
                "{}.{:02} {}.{:02} {}.{:02} {running}/{threads} {}\n",
                l1.0,
                l1.1,
                l5.0,
                l5.1,
                l15.0,
                l15.1,
                noise.below(4_000_000)
            );
            let mut system = v1::System::default();
            parse_loadavg(text.as_bytes(), &mut system);
            assert_eq!(
                (system.load1_centi, system.load5_centi, system.load15_centi),
                (
                    (l1.0 * 100 + l1.1) as u32,
                    (l5.0 * 100 + l5.1) as u32,
                    (l15.0 * 100 + l15.1) as u32
                )
            );
            assert_eq!(
                (system.threads_running, system.threads_total),
                (running as u32, threads as u32)
            );
            let mut system = v1::System::default();
            parse_loadavg(&assemble(&mut noise, ANY, 12), &mut system);
            parse_loadavg(&noise.bytes(60), &mut system);

            let up = format!("{}.{:02} {}.{:02}\n", l1.0, l1.1, l5.0, l5.1);
            assert_eq!(
                parse_uptime_ms(up.as_bytes()),
                (l1.0 * 1000 + l1.1 * 10) as u64
            );
            let _ = parse_uptime_ms(&assemble(&mut noise, ANY, 12));

            let handles = noise.draw() * noise.draw();
            let file_nr = format!("{handles}\t0\t{}\n", u64::MAX);
            assert_eq!(parse_file_handles(file_nr.as_bytes()), handles);
            let _ = parse_file_handles(&assemble(&mut noise, ANY, 12));
        }
    }
}
