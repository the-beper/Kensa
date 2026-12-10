// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Makes the models of src/core known to QML for the prototype pages, which are built only with KENSA_PROTOTYPES
#pragma once

#include "core/AppTreeModel.h"
#include "core/SortProxy.h"

#include <QtQmlIntegration>

struct AppTreeModelForeign {
    Q_GADGET
    QML_FOREIGN(AppTreeModel)
    QML_NAMED_ELEMENT(AppTreeModel)
};

struct SortProxyForeign {
    Q_GADGET
    QML_FOREIGN(SortProxy)
    QML_NAMED_ELEMENT(SortProxy)
};
