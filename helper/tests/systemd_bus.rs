// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

//! The spike subcommands against a fake `org.freedesktop.systemd1` on a private bus; needs `dbus-daemon` (it is in the build image)

#![allow(clippy::unwrap_used, clippy::expect_used)]

use std::collections::HashMap;
use std::fs;
use std::io::Read;
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use zbus::object_server::SignalEmitter;
use zbus::{Connection, ObjectPath, OwnedObjectPath, OwnedVariant, Variant, connection, interface};

const MANAGER_PATH: &str = "/org/freedesktop/systemd1";
const UNIT_PATH: &str = "/org/freedesktop/systemd1/unit/fake_2eservice";
// The helper's own deadline for a call is 5 s: a run that takes longer than this is hung
const RUN_LIMIT: Duration = Duration::from_secs(40);

type Program = (String, Vec<String>, bool);
struct Transient {
    name: String,
    mode: String,
    collect_mode: String,
    programs: Vec<Program>,
}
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

struct Fake {
    transient_calls: Arc<Mutex<Vec<Transient>>>,
    // ListUnits never answers
    hang: bool,
    job_result: &'static str,
}

#[interface(name = "org.freedesktop.systemd1.Manager")]
impl Fake {
    async fn list_units(&self) -> Vec<UnitRow> {
        if self.hang {
            std::future::pending::<()>().await;
        }
        let unit = |name: &str, active: &str| -> UnitRow {
            (
                name.to_owned(),
                format!("{name} unit"),
                "loaded".to_owned(),
                active.to_owned(),
                "running".to_owned(),
                String::new(),
                OwnedObjectPath::try_from(UNIT_PATH).unwrap(),
                0,
                String::new(),
                OwnedObjectPath::try_from("/").unwrap(),
            )
        };
        vec![
            unit("a.service", "active"),
            unit("b.service", "failed"),
            unit("c.service", "active"),
        ]
    }

    // The helper listens before it calls this, so what is emitted here reaches it
    async fn subscribe(
        &self,
        #[zbus(connection)] connection: &Connection,
        #[zbus(signal_emitter)] emitter: SignalEmitter<'_>,
    ) -> zbus::fdo::Result<()> {
        let unit = ObjectPath::try_from(UNIT_PATH).unwrap();
        Self::unit_new(&emitter, "fake.service", unit.clone()).await?;
        Self::unit_removed(&emitter, "fake.service", unit).await?;
        for _ in 0..2 {
            connection
                .emit_signal(
                    None::<&str>,
                    UNIT_PATH,
                    "org.freedesktop.DBus.Properties",
                    "PropertiesChanged",
                    &(
                        "org.freedesktop.systemd1.Unit",
                        HashMap::<&str, Variant<'_>>::new(),
                        Vec::<&str>::new(),
                    ),
                )
                .await?;
        }
        Ok(())
    }

    async fn start_transient_unit(
        &self,
        name: String,
        mode: String,
        properties: Vec<(String, OwnedVariant)>,
        _aux: Vec<(String, Vec<(String, OwnedVariant)>)>,
        #[zbus(signal_emitter)] emitter: SignalEmitter<'_>,
    ) -> zbus::fdo::Result<OwnedObjectPath> {
        let mut by_key: HashMap<_, _> = properties.into_iter().collect();
        let invalid = |what: &str| zbus::fdo::Error::InvalidArgs(what.into());
        let programs: Vec<Program> = by_key
            .remove("ExecStart")
            .ok_or_else(|| invalid("no ExecStart"))?
            .try_into()
            .map_err(|_| invalid("ExecStart is not a(sasb)"))?;
        let collect_mode: String = by_key
            .remove("CollectMode")
            .ok_or_else(|| invalid("no CollectMode"))?
            .try_into()
            .map_err(|_| invalid("CollectMode is not a string"))?;
        self.transient_calls.lock().unwrap().push(Transient {
            name: name.clone(),
            mode,
            collect_mode,
            programs,
        });
        let job = ObjectPath::try_from("/org/freedesktop/systemd1/job/1").unwrap();
        // The helper listens for the job before the call, so a signal sent before the reply is read after it
        Self::job_removed(&emitter, 1, job.clone(), &name, self.job_result).await?;
        Ok(job.into())
    }

    #[zbus(signal)]
    async fn unit_new(
        emitter: &SignalEmitter<'_>,
        id: &str,
        unit: ObjectPath<'_>,
    ) -> zbus::Result<()>;

    #[zbus(signal)]
    async fn unit_removed(
        emitter: &SignalEmitter<'_>,
        id: &str,
        unit: ObjectPath<'_>,
    ) -> zbus::Result<()>;

    #[zbus(signal)]
    async fn job_removed(
        emitter: &SignalEmitter<'_>,
        id: u32,
        job: ObjectPath<'_>,
        unit: &str,
        result: &str,
    ) -> zbus::Result<()>;
}

// Kills the daemon whatever happens after it started, a failed expect included
struct Daemon {
    child: Child,
    dir: PathBuf,
}

impl Drop for Daemon {
    fn drop(&mut self) {
        let _ = self.child.kill();
        let _ = self.child.wait();
        let _ = fs::remove_dir_all(&self.dir);
    }
}

struct Bus {
    // Declared before the daemon, so the connection goes first
    _connection: Connection,
    _daemon: Daemon,
    address: String,
    transient_calls: Arc<Mutex<Vec<Transient>>>,
}

struct Run {
    success: bool,
    stdout: String,
    stderr: String,
}

impl Bus {
    fn start(name: &str, hang: bool, job_result: &'static str) -> Self {
        let dir = std::env::temp_dir().join(format!("kensa-bus-{}-{name}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        // A socket file, not an abstract name: abstract names live in the network namespace, which build/build-env.sh shares with the host and other containers (--network=host), where PIDs repeat
        let address = format!("unix:path={}", dir.join("bus").display());
        let conf = dir.join("bus.conf");
        fs::write(
            &conf,
            format!(
                "<busconfig><type>session</type><listen>{address}</listen><auth>EXTERNAL</auth>\
                 <policy context=\"default\"><allow send_destination=\"*\" eavesdrop=\"true\"/>\
                 <allow eavesdrop=\"true\"/><allow own=\"*\"/></policy></busconfig>"
            ),
        )
        .unwrap();
        let child = Command::new("dbus-daemon")
            .arg(format!("--config-file={}", conf.display()))
            .arg("--nofork")
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
            .expect("dbus-daemon is needed to run these tests");
        let daemon = Daemon { child, dir };
        let transient_calls = Arc::new(Mutex::new(Vec::new()));
        let connection = zbus::block_on(async {
            // The daemon needs a moment before it accepts connections
            let mut last = None;
            for _ in 0..100 {
                let attempt = connection::Builder::address(address.as_str())
                    .name("org.freedesktop.systemd1")
                    .serve_at(
                        MANAGER_PATH,
                        Fake {
                            transient_calls: Arc::clone(&transient_calls),
                            hang,
                            job_result,
                        },
                    )
                    .build()
                    .await;
                match attempt {
                    Ok(connection) => return Ok(connection),
                    Err(error) => last = Some(error),
                }
                std::thread::sleep(Duration::from_millis(50));
            }
            Err::<Connection, zbus::Error>(last.unwrap())
        })
        .expect("the fake systemd did not connect");
        Self {
            _connection: connection,
            _daemon: daemon,
            address,
            transient_calls,
        }
    }

    fn helper(&self, subcommand: &str) -> Run {
        run_helper(subcommand, &self.address)
    }
}

fn run_helper(subcommand: &str, address: &str) -> Run {
    let mut child = Command::new(env!("CARGO_BIN_EXE_kensa-helper"))
        .arg(subcommand)
        .env("DBUS_SYSTEM_BUS_ADDRESS", address)
        .env("DBUS_SESSION_BUS_ADDRESS", address)
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .unwrap();
    let start = Instant::now();
    let status = loop {
        if let Some(status) = child.try_wait().unwrap() {
            break status;
        }
        if start.elapsed() > RUN_LIMIT {
            let _ = child.kill();
            let _ = child.wait();
            panic!("{subcommand} did not end within {RUN_LIMIT:?}");
        }
        std::thread::sleep(Duration::from_millis(50));
    };
    let read = |pipe: Option<&mut dyn Read>| {
        let mut text = String::new();
        if let Some(pipe) = pipe {
            pipe.read_to_string(&mut text).unwrap();
        }
        text
    };
    Run {
        success: status.success(),
        stdout: read(child.stdout.as_mut().map(|pipe| pipe as &mut dyn Read)),
        stderr: read(child.stderr.as_mut().map(|pipe| pipe as &mut dyn Read)),
    }
}

#[test]
fn lists_the_units_and_counts_the_changes_of_the_window() {
    let bus = Bus::start("units", false, "done");
    let run = bus.helper("spike-units");
    assert!(run.success, "{}", run.stderr);
    assert_eq!(
        run.stdout,
        "units=3\nactive_state.active=2\nactive_state.failed=1\nwatch_seconds=5\n\
         unit_new=1\nunit_removed=1\nproperties_changed=2\n"
    );
}

#[test]
fn a_call_that_never_replies_fails_the_run_after_its_deadline() {
    let bus = Bus::start("hang", true, "done");
    let start = Instant::now();
    let run = bus.helper("spike-units");
    assert!(!run.success, "{}", run.stdout);
    assert!(
        run.stderr.contains("ListUnits: no reply within 5 s"),
        "{}",
        run.stderr
    );
    assert!(start.elapsed() < Duration::from_secs(30));
}

#[test]
fn no_bus_to_connect_to_fails_both_commands() {
    for subcommand in ["spike-units", "spike-transient-unit"] {
        let run = run_helper(subcommand, "unix:path=/nonexistent/kensa-test-bus");
        assert!(!run.success, "{subcommand}: {}", run.stdout);
        assert!(
            run.stderr.starts_with("kensa-helper: connect to the "),
            "{}",
            run.stderr
        );
    }
}

#[test]
fn starts_the_fixed_transient_unit_and_reports_its_job() {
    let bus = Bus::start("transient", false, "done");
    let run = bus.helper("spike-transient-unit");
    assert!(run.success, "{}", run.stderr);
    let calls = bus.transient_calls.lock().unwrap();
    assert_eq!(calls.len(), 1);
    let call = calls.first().unwrap();
    assert!(
        call.name.starts_with("kensa-spike-") && call.name.ends_with(".service"),
        "{}",
        call.name
    );
    assert_eq!(call.mode, "fail");
    assert_eq!(call.collect_mode, "inactive-or-failed");
    assert_eq!(
        call.programs,
        [("/usr/bin/true".to_owned(), vec!["true".to_owned()], false)]
    );
    assert!(run.stdout.ends_with("result=done\n"), "{}", run.stdout);
    assert!(
        run.stdout.starts_with(&format!("unit={}\n", call.name)),
        "{}",
        run.stdout
    );
}

#[test]
fn a_job_that_does_not_end_with_done_fails_the_run() {
    let bus = Bus::start("failed-job", false, "failed\u{1b}[31m");
    let run = bus.helper("spike-transient-unit");
    assert!(!run.success, "{}", run.stdout);
    assert!(run.stdout.is_empty());
    // The result is bus text: printed escaped
    assert!(
        run.stderr.contains("ended with failed\\u{1b}[31m"),
        "{}",
        run.stderr
    );
}
