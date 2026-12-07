// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/HelperRun.h"

#include "core/FlatpakInfo.h"
#include "core/HelperClient.h"
#include "core/HostCall.h"

#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QFileInfo>
#include <QLocale>

#include <algorithm>
#include <climits>
#include <csignal>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

#include "protocol/ProtobufApply.h"
#include "protocol/SchemaId.h"

namespace {
// The descriptors the helper expects: the socket and, in the fd start, its own file
constexpr uint SocketFd = 3;
constexpr uint OwnFileFd = 4;
// An exec through this link runs the file that was passed as descriptor 4, whatever path it has now
const char *const FdProgram = "/proc/self/fd/4";

bool makeSocketPair(int (&descriptors)[2])
{
    return ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, descriptors) == 0;
}

// The locale the helper may be told: its POSIX form of at most 64 bytes of [A-Za-z0-9_.@-], or none
QString helperLocale()
{
    const QString name = QLocale().name();
    const auto allowed = [](QChar c) {
        return c.unicode() < 0x80
               && (c.isLetterOrNumber() || c == u'_' || c == u'.' || c == u'@' || c == u'-');
    };
    return name.size() <= 64 && std::all_of(name.cbegin(), name.cend(), allowed) ? name : QString();
}

const char *ownFileName(kensa::v1::OwnFileGadget::OwnFile value)
{
    using OwnFile = kensa::v1::OwnFileGadget::OwnFile;
    switch (value) {
    case OwnFile::OWN_FILE_CLOSED:
        return "closed";
    case OwnFile::OWN_FILE_ABSENT:
        return "absent";
    case OwnFile::OWN_FILE_FAILED:
        return "failed";
    case OwnFile::OWN_FILE_UNKNOWN:
        break;
    }
    return "unknown";
}

const char *hostPathName(kensa::v1::HostPathCheckGadget::HostPathCheck value)
{
    using Check = kensa::v1::HostPathCheckGadget::HostPathCheck;
    switch (value) {
    case Check::HOST_PATH_CHECK_SAME:
        return "same";
    case Check::HOST_PATH_CHECK_DIFFERENT:
        return "different";
    case Check::HOST_PATH_CHECK_MISSING:
        return "missing";
    case Check::HOST_PATH_CHECK_UNCHECKED:
        break;
    }
    return "unchecked";
}
} // namespace

HelperRun::HelperRun(const HostLauncher::Config &config, const QDBusConnection &bus,
                     HostLauncher::Target target, QObject *parent)
    : QObject(parent), m_config(config), m_bus(bus), m_target(target)
{
    for (QTimer *timer : {&m_helloTimer, &m_watchdog})
        timer->setSingleShot(true);
    connect(&m_helloTimer, &QTimer::timeout, this,
            [this] { fail(HostLauncher::Failure::NoHello); });
    connect(&m_watchdog, &QTimer::timeout, this, [this] { fail(HostLauncher::Failure::Hung); });
}

HelperRun::~HelperRun()
{
    shutdown();
    // A process that was killed and not yet reaped must be gone before its object is
    if (QProcess *process = m_process.data(); process && process->state() != QProcess::NotRunning)
        process->waitForFinished(1000);
}

void HelperRun::start()
{
    if (m_target == HostLauncher::Target::Host)
        startOnHost(true);
    else
        startLocal();
}

void HelperRun::stop()
{
    if (m_stopped)
        return;
    shutdown();
    if (QProcess *process = m_process.data())
        connect(process, &QProcess::stateChanged, this, &HelperRun::deleteWhenIdle);
    deleteWhenIdle();
}

void HelperRun::shutdown()
{
    m_stopped = true;
    m_helloTimer.stop();
    m_watchdog.stop();
    if (m_client) {
        m_client->close();
        m_client->deleteLater();
        m_client = nullptr;
    }
    // Without the reply of the call, the PID the helper gave in its Hello is the one to end
    if (const uint pid = m_pid != 0 ? m_pid : m_helloPid; pid != 0)
        sendSignal(pid, SIGKILL);
    m_pid = 0;
    m_helloPid = 0;
    m_earlyExits.clear();
    if (QProcess *process = m_process.data()) {
        process->disconnect(this);
        if (process->state() != QProcess::NotRunning)
            process->kill();
    }
}

void HelperRun::deleteWhenIdle()
{
    // A call in flight still has a helper to kill when its reply comes, and a process is reaped by its own object
    if (m_awaitingReply || (m_process && m_process->state() != QProcess::NotRunning))
        return;
    deleteLater();
}

void HelperRun::fail(HostLauncher::Failure failure)
{
    if (!m_stopped)
        Q_EMIT failed(failure);
}

QString HelperRun::hostHelperPath() const
{
    const QString appPath = flatpakInstanceValue(m_config.flatpakInfo, QStringLiteral("app-path"));
    const QString &inside = m_config.helperPath;
    // The path becomes an argument and the file of a start: only a plain absolute path of this app qualifies
    const auto plain = [](const QString &path) {
        return path.startsWith(u'/') && std::none_of(path.cbegin(), path.cend(), [](QChar c) {
                   return c.unicode() < 0x20;
               });
    };
    if (!plain(appPath) || !inside.startsWith(m_config.sandboxAppDir + u'/'))
        return {};
    return appPath + inside.mid(m_config.sandboxAppDir.size());
}

QStringList HelperRun::serveArguments(bool sandboxed) const
{
    QStringList arguments{QStringLiteral("serve"), QStringLiteral("--fd=%1").arg(SocketFd)};
    if (sandboxed)
        arguments << QStringLiteral("--sandboxed");
    if (m_target == HostLauncher::Target::Native && !m_config.helperRoot.isEmpty())
        arguments << QStringLiteral("--root=%1").arg(m_config.helperRoot);
    return arguments;
}

void HelperRun::startOnHost(bool throughDescriptor)
{
    int sockets[2];
    if (!makeSocketPair(sockets)) {
        qCInfo(lcHost, "cannot create the socket pair for the helper");
        fail(HostLauncher::Failure::SpawnFailed);
        return;
    }
    // A second try of the same run starts from a link of its own
    if (m_client) {
        m_client->close();
        m_client->deleteLater();
        m_client = nullptr;
    }
    attachClient(sockets[0]);

    QList<std::pair<uint, int>> descriptors{{SocketFd, sockets[1]}};
    int ownFile = -1;
    QString program = hostHelperPath();
    if (throughDescriptor) {
        ownFile = ::open(m_config.helperPath.toLocal8Bit().constData(), O_RDONLY | O_CLOEXEC);
        if (ownFile < 0) {
            qCInfo(lcHost, "cannot open the helper %s, starting it from the app path",
                   qPrintable(m_config.helperPath));
            ::close(sockets[1]);
            startOnHost(false);
            return;
        }
        descriptors.append({OwnFileFd, ownFile});
        program = QString::fromLatin1(FdProgram);
    } else if (program.isEmpty()) {
        qCInfo(lcHost, "the app path is unknown, so the helper cannot start from it");
        ::close(sockets[1]);
        fail(HostLauncher::Failure::SpawnFailed);
        return;
    }
    QStringList argv{program};
    argv += serveArguments(false);
    if (const QString hostPath = hostHelperPath(); !hostPath.isEmpty())
        argv << QStringLiteral("--host-path=") + hostPath;

    qCInfo(lcHost, "starting the helper on the host %s",
           throughDescriptor ? "through its file" : "from the app path");
    const QDBusPendingCall call = m_bus.asyncCall(
        HostCall::command(argv, descriptors, HostCall::WatchBus), m_config.timing.callMs);
    // The message holds its own copies; ours would keep the helper's end of the socket open
    ::close(sockets[1]);
    if (ownFile >= 0)
        ::close(ownFile);
    m_awaitingReply = true;
    auto *watcher = new QDBusPendingCallWatcher(call, this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this, throughDescriptor](QDBusPendingCallWatcher *finished) {
                onCallFinished(throughDescriptor, finished);
            });
}

void HelperRun::onCallFinished(bool throughDescriptor, QDBusPendingCallWatcher *watcher)
{
    watcher->deleteLater();
    const QDBusPendingReply<uint> reply = *watcher;
    m_awaitingReply = false;
    if (m_stopped) {
        // The run was given up while the call was out: its helper must not outlive it
        if (!reply.isError())
            sendSignal(reply.value(), SIGKILL);
        deleteWhenIdle();
        return;
    }
    // The static helper often says hello on the socket before the reply has crossed the bus and its proxy
    const bool helloFirst = m_hello.has_value();
    if (reply.isError()) {
        const QDBusError error = reply.error();
        qCInfo(lcHost, "HostCommand failed: %s: %s", qPrintable(error.name()),
               qPrintable(error.message()));
        // A helper that already answers is not replaced because the call that started it ran out of time; its own PID is the one the session helper knows, so it can still be killed
        if (!helloFirst) {
            if (HostCall::isMissingGrant(error))
                fail(HostLauncher::Failure::NoGrant);
            else if (throughDescriptor)
                startOnHost(false);
            else
                fail(HostLauncher::Failure::SpawnFailed);
            return;
        }
    }
    m_pid = reply.isError() ? m_helloPid : reply.value();
    if (m_earlyExits.contains(m_pid)) {
        fail(HostLauncher::Failure::Exited);
        return;
    }
    if (!helloFirst)
        m_helloTimer.start(m_config.timing.helloMs);
}

void HelperRun::hostCommandExited(uint pid, uint status)
{
    if (m_stopped)
        return;
    // Every app's exits arrive here: only a call in flight needs to keep the ones that beat its reply
    if (m_awaitingReply) {
        m_earlyExits.insert(pid, status);
        return;
    }
    if (pid == 0 || pid != m_pid)
        return;
    qCInfo(lcHost, "the helper %u ended with wait status %u", pid, status);
    fail(HostLauncher::Failure::Exited);
}

void HelperRun::startLocal()
{
    const bool sandboxed = m_target == HostLauncher::Target::Sandbox;
    int sockets[2];
    if (!makeSocketPair(sockets)) {
        qCInfo(lcHost, "cannot create the socket pair for the helper");
        fail(HostLauncher::Failure::NoHelper);
        return;
    }
    attachClient(sockets[0]);

    auto *process = new QProcess(this);
    m_process = process;
    process->setProgram(m_config.helperPath);
    process->setArguments(serveArguments(sandboxed));
    process->setStandardInputFile(QProcess::nullDevice());
    process->setProcessChannelMode(QProcess::ForwardedChannels);
    // Runs in the child between fork and exec: only calls that are safe there
    const int helperEnd = sockets[1];
    process->setChildProcessModifier([helperEnd] {
        if (helperEnd != int(SocketFd))
            ::dup2(helperEnd, int(SocketFd));
        else
            ::fcntl(int(SocketFd), F_SETFD, 0);
    });
    connect(process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart)
            return;
        qCInfo(lcHost, "cannot run the helper %s", qPrintable(m_config.helperPath));
        fail(HostLauncher::Failure::NoHelper);
    });
    connect(process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        qCInfo(lcHost, "the helper ended with code %d (%s)", code,
               status == QProcess::NormalExit ? "exit" : "signal");
        fail(HostLauncher::Failure::Exited);
    });
    qCInfo(lcHost, "starting the helper %s", sandboxed ? "in the sandbox" : "natively");
    process->start();
    ::close(sockets[1]);
    // Not from the started signal, which can come after the hello
    m_helloTimer.start(m_config.timing.helloMs);
}

void HelperRun::attachClient(int descriptor)
{
    m_client = new HelperClient(descriptor, this);
    connect(m_client, &HelperClient::hello, this, &HelperRun::onHello);
    connect(m_client, &HelperClient::sample, this, &HelperRun::onSample);
    connect(m_client, &HelperClient::closed, this, &HelperRun::onClosed);
}

bool HelperRun::isForeign(const kensa::v1::Hello &hello) const
{
    // The schema id tells a development helper that was built before the last change of protocol/kensa.proto, which the version alone does not
    return hello.versionMajor() != HelperClient::ProtocolMajor
           || hello.helperVersion() != QStringLiteral(KENSA_VERSION)
           || hello.schemaId() != kensa::SchemaId;
}

void HelperRun::onHello(const kensa::v1::Hello &hello)
{
    if (m_stopped)
        return;
    // A helper of another build too: it must be killed even if the call that started it never answers
    if (m_target == HostLauncher::Target::Host)
        m_helloPid = hello.pid();
    if (isForeign(hello)) {
        qCInfo(lcHost,
               "the helper is not from this build of Kensa: version %s (this build %s), schema "
               "%llx (this build %llx), protocol %u, host path %s",
               hello.helperVersion().toUtf8().toPercentEncoding().constData(), KENSA_VERSION,
               static_cast<unsigned long long>(hello.schemaId()),
               static_cast<unsigned long long>(kensa::SchemaId), hello.versionMajor(),
               hostPathName(hello.hostPathCheck()));
        // On the host a restart of the app brings the helper that matches; elsewhere the file that cannot be served is the app's own
        fail(m_target == HostLauncher::Target::Host ? HostLauncher::Failure::VersionMismatch
                                                    : HostLauncher::Failure::NoHelper);
        return;
    }
    m_helloTimer.stop();
    m_hello = hello;
    const QByteArray name = hello.processName().toPercentEncoding();
    qCInfo(lcHost, "the helper %u answers: version %s, mode %s, name %s, own file %s, host path %s",
           hello.pid(), hello.helperVersion().toUtf8().toPercentEncoding().constData(),
           hello.capabilities().sandboxed() ? "sandboxed" : "host", name.constData(),
           ownFileName(hello.ownFile()), hostPathName(hello.hostPathCheck()));

    const HostLauncher::Timing &timing = m_config.timing;
    const kensa::v1::Limits limits = hello.limits();
    const quint32 interval = std::clamp<quint32>(quint32(std::max(timing.intervalMs, 0)),
                                                 limits.minIntervalMs(), limits.maxIntervalMs());
    kensa::v1::Configure configure;
    configure.setIntervalMs(interval);
    configure.setLocale(helperLocale());
    m_client->configure(configure);
    const qint64 silence =
        std::max<qint64>(qint64(timing.silenceIntervals) * interval, timing.minSilenceMs);
    m_watchdog.setInterval(int(std::min<qint64>(silence, INT_MAX)));
    m_watchdog.start();
    Q_EMIT ready();
}

void HelperRun::onSample(const kensa::v1::Sample &sample)
{
    if (m_stopped)
        return;
    if (!kensa::applySample(m_store, sample)) {
        qCInfo(lcHost, "the helper sent a sample that the app refuses");
        fail(HostLauncher::Failure::Exited);
        return;
    }
    m_client->acknowledge(sample.seq());
    // Debug level, so only a run that enables kensa.* sees it, as build/live-check.sh does
    qCDebug(lcHost, "the sample %llu is applied, %s the system part",
            static_cast<unsigned long long>(sample.seq()), sample.hasSystem() ? "with" : "without");
    // The next sample is due within the silence limit of this acknowledgement
    m_watchdog.start();
    Q_EMIT sampleApplied(sample.seq());
}

void HelperRun::onClosed(const QString &reason)
{
    if (m_stopped)
        return;
    qCInfo(lcHost, "the link to the helper ended: %s", qPrintable(reason));
    // A child process says how it ended through QProcess, and a file that cannot run ends the socket before that is known: only make sure that it ends
    if (QProcess *process = m_process.data()) {
        process->kill();
        return;
    }
    fail(HostLauncher::Failure::Exited);
}

void HelperRun::sendSignal(uint pid, int signal)
{
    if (!m_bus.isConnected())
        return;
    // To the process group: the helper leads its own, and the session helper accepts the call only from the sender that started it
    m_bus.asyncCall(HostCall::signal(pid, signal, true), m_config.timing.callMs);
}
