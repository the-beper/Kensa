// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/HistoryStore.h"

#include <algorithm>
#include <cmath>
#include <limits>

HistoryStore::HistoryStore(QObject *parent) : QObject(parent) {}

void HistoryStore::Ring::push(float value)
{
    if (data.empty())
        return;
    data[static_cast<size_t>(head)] = value;
    head = (head + 1) % static_cast<int>(data.size());
    size = std::min(size + 1, static_cast<int>(data.size()));
    ++version;
}

void HistoryStore::setSeriesCount(int count)
{
    count = std::max(count, 0);
    if (count == seriesCount())
        return;
    const size_t before = m_series.size();
    m_series.resize(static_cast<size_t>(count));
    for (size_t i = before; i < m_series.size(); ++i)
        m_series[i].data.assign(static_cast<size_t>(m_capacity), 0.0f);
    Q_EMIT seriesCountChanged();
    Q_EMIT changed();
}

void HistoryStore::setCapacity(int capacity)
{
    capacity = std::max(capacity, 1);
    if (capacity == m_capacity)
        return;
    for (Ring &ring : m_series) {
        std::vector<float> data(static_cast<size_t>(capacity), 0.0f);
        const int keep = std::min(ring.size, capacity);
        const int cap = static_cast<int>(ring.data.size());
        for (int i = 0; i < keep; ++i)
            data[static_cast<size_t>(keep - 1 - i)] =
                ring.data[static_cast<size_t>((ring.head - 1 - i + cap) % cap)];
        ring.data = std::move(data);
        ring.size = keep;
        ring.head = keep % capacity;
        ++ring.version;
    }
    m_capacity = capacity;
    Q_EMIT capacityChanged();
    Q_EMIT changed();
}

void HistoryStore::pushTick(std::span<const float> values)
{
    // A series the span leaves out gets NaN, so that it stays in step with the others and its line breaks
    constexpr float none = std::numeric_limits<float>::quiet_NaN();
    for (size_t i = 0; i < m_series.size(); ++i)
        m_series[i].push(i < values.size() ? values[i] : none);
    Q_EMIT changed();
}

void HistoryStore::push(int series, float value)
{
    if (series < 0 || series >= seriesCount())
        return;
    m_series[static_cast<size_t>(series)].push(value);
    Q_EMIT changed();
}

int HistoryStore::size(int series) const
{
    return series >= 0 && series < seriesCount() ? m_series[static_cast<size_t>(series)].size : 0;
}

quint64 HistoryStore::version(int series) const
{
    return series >= 0 && series < seriesCount() ? m_series[static_cast<size_t>(series)].version
                                                 : 0;
}

int HistoryStore::copyWindow(int series, int count, float *out) const
{
    if (series < 0 || series >= seriesCount() || count <= 0)
        return 0;
    const Ring &ring = m_series[static_cast<size_t>(series)];
    const int real = std::min(count, ring.size);
    const int missing = count - real;
    std::fill_n(out, missing, std::numeric_limits<float>::quiet_NaN());
    const int cap = static_cast<int>(ring.data.size());
    // The oldest wanted sample, then up to the end of the ring buffer and from its start
    const int start = (ring.head - real + cap) % cap;
    const int first = std::min(real, cap - start);
    std::copy_n(ring.data.begin() + start, first, out + missing);
    std::copy_n(ring.data.begin(), real - first, out + missing + first);
    return real;
}
