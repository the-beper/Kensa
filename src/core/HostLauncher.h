// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Starts and supervises kensa-helper: on the host through HostCommand of the Flatpak session helper, or in the sandbox (the degraded mode) when the grant is missing or the host start keeps failing
#pragma once

#include <QDBusConnection>
#include <QElapsedTimer>
#include <QList>
#include <QObject>
#include <QString>
#include <QTimer>

#include <optional>

#include "kensa.qpb.h"

class HelperClient;
class HelperRun;

namespace kensa {
class SampleStore;
}

class HostLauncher : public QObject {
    Q_OBJECT
    Q_PROPERTY(State state READ state NOTIFY statusChanged)
    Q_PROPERTY(Failure failure READ failure NOTIFY statusChanged)
    Q_PROPERTY(bool canRetry READ canRetry NOTIFY statusChanged)

  public:
    // Starting: waiting for the helper's hello. Host and Sandboxed: a helper answers, on the host or in the sandbox. Restarting: waiting to start again after a failure. Unavailable: no helper could be started at all
    enum class State { Idle, Starting, Host, Sandboxed, Restarting, Unavailable };
    Q_ENUM(State)

    // Why the host is not served, shown to the user while the helper runs in the sandbox or not at all
    enum class Failure {
        None,
        NoGrant,
        SpawnFailed,
        Exited,
        NoHello,
        Hung,
        VersionMismatch,
        NoHelper
    };
    Q_ENUM(Failure)

    // How a helper is started: through HostCommand on the host, as a child in the sandbox, or as a child of an app that has no sandbox
    enum class Target { Host, Sandbox, Native };

    struct Timing {
        // No hello within this long counts as a failed start
        int helloMs = 3000;
        // The sample interval the helper is configured with
        int intervalMs = 1000;
        // The helper is killed when no sample comes for this many intervals, and at least for minSilenceMs
        int silenceIntervals = 4;
        int minSilenceMs = 4000;
        // The wait before each restart, which also caps the restarts within restartWindowMs
        QList<int> backoffMs = {500, 1000, 2000, 4000};
        int restartWindowMs = 60000;
        // The deadline of a HostCommand call
        int callMs = 5000;
        // After the host failed and the sandbox took over, the host is tried again after these waits, the last one repeating
        QList<int> probeMs = {60000, 300000, 900000};
    };

    struct Config {
        // Where the helper file is, in the sandbox, and the folder of the app in it
        QString helperPath;
        QString sandboxAppDir = QStringLiteral("/app");
        // The folder the helper reads /proc and the rest from instead of the system's, for a development run; empty is the system, and only a native start passes it
        QString helperRoot;
        // Its presence says the app runs in a Flatpak sandbox
        QString flatpakInfo = QStringLiteral("/.flatpak-info");
        // The session bus the Flatpak calls go to; unset is the session bus
        std::optional<QDBusConnection> bus;
        Timing timing;

        // The settings of this process: the installed helper, or the one KENSA_HELPER names, and the root KENSA_HELPER_ROOT names, outside a Flatpak sandbox
        static Config forThisProcess();
        // The same with the sandbox marker at another path, for tests
        static Config forThisProcess(const QString &flatpakInfo);
    };

    explicit HostLauncher(const Config &config, QObject *parent = nullptr);
    ~HostLauncher() override;

    // Starts the first attempt; calling it again does nothing
    void start();
    // Tries the host again after a failure the user can retry; a no-op while canRetry is false
    Q_INVOKABLE void retry();

    State state() const { return m_state; }
    Failure failure() const { return m_failure; }
    bool canRetry() const;
    // What the running helper said about itself, nothing before its hello
    std::optional<kensa::v1::Hello> hello() const;
    // What the samples of the running helper have built; empty between helpers
    const kensa::SampleStore &store() const;
    // The host PID of the helper started through HostCommand, 0 when there is none
    uint hostPid() const;
    // The link to the running helper, for callers that send requests; null between helpers, and it is replaced when the helper is
    HelperClient *client() const;

  Q_SIGNALS:
    void statusChanged();
    void helperReady();
    // A sample of the running helper was applied to the store and acknowledged
    void sampleApplied(quint64 seq);

  private Q_SLOTS:
    void onHostCommandExited(uint pid, uint status);

  private:
    void beginAttempt();
    // A run of a helper that is not started yet, with its signals connected
    HelperRun *createRun(Target target);
    void onRunReady(HelperRun *run);
    void onRunSample(HelperRun *run, quint64 seq);
    void onRunFailed(HelperRun *run, Failure failure);
    void helperFailed(Failure failure);
    // The host cannot be served: run the helper in the sandbox
    void degrade(Failure failure);
    void giveUp(Failure failure);
    // Ends the current helper and invalidates every callback of it
    void teardown();
    // The host is tried again beside the sandboxed helper after the next wait of Timing::probeMs
    void scheduleProbe();
    void startProbe();
    void onProbeFailed(Failure failure);
    // The host answers: its helper takes the place of the sandboxed one
    void promoteProbe();
    void cancelProbe();
    void setState(State state);
    void setFailure(Failure failure);

    Config m_config;
    QDBusConnection m_bus{QString()};
    State m_state = State::Idle;
    Failure m_failure = Failure::None;
    Target m_target = Target::Native;
    bool m_inFlatpak = false;
    HelperRun *m_current = nullptr;
    HelperRun *m_probe = nullptr;
    QTimer m_restartTimer;
    QTimer m_probeTimer;
    // The probes made since the host failed
    int m_probes = 0;
    QElapsedTimer m_clock;
    QList<qint64> m_restarts;
};
