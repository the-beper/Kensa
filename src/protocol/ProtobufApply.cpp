// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "protocol/ProtobufApply.h"

#include <QtProtobuf/qprotobufregistration.h>

#include <limits>
#include <optional>
#include <span>
#include <utility>

#include "protocol/SampleStore.h"

namespace kensa {

namespace {
template <typename T> std::span<const T> view(const QList<T> &list)
{
    return {list.constData(), size_t(list.size())};
}

// The wire scan: before QtProtobuf makes an object for each entry, the fields of the frame are walked once and counted, as protobuf reads them. Repeated message fields and unpacked scalars count across all their occurrences, packed arrays across all their chunks, a singular message field that appears twice is refused (protobuf would merge the two and concatenate their lists), and so is a tag that QtProtobuf could read as another field than the scan did. A message of the schema has a table: the fields that need a bound, and the highest field number it has, so that a field the schema does not know (QtProtobuf keeps a copy of each) is counted against a small budget for the whole frame. A new field of the schema goes into its table, and a field beyond maxField is an unknown one until it does
enum class Kind {
    // a repeated message: the entries over all occurrences, each with the table of its message
    Entries,
    // a singular message: at most one occurrence
    Nested,
    // a repeated scalar of 32-bit or 64-bit varints, packed or not: the entries over all chunks (a varint ends at a byte without the high bit) and their bytes
    Packed32,
    Packed64,
    // a bytes field that holds one byte per row: the bytes over all chunks
    Bytes,
    // a fixed-width 64-bit scalar
    Fixed64,
    // a field the client does not decode yet
    Reject,
};

struct Message;

struct FieldLimit {
    quint32 field = 0;
    Kind kind = Kind::Entries;
    size_t max = 0;
    const Message *inner = nullptr;
};

struct Message {
    quint32 maxField = 0;
    std::span<const FieldLimit> fields;
    // the fields without a row that are length-delimited (bytes); every other known field without a row is a varint
    quint32 lengthDelimited = 0;
};

constexpr quint32 bit(quint32 field)
{
    return quint32(1) << field;
}

constexpr size_t MaxRows = 16;
// The unknown fields a frame may carry in all: a helper of this schema sends none
constexpr size_t MaxUnknown = 16;

template <size_t N>
constexpr Message message(quint32 maxField, const FieldLimit (&rows)[N],
                          quint32 lengthDelimited = 0)
{
    static_assert(N <= MaxRows, "the scan keeps one counter per row of a table");
    return {maxField, std::span<const FieldLimit>(rows), lengthDelimited};
}

constexpr Message leaf(quint32 maxField, quint32 lengthDelimited = 0)
{
    return {maxField, {}, lengthDelimited};
}

constexpr size_t Slots = SampleStore::MaxSlots;
constexpr size_t DeviceCap = SampleStore::MaxDevices;
constexpr size_t Cpus = SampleStore::MaxCpus;

constexpr Message memoryMessage = leaf(16);
constexpr Message diskValuesMessage = leaf(5);
constexpr Message netValuesMessage = leaf(3);
constexpr Message gpuValuesMessage = leaf(7);
constexpr Message processInfoMessage = leaf(12, bit(7) | bit(8) | bit(9) | bit(10));
constexpr Message appMessage = leaf(6, bit(2) | bit(3) | bit(4) | bit(5));
constexpr Message userMessage = leaf(2, bit(2));
constexpr Message diskInfoMessage = leaf(8, bit(2) | bit(3));
constexpr Message gpuInfoMessage = leaf(9, bit(2) | bit(3) | bit(4));
constexpr Message cacheMessage = leaf(3);
constexpr Message addressMessage = leaf(2, bit(1));

constexpr FieldLimit systemRows[] = {
    {3, Kind::Packed32, Cpus},
    {4, Kind::Packed32, Cpus},
    {5, Kind::Nested, 0, &memoryMessage},
    {11, Kind::Packed32, Cpus},
    {15, Kind::Entries, DeviceCap, &diskValuesMessage},
    {16, Kind::Entries, DeviceCap, &netValuesMessage},
    {17, Kind::Entries, DeviceCap, &gpuValuesMessage},
};
constexpr Message systemMessage = message(17, systemRows);

constexpr FieldLimit columnRows[] = {
    {1, Kind::Packed32, Slots}, {2, Kind::Packed32, Slots}, {3, Kind::Packed64, Slots},
    {4, Kind::Packed64, Slots}, {5, Kind::Packed32, Slots}, {6, Kind::Bytes, Slots},
    {7, Kind::Packed32, Slots},
};
constexpr Message columnsMessage = message(7, columnRows);

constexpr FieldLimit ioRows[] = {
    {1, Kind::Packed32, Slots},
    {2, Kind::Packed64, Slots},
    {3, Kind::Packed64, Slots},
};
constexpr Message ioMessage = message(3, ioRows);

constexpr FieldLimit gpuRows[] = {
    {1, Kind::Packed32, Slots},
    {2, Kind::Packed32, Slots},
};
constexpr Message gpuMessage = message(2, gpuRows);

constexpr FieldLimit cpuRows[] = {
    {2, Kind::Packed32, Cpus},
    {6, Kind::Entries, SampleStore::MaxCaches, &cacheMessage},
};
constexpr Message cpuMessage = message(8, cpuRows, bit(1));

constexpr FieldLimit netRows[] = {
    {7, Kind::Entries, SampleStore::MaxAddresses, &addressMessage},
};
constexpr Message netInfoMessage = message(10, netRows, bit(2));

constexpr FieldLimit deviceRows[] = {
    {1, Kind::Nested, 0, &cpuMessage}, {2, Kind::Entries, DeviceCap, &diskInfoMessage},
    {3, Kind::Packed32, DeviceCap},    {4, Kind::Entries, DeviceCap, &netInfoMessage},
    {5, Kind::Packed32, DeviceCap},    {6, Kind::Entries, DeviceCap, &gpuInfoMessage},
    {7, Kind::Packed32, DeviceCap},
};
constexpr Message devicesMessage = message(7, deviceRows);

constexpr FieldLimit sampleRows[] = {
    {4, Kind::Nested, 0, &systemMessage},
    {5, Kind::Entries, SampleStore::MaxUsers, &userMessage},
    {6, Kind::Entries, SampleStore::MaxApps, &appMessage},
    {7, Kind::Entries, Slots, &processInfoMessage},
    {8, Kind::Packed32, Slots},
    {9, Kind::Nested, 0, &columnsMessage},
    {10, Kind::Entries, Slots, &processInfoMessage},
    {11, Kind::Packed32, SampleStore::MaxApps},
    {12, Kind::Nested, 0, &ioMessage},
    {13, Kind::Nested, 0, &gpuMessage},
    {14, Kind::Nested, 0, &devicesMessage},
};
constexpr Message sampleMessage = message(14, sampleRows);

constexpr Message limitsMessage = leaf(11);
constexpr FieldLimit capabilitiesRows[] = {
    {12, Kind::Bytes, 256},
};
constexpr Message capabilitiesMessage = message(13, capabilitiesRows);
constexpr FieldLimit helloRows[] = {
    {3, Kind::Bytes, 32},
    {4, Kind::Fixed64},
    {5, Kind::Nested, 0, &limitsMessage},
    {6, Kind::Nested, 0, &capabilitiesMessage},
    {8, Kind::Bytes, 16},
};
constexpr Message helloMessage = message(10, helloRows);

// A reply has an id and an error and, for a capture, its CaptureDone; every other body is refused until a request needs it
constexpr Message captureDoneMessage = leaf(1);
constexpr FieldLimit replyRows[] = {
    {3, Kind::Reject}, {4, Kind::Reject},
    {5, Kind::Reject}, {6, Kind::Nested, 0, &captureDoneMessage},
    {7, Kind::Reject},
};
constexpr Message replyMessage = message(7, replyRows);

constexpr size_t MaxChunkBytes = 1024 * 1024;
constexpr FieldLimit captureChunkRows[] = {
    {2, Kind::Bytes, MaxChunkBytes},
};
constexpr Message captureChunkMessage = message(2, captureChunkRows);
// An Event holds only a capture chunk until a request causes another
constexpr FieldLimit eventRows[] = {
    {1, Kind::Reject},
    {2, Kind::Nested, 0, &captureChunkMessage},
};
constexpr Message eventMessage = message(2, eventRows);

// The bodies of the app (Configure, Ack, Request) never come from the helper
constexpr FieldLimit envelopeRows[] = {
    {1, Kind::Nested, 0, &helloMessage},
    {2, Kind::Reject},
    {3, Kind::Nested, 0, &sampleMessage},
    {4, Kind::Reject},
    {5, Kind::Reject},
    {6, Kind::Nested, 0, &replyMessage},
    {7, Kind::Nested, 0, &eventMessage},
};
constexpr Message envelopeMessage = message(7, envelopeRows);

bool readVarint(const uchar *&p, const uchar *end, quint64 &value)
{
    value = 0;
    for (int shift = 0; shift < 70 && p < end; shift += 7) {
        const uchar byte = *p++;
        value |= quint64(byte & 0x7f) << shift;
        if (!(byte & 0x80)) {
            return true;
        }
    }
    return false;
}

// Walks the fields of one message without decoding them: calls f(field, wire, body) for each, with an empty body unless the field is length-delimited, and fails on a field that overruns the message, on a tag that does not fit 32 bits and on field number 0
template <typename F> bool forEachField(QByteArrayView data, F &&f)
{
    const uchar *p = reinterpret_cast<const uchar *>(data.constData());
    const uchar *const end = p + data.size();
    while (p < end) {
        quint64 tag = 0;
        if (!readVarint(p, end, tag) || tag > std::numeric_limits<quint32>::max()
            || (tag >> 3) == 0) {
            return false;
        }
        const quint32 field = quint32(tag >> 3);
        const int wire = int(tag & 7);
        quint64 length = 0;
        QByteArrayView body;
        switch (wire) {
        case 0:
            if (!readVarint(p, end, length)) {
                return false;
            }
            break;
        case 1:
        case 5:
            length = wire == 1 ? 8 : 4;
            if (quint64(end - p) < length) {
                return false;
            }
            p += length;
            break;
        case 2:
            if (!readVarint(p, end, length) || quint64(end - p) < length) {
                return false;
            }
            body = QByteArrayView(reinterpret_cast<const char *>(p), qsizetype(length));
            p += length;
            break;
        default:
            return false;
        }
        if (!f(field, wire, body)) {
            return false;
        }
    }
    return true;
}

// The body of a packed array holds whole varints of at most 10 bytes: QtProtobuf reads a packed array with an iterator that ends with the frame, not with the chunk, so a varint that is cut by the end of its chunk would be read on into the next field
bool wellFormedVarints(QByteArrayView body)
{
    if (body.isEmpty()) {
        return true;
    }
    if (body.back() & 0x80) {
        return false;
    }
    int run = 0;
    for (const char byte : body) {
        run = (byte & 0x80) ? run + 1 : 0;
        // the tenth byte of a varint has no continuation
        if (run >= 10) {
            return false;
        }
    }
    return true;
}

struct Scan {
    size_t unknown = 0;
};

bool within(QByteArrayView data, const Message &message, Scan &scan)
{
    // what each row of the table has seen so far in this message
    struct Count {
        size_t entries = 0;
        size_t bytes = 0;
        bool seen = false;
    };
    Count counts[MaxRows];
    return forEachField(data, [&](quint32 field, int wire, QByteArrayView body) {
        if (field > message.maxField) {
            return ++scan.unknown <= MaxUnknown;
        }
        for (size_t i = 0; i < message.fields.size(); ++i) {
            const FieldLimit &limit = message.fields[i];
            if (limit.field != field) {
                continue;
            }
            Count &count = counts[i];
            switch (limit.kind) {
            case Kind::Entries:
                return wire == 2 && ++count.entries <= limit.max
                       && (!limit.inner || within(body, *limit.inner, scan));
            case Kind::Nested:
                return wire == 2 && !std::exchange(count.seen, true)
                       && within(body, *limit.inner, scan);
            case Kind::Packed32:
            case Kind::Packed64: {
                if (wire == 0) {
                    return ++count.entries <= limit.max;
                }
                if (wire != 2 || !wellFormedVarints(body)) {
                    return false;
                }
                // a varint takes at most 5 bytes for 32 bits and 10 for 64
                count.bytes += size_t(body.size());
                for (const char byte : body) {
                    count.entries += (byte & 0x80) ? 0 : 1;
                }
                return count.entries <= limit.max
                       && count.bytes <= (limit.kind == Kind::Packed32 ? 5 : 10) * limit.max;
            }
            case Kind::Bytes:
                count.bytes += size_t(body.size());
                return wire == 2 && count.bytes <= limit.max;
            case Kind::Fixed64:
                return wire == 1;
            case Kind::Reject:
                return false;
            }
        }
        // a field of the schema that needs no bound arrives with its own wire type: a decoder that skipped the check would read the body of an opaque field as fields, and the limits would not hold
        return field != 0 && wire == ((message.lengthDelimited >> field) & 1 ? 2 : 0);
    });
}

std::optional<TextState> textState(v1::TextStateGadget::TextState state)
{
    switch (state) {
    case v1::TextStateGadget::TextState::TEXT_STATE_PRESENT:
        return TextState::Present;
    case v1::TextStateGadget::TextState::TEXT_STATE_PENDING:
        return TextState::Pending;
    case v1::TextStateGadget::TextState::TEXT_STATE_UNCHANGED:
        return TextState::Unchanged;
    case v1::TextStateGadget::TextState::TEXT_STATE_UNAVAILABLE:
        return TextState::Unavailable;
    }
    // a value the schema does not have
    return std::nullopt;
}

// False when a record has a text state the schema does not have
bool records(const QList<v1::ProcessInfo> &infos, std::vector<ProcessRecord> &out)
{
    out.reserve(size_t(infos.size()));
    for (const v1::ProcessInfo &info : infos) {
        const std::optional<TextState> state = textState(info.text());
        if (!state) {
            return false;
        }
        out.push_back({info.slot(), info.pid(), info.startTime(), info.ppid(), info.uid(),
                       info.kernelThread(), info.appSlot(), info.comm(), info.cmdline(), info.exe(),
                       info.cgroup(), *state});
    }
    return true;
}
} // namespace

bool withinLimits(QByteArrayView envelope)
{
    Scan scan;
    return within(envelope, envelopeMessage, scan);
}

bool applySample(SampleStore &store, const v1::Sample &sample)
{
    SampleInput input;
    input.seq = sample.seq();
    input.monotonicNs = sample.monotonicNs();
    input.skipped = sample.skipped();
    if (sample.hasSystem()) {
        input.system = sample.system();
    }
    if (sample.hasDevices()) {
        input.devices = sample.devices();
    }
    std::vector<UserEntry> users;
    users.reserve(size_t(sample.users().size()));
    for (const v1::User &user : sample.users()) {
        users.push_back({user.uid(), user.name()});
    }
    std::vector<AppEntry> apps;
    apps.reserve(size_t(sample.apps().size()));
    for (const v1::App &app : sample.apps()) {
        apps.push_back(
            {app.slot(),
             {app.appId(), app.desktopId(), app.name(), app.iconName(), app.iconFile()}});
    }
    std::vector<ProcessRecord> added;
    std::vector<ProcessRecord> changed;
    if (!records(sample.added(), added) || !records(sample.changed(), changed)) {
        return false;
    }
    input.users = users;
    input.apps = apps;
    input.appsGone = view(sample.appsGone());
    input.gone = view(sample.gone());
    input.added = added;
    input.changed = changed;
    if (sample.hasColumns()) {
        const v1::Columns &c = sample.columns();
        input.columns = {view(c.slot()),    view(c.cpuPermille()), view(c.privateKib()),
                         view(c.swapKib()), view(c.threads()),     QByteArrayView(c.state()),
                         view(c.nice())};
    }
    if (sample.hasIo()) {
        const v1::IoColumns &io = sample.io();
        input.io = {true, view(io.slot()), view(io.readBps()), view(io.writeBps())};
    }
    if (sample.hasGpu()) {
        const v1::GpuColumns &gpu = sample.gpu();
        input.gpu = {true, view(gpu.slot()), view(gpu.busyPermille())};
    }
    return store.apply(input);
}

ProtobufDecoder::ProtobufDecoder()
{
    qRegisterProtobufTypes();
}

bool ProtobufDecoder::applyEnvelope(SampleStore &store, QByteArrayView envelope)
{
    if (!withinLimits(envelope)) {
        return false;
    }
    v1::Envelope decoded;
    if (!decoded.deserialize(&m_serializer, envelope) || !decoded.hasSample()) {
        return false;
    }
    return applySample(store, decoded.sample());
}

} // namespace kensa
