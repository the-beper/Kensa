// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The processor and memory totals of the current helper's last sample, for the start page
#pragma once

#include <QObject>
#include <QtGlobal>

class HostLauncher;

class SystemTotals : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool known READ known NOTIFY changed)
    Q_PROPERTY(int cpuPermille READ cpuPermille NOTIFY changed)
    Q_PROPERTY(qint64 memoryUsedBytes READ memoryUsedBytes NOTIFY changed)
    Q_PROPERTY(qint64 memoryTotalBytes READ memoryTotalBytes NOTIFY changed)

  public:
    explicit SystemTotals(HostLauncher *launcher, QObject *parent = nullptr);

    // True while a helper serves and its samples carry a system part
    bool known() const { return m_known; }
    int cpuPermille() const { return m_cpuPermille; }
    qint64 memoryUsedBytes() const { return m_memoryUsedBytes; }
    qint64 memoryTotalBytes() const { return m_memoryTotalBytes; }

  Q_SIGNALS:
    void changed();

  private:
    void refresh();

    HostLauncher *m_launcher;
    bool m_known = false;
    int m_cpuPermille = 0;
    qint64 m_memoryUsedBytes = 0;
    qint64 m_memoryTotalBytes = 0;
};
