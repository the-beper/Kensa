// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/ProcessStore.h"

#include <algorithm>

ProcessUpdate ProcessStore::apply(const ProcessSample &sample)
{
    ProcessUpdate update;
    const auto remove = [&](quint32 slot) {
        m_rows[slot].live = false;
        --m_live;
        update.removed.push_back(slot);
    };
    for (const quint32 slot : sample.gone) {
        if (isLive(slot))
            remove(slot);
    }

    for (const NewProcess &process : sample.added) {
        if (process.slot >= MaxSlots)
            continue;
        if (process.slot >= m_rows.size())
            m_rows.resize(process.slot + 1);
        Row &row = m_rows[process.slot];
        // A slot that is still live is taken by another process: the old one goes first
        if (row.live)
            remove(process.slot);
        ++m_live;
        row.live = true;
        row.process = process;
        row.values =
            process.slot < sample.values.size() ? sample.values[process.slot] : ProcessValues{};
        update.inserted.push_back({process, row.values});
    }

    // A birth took its values above, so it compares equal here
    const size_t limit = std::min(m_rows.size(), sample.values.size());
    for (size_t slot = 0; slot < limit; ++slot) {
        Row &row = m_rows[slot];
        const ProcessValues &now = sample.values[slot];
        if (!row.live || row.values == now)
            continue;
        quint8 mask = 0;
        if (row.values.cpu != now.cpu)
            mask |= CpuChanged;
        if (row.values.memory != now.memory)
            mask |= MemoryChanged;
        if (row.values.disk != now.disk)
            mask |= DiskChanged;
        row.values = now;
        update.changed.push_back({static_cast<quint32>(slot), mask, now});
    }
    return update;
}
