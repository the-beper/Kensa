// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

use crate::collect::proc::Scanner;
use std::io;
use std::time::{Duration, Instant};

/// The self-test lines about the cost of a scan: the first scan, which reads the text of every process, then the median and 95th percentile of `runs` more back to back
pub fn probes(runs: usize) -> Vec<(&'static str, io::Result<String>)> {
    match measure(runs) {
        Ok(timing) => timing.lines(),
        Err(error) => vec![("scan", Err(error))],
    }
}

struct Timing {
    processes: usize,
    kernel_threads: usize,
    reads: usize,
    runs: usize,
    first: Duration,
    median: Duration,
    p95: Duration,
}

impl Timing {
    fn lines(&self) -> Vec<(&'static str, io::Result<String>)> {
        vec![
            ("scan_processes", Ok(self.processes.to_string())),
            ("scan_kernel_threads", Ok(self.kernel_threads.to_string())),
            ("scan_reads_per_run", Ok(self.reads.to_string())),
            ("scan_runs", Ok(self.runs.to_string())),
            ("scan_first_ms", Ok(millis(self.first))),
            ("scan_median_ms", Ok(millis(self.median))),
            ("scan_p95_ms", Ok(millis(self.p95))),
        ]
    }
}

fn measure(runs: usize) -> io::Result<Timing> {
    let no_runs = || io::Error::new(io::ErrorKind::InvalidInput, "no timed scan");
    let mut scanner = Scanner::host()?;
    let start = Instant::now();
    let mut scan = scanner.scan()?;
    let first = start.elapsed();
    let mut times = Vec::with_capacity(runs);
    for _ in 0..runs {
        let start = Instant::now();
        scan = scanner.scan()?;
        times.push(start.elapsed());
    }
    times.sort_unstable();
    Ok(Timing {
        processes: scan.processes.len(),
        kernel_threads: scan.processes.iter().filter(|p| p.kernel_thread).count(),
        reads: scan.reads,
        runs,
        first,
        median: percentile(&times, 50).ok_or_else(no_runs)?,
        p95: percentile(&times, 95).ok_or_else(no_runs)?,
    })
}

// Nearest rank: the smallest value with at least `percent` of the sorted values at or below it
fn percentile(sorted: &[Duration], percent: usize) -> Option<Duration> {
    let rank = (percent * sorted.len()).div_ceil(100);
    sorted.get(rank.checked_sub(1)?).copied()
}

fn millis(time: Duration) -> String {
    format!("{:.2}", time.as_secs_f64() * 1000.0)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn ms(values: &[u64]) -> Vec<Duration> {
        values.iter().map(|&v| Duration::from_millis(v)).collect()
    }

    #[test]
    fn percentiles_use_the_nearest_rank() {
        let twenty = ms(&(1..=20).collect::<Vec<_>>());
        assert_eq!(percentile(&twenty, 50), Some(Duration::from_millis(10)));
        assert_eq!(percentile(&twenty, 95), Some(Duration::from_millis(19)));
        assert_eq!(percentile(&twenty, 100), Some(Duration::from_millis(20)));
        let three = ms(&[5, 6, 7]);
        assert_eq!(percentile(&three, 50), Some(Duration::from_millis(6)));
        assert_eq!(percentile(&three, 95), Some(Duration::from_millis(7)));
        let one = ms(&[9]);
        assert_eq!(percentile(&one, 50), Some(Duration::from_millis(9)));
        assert_eq!(percentile(&one, 95), Some(Duration::from_millis(9)));
        assert_eq!(percentile(&[], 50), None);
    }

    #[test]
    fn milliseconds_have_two_decimals() {
        assert_eq!(millis(Duration::from_micros(16_283)), "16.28");
        assert_eq!(millis(Duration::from_micros(499)), "0.50");
        assert_eq!(millis(Duration::ZERO), "0.00");
    }

    #[test]
    fn the_probes_of_a_real_system_have_every_key_and_a_sane_count() {
        let lines = probes(3);
        let keys: Vec<_> = lines.iter().map(|(key, _)| *key).collect();
        assert_eq!(
            keys,
            [
                "scan_processes",
                "scan_kernel_threads",
                "scan_reads_per_run",
                "scan_runs",
                "scan_first_ms",
                "scan_median_ms",
                "scan_p95_ms"
            ]
        );
        let processes = lines.first().and_then(|(_, value)| value.as_ref().ok());
        assert!(processes.is_some_and(|count| count.parse::<usize>().is_ok_and(|n| n >= 1)));
    }
}
