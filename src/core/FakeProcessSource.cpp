// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/FakeProcessSource.h"

#include <QStringList>

#include <algorithm>

namespace {
const QStringList kAppNames = {
    QStringLiteral("Firefox"),     QStringLiteral("Dolphin"),   QStringLiteral("Konsole"),
    QStringLiteral("Kate"),        QStringLiteral("Okular"),    QStringLiteral("Spectacle"),
    QStringLiteral("Thunderbird"), QStringLiteral("Signal"),    QStringLiteral("Steam"),
    QStringLiteral("LibreOffice"), QStringLiteral("GIMP"),      QStringLiteral("Krita"),
    QStringLiteral("Kdenlive"),    QStringLiteral("VLC"),       QStringLiteral("Telegram"),
    QStringLiteral("Obsidian"),    QStringLiteral("Blender"),   QStringLiteral("OBS Studio"),
    QStringLiteral("Inkscape"),    QStringLiteral("Gwenview"),  QStringLiteral("Elisa"),
    QStringLiteral("Discover"),    QStringLiteral("KeePassXC"), QStringLiteral("Zotero"),
};
const QStringList kBackgroundNames = {
    QStringLiteral("pipewire"),    QStringLiteral("wireplumber"),
    QStringLiteral("dbus-daemon"), QStringLiteral("kded6"),
    QStringLiteral("baloo_file"),  QStringLiteral("kglobalacceld"),
    QStringLiteral("gvfsd"),       QStringLiteral("xdg-desktop-portal"),
    QStringLiteral("ssh-agent"),   QStringLiteral("kactivitymanagerd"),
};
const QStringList kSystemNames = {
    QStringLiteral("systemd"),       QStringLiteral("systemd-journald"),
    QStringLiteral("systemd-udevd"), QStringLiteral("NetworkManager"),
    QStringLiteral("polkitd"),       QStringLiteral("sshd"),
    QStringLiteral("cron"),          QStringLiteral("rtkit-daemon"),
    QStringLiteral("kworker"),       QStringLiteral("ksoftirqd"),
};
constexpr quint64 kMiB = 1024 * 1024;
} // namespace

FakeProcessSource::FakeProcessSource(int processCount, quint32 seed)
    : m_random(seed), m_target(std::max(processCount, 1))
{
}

quint32 FakeProcessSource::allocateSlot()
{
    if (!m_free.empty()) {
        const quint32 slot = m_free.back();
        m_free.pop_back();
        return slot;
    }
    m_entries.emplace_back();
    return static_cast<quint32>(m_entries.size() - 1);
}

NewProcess FakeProcessSource::birth(ProcessGroup group, const QString &app)
{
    const quint32 slot = allocateSlot();
    Entry &entry = m_entries[slot];
    entry = Entry();
    entry.live = true;
    NewProcess &process = entry.process;
    process.slot = slot;
    process.pid = m_nextPid;
    m_nextPid += 1 + static_cast<qint32>(m_random.bounded(3));
    process.startTime = static_cast<quint64>(process.pid) * 100;
    process.group = group;
    process.app = app;
    switch (group) {
    case ProcessGroup::Apps:
        process.name = app.toLower().replace(QLatin1Char(' '), QLatin1Char('-'))
                       + (m_random.bounded(4) == 0 ? QStringLiteral("-helper") : QString());
        entry.values.memory = (20 + m_random.bounded(500)) * kMiB;
        break;
    case ProcessGroup::Background:
        process.name = kBackgroundNames.at(m_random.bounded(kBackgroundNames.size()));
        entry.values.memory = (2 + m_random.bounded(80)) * kMiB;
        break;
    case ProcessGroup::System: {
        const QString name = kSystemNames.at(m_random.bounded(kSystemNames.size()));
        process.name =
            name == QLatin1String("kworker")
                ? QStringLiteral("kworker/%1:%2").arg(m_random.bounded(16)).arg(m_random.bounded(9))
                : name;
        entry.values.memory =
            name == QLatin1String("kworker") ? 0 : (1 + m_random.bounded(40)) * kMiB;
        break;
    }
    }
    if (m_random.bounded(5) == 0)
        entry.busy = static_cast<float>(0.1 + m_random.generateDouble() * 5);
    return process;
}

void FakeProcessSource::kill(quint32 slot, std::vector<quint32> &gone)
{
    Entry &entry = m_entries[slot];
    entry.live = false;
    entry.values = {};
    m_free.push_back(slot);
    gone.push_back(slot);
}

ProcessSample FakeProcessSource::next()
{
    ProcessSample sample;
    const auto startApp = [&] {
        QString name;
        for (const QString &candidate : kAppNames) {
            if (std::find(m_apps.begin(), m_apps.end(), candidate) == m_apps.end()) {
                name = candidate;
                break;
            }
        }
        if (name.isEmpty())
            name = QStringLiteral("App %1").arg(++m_nextApp);
        m_apps.push_back(name);
        const int count = 3 + static_cast<int>(m_random.bounded(10));
        for (int i = 0; i < count; ++i)
            sample.added.push_back(birth(ProcessGroup::Apps, name));
    };
    const auto live = [&] {
        return std::count_if(m_entries.begin(), m_entries.end(),
                             [](const Entry &entry) { return entry.live; });
    };

    if (!m_started) {
        m_started = true;
        while (live() < m_target / 4)
            startApp();
        while (live() < m_target / 4 + m_target / 5)
            sample.added.push_back(birth(ProcessGroup::Background, QString()));
        while (live() < m_target)
            sample.added.push_back(birth(ProcessGroup::System, QString()));
    } else {
        // About one process in 125 dies each tick; now and then a whole app closes and another opens
        for (quint32 slot = 0; slot < m_entries.size(); ++slot) {
            if (m_entries[slot].live && m_random.bounded(125) == 0)
                kill(slot, sample.gone);
        }
        if (m_random.bounded(20) == 0 && !m_apps.empty()) {
            const QString closing =
                m_apps.at(m_random.bounded(static_cast<quint32>(m_apps.size())));
            for (quint32 slot = 0; slot < m_entries.size(); ++slot) {
                if (m_entries[slot].live && m_entries[slot].process.app == closing)
                    kill(slot, sample.gone);
            }
            m_apps.erase(std::find(m_apps.begin(), m_apps.end(), closing));
            startApp();
        }
        while (live() < m_target) {
            const quint32 pick = m_random.bounded(100);
            if (pick < 25 && !m_apps.empty())
                sample.added.push_back(
                    birth(ProcessGroup::Apps,
                          m_apps.at(m_random.bounded(static_cast<quint32>(m_apps.size())))));
            else if (pick < 45)
                sample.added.push_back(birth(ProcessGroup::Background, QString()));
            else
                sample.added.push_back(birth(ProcessGroup::System, QString()));
        }
    }

    // Values: a busy process moves every tick, a sleeping one now and then wakes up
    sample.values.assign(m_entries.size(), {});
    for (size_t slot = 0; slot < m_entries.size(); ++slot) {
        Entry &entry = m_entries[slot];
        if (!entry.live)
            continue;
        if (entry.busy > 0) {
            entry.values.cpu =
                entry.busy * static_cast<float>(0.3 + m_random.generateDouble() * 1.4);
            if (m_random.bounded(30) == 0)
                entry.busy = 0;
        } else {
            entry.values.cpu = 0;
            if (m_random.bounded(50) == 0)
                entry.busy = static_cast<float>(0.1 + m_random.generateDouble() * 6);
        }
        if (entry.values.memory > 0 && m_random.bounded(8) == 0) {
            const quint64 step = m_random.bounded(512 * 1024);
            entry.values.memory = m_random.bounded(2)
                                      ? entry.values.memory + step
                                      : entry.values.memory - std::min(step, entry.values.memory);
        }
        entry.values.disk = m_random.bounded(60) == 0
                                ? static_cast<float>(m_random.generateDouble() * 5 * kMiB)
                                : 0;
        sample.values[slot] = entry.values;
    }
    return sample;
}
