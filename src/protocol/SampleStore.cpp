// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "protocol/SampleStore.h"

#include <QSet>

#include <algorithm>

namespace kensa {

namespace {
enum Mark : quint8 {
    Gone = 1,
    Inserted = 2,
    Seen = 4,
    IoSeen = 8,
    GpuSeen = 16,
    Changed = 32,
};

// Sets a field and its role bit when the value differs
template <typename T> void assign(T &field, T value, quint16 role, quint16 &mask)
{
    if (field != value) {
        field = value;
        mask |= role;
    }
}

template <typename T> bool sizedFor(std::span<const T> column, size_t rows)
{
    return column.empty() || column.size() == rows;
}

QByteArray capped(QByteArray text, qsizetype length)
{
    if (text.size() > length) {
        text.truncate(length);
    }
    return text;
}

v1::CpuInfo cappedCpu(v1::CpuInfo cpu)
{
    cpu.setModelName(capped(cpu.modelName(), SampleStore::MaxCpuModel));
    return cpu;
}

v1::DiskInfo cappedDisk(v1::DiskInfo disk)
{
    disk.setName(capped(disk.name(), SampleStore::MaxDeviceName));
    disk.setModel(capped(disk.model(), SampleStore::MaxDiskModel));
    return disk;
}

v1::NetInfo cappedNet(v1::NetInfo net)
{
    net.setName(capped(net.name(), SampleStore::MaxNetName));
    return net;
}

v1::GpuInfo cappedGpu(v1::GpuInfo gpu)
{
    gpu.setPciAddress(capped(gpu.pciAddress(), SampleStore::MaxDeviceName));
    gpu.setCard(capped(gpu.card(), SampleStore::MaxDeviceName));
    gpu.setDriver(capped(gpu.driver(), SampleStore::MaxDeviceName));
    return gpu;
}

// The ids a list of devices describes, and whether it lists none of the gone ids
template <typename List, typename Gone>
bool describedAndGone(const List &described, const Gone &gone, QSet<quint32> &ids)
{
    for (const auto &device : described) {
        ids.insert(device.id_proto());
    }
    return std::none_of(gone.begin(), gone.end(), [&](quint32 id) { return ids.contains(id); });
}

// The number of devices of a family once the sample is applied
template <typename Known>
size_t deviceCount(const Known &known, const QSet<quint32> &described, const QList<quint32> &gone)
{
    QSet<quint32> after;
    for (auto it = known.keyBegin(); it != known.keyEnd(); ++it) {
        after.insert(*it);
    }
    for (const quint32 id : gone) {
        after.remove(id);
    }
    after.unite(described);
    return size_t(after.size());
}

bool devicesWithinLimits(const SampleStore &store, const v1::Devices &devices)
{
    QSet<quint32> disks;
    QSet<quint32> nets;
    QSet<quint32> gpus;
    if (!describedAndGone(devices.disks(), devices.disksGone(), disks)
        || !describedAndGone(devices.nets(), devices.netsGone(), nets)
        || !describedAndGone(devices.gpus(), devices.gpusGone(), gpus)) {
        return false;
    }
    if (devices.hasCpu()
        && (size_t(devices.cpu().online().size()) > SampleStore::MaxCpus
            || size_t(devices.cpu().caches().size()) > SampleStore::MaxCaches)) {
        return false;
    }
    for (const v1::NetInfo &net : devices.nets()) {
        if (size_t(net.addresses().size()) > SampleStore::MaxAddresses) {
            return false;
        }
    }
    return deviceCount(store.disks(), disks, devices.disksGone()) <= SampleStore::MaxDevices
           && deviceCount(store.nets(), nets, devices.netsGone()) <= SampleStore::MaxDevices
           && deviceCount(store.gpus(), gpus, devices.gpusGone()) <= SampleStore::MaxDevices;
}

bool systemWithinLimits(const v1::System &system)
{
    return size_t(system.cpuCorePermille().size()) <= SampleStore::MaxCpus
           && size_t(system.cpuCoreKernelPermille().size()) <= SampleStore::MaxCpus
           && size_t(system.cpuCoreKhz().size()) <= SampleStore::MaxCpus
           && size_t(system.disks().size()) <= SampleStore::MaxDevices
           && size_t(system.nets().size()) <= SampleStore::MaxDevices
           && size_t(system.gpus().size()) <= SampleStore::MaxDevices;
}

// The text of a record into a row, by its state; the roles that moved
void setText(ProcessRow &row, ProcessRecord &record, quint16 &mask)
{
    switch (record.text) {
    case TextState::Unchanged:
        return;
    case TextState::Present:
        assign(row.text, RowText::Present, TextRole, mask);
        assign(row.cmdline, capped(std::move(record.cmdline), SampleStore::MaxCmdline), TextRole,
               mask);
        assign(row.exe, capped(std::move(record.exe), SampleStore::MaxPath), TextRole, mask);
        assign(row.cgroup, capped(std::move(record.cgroup), SampleStore::MaxPath), TextRole, mask);
        return;
    case TextState::Pending:
    case TextState::Unavailable:
        assign(row.text,
               record.text == TextState::Pending ? RowText::Pending : RowText::Unavailable,
               TextRole, mask);
        assign(row.cmdline, QByteArray(), TextRole, mask);
        assign(row.exe, QByteArray(), TextRole, mask);
        assign(row.cgroup, QByteArray(), TextRole, mask);
        return;
    }
}
} // namespace

void SampleStore::touch(quint32 slot, quint16 roles)
{
    qint32 &at = m_changeAt[slot];
    if (at < 0) {
        at = qint32(m_update.changed.size());
        m_update.changed.push_back({slot, roles});
    } else {
        m_update.changed[size_t(at)].roles |= roles;
    }
}

bool SampleStore::apply(SampleInput &in)
{
    const size_t addedCount = in.added.size();
    const ColumnSpans &c = in.columns;
    const size_t n = c.slot.size();

    // Everything is checked before anything changes
    if (in.gone.size() > size_t(m_live) || addedCount > MaxSlots || in.changed.size() > MaxSlots) {
        return false;
    }
    // The limits count what the store holds once the sample is applied, so a renamed user or a replaced app counts once
    if (!in.users.empty()) {
        QSet<quint32> fresh;
        for (const UserEntry &user : in.users) {
            if (!m_users.contains(user.uid)) {
                fresh.insert(user.uid);
            }
        }
        if (size_t(m_users.size()) + size_t(fresh.size()) > MaxUsers) {
            return false;
        }
    }
    QSet<quint32> goneApps;
    QSet<quint32> newApps;
    if (!in.apps.empty() || !in.appsGone.empty()) {
        for (const AppEntry &app : in.apps) {
            if (app.slot == 0 || app.slot >= MaxApps) {
                return false;
            }
            newApps.insert(app.slot);
        }
        for (const quint32 slot : in.appsGone) {
            if (slot == 0 || slot >= MaxApps) {
                return false;
            }
            goneApps.insert(slot);
        }
        // slots below MaxApps are all there can be, so the apps never pass their limit
    }
    auto appLive = [&](quint32 slot) {
        return slot == 0 || newApps.contains(slot)
               || (m_apps.contains(slot) && !goneApps.contains(slot));
    };

    // The rows grow by at most one per added record, so a far slot cannot ask for memory the frame did not pay for
    const size_t limit = std::min<size_t>(m_rows.size() + addedCount, MaxSlots);
    m_marks.assign(limit, 0);
    auto liveAfter = [&](quint32 slot) {
        const quint8 marks = m_marks[slot];
        return (marks & Inserted) || (slot < m_rows.size() && m_rows[slot].live && !(marks & Gone));
    };
    for (const quint32 slot : in.gone) {
        if (slot >= m_rows.size() || !m_rows[slot].live || (m_marks[slot] & Gone)) {
            return false;
        }
        m_marks[slot] |= Gone;
    }
    quint32 highest = 0;
    for (const ProcessRecord &row : in.added) {
        if (row.slot >= limit || liveAfter(row.slot) || row.text == TextState::Unchanged
            || !appLive(row.appSlot)) {
            return false;
        }
        m_marks[row.slot] |= Inserted;
        highest = std::max(highest, row.slot);
    }
    for (const ProcessRecord &record : in.changed) {
        if (record.slot >= m_rows.size() || !liveAfter(record.slot)
            || (m_marks[record.slot] & Inserted) || !appLive(record.appSlot)) {
            return false;
        }
        const ProcessRow &row = m_rows[record.slot];
        if (row.pid != record.pid || row.startTime != record.startTime) {
            return false;
        }
        m_marks[record.slot] |= Changed;
    }
    // A process that stays names an app that is gone, unless a changed record moves it
    if (!goneApps.isEmpty()) {
        for (size_t slot = 0; slot < m_rows.size(); ++slot) {
            const ProcessRow &row = m_rows[slot];
            if (row.live && !(m_marks[slot] & (Gone | Changed)) && goneApps.contains(row.appSlot)
                && !newApps.contains(row.appSlot)) {
                return false;
            }
        }
    }
    if (!sizedFor(c.cpuPermille, n) || !sizedFor(c.privateKib, n) || !sizedFor(c.swapKib, n)
        || !sizedFor(c.threads, n) || !sizedFor(c.nice, n)
        || (!c.state.isEmpty() && size_t(c.state.size()) != n)) {
        return false;
    }
    for (const char state : c.state) {
        // char is unsigned on some architectures
        if (static_cast<unsigned char>(state) > 127) {
            return false;
        }
    }
    for (const quint32 slot : c.slot) {
        if (slot >= limit || !liveAfter(slot) || (m_marks[slot] & Seen)) {
            return false;
        }
        m_marks[slot] |= Seen;
    }
    if (in.io.present) {
        if (in.io.readBps.size() != in.io.slot.size()
            || in.io.writeBps.size() != in.io.slot.size()) {
            return false;
        }
        for (const quint32 slot : in.io.slot) {
            if (slot >= limit || !liveAfter(slot) || (m_marks[slot] & IoSeen)) {
                return false;
            }
            m_marks[slot] |= IoSeen;
        }
    }
    if (in.gpu.present) {
        if (in.gpu.busyPermille.size() != in.gpu.slot.size()) {
            return false;
        }
        for (const quint32 slot : in.gpu.slot) {
            if (slot >= limit || !liveAfter(slot) || (m_marks[slot] & GpuSeen)) {
                return false;
            }
            m_marks[slot] |= GpuSeen;
        }
    }
    if ((in.devices && !devicesWithinLimits(*this, *in.devices))
        || (in.system && !systemWithinLimits(*in.system))) {
        return false;
    }

    // Applied in the order users, apps gone, apps, gone, added, changed, columns, io, gpu, devices, system
    m_update.seq = in.seq;
    m_update.monotonicNs = in.monotonicNs;
    m_update.skipped = in.skipped;
    m_update.removed.clear();
    m_update.inserted.clear();
    m_update.changed.clear();
    m_changeAt.assign(limit, -1);
    for (UserEntry &user : in.users) {
        m_users.insert(user.uid, capped(std::move(user.name), MaxName));
    }
    for (const quint32 slot : in.appsGone) {
        m_apps.remove(slot);
    }
    for (AppEntry &app : in.apps) {
        app.info.appId = capped(std::move(app.info.appId), MaxAppText);
        app.info.desktopId = capped(std::move(app.info.desktopId), MaxAppText);
        app.info.name = capped(std::move(app.info.name), MaxAppText);
        app.info.iconName = capped(std::move(app.info.iconName), MaxAppText);
        m_apps.insert(app.slot, std::move(app.info));
    }
    for (const quint32 slot : in.gone) {
        m_rows[slot] = ProcessRow();
        --m_live;
        m_update.removed.push_back(slot);
    }
    if (addedCount != 0 && highest >= m_rows.size()) {
        m_rows.resize(highest + 1);
    }
    for (ProcessRecord &record : in.added) {
        ProcessRow &target = m_rows[record.slot];
        target = ProcessRow();
        target.live = true;
        target.pid = record.pid;
        target.startTime = record.startTime;
        target.ppid = record.ppid;
        target.uid = record.uid;
        target.kernelThread = record.kernelThread;
        target.appSlot = record.appSlot;
        target.comm = capped(std::move(record.comm), MaxComm);
        quint16 ignored = 0;
        setText(target, record, ignored);
        ++m_live;
        m_update.inserted.push_back(record.slot);
    }
    for (ProcessRecord &record : in.changed) {
        ProcessRow &row = m_rows[record.slot];
        quint16 mask = 0;
        assign(row.ppid, record.ppid, ParentRole, mask);
        assign(row.uid, record.uid, UserRole, mask);
        assign(row.appSlot, record.appSlot, AppRole, mask);
        assign(row.comm, capped(std::move(record.comm), MaxComm), NameRole, mask);
        setText(row, record, mask);
        if (mask != 0) {
            touch(record.slot, mask);
        }
    }

    const bool cpu = !c.cpuPermille.empty();
    const bool memory = !c.privateKib.empty();
    const bool swap = !c.swapKib.empty();
    const bool threads = !c.threads.empty();
    const bool state = !c.state.isEmpty();
    const bool nice = !c.nice.empty();
    for (size_t i = 0; i < n; ++i) {
        const quint32 slot = c.slot[i];
        ProcessRow &row = m_rows[slot];
        quint16 mask = 0;
        if (cpu) {
            assign(row.cpuPermille, c.cpuPermille[i], CpuRole, mask);
        }
        if (memory) {
            assign(row.privateKib, c.privateKib[i], MemoryRole, mask);
        }
        if (swap) {
            assign(row.swapKib, c.swapKib[i], SwapRole, mask);
        }
        if (threads) {
            assign(row.threads, c.threads[i], ThreadsRole, mask);
        }
        if (state) {
            assign(row.state, c.state[qsizetype(i)], StateRole, mask);
        }
        if (nice) {
            assign(row.nice, c.nice[i], NiceRole, mask);
        }
        if (mask != 0) {
            touch(slot, mask);
        }
    }
    if (in.io.present) {
        for (size_t i = 0; i < in.io.slot.size(); ++i) {
            const quint32 slot = in.io.slot[i];
            ProcessRow &row = m_rows[slot];
            quint16 mask = 0;
            assign(row.hasIo, true, quint16(IoReadRole | IoWriteRole), mask);
            assign(row.ioReadBps, in.io.readBps[i], IoReadRole, mask);
            assign(row.ioWriteBps, in.io.writeBps[i], IoWriteRole, mask);
            if (mask != 0) {
                touch(slot, mask);
            }
        }
        // A row the block does not list has no value
        for (size_t slot = 0; slot < m_rows.size(); ++slot) {
            ProcessRow &row = m_rows[slot];
            if (row.hasIo && !(m_marks[slot] & IoSeen)) {
                row.hasIo = false;
                row.ioReadBps = 0;
                row.ioWriteBps = 0;
                touch(quint32(slot), quint16(IoReadRole | IoWriteRole));
            }
        }
    }
    if (in.gpu.present) {
        for (size_t i = 0; i < in.gpu.slot.size(); ++i) {
            const quint32 slot = in.gpu.slot[i];
            ProcessRow &row = m_rows[slot];
            quint16 mask = 0;
            assign(row.hasGpu, true, GpuRole, mask);
            assign(row.gpuBusyPermille, in.gpu.busyPermille[i], GpuRole, mask);
            if (mask != 0) {
                touch(slot, mask);
            }
        }
        for (size_t slot = 0; slot < m_rows.size(); ++slot) {
            ProcessRow &row = m_rows[slot];
            if (row.hasGpu && !(m_marks[slot] & GpuSeen)) {
                row.hasGpu = false;
                row.gpuBusyPermille = 0;
                touch(quint32(slot), GpuRole);
            }
        }
    }
    if (in.devices) {
        const v1::Devices &devices = *in.devices;
        for (const quint32 id : devices.disksGone()) {
            m_disks.remove(id);
        }
        for (const quint32 id : devices.netsGone()) {
            m_nets.remove(id);
        }
        for (const quint32 id : devices.gpusGone()) {
            m_gpus.remove(id);
        }
        if (devices.hasCpu()) {
            m_cpu = cappedCpu(devices.cpu());
        }
        for (const v1::DiskInfo &disk : devices.disks()) {
            m_disks.insert(disk.id_proto(), cappedDisk(disk));
        }
        for (const v1::NetInfo &net : devices.nets()) {
            m_nets.insert(net.id_proto(), cappedNet(net));
        }
        for (const v1::GpuInfo &gpu : devices.gpus()) {
            m_gpus.insert(gpu.id_proto(), cappedGpu(gpu));
        }
    }
    if (in.system) {
        m_system = std::move(*in.system);
    }
    return true;
}

} // namespace kensa
