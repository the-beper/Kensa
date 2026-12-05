// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "protocol/Frame.h"

#include <QtEndian>

namespace kensa {

namespace {
constexpr qsizetype PrefixSize = 4;
}

FrameView nextFrame(QByteArrayView buffer, quint32 cap)
{
    if (buffer.size() < PrefixSize) {
        return {};
    }
    const quint32 length = qFromLittleEndian<quint32>(buffer.constData());
    if (length > cap) {
        return {FrameStatus::TooLarge, {}, 0};
    }
    if (buffer.size() - PrefixSize < qsizetype(length)) {
        return {};
    }
    return {FrameStatus::Complete, buffer.sliced(PrefixSize, length),
            PrefixSize + qsizetype(length)};
}

} // namespace kensa
