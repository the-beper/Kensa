// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArrayView>
#include <QProtobufSerializer>

#include "kensa.qpb.h"

namespace kensa {

class SampleStore;

// Applies a decoded Sample to the store; false, with the store untouched, when SampleStore::apply refuses it
bool applySample(SampleStore &store, const v1::Sample &sample);

// Whether the entries of an Envelope's repeated fields, the bytes of its packed arrays, its singular messages and its unknown fields are within the limits of the store, counted on the wire as protobuf reads it and before any object is made; every field of a Sample, a Hello, a Reply and an Event has a bound, and every other body of the Envelope is refused until the client decodes it; a Reply has its id, its error and the CaptureDone of a capture, and an Event a CaptureChunk with at most 1 MiB of data, since no other request is served yet
bool withinLimits(QByteArrayView envelope);

// The QtProtobuf path of the helper link: bytes of an Envelope in, the diff in the store out
class ProtobufDecoder {
  public:
    // The generated registrars of an enum list run before or after qtprotoreg's own call depending on the link order, so the types are registered here too
    ProtobufDecoder();
    // False when the bytes are not an Envelope holding a Sample within the limits of SampleStore, or the Sample is refused; the limits on the number of entries are read off the wire first, so that a frame of empty entries costs no object per entry
    bool applyEnvelope(SampleStore &store, QByteArrayView envelope);

  private:
    QProtobufSerializer m_serializer;
};

} // namespace kensa
