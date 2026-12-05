// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArrayView>

namespace kensa {

enum class FrameStatus {
    Complete,
    // the buffer holds a prefix of a frame
    NeedMore,
    // the length prefix is above the cap: the connection is closed, nothing is allocated for it
    TooLarge,
};

struct FrameView {
    FrameStatus status = FrameStatus::NeedMore;
    // the Envelope bytes, a view into the buffer; empty unless Complete
    QByteArrayView body;
    // the bytes of the whole frame, prefix included, to drop from the buffer when Complete
    qsizetype size = 0;
};

// The first frame of the buffer: a 4-byte little-endian length, then that many bytes of Envelope
FrameView nextFrame(QByteArrayView buffer, quint32 cap);

} // namespace kensa
