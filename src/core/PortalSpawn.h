// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from KuickShare's src/shell/portalspawn.h (THIRD_PARTY.md): the arguments of the Flatpak spawn calls that need unusual D-Bus types
#pragma once

#include <QByteArray>
#include <QDBusArgument>
#include <QDBusUnixFileDescriptor>
#include <QMetaType>
#include <QStringList>
#include <QVariant>

#include <utility>

namespace PortalSpawn {
// A plain QVariantMap would be marshalled as a{sv}; the session helper wants these maps with other types
inline QVariant emptyMap(QMetaType keyType, QMetaType valueType)
{
    QDBusArgument argument;
    argument.beginMap(keyType, valueType);
    argument.endMap();
    return QVariant::fromValue(argument);
}

// `items` as an array of NUL-terminated byte strings (aay), the shape of an argv; QByteArrayList is not registered for D-Bus marshalling, so the array is built by hand
inline QVariant byteArgv(const QStringList &items)
{
    QDBusArgument argument;
    argument.beginArray(QMetaType::fromType<QByteArray>());
    for (const QString &item : items)
        argument << item.toUtf8() + '\0';
    argument.endArray();
    return QVariant::fromValue(argument);
}

// `descriptors` as a map of target number to descriptor (a{uh}); the message carries its own duplicates
inline QVariant descriptorMap(const QList<std::pair<uint, int>> &descriptors)
{
    QDBusArgument argument;
    argument.beginMap(QMetaType::fromType<uint>(), QMetaType::fromType<QDBusUnixFileDescriptor>());
    for (const auto &[target, descriptor] : descriptors) {
        argument.beginMapEntry();
        argument << target << QDBusUnixFileDescriptor(descriptor);
        argument.endMapEntry();
    }
    argument.endMap();
    return QVariant::fromValue(argument);
}
} // namespace PortalSpawn
