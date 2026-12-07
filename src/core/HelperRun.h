// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// One started helper, from its start to its end: the process, the link to it, the checks of its Hello, the store its samples build and the timers that tell a silent helper from a slow one. HostLauncher holds the current one and, while it probes the host, a second
#pragma once

#include "core/HostLauncher.h"

#include <QDBusConnection>
#include <QHash>
#include <QLoggingCategory>
#include <QObject>
#include <QPointer>
#include <QProcess>
#include <QTimer>

#include <optional>

#include "protocol/SampleStore.h"

class HelperClient;
class QDBusPendingCallWatcher;

Q_DECLARE_LOGGING_CATEGORY(lcHost)

class HelperRun : public QObject {
    Q_OBJECT

  public:
    HelperRun(const HostLauncher::Config &config, const QDBusConnection &bus,
              HostLauncher::Target target, QObject *parent);
    ~HelperRun() override;

    // Starts the helper: ready, sampleApplied or failed follow
    void start();
    // Ends the helper and every callback of it, and deletes the run once nothing of it is left in flight
    void stop();
    // The end of a process of the session helper; only the one this run started counts
    void hostCommandExited(uint pid, uint status);

    HostLauncher::Target target() const { return m_target; }
    // What the helper said about itself, nothing before its accepted Hello
    const std::optional<kensa::v1::Hello> &hello() const { return m_hello; }
    // What the samples of this helper have built
    const kensa::SampleStore &store() const { return m_store; }
    // The host PID of the helper started through HostCommand, 0 when there is none
    uint hostPid() const { return m_pid; }
    // The link to the helper, null until its Hello is accepted and after the run ended; for callers that send requests
    HelperClient *client() const { return m_hello ? m_client : nullptr; }

  Q_SIGNALS:
    // The Hello was accepted and the helper is configured
    void ready();
    // A sample was applied and acknowledged
    void sampleApplied(quint64 seq);
    // The run is over: the helper does not serve, and why
    void failed(HostLauncher::Failure failure);

  private:
    void startOnHost(bool throughDescriptor);
    void startLocal();
    void onCallFinished(bool throughDescriptor, QDBusPendingCallWatcher *watcher);
    void attachClient(int descriptor);
    void onHello(const kensa::v1::Hello &hello);
    // True when the helper is not of this build: another version, schema or protocol
    bool isForeign(const kensa::v1::Hello &hello) const;
    void onSample(const kensa::v1::Sample &sample);
    void onClosed(const QString &reason);
    void fail(HostLauncher::Failure failure);
    // Ends everything but the deletion of the object
    void shutdown();
    // Deletes the run once no D-Bus reply and no process of it is outstanding
    void deleteWhenIdle();
    void sendSignal(uint pid, int signal);
    QString hostHelperPath() const;
    QStringList serveArguments(bool sandboxed) const;

    HostLauncher::Config m_config;
    QDBusConnection m_bus;
    HostLauncher::Target m_target;
    bool m_stopped = false;
    uint m_pid = 0;
    bool m_awaitingReply = false;
    // A HostCommandExited that came before the reply with the PID
    QHash<uint, uint> m_earlyExits;
    QPointer<QProcess> m_process;
    // The PID a helper on the host gave in its Hello, 0 before it
    uint m_helloPid = 0;
    HelperClient *m_client = nullptr;
    std::optional<kensa::v1::Hello> m_hello;
    kensa::SampleStore m_store;
    QTimer m_helloTimer;
    QTimer m_watchdog;
};
