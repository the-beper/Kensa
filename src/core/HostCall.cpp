// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/HostCall.h"

#include "core/PortalSpawn.h"

#include <QByteArray>
#include <QDBusMetaType>
#include <QDBusUnixFileDescriptor>

namespace HostCall {
namespace {
QDBusMessage method(const QString &name)
{
    return QDBusMessage::createMethodCall(QString::fromLatin1(Service), QString::fromLatin1(Path),
                                          QString::fromLatin1(Interface), name);
}
} // namespace

QDBusMessage command(const QStringList &argv, const QList<std::pair<uint, int>> &descriptors,
                     uint flags)
{
    // The working directory is a byte string with its NUL
    const QByteArray directory("/\0", 2);
    QDBusMessage message = method(QStringLiteral("HostCommand"));
    message.setArguments(
        {directory, PortalSpawn::byteArgv(argv), PortalSpawn::descriptorMap(descriptors),
         PortalSpawn::emptyMap(QMetaType::fromType<QString>(), QMetaType::fromType<QString>()),
         flags});
    return message;
}

QDBusMessage signal(uint pid, int signal, bool toProcessGroup)
{
    QDBusMessage message = method(QStringLiteral("HostCommandSignal"));
    message.setArguments({pid, uint(signal), toProcessGroup});
    return message;
}

bool isMissingGrant(const QDBusError &error)
{
    // xdg-dbus-proxy answers ServiceUnknown for a name it hides (NameHasNoOwner when the call asks not to start the service) and AccessDenied for one the app may see but not talk to; both mean the app has no grant
    return error.type() == QDBusError::ServiceUnknown || error.type() == QDBusError::AccessDenied
           || error.name() == QLatin1String("org.freedesktop.DBus.Error.NameHasNoOwner");
}
} // namespace HostCall
