// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "protocol/ProtobufApply.h"

#include <QtProtobuf/qprotobufregistration.h>

#include "protocol/SampleStore.h"

namespace kensa {

namespace {
SystemCounters systemCounters(const v1::System &system)
{
    SystemCounters out;
    out.cpuTotalPermille = system.cpuTotalPermille();
    out.cpuKernelPermille = system.cpuKernelPermille();
    out.cpuCorePermille.assign(system.cpuCorePermille().begin(), system.cpuCorePermille().end());
    out.cpuCoreKernelPermille.assign(system.cpuCoreKernelPermille().begin(),
                                     system.cpuCoreKernelPermille().end());
    const v1::Memory &memory = system.memory();
    out.memTotalKib = memory.totalKib();
    out.memFreeKib = memory.freeKib();
    out.memAvailableKib = memory.availableKib();
    out.memBuffersKib = memory.buffersKib();
    out.memCachedKib = memory.cachedKib();
    out.memShmemKib = memory.shmemKib();
    out.swapTotalKib = memory.swapTotalKib();
    out.swapFreeKib = memory.swapFreeKib();
    out.load1Centi = system.load1Centi();
    out.load5Centi = system.load5Centi();
    out.load15Centi = system.load15Centi();
    out.tasksRunning = system.tasksRunning();
    out.tasksTotal = system.tasksTotal();
    return out;
}

template <typename T> std::span<const T> view(const QList<T> &list)
{
    return {list.constData(), size_t(list.size())};
}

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

// Walks the fields of one message without decoding them: calls f(field, body) for each length-delimited one, and fails on a field that overruns the message
template <typename F> bool forEachField(QByteArrayView data, F &&f)
{
    const uchar *p = reinterpret_cast<const uchar *>(data.constData());
    const uchar *const end = p + data.size();
    while (p < end) {
        quint64 tag = 0;
        if (!readVarint(p, end, tag)) {
            return false;
        }
        const quint32 field = quint32(tag >> 3);
        quint64 length = 0;
        switch (tag & 7) {
        case 0:
            if (!readVarint(p, end, length)) {
                return false;
            }
            break;
        case 1:
        case 5:
            length = (tag & 7) == 1 ? 8 : 4;
            if (quint64(end - p) < length) {
                return false;
            }
            p += length;
            break;
        case 2: {
            if (!readVarint(p, end, length) || quint64(end - p) < length) {
                return false;
            }
            const QByteArrayView body(reinterpret_cast<const char *>(p), qsizetype(length));
            p += length;
            if (!f(field, body)) {
                return false;
            }
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

// The bounds a sample must keep, read off the wire before QtProtobuf allocates an object per entry: the number of repeated messages and the byte length of the packed arrays (a varint takes at most 5 bytes for 32 bits and 10 for 64)
bool columnsWithinLimits(QByteArrayView columns)
{
    return forEachField(columns, [](quint32 field, QByteArrayView body) {
        return body.size() <= qsizetype(field == 8 ? 1 : 10) * SampleStore::MaxSlots;
    });
}

bool sampleWithinLimits(QByteArrayView sample)
{
    size_t users = 0;
    size_t apps = 0;
    size_t processes = 0;
    return forEachField(sample, [&](quint32 field, QByteArrayView body) {
        switch (field) {
        case 5:
            return ++users <= SampleStore::MaxUsers;
        case 6:
            return ++apps <= SampleStore::MaxApps;
        case 7:
            return ++processes <= SampleStore::MaxSlots;
        case 8:
            return body.size() <= qsizetype(5) * SampleStore::MaxSlots;
        case 9:
            return columnsWithinLimits(body);
        default:
            return true;
        }
    });
}

bool envelopeWithinLimits(QByteArrayView envelope)
{
    return forEachField(envelope, [](quint32 field, QByteArrayView body) {
        return field != 3 || sampleWithinLimits(body);
    });
}
} // namespace

bool applySample(SampleStore &store, const v1::Sample &sample)
{
    SampleInput input;
    input.seq = sample.seq();
    input.monotonicNs = sample.monotonicNs();
    input.skipped = sample.skipped();
    if (sample.hasSystem()) {
        input.system = systemCounters(sample.system());
    }
    std::vector<UserEntry> users;
    users.reserve(size_t(sample.users().size()));
    for (const v1::User &user : sample.users()) {
        users.push_back({user.uid(), user.name()});
    }
    std::vector<AppEntry> apps;
    apps.reserve(size_t(sample.apps().size()));
    for (const v1::App &app : sample.apps()) {
        apps.push_back({app.slot(), {app.appId(), app.desktopId(), app.name(), app.iconName()}});
    }
    std::vector<NewRow> news;
    news.reserve(size_t(sample.newProcesses().size()));
    for (const v1::NewProcess &process : sample.newProcesses()) {
        news.push_back({process.slot(), process.pid(), process.startTime(), process.ppid(),
                        process.uid(), process.kernelThread(), process.appSlot(), process.comm(),
                        process.cmdline(), process.exe(), process.cgroup()});
    }
    input.users = users;
    input.apps = apps;
    input.news = news;
    input.gone = view(sample.gone());
    if (sample.hasColumns()) {
        const v1::Columns &c = sample.columns();
        input.columns = {view(c.slot()),       view(c.cpuPermille()),     view(c.rssKib()),
                         view(c.swapKib()),    view(c.ioReadBps()),       view(c.ioWriteBps()),
                         view(c.threads()),    QByteArrayView(c.state()), view(c.nice()),
                         view(c.gpuEngineNs())};
    }
    return store.apply(input);
}

ProtobufDecoder::ProtobufDecoder()
{
    qRegisterProtobufTypes();
}

bool ProtobufDecoder::applyEnvelope(SampleStore &store, QByteArrayView envelope)
{
    if (!envelopeWithinLimits(envelope)) {
        return false;
    }
    v1::Envelope decoded;
    if (!decoded.deserialize(&m_serializer, envelope) || !decoded.hasSample()) {
        return false;
    }
    return applySample(store, decoded.sample());
}

} // namespace kensa
