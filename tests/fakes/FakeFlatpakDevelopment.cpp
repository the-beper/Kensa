// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "FakeFlatpakDevelopment.h"

#include <QDBusArgument>
#include <QDBusUnixFileDescriptor>
#include <QTimer>

#include <csignal>
#include <fcntl.h>
#include <unistd.h>

namespace {
constexpr auto Service = "org.freedesktop.Flatpak";
constexpr auto Path = "/org/freedesktop/Flatpak/Development";
constexpr auto Interface = "org.freedesktop.Flatpak.Development";
constexpr auto DescriptorLink = "/proc/self/fd/4";
// The most descriptors one start maps
constexpr int MaxDescriptors = 8;

QStringList readArgv(const QDBusArgument &argument)
{
    QStringList argv;
    argument.beginArray();
    while (!argument.atEnd()) {
        QByteArray item;
        argument >> item;
        // Each item carries its NUL
        argv << QString::fromLocal8Bit(item.chopped(item.endsWith('\0') ? 1 : 0));
    }
    argument.endArray();
    return argv;
}

QList<std::pair<uint, QDBusUnixFileDescriptor>> readDescriptors(const QDBusArgument &argument)
{
    QList<std::pair<uint, QDBusUnixFileDescriptor>> map;
    argument.beginMap();
    while (!argument.atEnd()) {
        uint target = 0;
        QDBusUnixFileDescriptor descriptor;
        argument.beginMapEntry();
        argument >> target >> descriptor;
        argument.endMapEntry();
        map.append({target, descriptor});
    }
    argument.endMap();
    return map;
}
} // namespace

FakeFlatpakDevelopment::FakeFlatpakDevelopment(const QString &connectionName)
    : m_connectionName(connectionName),
      m_connection(QDBusConnection::connectToBus(QDBusConnection::SessionBus, connectionName))
{
}

FakeFlatpakDevelopment::~FakeFlatpakDevelopment()
{
    unregisterService();
    for (const Child &child : std::as_const(m_children)) {
        if (child.process && child.process->state() != QProcess::NotRunning) {
            ::kill(-pid_t(child.process->processId()), SIGKILL);
            child.process->waitForFinished(2000);
        }
    }
    m_connection = QDBusConnection(QString());
    QDBusConnection::disconnectFromBus(m_connectionName);
}

bool FakeFlatpakDevelopment::registerService()
{
    return m_connection.registerVirtualObject(QString::fromLatin1(Path), this)
           && m_connection.registerService(QString::fromLatin1(Service));
}

void FakeFlatpakDevelopment::unregisterService()
{
    m_connection.unregisterService(QString::fromLatin1(Service));
    m_connection.unregisterObject(QString::fromLatin1(Path));
}

void FakeFlatpakDevelopment::failWith(const QString &errorName, const QString &message, int times)
{
    m_failures.append({errorName, message, false, times});
}

void FakeFlatpakDevelopment::failThroughDescriptor(const QString &errorName, const QString &message)
{
    m_failures.append({errorName, message, true, -1});
}

void FakeFlatpakDevelopment::signalAll(int signal)
{
    for (const Child &child : std::as_const(m_children)) {
        if (child.process && child.process->state() != QProcess::NotRunning)
            ::kill(-pid_t(child.process->processId()), signal);
    }
}

int FakeFlatpakDevelopment::running() const
{
    int count = 0;
    for (const Child &child : m_children)
        count += child.process && child.process->state() != QProcess::NotRunning ? 1 : 0;
    return count;
}

bool FakeFlatpakDevelopment::handleMessage(const QDBusMessage &message,
                                           const QDBusConnection &connection)
{
    if (message.type() != QDBusMessage::MethodCallMessage
        || message.interface() != QLatin1String(Interface))
        return false;
    if (message.member() == QLatin1String("HostCommand")) {
        hostCommand(message, connection);
        return true;
    }
    if (message.member() == QLatin1String("HostCommandSignal")) {
        hostCommandSignal(message, connection);
        return true;
    }
    return false;
}

void FakeFlatpakDevelopment::hostCommand(const QDBusMessage &message,
                                         const QDBusConnection &connection)
{
    const QList<QVariant> arguments = message.arguments();
    if (arguments.size() != 5) {
        connection.send(message.createErrorReply(QDBusError::InvalidArgs, QStringLiteral("five")));
        return;
    }
    const QStringList argv = readArgv(arguments.at(1).value<QDBusArgument>());
    const auto descriptors = readDescriptors(arguments.at(2).value<QDBusArgument>());
    Call call;
    call.argv = argv;
    call.flags = arguments.at(4).toUInt();
    call.sender = message.service();
    QList<std::pair<uint, int>> map;
    for (const auto &[target, descriptor] : descriptors) {
        call.descriptors.append(target);
        map.append({target, descriptor.fileDescriptor()});
    }
    m_calls.append(call);

    const bool throughDescriptor =
        !argv.isEmpty() && argv.constFirst() == QLatin1String(DescriptorLink);
    for (Failure &failure : m_failures) {
        if (failure.remaining == 0 || (failure.onlyThroughDescriptor && !throughDescriptor))
            continue;
        if (failure.remaining > 0)
            --failure.remaining;
        connection.send(message.createErrorReply(failure.name, failure.message));
        return;
    }
    if (argv.isEmpty() || map.size() > MaxDescriptors || (call.flags & ~3u) != 0) {
        connection.send(message.createErrorReply(QDBusError::InvalidArgs, QStringLiteral("bad")));
        return;
    }

    auto *process = new QProcess(this);
    process->setProgram(argv.constFirst());
    process->setArguments(argv.mid(1));
    process->setProcessChannelMode(QProcess::ForwardedChannels);
    process->setStandardInputFile(QProcess::nullDevice());
    // Between fork and exec: the sources move out of the way first, so that a source that is a target number is not overwritten, then the process leads its own session, as the session helper makes it
    process->setChildProcessModifier([map] {
        int moved[MaxDescriptors];
        for (qsizetype i = 0; i < map.size(); ++i)
            moved[i] = ::fcntl(map.at(i).second, F_DUPFD, 100);
        for (qsizetype i = 0; i < map.size(); ++i)
            ::dup2(moved[i], int(map.at(i).first));
        ::setsid();
    });
    process->start();
    if (!process->waitForStarted(5000)) {
        const QString reason = process->errorString();
        delete process;
        connection.send(message.createErrorReply(
            QStringLiteral("org.freedesktop.DBus.Error.Failed"),
            QStringLiteral("Failed to execute child process: %1").arg(reason)));
        return;
    }
    const uint pid = uint(process->processId());
    m_children.insert(pid, {process, message.service()});
    connect(process, &QProcess::finished, this,
            [this, pid](int code, QProcess::ExitStatus status) { emitExited(pid, status, code); });

    if (!m_lateError.isEmpty()) {
        const QDBusMessage error = message.createErrorReply(m_lateError, QStringLiteral("Timeout"));
        message.setDelayedReply(true);
        QTimer::singleShot(m_lateErrorMs, this, [connection, error] { connection.send(error); });
        return;
    }
    const QDBusMessage reply = message.createReply(QVariant::fromValue(pid));
    if (m_delayMs <= 0) {
        connection.send(reply);
        return;
    }
    message.setDelayedReply(true);
    QTimer::singleShot(m_delayMs, this, [connection, reply] { connection.send(reply); });
}

void FakeFlatpakDevelopment::hostCommandSignal(const QDBusMessage &message,
                                               const QDBusConnection &connection)
{
    const QList<QVariant> arguments = message.arguments();
    if (arguments.size() != 3) {
        connection.send(message.createErrorReply(QDBusError::InvalidArgs, QStringLiteral("three")));
        return;
    }
    SignalCall call;
    call.pid = arguments.at(0).toUInt();
    call.signal = arguments.at(1).toInt();
    call.toGroup = arguments.at(2).toBool();
    call.sender = message.service();
    const auto child = m_children.constFind(call.pid);
    call.accepted = child != m_children.cend() && child->sender == call.sender;
    m_signalCalls.append(call);
    if (!call.accepted) {
        connection.send(message.createErrorReply(
            QDBusError::AccessDenied,
            QStringLiteral("Terminating unrelated processes is not allowed")));
        return;
    }
    if (child->process && child->process->state() != QProcess::NotRunning)
        ::kill(call.toGroup ? -pid_t(call.pid) : pid_t(call.pid), call.signal);
    connection.send(message.createReply());
}

void FakeFlatpakDevelopment::emitExited(uint pid, QProcess::ExitStatus status, int code)
{
    // The wait status: the exit code in the second byte, or the signal in the first (SIGKILL stands for any)
    const uint wait = status == QProcess::NormalExit ? uint(code) << 8 : uint(SIGKILL);
    QDBusMessage exited =
        QDBusMessage::createSignal(QString::fromLatin1(Path), QString::fromLatin1(Interface),
                                   QStringLiteral("HostCommandExited"));
    exited << pid << wait;
    m_connection.send(exited);
}
