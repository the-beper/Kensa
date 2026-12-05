// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Makes HostLauncher of kensa_core known to QML as a type that the application hands to Main, with its states
#pragma once

#include "core/HostLauncher.h"

#include <QtQmlIntegration>

struct HostLauncherForeign {
    Q_GADGET
    QML_FOREIGN(HostLauncher)
    QML_NAMED_ELEMENT(HostLauncher)
    QML_UNCREATABLE("The application creates the launcher")
};
