// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Makes SystemTotals of kensa_core known to QML as a type that the application hands to Main
#pragma once

#include "core/SystemTotals.h"

#include <QtQmlIntegration>

struct SystemTotalsForeign {
    Q_GADGET
    QML_FOREIGN(SystemTotals)
    QML_NAMED_ELEMENT(SystemTotals)
    QML_UNCREATABLE("The application creates the totals")
};
