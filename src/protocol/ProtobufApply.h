// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArrayView>
#include <QProtobufSerializer>

#include "kensa.qpb.h"

namespace kensa {

class SampleStore;

// Applies a decoded Sample: users, apps, gone, new processes, then the columns; false when the columns are inconsistent
bool applySample(SampleStore &store, const v1::Sample &sample);

// The QtProtobuf path of the helper link: bytes of an Envelope in, the diff in the store out
class ProtobufDecoder {
  public:
    // The generated registrars of an enum list run before or after qtprotoreg's own call depending on the link order, so the types are registered here too
    ProtobufDecoder();
    // False when the bytes are not an Envelope holding a Sample, or the Sample is inconsistent
    bool applyEnvelope(SampleStore &store, QByteArrayView envelope);

  private:
    QProtobufSerializer m_serializer;
};

} // namespace kensa
