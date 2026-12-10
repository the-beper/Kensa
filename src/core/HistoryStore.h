// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QObject>

#include <span>
#include <vector>

// One ring of floats per series (a core, a disk, an interface), as many samples as the longest history asks for. All series of a tick are pushed together, so one signal per tick tells a graph to redraw
class HistoryStore : public QObject {
    Q_OBJECT
    Q_PROPERTY(int seriesCount READ seriesCount WRITE setSeriesCount NOTIFY seriesCountChanged)
    Q_PROPERTY(int capacity READ capacity WRITE setCapacity NOTIFY capacityChanged)

  public:
    explicit HistoryStore(QObject *parent = nullptr);

    int seriesCount() const { return static_cast<int>(m_series.size()); }
    // Series are added or dropped at the end; a new one starts empty
    void setSeriesCount(int count);
    // Samples a ring keeps; a smaller capacity keeps the newest ones
    int capacity() const { return m_capacity; }
    void setCapacity(int capacity);

    // One value per series for one tick, in series order, and one changed() for the whole tick. A series beyond the span gets NaN, a value beyond the series is dropped
    void pushTick(std::span<const float> values);
    void push(int series, float value);

    int size(int series) const;
    // The newest `count` samples of a series, oldest first. Where the ring holds fewer, the leading entries are NaN. Returns how many entries are real
    int copyWindow(int series, int count, float *out) const;
    // Counts the pushes of a series, so that a reader can tell a series that did not change
    quint64 version(int series) const;

  Q_SIGNALS:
    void changed();
    void seriesCountChanged();
    void capacityChanged();

  private:
    struct Ring {
        std::vector<float> data;
        int head = 0;
        int size = 0;
        quint64 version = 0;
        void push(float value);
    };

    std::vector<Ring> m_series;
    int m_capacity = 3600;
};
