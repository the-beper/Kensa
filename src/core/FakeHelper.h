// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/AppTreeModel.h"
#include "core/HistoryStore.h"
#include "core/ProcessStore.h"

#include <QObject>
#include <QRandomGenerator>
#include <QTimer>
#include <QtQml/qqmlregistration.h>

#include <memory>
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

class FakeHelper : public QObject {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool running READ running WRITE setRunning NOTIFY runningChanged)
    // Milliseconds between samples
    Q_PROPERTY(int interval READ interval WRITE setInterval NOTIFY intervalChanged)
    // Processes and cores to produce: set them before the helper runs
    Q_PROPERTY(int processCount READ processCount WRITE setProcessCount NOTIFY processCountChanged)
    Q_PROPERTY(int coreCount READ coreCount WRITE setCoreCount NOTIFY coreCountChanged)
    Q_PROPERTY(uint seed READ seed WRITE setSeed NOTIFY seedChanged)
    Q_PROPERTY(AppTreeModel *model READ model WRITE setModel NOTIFY modelChanged)
    Q_PROPERTY(HistoryStore *history READ history WRITE setHistory NOTIFY historyChanged)
    // Microseconds the last sample took in the store and the model
    Q_PROPERTY(qint64 lastApplyMicroseconds READ lastApplyMicroseconds NOTIFY ticked)

  public:
    explicit FakeHelper(QObject *parent = nullptr);

    bool running() const { return m_timer.isActive(); }
    void setRunning(bool running);
    int interval() const { return m_timer.interval(); }
    void setInterval(int interval);
    int processCount() const { return m_processCount; }
    void setProcessCount(int count);
    int coreCount() const { return m_coreCount; }
    void setCoreCount(int count);
    uint seed() const { return m_seed; }
    void setSeed(uint seed);
    AppTreeModel *model() const { return m_model; }
    void setModel(AppTreeModel *model);
    HistoryStore *history() const { return m_history; }
    void setHistory(HistoryStore *history);
    qint64 lastApplyMicroseconds() const { return m_lastApply; }

    // One sample now, as the timer does
    Q_INVOKABLE void tick();

  Q_SIGNALS:
    void runningChanged();
    void intervalChanged();
    void processCountChanged();
    void coreCountChanged();
    void seedChanged();
    void modelChanged();
    void historyChanged();
    void ticked();

  private:
    void restart();

    QTimer m_timer;
    int m_processCount = 1000;
    int m_coreCount = 0;
    uint m_seed = 1;
    AppTreeModel *m_model = nullptr;
    HistoryStore *m_history = nullptr;
    std::unique_ptr<FakeProcessSource> m_source;
    ProcessStore m_store;
    // The load of each core, a random walk with now and then a spike
    std::vector<float> m_cores;
    std::vector<float> m_targets;
    QRandomGenerator m_coreRandom;
    qint64 m_lastApply = 0;
};
