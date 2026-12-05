// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/ProcessStore.h"

#include <QRandomGenerator>

#include <vector>

// A stand-in for the helper that needs no host: about 1,000 processes in the three groups with births and deaths (whole apps included), and per-core load values, one sample per tick. It is deterministic for a seed, so tests and benchmarks repeat
class FakeProcessSource {
  public:
    explicit FakeProcessSource(int processCount = 1000, quint32 seed = 1);

    ProcessSample next();

  private:
    struct Entry {
        bool live = false;
        // Share of the machine's CPU while busy, zero for a process that sleeps
        float busy = 0;
        ProcessValues values;
        NewProcess process;
    };

    quint32 allocateSlot();
    NewProcess birth(ProcessGroup group, const QString &app);
    void kill(quint32 slot, std::vector<quint32> &gone);

    QRandomGenerator m_random;
    int m_target;
    std::vector<Entry> m_entries;
    std::vector<quint32> m_free;
    qint32 m_nextPid = 1000;
    int m_nextApp = 0;
    std::vector<QString> m_apps;
    bool m_started = false;
};
