// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "protocol/SampleStore.h"

#include <algorithm>

namespace kensa {

namespace {
enum Mark : quint8 {
    Gone = 1,
    Inserted = 2,
    Seen = 4,
};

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

QByteArray capped(QByteArray text, qsizetype length)
{
    if (text.size() > length) {
        text.truncate(length);
    }
    return text;
}
} // namespace

bool SampleStore::apply(SampleInput &in)
{
    const size_t newCount = in.news.size();
    const ColumnSpans &c = in.columns;
    const size_t n = c.slot.size();

    // Everything is checked before anything changes
    if (in.gone.size() > size_t(m_live) || newCount > MaxSlots
        || m_users.size() + in.users.size() > MaxUsers
        || m_apps.size() + in.apps.size() > MaxApps) {
        return false;
    }
    for (const AppEntry &app : in.apps) {
        if (app.slot == 0 || app.slot >= MaxApps) {
            return false;
        }
    }
    // The rows grow by at most one per new row, so a far slot cannot ask for memory the frame did not pay for
    const size_t limit = std::min<size_t>(m_rows.size() + newCount, MaxSlots);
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
    for (const NewRow &row : in.news) {
        if (row.slot >= limit || liveAfter(row.slot)) {
            return false;
        }
        m_marks[row.slot] |= Inserted;
        highest = std::max(highest, row.slot);
    }
    if (!sizedFor(c.cpuPermille, n) || !sizedFor(c.rssKib, n) || !sizedFor(c.swapKib, n)
        || !sizedFor(c.ioReadBps, n) || !sizedFor(c.ioWriteBps, n) || !sizedFor(c.threads, n)
        || !sizedFor(c.nice, n) || !sizedFor(c.gpuEngineNs, n)
        || (!c.state.isEmpty() && size_t(c.state.size()) != n)) {
        return false;
    }
    for (const char state : c.state) {
        if (state < 0) {
            return false;
        }
    }
    for (const quint32 slot : c.slot) {
        if (slot >= limit || !liveAfter(slot) || (m_marks[slot] & Seen)) {
            return false;
        }
        m_marks[slot] |= Seen;
    }

    m_update.seq = in.seq;
    m_update.monotonicNs = in.monotonicNs;
    m_update.skipped = in.skipped;
    m_update.removed.clear();
    m_update.inserted.clear();
    m_update.changed.clear();
    for (UserEntry &user : in.users) {
        m_users.insert(user.uid, capped(std::move(user.name), MaxName));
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
    if (newCount != 0 && highest >= m_rows.size()) {
        m_rows.resize(highest + 1);
    }
    for (NewRow &row : in.news) {
        ProcessRow &target = m_rows[row.slot];
        target = ProcessRow();
        target.live = true;
        target.pid = row.pid;
        target.startTime = row.startTime;
        target.ppid = row.ppid;
        target.uid = row.uid;
        target.kernelThread = row.kernelThread;
        target.appSlot = row.appSlot;
        target.comm = capped(std::move(row.comm), MaxComm);
        target.cmdline = capped(std::move(row.cmdline), MaxCmdline);
        target.exe = capped(std::move(row.exe), MaxPath);
        target.cgroup = capped(std::move(row.cgroup), MaxPath);
        ++m_live;
        m_update.inserted.push_back(row.slot);
    }
    if (in.system) {
        m_system = std::move(*in.system);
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
