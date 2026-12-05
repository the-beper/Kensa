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
} // namespace

bool applySample(SampleStore &store, const v1::Sample &sample)
{
    store.begin(sample.seq(), sample.monotonicNs(), sample.skipped());
    for (const v1::User &user : sample.users()) {
        store.setUser(user.uid(), user.name());
    }
    for (const v1::App &app : sample.apps()) {
        store.setApp(app.slot(), {app.appId(), app.desktopId(), app.name(), app.iconName()});
    }
    // A slot that is freed and reused in one sample arrives in gone and in newProcesses
    for (const quint32 slot : sample.gone()) {
        store.remove(slot);
    }
    for (const v1::NewProcess &process : sample.newProcesses()) {
        if (!store.insert({process.slot(), process.pid(), process.startTime(), process.ppid(),
                           process.uid(), process.kernelThread(), process.appSlot(), process.comm(),
                           process.cmdline(), process.exe(), process.cgroup()})) {
            return false;
        }
    }
    if (sample.hasSystem()) {
        store.setSystem(systemCounters(sample.system()));
    }
    if (!sample.hasColumns()) {
        return true;
    }
    const v1::Columns &c = sample.columns();
    return store.applyColumns({view(c.slot()), view(c.cpuPermille()), view(c.rssKib()),
                               view(c.swapKib()), view(c.ioReadBps()), view(c.ioWriteBps()),
                               view(c.threads()), QByteArrayView(c.state()), view(c.nice()),
                               view(c.gpuEngineNs())});
}

ProtobufDecoder::ProtobufDecoder()
{
    qRegisterProtobufTypes();
}

bool ProtobufDecoder::applyEnvelope(SampleStore &store, QByteArrayView envelope)
{
    v1::Envelope decoded;
    if (!decoded.deserialize(&m_serializer, envelope) || !decoded.hasSample()) {
        return false;
    }
    return applySample(store, decoded.sample());
}

} // namespace kensa
