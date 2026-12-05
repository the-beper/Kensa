// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

use std::collections::BTreeMap;
use std::fmt::Write as _;
use std::future::poll_fn;
use std::io::{self, Write};
use std::pin::pin;
use std::task::Poll;
use std::time::{Duration, Instant};

use zbus::export::futures_core::Stream;
use zbus::message::Type;
use zbus::{Array, OwnedObjectPath, Structure, Variant};
use zbus::{Connection, MatchRule, MessageStream, proxy};
use zruntime::SharedRuntime;

const WATCH_WINDOW: Duration = Duration::from_secs(5);
const JOB_DEADLINE: Duration = Duration::from_secs(5);
const UNIT_PATHS: &str = "/org/freedesktop/systemd1/unit";

// The fixed program of the transient unit: no argument of the command line reaches it
const TRANSIENT_PROGRAM: &str = "/usr/bin/true";

type UnitRow = (
    String,
    String,
    String,
    String,
    String,
    String,
    OwnedObjectPath,
    u32,
    String,
    OwnedObjectPath,
);

#[proxy(
    interface = "org.freedesktop.systemd1.Manager",
    default_service = "org.freedesktop.systemd1",
    default_path = "/org/freedesktop/systemd1"
)]
trait Manager {
    fn list_units(&self) -> zbus::Result<Vec<UnitRow>>;

    fn subscribe(&self) -> zbus::Result<()>;

    fn start_transient_unit(
        &self,
        name: &str,
        mode: &str,
        properties: &[(&str, Variant<'_>)],
        aux: &[(&str, Vec<(&str, Variant<'_>)>)],
    ) -> zbus::Result<OwnedObjectPath>;

    #[zbus(signal)]
    fn unit_new(&self, id: String, unit: OwnedObjectPath) -> zbus::Result<()>;

    #[zbus(signal)]
    fn unit_removed(&self, id: String, unit: OwnedObjectPath) -> zbus::Result<()>;

    #[zbus(signal)]
    fn job_removed(
        &self,
        id: u32,
        job: OwnedObjectPath,
        unit: String,
        result: String,
    ) -> zbus::Result<()>;
}

#[derive(Default, Debug, PartialEq, Eq)]
struct Report {
    units: usize,
    by_active_state: BTreeMap<String, usize>,
    unit_new: usize,
    unit_removed: usize,
    properties_changed: usize,
}

enum Event {
    UnitNew,
    UnitRemoved,
    PropertiesChanged,
}

impl Report {
    fn count_units(&mut self, rows: &[UnitRow]) {
        self.units = rows.len();
        for row in rows {
            *self.by_active_state.entry(row.3.clone()).or_default() += 1;
        }
    }

    fn count_event(&mut self, event: &Event) {
        match event {
            Event::UnitNew => self.unit_new += 1,
            Event::UnitRemoved => self.unit_removed += 1,
            Event::PropertiesChanged => self.properties_changed += 1,
        }
    }

    fn render(&self) -> String {
        let mut text = format!("units={}\n", self.units);
        for (state, count) in &self.by_active_state {
            // Writing to a String cannot fail
            let _ = writeln!(text, "active_state.{state}={count}");
        }
        let _ = writeln!(text, "watch_seconds={}", WATCH_WINDOW.as_secs());
        let _ = writeln!(text, "unit_new={}", self.unit_new);
        let _ = writeln!(text, "unit_removed={}", self.unit_removed);
        let _ = writeln!(text, "properties_changed={}", self.properties_changed);
        text
    }
}

/// Lists the units of the system manager, subscribes to its signals and counts the unit changes of a few seconds
pub fn spike_units() -> io::Result<String> {
    zbus::block_on(list_and_watch()).map_err(io::Error::other)
}

async fn list_and_watch() -> zbus::Result<String> {
    let connection = Connection::system().await?;
    let manager = ManagerProxy::new(&connection).await?;
    let mut report = Report::default();

    // Listening comes first, so that no change between the list and the end of the window is missed
    let mut new = pin!(manager.receive_unit_new().await?);
    let mut removed = pin!(manager.receive_unit_removed().await?);
    let properties = MatchRule::builder()
        .msg_type(Type::Signal)
        .interface("org.freedesktop.DBus.Properties")
        .member("PropertiesChanged")
        .path_namespace(UNIT_PATHS)
        .build()?;
    let mut changed = pin!(MessageStream::for_match_rule(properties, &connection, None).await?);
    manager.subscribe().await?;
    report.count_units(&manager.list_units().await?);

    let deadline = Instant::now() + WATCH_WINDOW;
    let runtime = SharedRuntime::current()?;
    loop {
        let next = poll_fn(|cx| {
            if let Poll::Ready(item) = new.as_mut().poll_next(cx) {
                return Poll::Ready(item.map(|_| Event::UnitNew));
            }
            if let Poll::Ready(item) = removed.as_mut().poll_next(cx) {
                return Poll::Ready(item.map(|_| Event::UnitRemoved));
            }
            if let Poll::Ready(item) = changed.as_mut().poll_next(cx) {
                return Poll::Ready(item.map(|_| Event::PropertiesChanged));
            }
            Poll::Pending
        });
        match runtime.timeout_at(deadline, next).await {
            Ok(Some(event)) => report.count_event(&event),
            Ok(None) | Err(_) => break,
        }
    }
    Ok(report.render())
}

/// Starts a harmless transient unit on the user manager and waits for its job: the one write call of the spike, behind its own subcommand
pub fn spike_transient_unit() -> io::Result<String> {
    zbus::block_on(start_transient()).map_err(io::Error::other)
}

async fn start_transient() -> zbus::Result<String> {
    let connection = Connection::session().await?;
    let manager = ManagerProxy::new(&connection).await?;
    let name = format!("kensa-spike-{}.service", std::process::id());
    let mut jobs = pin!(manager.receive_job_removed().await?);

    let exec_start = Structure::builder()
        .add_field(TRANSIENT_PROGRAM)
        .add_field(vec!["true"])
        .add_field(false)
        .build()?;
    let mut exec_starts = Array::new(&zbus::signature!("(sasb)"));
    exec_starts.append(Variant::from(exec_start))?;
    let properties = [
        ("Description", Variant::from("Kensa spike")),
        ("Type", Variant::from("oneshot")),
        ("ExecStart", Variant::from(exec_starts)),
    ];
    let job = manager
        .start_transient_unit(&name, "fail", &properties, &[])
        .await?;

    let runtime = SharedRuntime::current()?;
    let deadline = Instant::now() + JOB_DEADLINE;
    let result = loop {
        let next = poll_fn(|cx| jobs.as_mut().poll_next(cx));
        match runtime.timeout_at(deadline, next).await {
            Ok(Some(signal)) => {
                let args = signal.args()?;
                if args.unit == name {
                    break args.result;
                }
            }
            Ok(None) => break String::from("stream ended"),
            Err(_) => break String::from("timeout"),
        }
    };
    Ok(format!("unit={name}\njob={job}\nresult={result}\n"))
}

pub fn print(text: &str) -> io::Result<()> {
    io::stdout().write_all(text.as_bytes())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn row(name: &str, active: &str) -> UnitRow {
        let path = OwnedObjectPath::default;
        (
            name.to_owned(),
            String::new(),
            String::from("loaded"),
            active.to_owned(),
            String::from("running"),
            String::new(),
            path(),
            0,
            String::new(),
            path(),
        )
    }

    #[test]
    fn report_counts_units_by_active_state_and_events_by_kind() {
        let mut report = Report::default();
        report.count_units(&[
            row("a.service", "active"),
            row("b.service", "failed"),
            row("c.service", "active"),
        ]);
        for event in [
            Event::UnitNew,
            Event::PropertiesChanged,
            Event::PropertiesChanged,
            Event::UnitRemoved,
        ] {
            report.count_event(&event);
        }
        assert_eq!(
            report.render(),
            "units=3\nactive_state.active=2\nactive_state.failed=1\nwatch_seconds=5\n\
             unit_new=1\nunit_removed=1\nproperties_changed=2\n"
        );
    }
}
