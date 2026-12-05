// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The process rows as the interface keeps them: a vector indexed by slot with the static fields and the last values. The structs below are the whole input and output of the store, plain C++ without Qt Quick or the protocol
#pragma once

#include <QString>
#include <QtGlobal>

#include <vector>

enum class ProcessGroup : quint8 { Apps, Background, System };

// What a process is, sent once when its slot is first used
struct NewProcess {
    quint32 slot = 0;
    qint32 pid = 0;
    quint64 startTime = 0;
    QString name;
    ProcessGroup group = ProcessGroup::System;
    // Names the app of a process in the Apps group; empty in the other groups
    QString app;
};

struct ProcessValues {
    // Percent of the whole machine
    float cpu = 0;
    quint64 memory = 0;
    // Bytes per second
    float disk = 0;

    bool operator==(const ProcessValues &) const = default;
};

// One sample from the helper: the processes that appeared, the slots that went away, and the values of every slot, indexed by slot (a dead slot has zeros)
struct ProcessSample {
    std::vector<NewProcess> added;
    std::vector<quint32> gone;
    std::vector<ProcessValues> values;
};

enum ProcessValueBit : quint8 { CpuChanged = 1, MemoryChanged = 2, DiskChanged = 4 };

// What one sample changed, ready to apply on the GUI thread: removed slots first, then inserted ones, then the changed values
struct ProcessUpdate {
    struct Inserted {
        NewProcess process;
        ProcessValues values;
    };
    struct Changed {
        quint32 slot = 0;
        quint8 mask = 0;
        ProcessValues values;
    };
    std::vector<quint32> removed;
    std::vector<Inserted> inserted;
    std::vector<Changed> changed;

    bool isEmpty() const { return removed.empty() && inserted.empty() && changed.empty(); }
};

class ProcessStore {
  public:
    // The most slots a store holds, as in the protocol's sample store: a slot at or above it is ignored
    static constexpr quint32 MaxSlots = 65536;

    ProcessStore() = default;

    ProcessUpdate apply(const ProcessSample &sample);

    qsizetype liveCount() const { return m_live; }
    bool isLive(quint32 slot) const { return slot < m_rows.size() && m_rows[slot].live; }
    const NewProcess &process(quint32 slot) const { return m_rows[slot].process; }
    const ProcessValues &values(quint32 slot) const { return m_rows[slot].values; }
    quint32 slotCount() const { return static_cast<quint32>(m_rows.size()); }

  private:
    struct Row {
        NewProcess process;
        ProcessValues values;
        bool live = false;
    };
    std::vector<Row> m_rows;
    qsizetype m_live = 0;
};
