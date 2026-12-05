// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// A value of /.flatpak-info, the key file the sandbox gets from Flatpak
#pragma once

#include <QString>

// The value of `key` in the [Instance] group of the key file at `path`; empty when the file, the group or the key is missing
QString flatpakInstanceValue(const QString &path, const QString &key);
