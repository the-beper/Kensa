// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/FlatpakInfo.h"

#include <QFile>

QString flatpakInstanceValue(const QString &path, const QString &key)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return {};
    const QByteArray wanted = key.toUtf8();
    bool inInstance = false;
    // The file is small; one that is not a key file simply yields nothing
    for (const QByteArray &raw : file.read(64 * 1024).split('\n')) {
        const QByteArray line = raw.trimmed();
        if (line.startsWith('[')) {
            inInstance = line == "[Instance]";
            continue;
        }
        const qsizetype equals = line.indexOf('=');
        if (inInstance && equals > 0 && line.left(equals).trimmed() == wanted)
            return QString::fromUtf8(line.mid(equals + 1).trimmed());
    }
    return {};
}
