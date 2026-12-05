// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/HelperLink.h"

#include <QHash>
#include <QMetaType>

#include <utility>

namespace {
// A line of the helper is at most a few hundred bytes; one that grows past this without its newline is not the helper
constexpr qint64 MaxLine = 64 * 1024;
} // namespace

HelperLink::HelperLink(int descriptor, QObject *parent) : QObject(parent)
{
    qRegisterMetaType<HelperLink::Hello>();
    connect(&m_socket, &QLocalSocket::readyRead, this, &HelperLink::readLines);
    // Both an end of stream and an error end the link; a second report is ignored
    connect(&m_socket, &QLocalSocket::disconnected, this, &HelperLink::end);
    connect(&m_socket, &QLocalSocket::errorOccurred, this, &HelperLink::end);
    if (!m_socket.setSocketDescriptor(descriptor, QLocalSocket::ConnectedState,
                                      QIODevice::ReadWrite)) {
        // The descriptor is not usable: report it once the caller has connected
        QMetaObject::invokeMethod(this, &HelperLink::end, Qt::QueuedConnection);
    }
}

std::optional<HelperLink::Hello> HelperLink::parseHello(const QByteArray &line)
{
    const QList<QByteArray> words = line.trimmed().split(' ');
    if (words.isEmpty() || words.constFirst() != "hello")
        return std::nullopt;
    QHash<QByteArray, QString> values;
    for (qsizetype i = 1; i < words.size(); ++i) {
        const qsizetype equals = words.at(i).indexOf('=');
        if (equals <= 0)
            return std::nullopt;
        values.insert(words.at(i).left(equals), QString::fromLatin1(words.at(i).mid(equals + 1)));
    }
    for (const char *key : {"version", "build", "mode", "pid", "comm"}) {
        if (values.value(key).isEmpty())
            return std::nullopt;
    }
    bool pidOk = false;
    Hello hello;
    hello.pid = values.value("pid").toLongLong(&pidOk);
    if (!pidOk || hello.pid <= 0)
        return std::nullopt;
    hello.mode = values.value("mode");
    if (hello.mode != QLatin1String("host") && hello.mode != QLatin1String("sandboxed"))
        return std::nullopt;
    hello.version = values.value("version");
    hello.build = values.value("build");
    hello.name = values.value("comm");
    hello.ownFile = values.value("fd4");
    hello.hostPath = values.value("host_path");
    return hello;
}

void HelperLink::configure(int intervalMs)
{
    send("configure " + QByteArray::number(intervalMs) + '\n');
}

void HelperLink::acknowledge(quint64 sequence)
{
    send("ack " + QByteArray::number(sequence) + '\n');
}

void HelperLink::close()
{
    m_closed = true;
    m_socket.disconnect(this);
    m_socket.abort();
}

void HelperLink::send(const QByteArray &line)
{
    if (!m_closed)
        m_socket.write(line);
}

void HelperLink::end()
{
    if (std::exchange(m_closed, true))
        return;
    m_socket.abort();
    Q_EMIT closed();
}

void HelperLink::readLines()
{
    while (!m_closed && m_socket.canReadLine()) {
        const QByteArray line = m_socket.readLine(MaxLine);
        if (!line.endsWith('\n')) {
            end();
            return;
        }
        if (!m_helloSeen) {
            const std::optional<Hello> parsed = parseHello(line);
            if (!parsed) {
                end();
                return;
            }
            m_helloSeen = true;
            Q_EMIT hello(*parsed);
        } else if (line.startsWith("sample ")) {
            bool ok = false;
            const quint64 sequence = line.mid(7).trimmed().toULongLong(&ok);
            if (!ok) {
                end();
                return;
            }
            Q_EMIT sample(sequence);
        } else {
            Q_EMIT unexpected();
        }
    }
    // A long line that never ends is not the helper's
    if (!m_closed && m_socket.bytesAvailable() > MaxLine)
        end();
}
