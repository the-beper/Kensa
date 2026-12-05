// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later

//! The spike subcommands against a fake `org.freedesktop.systemd1` on a private bus; needs `dbus-daemon` (it is in the build image)

#![allow(clippy::unwrap_used, clippy::expect_used)]

use std::collections::HashMap;
use std::fs;
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::{Arc, Mutex};
use std::time::Duration;

use zbus::object_server::SignalEmitter;
use zbus::{Connection, ObjectPath, OwnedObjectPath, OwnedVariant, Variant, connection, interface};

const MANAGER_PATH: &str = "/org/freedesktop/systemd1";
const UNIT_PATH: &str = "/org/freedesktop/systemd1/unit/fake_2eservice";

type Program = (String, Vec<String>, bool);
type TransientCalls = Arc<Mutex<Vec<(String, String, Vec<Program>)>>>;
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
    transient_calls: TransientCalls,
}

#[interface(name = "org.freedesktop.systemd1.Manager")]
impl Fake {
    fn list_units(&self) -> Vec<UnitRow> {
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
        let exec_start = properties
            .into_iter()
            .find(|(key, _)| key == "ExecStart")
            .ok_or_else(|| zbus::fdo::Error::InvalidArgs("no ExecStart".into()))?
            .1;
        let programs: Vec<Program> = exec_start
            .try_into()
            .map_err(|_| zbus::fdo::Error::InvalidArgs("ExecStart is not a(sasb)".into()))?;
        self.transient_calls
            .lock()
            .unwrap()
            .push((name.clone(), mode, programs));
        let job = ObjectPath::try_from("/org/freedesktop/systemd1/job/1").unwrap();
        // The helper listens for the job before the call, so a signal sent before the reply is read after it
        Self::job_removed(&emitter, 1, job.clone(), &name, "done").await?;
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

struct Bus {
    daemon: Child,
    address: String,
    dir: PathBuf,
    // Kept so the connection serves the fake until the test ends
    _connection: Connection,
    transient_calls: TransientCalls,
}

impl Bus {
    fn start(name: &str) -> Self {
        let dir = std::env::temp_dir().join(format!("kensa-bus-{}-{name}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        let address = format!(
            "unix:abstract=kensa-helper-it-{}-{name}",
            std::process::id()
        );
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
        let daemon = Command::new("dbus-daemon")
            .arg(format!("--config-file={}", conf.display()))
            .arg("--nofork")
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
            .expect("dbus-daemon is needed to run these tests");
        let transient_calls = TransientCalls::default();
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
            daemon,
            address,
            dir,
            _connection: connection,
            transient_calls,
        }
    }

    fn helper(&self, subcommand: &str) -> (bool, String) {
        let output = Command::new(env!("CARGO_BIN_EXE_kensa-helper"))
            .arg(subcommand)
            .env("DBUS_SYSTEM_BUS_ADDRESS", &self.address)
            .env("DBUS_SESSION_BUS_ADDRESS", &self.address)
            .output()
            .unwrap();
        (
            output.status.success(),
            String::from_utf8_lossy(&output.stdout).into_owned(),
        )
    }
}

impl Drop for Bus {
    fn drop(&mut self) {
        let _ = self.daemon.kill();
        let _ = self.daemon.wait();
        let _ = fs::remove_dir_all(&self.dir);
    }
}

#[test]
fn lists_the_units_and_counts_the_changes_of_the_window() {
    let bus = Bus::start("units");
    let (ok, out) = bus.helper("spike-units");
    assert!(ok, "{out}");
    assert_eq!(
        out,
        "units=3\nactive_state.active=2\nactive_state.failed=1\nwatch_seconds=5\n\
         unit_new=1\nunit_removed=1\nproperties_changed=2\n"
    );
}

#[test]
fn starts_the_fixed_transient_unit_and_reports_its_job() {
    let bus = Bus::start("transient");
    let (ok, out) = bus.helper("spike-transient-unit");
    assert!(ok, "{out}");
    let calls = bus.transient_calls.lock().unwrap();
    assert_eq!(calls.len(), 1);
    let (name, mode, programs) = calls.first().unwrap();
    assert!(
        name.starts_with("kensa-spike-") && name.ends_with(".service"),
        "{name}"
    );
    assert_eq!(mode, "fail");
    assert_eq!(programs.len(), 1);
    assert_eq!(programs.first().unwrap().0, "/usr/bin/true");
    assert_eq!(programs.first().unwrap().1, ["true"]);
    assert!(out.ends_with("result=done\n"), "{out}");
    assert!(out.starts_with(&format!("unit={name}\n")), "{out}");
}
