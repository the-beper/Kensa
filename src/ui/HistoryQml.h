// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Makes the history store of src/core known to QML, next to the HistoryGraph item that draws it
#pragma once

#include "core/HistoryStore.h"

#include <QtQmlIntegration>

struct HistoryStoreForeign {
    Q_GADGET
    QML_FOREIGN(HistoryStore)
    QML_NAMED_ELEMENT(HistoryStore)
};
