// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The start and supervision of the helper against a fake of the Flatpak session helper (tests/fakes). The fake helper's modes are in tests/fakes/fake_helper.cpp
#include "core/FlatpakInfo.h"
#include "core/HostCall.h"
#include "core/HostLauncher.h"
#include "fakes/HostFixture.h"
#include "protocol/SampleStore.h"
#include "protocol/SchemaId.h"

#include <QDBusConnectionInterface>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QTimer>
#include <QtTest/QtTest>

#include <csignal>

using host::scaledMs;
using host::waitForState;
using State = HostLauncher::State;
using Failure = HostLauncher::Failure;
using OwnFile = kensa::v1::OwnFileGadget::OwnFile;
using HostPathCheck = kensa::v1::HostPathCheckGadget::HostPathCheck;

namespace {
// The longest pause of the event loop while the test waits: a call that blocks the GUI thread shows here
struct StallMeter {
    StallMeter()
    {
        m_clock.start();
        m_timer.setInterval(10);
        QObject::connect(&m_timer, &QTimer::timeout,
                         [this] { m_longest = std::max(m_longest, m_clock.restart()); });
        m_timer.start();
    }
    qint64 longestMs() const { return m_longest; }

  private:
    QTimer m_timer;
    QElapsedTimer m_clock;
    qint64 m_longest = 0;
};

// Puts KENSA_HELPER and KENSA_HELPER_ROOT back as they were, since build/check.sh sets KENSA_HELPER for the whole run
auto restoreDevelopmentVariables()
{
    const auto saved = [](const char *name) {
        return std::make_pair(qEnvironmentVariableIsSet(name), qgetenv(name));
    };
    return qScopeGuard([helper = saved("KENSA_HELPER"), root = saved("KENSA_HELPER_ROOT")] {
        for (const auto &[name, value] :
             {std::make_pair("KENSA_HELPER", helper), std::make_pair("KENSA_HELPER_ROOT", root)}) {
            if (value.first)
                qputenv(name, value.second);
            else
                qunsetenv(name);
        }
    });
}
} // namespace

class TestHostLauncher : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void theInstanceGroupOfFlatpakInfoIsRead()
    {
        host::Fixture fixture;
        QCOMPARE(flatpakInstanceValue(fixture.flatpakInfo(), QStringLiteral("app-commit")),
                 QStringLiteral("abc123"));
        // The same key of another group does not count, and neither does a missing key or file
        QCOMPARE(flatpakInstanceValue(fixture.flatpakInfo(), QStringLiteral("name")), QString());
        QCOMPARE(flatpakInstanceValue(fixture.flatpakInfo(), QStringLiteral("missing")), QString());
        QCOMPARE(flatpakInstanceValue(fixture.dir.filePath(QStringLiteral("none")),
                                      QStringLiteral("app-path")),
                 QString());
    }

    void theStartThroughTheFileRunsTheHelperOnTheHost()
    {
        host::Fixture fixture;
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        QCOMPARE(launcher.failure(), Failure::None);
        QVERIFY(!launcher.canRetry());

        const std::optional<kensa::v1::Hello> hello = launcher.hello();
        QVERIFY(hello);
        QVERIFY(!hello->capabilities().sandboxed());
        QCOMPARE(hello->schemaId(), kensa::SchemaId);
        QCOMPARE(hello->helperVersion(), QStringLiteral(KENSA_VERSION));
        // The exec went through /proc/self/fd/4: the process names itself and has closed that file
        QCOMPARE(hello->processName(), QByteArray("kensa-helper"));
        QVERIFY(hello->ownFile() == OwnFile::OWN_FILE_CLOSED);
        QVERIFY(hello->hostPathCheck() == HostPathCheck::HOST_PATH_CHECK_SAME);
        QCOMPARE(launcher.hostPid(), hello->pid());

        const QList<FakeFlatpakDevelopment::Call> calls = fixture.fake->calls();
        QCOMPARE(calls.size(), 1);
        const FakeFlatpakDevelopment::Call &call = calls.constFirst();
        QCOMPARE(call.argv.value(0), QStringLiteral("/proc/self/fd/4"));
        QCOMPARE(call.argv.mid(1),
                 QStringList({QStringLiteral("serve"), QStringLiteral("--fd=3"),
                              QStringLiteral("--host-path=") + fixture.hostHelperPath()}));
        QCOMPARE(call.descriptors, QList<uint>({3, 4}));
        QCOMPARE(call.flags, HostCall::WatchBus);
    }

    void aRefusedCallIsAMissingGrantToo()
    {
        host::Fixture fixture;
        // What the proxy answers for a name the app may see but not talk to
        fixture.fake->failWith(QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"),
                               QStringLiteral("Sender is not allowed to send to this name"));
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QCOMPARE(launcher.failure(), Failure::NoGrant);
        QVERIFY(!launcher.canRetry());
    }

    void aHelperOfAnotherVersionOnTheHostIsNotUsed()
    {
        host::Fixture fixture;
        qputenv("KENSA_FAKE_VERSION", "0.0.0");
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QCOMPARE(launcher.failure(), Failure::VersionMismatch);
        // The host helper is gone, and a new try would start the same file
        QVERIFY(!launcher.canRetry());
        QCOMPARE(fixture.fake->calls().size(), 1);
        QVERIFY(launcher.hello()->capabilities().sandboxed());
        // The helper on the host was killed
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->running(), 0, scaledMs(5000));
    }

    void aMissingGrantRunsTheHelperInTheSandbox()
    {
        host::Fixture fixture;
        // What the proxy answers for a name the app has no right to talk to
        fixture.fake->failWith(QStringLiteral("org.freedesktop.DBus.Error.ServiceUnknown"),
                               QStringLiteral("The name org.freedesktop.Flatpak is not known"));
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QCOMPARE(launcher.failure(), Failure::NoGrant);
        // A retry cannot help: an override applies from the next start of the app
        QVERIFY(!launcher.canRetry());
        const std::optional<kensa::v1::Hello> hello = launcher.hello();
        QVERIFY(hello);
        QVERIFY(hello->capabilities().sandboxed());
        QVERIFY(hello->ownFile() == OwnFile::OWN_FILE_ABSENT);
        QCOMPARE(fixture.fake->calls().size(), 1);
    }

    void aBusWithoutTheSessionHelperIsTheSameAsAMissingGrant()
    {
        host::Fixture fixture;
        const QStringList activatable =
            QDBusConnection::sessionBus().interface()->activatableServiceNames();
        if (activatable.contains(QStringLiteral("org.freedesktop.Flatpak")))
            QSKIP("this bus can start a session helper by itself");
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QCOMPARE(launcher.failure(), Failure::NoGrant);
        QVERIFY(launcher.hello()->capabilities().sandboxed());
    }

    void aRefusedStartThroughTheFileFallsBackToTheAppPath()
    {
        host::Fixture fixture;
        fixture.fake->failThroughDescriptor(QStringLiteral("org.freedesktop.DBus.Error.Failed"),
                                            QStringLiteral("Permission denied"));
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        QCOMPARE(launcher.failure(), Failure::None);
        const QList<FakeFlatpakDevelopment::Call> calls = fixture.fake->calls();
        QCOMPARE(calls.size(), 2);
        QCOMPARE(calls.at(1).argv.value(0), fixture.hostHelperPath());
        QCOMPARE(calls.at(1).descriptors, QList<uint>({3}));
        // No file of its own to close, and the path the app gave is the file it runs
        QVERIFY(launcher.hello()->ownFile() == OwnFile::OWN_FILE_ABSENT);
        QVERIFY(launcher.hello()->hostPathCheck() == HostPathCheck::HOST_PATH_CHECK_SAME);
    }

    void aSpawnErrorOnBothStartsLeavesTheSandboxUntilARetry()
    {
        host::Fixture fixture;
        // The start through the file and the one from the app path both fail, the next ones do not
        fixture.fake->failWith(QStringLiteral("org.freedesktop.DBus.Error.Failed"),
                               QStringLiteral("No such file or directory"), 2);
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QCOMPARE(launcher.failure(), Failure::SpawnFailed);
        QVERIFY(launcher.canRetry());
        QCOMPARE(fixture.fake->calls().size(), 2);

        launcher.retry();
        QVERIFY(waitForState(launcher, State::Host));
        QCOMPARE(launcher.failure(), Failure::None);
        QCOMPARE(fixture.fake->calls().size(), 3);
    }

    void aHelperThatExitsAtOnceIsStartedAgainAFewTimesThenTheSandboxTakesOver()
    {
        host::Fixture fixture;
        fixture.helperModes("exit-early");
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        int restarting = 0;
        QObject::connect(&launcher, &HostLauncher::statusChanged,
                         [&] { restarting += launcher.state() == State::Restarting ? 1 : 0; });
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QCOMPARE(launcher.failure(), Failure::Exited);
        QVERIFY(launcher.canRetry());
        // One start and four restarts
        QCOMPARE(restarting, 4);
        QCOMPARE(fixture.fake->calls().size(), 5);
    }

    void aSandboxedHelperThatKeepsFailingLeavesNoHelper()
    {
        host::Fixture fixture;
        fixture.helperModes("normal", "exit-early");
        fixture.fake->failWith(QStringLiteral("org.freedesktop.DBus.Error.ServiceUnknown"),
                               QStringLiteral("unknown"));
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Unavailable));
        QCOMPARE(launcher.failure(), Failure::NoHelper);
        QVERIFY(launcher.canRetry());
        QVERIFY(!launcher.hello());
    }

    void aHelperThatNeverSaysHelloIsKilledAndStartedAgain()
    {
        host::Fixture fixture;
        fixture.helperModes("silent", "normal", 1);
        QVERIFY(fixture.fake->registerService());
        HostLauncher::Config config = fixture.config();
        config.timing.helloMs = scaledMs(400);
        HostLauncher launcher(config);
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        QCOMPARE(fixture.fake->calls().size(), 2);
        // The first one was killed through its process group by the app that started it, and only the second is left
        const QList<FakeFlatpakDevelopment::SignalCall> kills = fixture.fake->signalCalls();
        QCOMPARE(kills.size(), 1);
        QCOMPARE(kills.constFirst().signal, int(SIGKILL));
        QVERIFY(kills.constFirst().toGroup);
        QVERIFY(kills.constFirst().accepted);
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->running(), 1, scaledMs(5000));
    }

    void aHelloThatIsNotOneEndsTheStartAndTheHelperStartsAgain()
    {
        host::Fixture fixture;
        fixture.helperModes("bad-hello", "normal", 1);
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        QCOMPARE(fixture.fake->calls().size(), 2);
    }

    void aFrameThatNeverEndsIsKilledAndTheHelperStartsAgain()
    {
        host::Fixture fixture;
        fixture.helperModes("flood", "normal", 1);
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        // The first helper said hello before its broken frame, so the state passes Host on the way
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->calls().size(), 2, scaledMs(8000));
        QVERIFY(waitForState(launcher, State::Host));
    }

    void aLengthAboveTheCapEndsTheLinkAndTheHelperStartsAgain()
    {
        host::Fixture fixture;
        fixture.helperModes("oversized", "normal", 1);
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        // The first helper said hello before its broken frame, so the state passes Host on the way
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->calls().size(), 2, scaledMs(8000));
        QVERIFY(waitForState(launcher, State::Host));
    }

    void aSampleBeforeTheHelloEndsTheLinkAndTheHelperStartsAgain()
    {
        host::Fixture fixture;
        fixture.helperModes("sample-first", "normal", 1);
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        QCOMPARE(fixture.fake->calls().size(), 2);
    }

    void aSampleTheStoreRefusesEndsTheRun()
    {
        host::Fixture fixture;
        fixture.helperModes("refused-sample", "normal", 1);
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        int restarting = 0;
        QObject::connect(&launcher, &HostLauncher::statusChanged,
                         [&] { restarting += launcher.state() == State::Restarting ? 1 : 0; });
        launcher.start();
        // The first helper says hello, so the state passes Host on the way; its first sample is refused, which ends the run, and the second helper takes over
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->calls().size(), 2, scaledMs(8000));
        QVERIFY(waitForState(launcher, State::Host));
        QCOMPARE(restarting, 1);
        QVERIFY(launcher.hello());
        QSignalSpy samples(&launcher, &HostLauncher::sampleApplied);
        QTRY_VERIFY_WITH_TIMEOUT(samples.count() >= 1, scaledMs(5000));
        QCOMPARE(launcher.failure(), Failure::None);
        QCOMPARE(fixture.fake->calls().size(), 2);
    }

    void aHelperThatCrashesIsStartedAgain()
    {
        host::Fixture fixture;
        fixture.helperModes("crash", "normal", 1);
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->calls().size(), 2, scaledMs(8000));
        QVERIFY(waitForState(launcher, State::Host));
        QVERIFY(launcher.hello());
    }

    void aHelperThatStopsAnsweringIsKilledAndStartedAgainWithinFourIntervals()
    {
        host::Fixture fixture;
        fixture.helperModes("hang", "normal", 1);
        QVERIFY(fixture.fake->registerService());
        const HostLauncher::Config config = fixture.config();
        HostLauncher launcher(config);
        QElapsedTimer clock;
        clock.start();
        qint64 lastSample = 0;
        // Only the samples of the helper that was killed count
        QObject::connect(&launcher, &HostLauncher::sampleApplied, [&] {
            if (fixture.fake->signalCalls().isEmpty())
                lastSample = clock.elapsed();
        });
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->signalCalls().size(), 1, scaledMs(8000));
        const qint64 killed = clock.elapsed();
        const int interval = config.timing.intervalMs;
        // Four silent intervals, and no more than the loop and the call need on top
        QVERIFY2(lastSample > 0, "the helper sent no sample before it stopped");
        QVERIFY2(killed - lastSample >= 3 * interval,
                 qPrintable(QString::number(killed - lastSample)));
        QVERIFY2(killed - lastSample <= 4 * interval + scaledMs(400),
                 qPrintable(QString::number(killed - lastSample)));
        QCOMPARE(fixture.fake->signalCalls().constFirst().signal, int(SIGKILL));
        // A new helper answers and samples again
        QSignalSpy samples(&launcher, &HostLauncher::sampleApplied);
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->calls().size(), 2, scaledMs(5000));
        QVERIFY(waitForState(launcher, State::Host));
        QVERIFY(samples.wait(scaledMs(5000)));
        QCOMPARE(launcher.failure(), Failure::None);
    }

    void theEventLoopKeepsRunningWhileTheSessionHelperAnswersLate()
    {
        host::Fixture fixture;
        const int delay = scaledMs(1200);
        fixture.fake->delayReplies(delay);
        QVERIFY(fixture.fake->registerService());
        HostLauncher::Config config = fixture.config();
        config.timing.helloMs = scaledMs(1500);
        HostLauncher launcher(config);
        StallMeter meter;
        launcher.start();
        QCOMPARE(launcher.state(), State::Starting);
        QVERIFY(waitForState(launcher, State::Host, 15000));
        // A call that blocked on the reply would show as a pause of the whole delay
        QVERIFY2(meter.longestMs() < delay / 3, qPrintable(QString::number(meter.longestMs())));
        // The helper said hello before the reply came: the reply must not start the hello timer again, which would kill a healthy helper once it ran out
        QTest::qWait(delay + config.timing.helloMs + scaledMs(300));
        QCOMPARE(launcher.state(), State::Host);
        QCOMPARE(launcher.failure(), Failure::None);
        QCOMPARE(fixture.fake->calls().size(), 1);
        QCOMPARE(fixture.fake->running(), 1);
    }

    void aCallThatFailsAfterTheHelperSaidHelloLeavesTheHelperRunning()
    {
        host::Fixture fixture;
        fixture.fake->failAfterStart(QStringLiteral("org.freedesktop.DBus.Error.NoReply"),
                                     scaledMs(800));
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        QTest::qWait(scaledMs(1500));
        QCOMPARE(launcher.state(), State::Host);
        QCOMPARE(launcher.failure(), Failure::None);
        QCOMPARE(fixture.fake->calls().size(), 1);
        QCOMPARE(fixture.fake->running(), 1);
        // Without the call's reply the PID of the Hello stands in for it
        QVERIFY(launcher.hostPid() != 0);
        QCOMPARE(launcher.hostPid(), launcher.hello()->pid());
    }

    void aHelperWhoseCallFailedAfterItsHelloIsStillKilledAtTheEnd()
    {
        host::Fixture fixture;
        fixture.fake->failAfterStart(QStringLiteral("org.freedesktop.DBus.Error.NoReply"),
                                     scaledMs(800));
        QVERIFY(fixture.fake->registerService());
        auto launcher = std::make_unique<HostLauncher>(fixture.config());
        launcher->start();
        QVERIFY(waitForState(*launcher, State::Host));
        // The call has failed by now, and the run keeps the helper it started
        QTest::qWait(scaledMs(1500));
        const uint pid = launcher->hostPid();
        QCOMPARE(pid, launcher->hello()->pid());
        launcher.reset();
        QTRY_VERIFY_WITH_TIMEOUT(
            [&] {
                const QList<FakeFlatpakDevelopment::SignalCall> calls = fixture.fake->signalCalls();
                return std::any_of(calls.cbegin(), calls.cend(), [pid](const auto &call) {
                    return call.pid == pid && call.signal == SIGKILL && call.accepted;
                });
            }(),
            scaledMs(5000));
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->running(), 0, scaledMs(5000));
    }

    void aProbeThatFindsTheGrantGoneStopsProbing()
    {
        host::Fixture fixture;
        fixture.helperModes("exit-early");
        QVERIFY(fixture.fake->registerService());
        HostLauncher::Config config = fixture.config();
        config.timing.probeMs = {scaledMs(1000)};
        HostLauncher launcher(config);
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QCOMPARE(launcher.failure(), Failure::Exited);
        fixture.fake->failWith(QStringLiteral("org.freedesktop.DBus.Error.ServiceUnknown"),
                               QStringLiteral("unknown"));
        QTRY_COMPARE_WITH_TIMEOUT(launcher.failure(), Failure::NoGrant, scaledMs(8000));
        QCOMPARE(launcher.state(), State::Sandboxed);
        QVERIFY(!launcher.canRetry());
        const qsizetype calls = fixture.fake->calls().size();
        QTest::qWait(scaledMs(2500));
        QCOMPARE(fixture.fake->calls().size(), calls);
    }

    void theEventLoopKeepsRunningWhileAHelperHangsAndIsKilled()
    {
        host::Fixture fixture;
        fixture.helperModes("hang", "normal", 1);
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        StallMeter meter;
        launcher.start();
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->calls().size(), 2, scaledMs(8000));
        QVERIFY(waitForState(launcher, State::Host));
        QVERIFY2(meter.longestMs() < scaledMs(400), qPrintable(QString::number(meter.longestMs())));
    }

    void theHelperEndsWhenTheLauncherIsGone()
    {
        host::Fixture fixture;
        QVERIFY(fixture.fake->registerService());
        {
            HostLauncher launcher(fixture.config());
            launcher.start();
            QVERIFY(waitForState(launcher, State::Host));
            QCOMPARE(fixture.fake->running(), 1);
        }
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->running(), 0, scaledMs(5000));
    }

    void theDevelopmentVariablesAreIgnoredInASandbox()
    {
        host::Fixture fixture;
        const auto restore = restoreDevelopmentVariables();
        qunsetenv("KENSA_HELPER");
        qunsetenv("KENSA_HELPER_ROOT");
        const HostLauncher::Config plain =
            HostLauncher::Config::forThisProcess(fixture.flatpakInfo());
        qputenv("KENSA_HELPER", "/x/helper");
        qputenv("KENSA_HELPER_ROOT", "/x/root");
        const HostLauncher::Config config =
            HostLauncher::Config::forThisProcess(fixture.flatpakInfo());
        QCOMPARE(config.helperPath, plain.helperPath);
        QVERIFY(config.helperRoot.isEmpty());
        QCOMPARE(config.flatpakInfo, fixture.flatpakInfo());
    }

    void theDevelopmentVariablesApplyOutsideASandbox()
    {
        host::Fixture fixture;
        const auto restore = restoreDevelopmentVariables();
        const QString none = fixture.dir.filePath(QStringLiteral("no-flatpak-info"));
        qputenv("KENSA_HELPER", "/x/helper");
        qputenv("KENSA_HELPER_ROOT", "rel");
        const HostLauncher::Config config = HostLauncher::Config::forThisProcess(none);
        QCOMPARE(config.helperPath, QStringLiteral("/x/helper"));
        QCOMPARE(config.helperRoot, QDir::current().absoluteFilePath(QStringLiteral("rel")));
        QCOMPARE(config.flatpakInfo, none);
    }

    void theDevelopmentRootGoesToANativeStartOnly()
    {
        host::Fixture fixture;
        QVERIFY(fixture.fake->registerService());
        HostLauncher::Config config = fixture.config();
        config.helperRoot = QStringLiteral("/a/root/for/tests");
        HostLauncher launcher(config);
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        const QStringList argv = fixture.fake->calls().at(0).argv;
        QVERIFY2(std::none_of(argv.cbegin(), argv.cend(),
                              [](const QString &arg) { return arg.startsWith(u"--root"); }),
                 qPrintable(argv.join(u' ')));
    }

    void anAppWithoutASandboxRunsTheHelperItself()
    {
        host::Fixture fixture;
        // No session helper is needed, and none is there
        HostLauncher launcher(fixture.nativeConfig());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        QCOMPARE(launcher.failure(), Failure::None);
        QVERIFY(!launcher.hello()->capabilities().sandboxed());
        QVERIFY(launcher.hello()->ownFile() == OwnFile::OWN_FILE_ABSENT);
        QVERIFY(launcher.hello()->hostPathCheck() == HostPathCheck::HOST_PATH_CHECK_UNCHECKED);
        QCOMPARE(launcher.hostPid(), 0u);
    }

    void aMissingHelperFileLeavesNoHelperUntilARetry()
    {
        host::Fixture fixture;
        HostLauncher::Config config = fixture.nativeConfig();
        config.helperPath = fixture.dir.filePath(QStringLiteral("none"));
        HostLauncher launcher(config);
        int restarting = 0;
        QObject::connect(&launcher, &HostLauncher::statusChanged,
                         [&] { restarting += launcher.state() == State::Restarting ? 1 : 0; });
        launcher.start();
        QVERIFY(waitForState(launcher, State::Unavailable));
        QCOMPARE(launcher.failure(), Failure::NoHelper);
        QVERIFY(launcher.canRetry());
        // A file that is not there is no reason to try again
        QCOMPARE(restarting, 0);

        QFile::remove(fixture.dir.filePath(QStringLiteral("none")));
        QVERIFY(QFile::link(QStringLiteral(KENSA_FAKE_HELPER),
                            fixture.dir.filePath(QStringLiteral("none"))));
        launcher.retry();
        QVERIFY(waitForState(launcher, State::Host));
        QCOMPARE(launcher.failure(), Failure::None);
    }

    void aHelperWithAnotherSchemaOnTheHostIsNotUsed_data()
    {
        QTest::addColumn<QByteArray>("mode");
        QTest::newRow("another schema id") << QByteArray("wrong-schema");
        QTest::newRow("another protocol") << QByteArray("wrong-major");
    }

    void aHelperWithAnotherSchemaOnTheHostIsNotUsed()
    {
        QFETCH(QByteArray, mode);
        host::Fixture fixture;
        fixture.helperModes(mode.constData());
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QCOMPARE(launcher.failure(), Failure::VersionMismatch);
        QVERIFY(!launcher.canRetry());
        QCOMPARE(fixture.fake->calls().size(), 1);
        QVERIFY(launcher.hello()->capabilities().sandboxed());
        // The helper on the host was killed
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->running(), 0, scaledMs(5000));
    }

    void aLocalHelperWithAnotherSchemaLeavesNoHelper()
    {
        host::Fixture fixture;
        fixture.helperModes("wrong-schema");
        HostLauncher launcher(fixture.nativeConfig());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Unavailable));
        QCOMPARE(launcher.failure(), Failure::NoHelper);
        QVERIFY(launcher.canRetry());
        QVERIFY(!launcher.hello());
    }

    void aPausedHelperIsNotKilledByTheWatchdog()
    {
        host::Fixture fixture;
        QVERIFY(fixture.fake->registerService());
        const HostLauncher::Config config = fixture.config();
        HostLauncher launcher(config);
        QSignalSpy samples(&launcher, &HostLauncher::sampleApplied);
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        // The launcher has no call to pause the helper yet, and a paused helper sends what the fake always sends: the header of a sample once per interval, each one acknowledged. Ten silence limits of them keep the one helper
        const int wanted = 10 * config.timing.silenceIntervals;
        QTRY_VERIFY_WITH_TIMEOUT(samples.count() >= wanted, scaledMs(20000));
        QCOMPARE(launcher.state(), State::Host);
        QCOMPARE(launcher.failure(), Failure::None);
        QCOMPARE(fixture.fake->calls().size(), 1);
        for (int i = 0; i < wanted; ++i)
            QCOMPARE(samples.at(i).at(0).toULongLong(), quint64(i + 1));
    }

    void theWatchdogCountsFromTheAck()
    {
        host::Fixture fixture;
        fixture.helperModes("hang", "normal", 1);
        QVERIFY(fixture.fake->registerService());
        const HostLauncher::Config config = fixture.config();
        HostLauncher launcher(config);
        QElapsedTimer clock;
        clock.start();
        qint64 lastApplied = 0;
        QObject::connect(&launcher, &HostLauncher::sampleApplied, [&] {
            if (fixture.fake->signalCalls().isEmpty())
                lastApplied = clock.elapsed();
        });
        launcher.start();
        QTRY_COMPARE_WITH_TIMEOUT(fixture.fake->signalCalls().size(), 1, scaledMs(8000));
        const qint64 killed = clock.elapsed();
        const int silence = config.timing.silenceIntervals * config.timing.intervalMs;
        // A sample is acknowledged once the GUI thread applied it, and the watchdog starts again with that Ack: the kill comes a whole silence limit after the last applied sample
        QVERIFY2(lastApplied > 0, "the helper sent no sample before it stopped");
        // The watchdog is a coarse timer, which Qt lets fire up to 5 % of its interval early, and both readings are whole milliseconds
        QVERIFY2(killed - lastApplied >= silence - silence / 20 - 2,
                 qPrintable(QString::number(killed - lastApplied)));
        QVERIFY2(killed - lastApplied <= silence + scaledMs(400),
                 qPrintable(QString::number(killed - lastApplied)));
    }

    void aDegradedLauncherProbesTheHostAndSwitchesAfterAnAcknowledgedSample()
    {
        host::Fixture fixture;
        // Five starts on the host fail, the probe is the sixth
        fixture.helperModes("exit-early", "normal", 5);
        QVERIFY(fixture.fake->registerService());
        HostLauncher::Config config = fixture.config();
        config.timing.probeMs = {scaledMs(300)};
        HostLauncher launcher(config);
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QCOMPARE(launcher.failure(), Failure::Exited);
        QVERIFY(launcher.canRetry());
        const quint32 sandboxPid = launcher.hello()->pid();

        QSignalSpy applied(&launcher, &HostLauncher::sampleApplied);
        QVERIFY(waitForState(launcher, State::Host));
        QCOMPARE(launcher.failure(), Failure::None);
        QVERIFY(!launcher.canRetry());
        QCOMPARE(fixture.fake->calls().size(), 6);
        QVERIFY(!launcher.hello()->capabilities().sandboxed());
        QCOMPARE(launcher.hostPid(), launcher.hello()->pid());
        // The switch came with the first sample of the probe, which its store holds
        QVERIFY(launcher.store().update().seq >= 1);

        // Data keeps flowing, from the new helper, and the one in the sandbox is gone
        const int seen = applied.count();
        QTRY_VERIFY_WITH_TIMEOUT(applied.count() >= seen + 3, scaledMs(8000));
        QTRY_VERIFY_WITH_TIMEOUT(::kill(pid_t(sandboxPid), 0) != 0, scaledMs(8000));
        // No probe follows
        QTest::qWait(config.timing.probeMs.constFirst() * 2);
        QCOMPARE(fixture.fake->calls().size(), 6);
    }

    void aFailedProbeKeepsTheSandboxedHelperRunning()
    {
        host::Fixture fixture;
        // Every start on the host fails, the probes included
        fixture.helperModes("exit-early");
        QVERIFY(fixture.fake->registerService());
        HostLauncher::Config config = fixture.config();
        config.timing.probeMs = {scaledMs(150)};
        HostLauncher launcher(config);
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));

        QSignalSpy applied(&launcher, &HostLauncher::sampleApplied);
        // Two probes, the second one made after the first failed
        QTRY_VERIFY_WITH_TIMEOUT(fixture.fake->calls().size() >= 7, scaledMs(8000));
        const int seen = applied.count();
        QTRY_VERIFY_WITH_TIMEOUT(applied.count() >= seen + 3, scaledMs(8000));
        QCOMPARE(launcher.state(), State::Sandboxed);
        QCOMPARE(launcher.failure(), Failure::Exited);
        QVERIFY(launcher.canRetry());
        QVERIFY(launcher.hello()->capabilities().sandboxed());
    }

    void noGrantAndVersionMismatchAreNeverProbed_data()
    {
        QTest::addColumn<bool>("withoutGrant");
        QTest::addColumn<Failure>("expected");
        QTest::newRow("no grant") << true << Failure::NoGrant;
        QTest::newRow("another schema") << false << Failure::VersionMismatch;
    }

    void noGrantAndVersionMismatchAreNeverProbed()
    {
        QFETCH(bool, withoutGrant);
        QFETCH(Failure, expected);
        host::Fixture fixture;
        if (withoutGrant) {
            fixture.fake->failWith(QStringLiteral("org.freedesktop.DBus.Error.ServiceUnknown"),
                                   QStringLiteral("The name org.freedesktop.Flatpak is not known"));
        } else {
            fixture.helperModes("wrong-schema");
        }
        QVERIFY(fixture.fake->registerService());
        HostLauncher::Config config = fixture.config();
        config.timing.probeMs = {scaledMs(50)};
        HostLauncher launcher(config);
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QCOMPARE(launcher.failure(), expected);
        const int calls = fixture.fake->calls().size();
        // A probe would have started a helper on the host many times over by now
        QTest::qWait(scaledMs(600));
        QCOMPARE(fixture.fake->calls().size(), calls);
        QCOMPARE(launcher.state(), State::Sandboxed);
        QCOMPARE(launcher.failure(), expected);
    }
};

QTEST_MAIN(TestHostLauncher)
#include "test_host_launcher.moc"
