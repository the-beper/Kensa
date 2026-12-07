// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/SystemTotals.h"

#include "core/HostLauncher.h"
#include "protocol/SampleStore.h"

#include <algorithm>
#include <limits>

SystemTotals::SystemTotals(HostLauncher *launcher, QObject *parent)
    : QObject(parent), m_launcher(launcher)
{
    connect(launcher, &HostLauncher::sampleApplied, this, &SystemTotals::refresh);
    connect(launcher, &HostLauncher::statusChanged, this, &SystemTotals::refresh);
    refresh();
}

void SystemTotals::refresh()
{
    bool known = false;
    int cpuPermille = 0;
    qint64 used = 0;
    qint64 total = 0;
    const HostLauncher::State state = m_launcher->state();
    if (state == HostLauncher::State::Host || state == HostLauncher::State::Sandboxed) {
        const kensa::v1::System &system = m_launcher->store().system();
        // The helper is a peer: a total past what bytes in a qint64 can hold is cut there
        const quint64 totalKib = std::min<quint64>(
            system.memory().totalKib(), quint64(std::numeric_limits<qint64>::max()) / 1024);
        // Until the first sample with a system part the store holds the default, which has no memory
        if (totalKib > 0) {
            known = true;
            cpuPermille = int(std::min<quint32>(system.cpuTotalPermille(), 1000));
            const quint64 availableKib =
                std::min<quint64>(system.memory().availableKib(), totalKib);
            total = qint64(totalKib * 1024);
            used = qint64((totalKib - availableKib) * 1024);
        }
    }
    if (known == m_known && cpuPermille == m_cpuPermille && used == m_memoryUsedBytes
        && total == m_memoryTotalBytes)
        return;
    m_known = known;
    m_cpuPermille = cpuPermille;
    m_memoryUsedBytes = used;
    m_memoryTotalBytes = total;
    Q_EMIT changed();
}
