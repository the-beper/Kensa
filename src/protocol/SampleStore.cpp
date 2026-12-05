// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "protocol/SampleStore.h"

namespace kensa {

namespace {
// Sets a field and its role bit when the value differs
template <typename T> void assign(T &field, T value, ColumnRole role, quint16 &mask)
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
} // namespace

void SampleStore::begin(uint64_t seq, uint64_t monotonicNs, quint32 skipped)
{
    m_update.seq = seq;
    m_update.monotonicNs = monotonicNs;
    m_update.skipped = skipped;
    m_update.removed.clear();
    m_update.inserted.clear();
    m_update.changed.clear();
    m_update.ignored = 0;
}

bool SampleStore::remove(quint32 slot)
{
    if (slot >= m_rows.size() || !m_rows[slot].live) {
        return false;
    }
    m_rows[slot] = ProcessRow();
    --m_live;
    m_update.removed.push_back(slot);
    return true;
}

bool SampleStore::insert(NewRow &&row)
{
    if (row.slot >= MaxSlots) {
        return false;
    }
    if (row.slot >= m_rows.size()) {
        m_rows.resize(row.slot + 1);
    }
    ProcessRow &target = m_rows[row.slot];
    if (!target.live) {
        ++m_live;
    }
    target = ProcessRow();
    target.live = true;
    target.pid = row.pid;
    target.startTime = row.startTime;
    target.ppid = row.ppid;
    target.uid = row.uid;
    target.kernelThread = row.kernelThread;
    target.appSlot = row.appSlot;
    target.comm = std::move(row.comm);
    target.cmdline = std::move(row.cmdline);
    target.exe = std::move(row.exe);
    target.cgroup = std::move(row.cgroup);
    m_update.inserted.push_back(row.slot);
    return true;
}

void SampleStore::setUser(quint32 uid, QByteArray name)
{
    m_users.insert(uid, std::move(name));
}

void SampleStore::setApp(quint32 slot, AppInfo &&app)
{
    m_apps.insert(slot, std::move(app));
}

void SampleStore::setSystem(SystemCounters &&system)
{
    m_system = std::move(system);
}

bool SampleStore::applyColumns(const ColumnSpans &c)
{
    const size_t n = c.slot.size();
    if (!sizedFor(c.cpuPermille, n) || !sizedFor(c.rssKib, n) || !sizedFor(c.swapKib, n)
        || !sizedFor(c.ioReadBps, n) || !sizedFor(c.ioWriteBps, n) || !sizedFor(c.threads, n)
        || !sizedFor(c.nice, n) || !sizedFor(c.gpuEngineNs, n)
        || (!c.state.isEmpty() && size_t(c.state.size()) != n)) {
        return false;
    }
    const bool cpu = !c.cpuPermille.empty();
    const bool rss = !c.rssKib.empty();
    const bool swap = !c.swapKib.empty();
    const bool ioRead = !c.ioReadBps.empty();
    const bool ioWrite = !c.ioWriteBps.empty();
    const bool threads = !c.threads.empty();
    const bool state = !c.state.isEmpty();
    const bool nice = !c.nice.empty();
    const bool gpu = !c.gpuEngineNs.empty();
    for (size_t i = 0; i < n; ++i) {
        const quint32 slot = c.slot[i];
        if (slot >= m_rows.size() || !m_rows[slot].live) {
            ++m_update.ignored;
            continue;
        }
        ProcessRow &row = m_rows[slot];
        quint16 mask = 0;
        if (cpu) {
            assign(row.cpuPermille, c.cpuPermille[i], CpuRole, mask);
        }
        if (rss) {
            assign(row.rssKib, c.rssKib[i], MemoryRole, mask);
        }
        if (swap) {
            assign(row.swapKib, c.swapKib[i], SwapRole, mask);
        }
        if (ioRead) {
            assign(row.ioReadBps, c.ioReadBps[i], IoReadRole, mask);
        }
        if (ioWrite) {
            assign(row.ioWriteBps, c.ioWriteBps[i], IoWriteRole, mask);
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
        if (gpu) {
            assign(row.gpuEngineNs, c.gpuEngineNs[i], GpuRole, mask);
        }
        if (mask != 0) {
            m_update.changed.push_back({slot, mask});
        }
    }
    return true;
}

} // namespace kensa
