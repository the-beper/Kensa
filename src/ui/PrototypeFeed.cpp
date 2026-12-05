// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/PrototypeFeed.h"

#include <QElapsedTimer>

#include <algorithm>

PrototypeFeed::PrototypeFeed(QObject *parent) : QObject(parent)
{
    m_timer.setInterval(1000);
    connect(&m_timer, &QTimer::timeout, this, &PrototypeFeed::tick);
}

void PrototypeFeed::setRunning(bool running)
{
    if (running == m_timer.isActive())
        return;
    if (running) {
        m_timer.start();
        // The first sample does not wait a whole interval
        QMetaObject::invokeMethod(this, &PrototypeFeed::tick, Qt::QueuedConnection);
    } else {
        m_timer.stop();
    }
    Q_EMIT runningChanged();
}

void PrototypeFeed::setInterval(int interval)
{
    interval = std::max(interval, 1);
    if (interval == m_timer.interval())
        return;
    m_timer.setInterval(interval);
    Q_EMIT intervalChanged();
}

void PrototypeFeed::setProcessCount(int count)
{
    if (count == m_processCount)
        return;
    m_processCount = count;
    m_source.reset();
    Q_EMIT processCountChanged();
}

void PrototypeFeed::setCoreCount(int count)
{
    if (count == m_coreCount)
        return;
    m_coreCount = std::max(count, 0);
    Q_EMIT coreCountChanged();
}

void PrototypeFeed::setSeed(uint seed)
{
    if (seed == m_seed)
        return;
    m_seed = seed;
    m_source.reset();
    Q_EMIT seedChanged();
}

void PrototypeFeed::setModel(AppTreeModel *model)
{
    if (model == m_model)
        return;
    m_model = model;
    Q_EMIT modelChanged();
}

void PrototypeFeed::setHistory(HistoryStore *history)
{
    if (history == m_history)
        return;
    m_history = history;
    Q_EMIT historyChanged();
}

void PrototypeFeed::tick()
{
    if (m_model && m_processCount > 0) {
        if (!m_source)
            m_source = std::make_unique<FakeProcessSource>(m_processCount, m_seed);
        const ProcessSample sample = m_source->next();
        QElapsedTimer timer;
        timer.start();
        m_model->apply(m_store.apply(sample));
        m_lastApply = timer.nsecsElapsed() / 1000;
    }
    if (m_history && m_coreCount > 0) {
        if (m_history->seriesCount() != m_coreCount)
            m_history->setSeriesCount(m_coreCount);
        if (m_cores.size() != static_cast<size_t>(m_coreCount)) {
            m_coreRandom.seed(m_seed);
            m_cores.assign(static_cast<size_t>(m_coreCount), 0.1f);
            m_targets.assign(static_cast<size_t>(m_coreCount), 0.1f);
        }
        for (size_t core = 0; core < m_cores.size(); ++core) {
            if (m_coreRandom.bounded(25) == 0)
                m_targets[core] = static_cast<float>(0.02 + m_coreRandom.generateDouble() * 0.93);
            const float noise = static_cast<float>(m_coreRandom.generateDouble() - 0.5) * 0.12f;
            m_cores[core] = std::clamp(
                m_cores[core] + (m_targets[core] - m_cores[core]) * 0.35f + noise, 0.0f, 1.0f);
        }
        m_history->pushTick(m_cores);
    }
    Q_EMIT ticked();
}
