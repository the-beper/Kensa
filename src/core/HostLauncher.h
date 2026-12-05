// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Starts and supervises kensa-helper: on the host through HostCommand of the Flatpak session helper, or in the sandbox (the degraded mode) when the grant is missing or the host start keeps failing
#pragma once

#include "core/HelperLink.h"

#include <QDBusConnection>
#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QTimer>

#include <optional>

class QDBusPendingCallWatcher;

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
    };

    struct Config {
        // Where the helper file is, in the sandbox, and the folder of the app in it
        QString helperPath;
        QString sandboxAppDir = QStringLiteral("/app");
        // Its presence says the app runs in a Flatpak sandbox
        QString flatpakInfo = QStringLiteral("/.flatpak-info");
        // The reported build; empty takes the commit of /.flatpak-info, then the version
        QString build;
        // The session bus the Flatpak calls go to; unset is the session bus
        std::optional<QDBusConnection> bus;
        Timing timing;

        // The settings of this process: the installed helper, or the one KENSA_HELPER names outside a Flatpak sandbox
        static Config forThisProcess();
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
    std::optional<HelperLink::Hello> hello() const { return m_hello; }
    // The running helper's link, null between helpers
    HelperLink *link() const { return m_link; }
    // The host PID of the helper started through HostCommand, 0 when there is none
    uint hostPid() const { return m_pid; }

  Q_SIGNALS:
    void statusChanged();
    void helperReady();
    void sampleReceived(quint64 sequence);

  private Q_SLOTS:
    void onHostCommandExited(uint pid, uint status);

  private:
    enum class Target { Host, Sandbox, Native };

    void beginAttempt();
    void startOnHost(bool throughDescriptor);
    void startLocal();
    void onCallFinished(quint64 generation, bool throughDescriptor,
                        QDBusPendingCallWatcher *watcher);
    void attachLink(int descriptor);
    void onHello(const HelperLink::Hello &hello);
    // True when a helper on the host is not of this app's version
    bool isForeignHelper(const HelperLink::Hello &hello) const;
    void onSample(quint64 sequence);
    void helperFailed(Failure failure);
    // The host cannot be served: run the helper in the sandbox
    void degrade(Failure failure);
    void giveUp(Failure failure);
    // Ends whatever runs and invalidates every callback of it
    void teardown();
    void sendSignal(uint pid, int signal);
    void setState(State state);
    void setFailure(Failure failure);
    QString hostHelperPath() const;
    QString buildName() const;
    QStringList serveArguments(bool sandboxed) const;

    Config m_config;
    QDBusConnection m_bus{QString()};
    State m_state = State::Idle;
    Failure m_failure = Failure::None;
    Target m_target = Target::Native;
    bool m_inFlatpak = false;
    // Every attempt has its own number; the callbacks of an older one are dropped
    quint64 m_generation = 0;
    uint m_pid = 0;
    bool m_awaitingReply = false;
    // A HostCommandExited that came before the reply with the PID
    QHash<uint, uint> m_earlyExits;
    QPointer<QProcess> m_process;
    HelperLink *m_link = nullptr;
    std::optional<HelperLink::Hello> m_hello;
    QTimer m_helloTimer;
    QTimer m_watchdog;
    QTimer m_restartTimer;
    QElapsedTimer m_clock;
    QList<qint64> m_restarts;
};
