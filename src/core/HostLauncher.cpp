// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/HostLauncher.h"

#include "core/FlatpakInfo.h"
#include "core/HostCall.h"

#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMetaEnum>
#include <QRegularExpression>

#include <algorithm>
#include <csignal>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

Q_LOGGING_CATEGORY(lcHost, "kensa.core.host")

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

const char *failureName(HostLauncher::Failure failure)
{
    return QMetaEnum::fromType<HostLauncher::Failure>().valueToKey(int(failure));
}
} // namespace

HostLauncher::Config HostLauncher::Config::forThisProcess()
{
    Config config;
    config.helperPath = QStringLiteral(KENSA_HELPER_PATH);
    // The variable is for a development build: in a sandbox it would name a file to run on the host
    if (!QFileInfo::exists(config.flatpakInfo)) {
        const QString named = qEnvironmentVariable("KENSA_HELPER");
        if (!named.isEmpty())
            config.helperPath = named;
    }
    return config;
}

HostLauncher::HostLauncher(const Config &config, QObject *parent)
    : QObject(parent), m_config(config)
{
    m_clock.start();
    for (QTimer *timer : {&m_helloTimer, &m_watchdog, &m_restartTimer})
        timer->setSingleShot(true);
    connect(&m_helloTimer, &QTimer::timeout, this, [this] { helperFailed(Failure::NoHello); });
    connect(&m_watchdog, &QTimer::timeout, this, [this] { helperFailed(Failure::Hung); });
    connect(&m_restartTimer, &QTimer::timeout, this, &HostLauncher::beginAttempt);
}

HostLauncher::~HostLauncher()
{
    teardown();
    // A process that was killed and not yet reaped must be gone before its object is
    for (QProcess *process : findChildren<QProcess *>()) {
        process->kill();
        process->waitForFinished(1000);
    }
}

bool HostLauncher::canRetry() const
{
    // Without the grant a retry cannot help: an override applies from the next start of the app
    // Neither a removed grant nor an updated app is fixed by trying again: both need a new start of the app
    return m_failure != Failure::None && m_failure != Failure::NoGrant
           && m_failure != Failure::VersionMismatch
           && (m_state == State::Sandboxed || m_state == State::Unavailable);
}

void HostLauncher::start()
{
    if (m_state != State::Idle)
        return;
    m_inFlatpak = QFileInfo::exists(m_config.flatpakInfo);
    if (m_inFlatpak) {
        m_bus = m_config.bus.value_or(QDBusConnection::sessionBus());
        // Subscribed before the first call, so that no exit is missed
        m_bus.connect(QString::fromLatin1(HostCall::Service), QString::fromLatin1(HostCall::Path),
                      QString::fromLatin1(HostCall::Interface), QStringLiteral("HostCommandExited"),
                      this, SLOT(onHostCommandExited(uint, uint)));
    }
    m_target = m_inFlatpak ? Target::Host : Target::Native;
    beginAttempt();
}

void HostLauncher::retry()
{
    if (!canRetry())
        return;
    teardown();
    m_restarts.clear();
    setFailure(Failure::None);
    m_target = m_inFlatpak ? Target::Host : Target::Native;
    beginAttempt();
}

void HostLauncher::beginAttempt()
{
    ++m_generation;
    m_earlyExits.clear();
    setState(State::Starting);
    if (m_target == Target::Host)
        startOnHost(true);
    else
        startLocal();
}

QString HostLauncher::hostHelperPath() const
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

QString HostLauncher::buildName() const
{
    QString build = m_config.build;
    if (build.isEmpty())
        build = flatpakInstanceValue(m_config.flatpakInfo, QStringLiteral("app-commit"));
    if (build.isEmpty())
        build = QStringLiteral(KENSA_VERSION);
    // The helper accepts a short token of letters, digits and . _ + -
    static const QRegularExpression unsafe(QStringLiteral("[^A-Za-z0-9._+-]"));
    build.replace(unsafe, QStringLiteral("-"));
    return build.left(64);
}

QStringList HostLauncher::serveArguments(bool sandboxed) const
{
    QStringList arguments{QStringLiteral("serve"), QStringLiteral("--fd=%1").arg(SocketFd),
                          QStringLiteral("--build=") + buildName()};
    if (sandboxed)
        arguments << QStringLiteral("--sandboxed");
    return arguments;
}

void HostLauncher::startOnHost(bool throughDescriptor)
{
    const quint64 generation = m_generation;
    int sockets[2];
    if (!makeSocketPair(sockets)) {
        qCInfo(lcHost, "cannot create the socket pair for the helper");
        degrade(Failure::SpawnFailed);
        return;
    }
    // A second try of the same attempt starts from a link of its own
    if (m_link) {
        m_link->close();
        m_link->deleteLater();
        m_link = nullptr;
    }
    attachLink(sockets[0]);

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
        degrade(Failure::SpawnFailed);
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
            [this, generation, throughDescriptor](QDBusPendingCallWatcher *finished) {
                onCallFinished(generation, throughDescriptor, finished);
            });
}

void HostLauncher::onCallFinished(quint64 generation, bool throughDescriptor,
                                  QDBusPendingCallWatcher *watcher)
{
    watcher->deleteLater();
    const QDBusPendingReply<uint> reply = *watcher;
    if (generation != m_generation) {
        // The attempt was given up while the call was out: its helper must not outlive it
        if (!reply.isError())
            sendSignal(reply.value(), SIGKILL);
        return;
    }
    m_awaitingReply = false;
    // The static helper often says hello on the socket before the reply has crossed the bus and its proxy
    const bool helloFirst = m_hello.has_value();
    if (reply.isError()) {
        const QDBusError error = reply.error();
        qCInfo(lcHost, "HostCommand failed: %s: %s", qPrintable(error.name()),
               qPrintable(error.message()));
        // A helper that already answers is not replaced because the call that started it ran out of time
        if (helloFirst)
            return;
        if (HostCall::isMissingGrant(error))
            degrade(Failure::NoGrant);
        else if (throughDescriptor)
            startOnHost(false);
        else
            degrade(Failure::SpawnFailed);
        return;
    }
    m_pid = reply.value();
    if (m_earlyExits.contains(m_pid)) {
        helperFailed(Failure::Exited);
        return;
    }
    if (!helloFirst)
        m_helloTimer.start(m_config.timing.helloMs);
}

void HostLauncher::onHostCommandExited(uint pid, uint status)
{
    // Every app's exits arrive here: only a call in flight needs to keep the ones that beat its reply
    if (m_awaitingReply) {
        m_earlyExits.insert(pid, status);
        return;
    }
    if (pid == 0 || pid != m_pid)
        return;
    qCInfo(lcHost, "the helper %u ended with wait status %u", pid, status);
    helperFailed(Failure::Exited);
}

void HostLauncher::startLocal()
{
    const quint64 generation = m_generation;
    const bool sandboxed = m_target == Target::Sandbox;
    int sockets[2];
    if (!makeSocketPair(sockets)) {
        qCInfo(lcHost, "cannot create the socket pair for the helper");
        giveUp(Failure::NoHelper);
        return;
    }
    attachLink(sockets[0]);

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
    connect(process, &QProcess::errorOccurred, this,
            [this, generation](QProcess::ProcessError error) {
                if (generation != m_generation || error != QProcess::FailedToStart)
                    return;
                qCInfo(lcHost, "cannot run the helper %s", qPrintable(m_config.helperPath));
                giveUp(Failure::NoHelper);
            });
    connect(process, &QProcess::finished, this,
            [this, generation](int code, QProcess::ExitStatus status) {
                if (generation != m_generation)
                    return;
                qCInfo(lcHost, "the helper ended with code %d (%s)", code,
                       status == QProcess::NormalExit ? "exit" : "signal");
                helperFailed(Failure::Exited);
            });
    qCInfo(lcHost, "starting the helper %s", sandboxed ? "in the sandbox" : "natively");
    process->start();
    ::close(sockets[1]);
    // Not from the started signal, which can come after the hello
    m_helloTimer.start(m_config.timing.helloMs);
}

void HostLauncher::attachLink(int descriptor)
{
    const quint64 generation = m_generation;
    m_link = new HelperLink(descriptor, this);
    connect(m_link, &HelperLink::hello, this, [this, generation](const HelperLink::Hello &hello) {
        if (generation == m_generation)
            onHello(hello);
    });
    connect(m_link, &HelperLink::sample, this, [this, generation](quint64 sequence) {
        if (generation == m_generation)
            onSample(sequence);
    });
    connect(m_link, &HelperLink::closed, this, [this, generation] {
        // A child process says how it ended through QProcess, and a file that cannot run ends the socket before that is known
        if (generation != m_generation || m_process)
            return;
        qCInfo(lcHost, "the socket to the helper ended");
        helperFailed(Failure::Exited);
    });
}

void HostLauncher::onHello(const HelperLink::Hello &hello)
{
    if (isForeignHelper(hello)) {
        qCInfo(lcHost, "the helper is not from this build of Kensa (version %s, host path %s)",
               qPrintable(hello.version), qPrintable(hello.hostPath));
        degrade(Failure::VersionMismatch);
        return;
    }
    m_helloTimer.stop();
    m_hello = hello;
    qCInfo(lcHost,
           "the helper %lld answers: version %s, build %s, mode %s, name %s, own file %s, "
           "host path %s",
           hello.pid, qPrintable(hello.version), qPrintable(hello.build), qPrintable(hello.mode),
           qPrintable(hello.name), qPrintable(hello.ownFile), qPrintable(hello.hostPath));
    setState(m_target == Target::Sandbox ? State::Sandboxed : State::Host);
    const Timing &timing = m_config.timing;
    m_link->configure(timing.intervalMs);
    m_watchdog.start(std::max(timing.silenceIntervals * timing.intervalMs, timing.minSilenceMs));
    Q_EMIT helperReady();
}

bool HostLauncher::isForeignHelper(const HelperLink::Hello &hello) const
{
    // The sandboxed and the native helper are this app's own file; the one on the host runs whatever the session helper was given, and the app-path start runs what is at that path now
    return m_target == Target::Host && hello.version != QStringLiteral(KENSA_VERSION);
}

void HostLauncher::onSample(quint64 sequence)
{
    m_link->acknowledge(sequence);
    // The next sample is due within the silence limit of this one
    m_watchdog.start();
    Q_EMIT sampleReceived(sequence);
}

void HostLauncher::helperFailed(Failure failure)
{
    qCInfo(lcHost, "the helper failed: %s", failureName(failure));
    teardown();
    const qint64 now = m_clock.elapsed();
    while (!m_restarts.isEmpty() && now - m_restarts.constFirst() > m_config.timing.restartWindowMs)
        m_restarts.removeFirst();
    const QList<int> &backoff = m_config.timing.backoffMs;
    if (m_restarts.size() < backoff.size()) {
        const int wait = backoff.at(m_restarts.size());
        m_restarts.append(now);
        setState(State::Restarting);
        m_restartTimer.start(wait);
        return;
    }
    giveUp(failure);
}

void HostLauncher::degrade(Failure failure)
{
    qCInfo(lcHost, "no helper on the host (%s): running it in the sandbox", failureName(failure));
    teardown();
    m_target = Target::Sandbox;
    m_restarts.clear();
    setFailure(failure);
    beginAttempt();
}

void HostLauncher::giveUp(Failure failure)
{
    if (m_target == Target::Host) {
        degrade(failure);
        return;
    }
    teardown();
    setFailure(Failure::NoHelper);
    setState(State::Unavailable);
}

void HostLauncher::teardown()
{
    ++m_generation;
    for (QTimer *timer : {&m_helloTimer, &m_watchdog, &m_restartTimer})
        timer->stop();
    if (m_link) {
        m_link->close();
        m_link->deleteLater();
        m_link = nullptr;
    }
    if (m_pid != 0)
        sendSignal(m_pid, SIGKILL);
    m_pid = 0;
    m_awaitingReply = false;
    m_earlyExits.clear();
    m_hello.reset();
    if (QProcess *process = m_process.data()) {
        process->disconnect(this);
        m_process = nullptr;
        if (process->state() == QProcess::NotRunning) {
            process->deleteLater();
        } else {
            connect(process, &QProcess::finished, process, &QObject::deleteLater);
            process->kill();
        }
    }
}

void HostLauncher::sendSignal(uint pid, int signal)
{
    if (!m_bus.isConnected())
        return;
    // To the process group: the helper leads its own, and the session helper accepts the call only from the sender that started it
    m_bus.asyncCall(HostCall::signal(pid, signal, true), m_config.timing.callMs);
}

void HostLauncher::setState(State state)
{
    if (std::exchange(m_state, state) != state)
        Q_EMIT statusChanged();
}

void HostLauncher::setFailure(Failure failure)
{
    if (std::exchange(m_failure, failure) != failure)
        Q_EMIT statusChanged();
}
