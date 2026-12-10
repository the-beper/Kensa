// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/HostLauncher.h"

#include "core/FlatpakInfo.h"
#include "core/HelperRun.h"
#include "core/HostCall.h"

#include <QFileInfo>
#include <QMetaEnum>

#include <algorithm>
#include <utility>

#include "protocol/SampleStore.h"

// Debug messages of this category are off unless a rule such as QT_LOGGING_RULES=kensa.*=true turns them on
Q_LOGGING_CATEGORY(lcHost, "kensa.core.host", QtInfoMsg)

namespace {
const char *failureName(HostLauncher::Failure failure)
{
    return QMetaEnum::fromType<HostLauncher::Failure>().valueToKey(int(failure));
}
} // namespace

HostLauncher::Config HostLauncher::Config::forThisProcess()
{
    return forThisProcess(Config().flatpakInfo);
}

HostLauncher::Config HostLauncher::Config::forThisProcess(const QString &flatpakInfo)
{
    Config config;
    config.flatpakInfo = flatpakInfo;
    config.helperPath = QStringLiteral(KENSA_HELPER_PATH);
    // The variables are for a development build: in a sandbox it would name a file to run on the host
    if (!QFileInfo::exists(config.flatpakInfo)) {
        const QString named = qEnvironmentVariable("KENSA_HELPER");
        if (!named.isEmpty())
            config.helperPath = named;
        // The helper takes an absolute path only
        if (const QString root = qEnvironmentVariable("KENSA_HELPER_ROOT"); !root.isEmpty())
            config.helperRoot = QFileInfo(root).absoluteFilePath();
    }
    return config;
}

HostLauncher::HostLauncher(const Config &config, QObject *parent)
    : QObject(parent), m_config(config)
{
    m_clock.start();
    for (QTimer *timer : {&m_restartTimer, &m_probeTimer})
        timer->setSingleShot(true);
    connect(&m_restartTimer, &QTimer::timeout, this, &HostLauncher::beginAttempt);
    connect(&m_probeTimer, &QTimer::timeout, this, &HostLauncher::startProbe);
}

HostLauncher::~HostLauncher()
{
    // The runs are children of the launcher, and each one ends its own process
    cancelProbe();
    teardown();
}

bool HostLauncher::canRetry() const
{
    // Neither a removed grant nor an updated app is fixed by trying again: both need a new start of the app (an override applies from then)
    return m_failure != Failure::None && m_failure != Failure::NoGrant
           && m_failure != Failure::VersionMismatch
           && (m_state == State::Sandboxed || m_state == State::Unavailable);
}

std::optional<kensa::v1::Hello> HostLauncher::hello() const
{
    return m_current ? m_current->hello() : std::nullopt;
}

const kensa::SampleStore &HostLauncher::store() const
{
    static const kensa::SampleStore none;
    return m_current ? m_current->store() : none;
}

uint HostLauncher::hostPid() const
{
    return m_current ? m_current->hostPid() : 0;
}

HelperClient *HostLauncher::client() const
{
    return m_current ? m_current->client() : nullptr;
}

void HostLauncher::start()
{
    if (m_state != State::Idle)
        return;
    m_inFlatpak = QFileInfo::exists(m_config.flatpakInfo);
    if (m_inFlatpak) {
        m_bus = m_config.bus.value_or(QDBusConnection::sessionBus());
        // Subscribed before the first call, so that no exit is missed
        m_bus.connect(QString::fromLatin1(HostCall::Service), QString::fromLatin1(HostCall::Path),
                      QString::fromLatin1(HostCall::Interface), QStringLiteral("HostCommandExited"),
                      this, SLOT(onHostCommandExited(uint, uint)));
    }
    m_target = m_inFlatpak ? Target::Host : Target::Native;
    beginAttempt();
}

void HostLauncher::retry()
{
    if (!canRetry())
        return;
    cancelProbe();
    teardown();
    m_restarts.clear();
    setFailure(Failure::None);
    m_target = m_inFlatpak ? Target::Host : Target::Native;
    beginAttempt();
}

void HostLauncher::beginAttempt()
{
    setState(State::Starting);
    m_current = createRun(m_target);
    // A run can fail before start returns, and the handler then replaces it
    m_current->start();
}

HelperRun *HostLauncher::createRun(Target target)
{
    auto *run = new HelperRun(m_config, m_bus, target, this);
    connect(run, &HelperRun::ready, this, [this, run] { onRunReady(run); });
    connect(run, &HelperRun::sampleApplied, this,
            [this, run](quint64 seq) { onRunSample(run, seq); });
    connect(run, &HelperRun::failed, this,
            [this, run](Failure failure) { onRunFailed(run, failure); });
    return run;
}

void HostLauncher::onHostCommandExited(uint pid, uint status)
{
    // Both runs see every exit: each one keeps the ones that beat its own reply and acts on its own PID
    const QList<HelperRun *> runs{m_current, m_probe};
    for (HelperRun *run : runs) {
        if (run)
            run->hostCommandExited(pid, status);
    }
}

void HostLauncher::onRunReady(HelperRun *run)
{
    if (run != m_current)
        return;
    setState(m_target == Target::Sandbox ? State::Sandboxed : State::Host);
    Q_EMIT helperReady();
}

void HostLauncher::onRunSample(HelperRun *run, quint64 seq)
{
    if (run == m_probe)
        promoteProbe();
    if (run == m_current)
        Q_EMIT sampleApplied(seq);
}

void HostLauncher::onRunFailed(HelperRun *run, Failure failure)
{
    if (run == m_probe) {
        onProbeFailed(failure);
        return;
    }
    if (run != m_current)
        return;
    switch (failure) {
    case Failure::Exited:
    case Failure::NoHello:
    case Failure::Hung:
        helperFailed(failure);
        break;
    case Failure::NoGrant:
    case Failure::SpawnFailed:
    case Failure::VersionMismatch:
        degrade(failure);
        break;
    case Failure::NoHelper:
        giveUp(failure);
        break;
    case Failure::None:
        break;
    }
}

void HostLauncher::helperFailed(Failure failure)
{
    qCInfo(lcHost, "the helper failed: %s", failureName(failure));
    teardown();
    const qint64 now = m_clock.elapsed();
    while (!m_restarts.isEmpty() && now - m_restarts.constFirst() > m_config.timing.restartWindowMs)
        m_restarts.removeFirst();
    const QList<int> &backoff = m_config.timing.backoffMs;
    if (m_restarts.size() < backoff.size()) {
        const int wait = backoff.at(m_restarts.size());
        m_restarts.append(now);
        setState(State::Restarting);
        m_restartTimer.start(wait);
        return;
    }
    giveUp(failure);
}

void HostLauncher::degrade(Failure failure)
{
    qCInfo(lcHost, "no helper on the host (%s): running it in the sandbox", failureName(failure));
    cancelProbe();
    teardown();
    m_target = Target::Sandbox;
    m_restarts.clear();
    setFailure(failure);
    // A missing grant and another build are not mended by trying again
    if (failure != Failure::NoGrant && failure != Failure::VersionMismatch)
        scheduleProbe();
    beginAttempt();
}

void HostLauncher::giveUp(Failure failure)
{
    if (m_target == Target::Host) {
        degrade(failure);
        return;
    }
    teardown();
    setFailure(Failure::NoHelper);
    setState(State::Unavailable);
}

void HostLauncher::teardown()
{
    m_restartTimer.stop();
    if (HelperRun *run = std::exchange(m_current, nullptr))
        run->stop();
}

void HostLauncher::scheduleProbe()
{
    const QList<int> &waits = m_config.timing.probeMs;
    if (waits.isEmpty())
        return;
    m_probeTimer.start(waits.at(std::min<qsizetype>(m_probes, waits.size() - 1)));
    ++m_probes;
}

void HostLauncher::startProbe()
{
    qCInfo(lcHost, "trying the host again beside the helper in the sandbox");
    m_probe = createRun(Target::Host);
    m_probe->start();
}

void HostLauncher::onProbeFailed(Failure failure)
{
    qCInfo(lcHost, "the host still has no helper (%s)", failureName(failure));
    std::exchange(m_probe, nullptr)->stop();
    // A grant removed or an update installed since the fallback: the box now says what the user can do, and trying again cannot mend it
    if (failure == Failure::NoGrant || failure == Failure::VersionMismatch) {
        if (m_state == State::Sandboxed)
            setFailure(failure);
        return;
    }
    scheduleProbe();
}

void HostLauncher::promoteProbe()
{
    qCInfo(lcHost, "the host answers again: its helper replaces the one in the sandbox");
    m_restartTimer.stop();
    m_probeTimer.stop();
    m_probes = 0;
    HelperRun *previous = std::exchange(m_current, std::exchange(m_probe, nullptr));
    if (previous)
        previous->stop();
    m_target = Target::Host;
    m_restarts.clear();
    setFailure(Failure::None);
    setState(State::Host);
    Q_EMIT helperReady();
}

void HostLauncher::cancelProbe()
{
    m_probeTimer.stop();
    m_probes = 0;
    if (HelperRun *run = std::exchange(m_probe, nullptr))
        run->stop();
}

void HostLauncher::setState(State state)
{
    if (std::exchange(m_state, state) != state)
        Q_EMIT statusChanged();
}

void HostLauncher::setFailure(Failure failure)
{
    if (std::exchange(m_failure, failure) != failure)
        Q_EMIT statusChanged();
}
