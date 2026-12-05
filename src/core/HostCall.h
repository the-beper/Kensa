// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The two calls of org.freedesktop.Flatpak.Development that the host start uses, and the signal that reports the end of the process
#pragma once

#include <QDBusError>
#include <QDBusMessage>
#include <QList>
#include <QStringList>

#include <utility>

namespace HostCall {
inline constexpr auto Service = "org.freedesktop.Flatpak";
inline constexpr auto Path = "/org/freedesktop/Flatpak/Development";
inline constexpr auto Interface = "org.freedesktop.Flatpak.Development";

// The flags of HostCommand: the session helper rejects any other bit
inline constexpr uint WatchBus = 2;

// HostCommand(cwd "/", argv, fds, no environment, flags): `descriptors` are pairs of the number the process gets and ours
QDBusMessage command(const QStringList &argv, const QList<std::pair<uint, int>> &descriptors,
                     uint flags);

// HostCommandSignal(pid, signal, to the process group): only the caller that started the pid may send it
QDBusMessage signal(uint pid, int signal, bool toProcessGroup);

// True when org.freedesktop.Flatpak is out of reach: the proxy hides the name of an app without the grant or refuses the call, and a bus without the session helper has no such name either
bool isMissingGrant(const QDBusError &error);
} // namespace HostCall
