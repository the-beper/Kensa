// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The start and supervision of the helper against a fake of the Flatpak session helper (tests/fakes), and the line protocol of the link. The fake helper's modes are in tests/fakes/fake_helper.cpp
#include "core/FlatpakInfo.h"
#include "core/HelperLink.h"
#include "core/HostCall.h"
#include "core/HostLauncher.h"
#include "fakes/HostFixture.h"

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

namespace {
// The line the Rust side prints for the same fields (helper/src/serve.rs, the golden hello)
const QByteArray goldenHello =
    "hello version=0.0.1 build=abc123 mode=host pid=4242 comm=kensa-helper fd4=closed "
    "host_path=same\n";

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
} // namespace

class TestHostLauncher : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void theHelloLineOfTheHelperParses()
    {
        const std::optional<HelperLink::Hello> hello = HelperLink::parseHello(goldenHello);
        QVERIFY(hello);
        QCOMPARE(hello->version, QStringLiteral("0.0.1"));
        QCOMPARE(hello->build, QStringLiteral("abc123"));
        QCOMPARE(hello->mode, QStringLiteral("host"));
        QCOMPARE(hello->pid, qint64(4242));
        QCOMPARE(hello->name, QStringLiteral("kensa-helper"));
        QCOMPARE(hello->ownFile, QStringLiteral("closed"));
        QCOMPARE(hello->hostPath, QStringLiteral("same"));
        // A key the app does not know is skipped, so a newer helper stays readable
        QVERIFY(HelperLink::parseHello(goldenHello.trimmed() + " extra=1\n"));
    }

    void aLineThatIsNotAHelloIsRefused_data()
    {
        QTest::addColumn<QByteArray>("line");
        QTest::newRow("empty") << QByteArray("\n");
        QTest::newRow("another word") << QByteArray("sample 1\n");
        QTest::newRow("no keys") << QByteArray("hello nonsense\n");
        QTest::newRow("no pid") << QByteArray(
            "hello version=1 build=b mode=host comm=kensa-helper\n");
        QTest::newRow("pid zero") << QByteArray(
            "hello version=1 build=b mode=host pid=0 comm=kensa-helper\n");
        QTest::newRow("pid text") << QByteArray(
            "hello version=1 build=b mode=host pid=x comm=kensa-helper\n");
        QTest::newRow("mode other")
            << QByteArray("hello version=1 build=b mode=root pid=5 comm=kensa-helper\n");
        QTest::newRow("empty value")
            << QByteArray("hello version= build=b mode=host pid=5 comm=kensa-helper\n");
    }

    void aLineThatIsNotAHelloIsRefused()
    {
        QFETCH(QByteArray, line);
        QVERIFY(!HelperLink::parseHello(line));
    }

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

        const std::optional<HelperLink::Hello> hello = launcher.hello();
        QVERIFY(hello);
        QCOMPARE(hello->mode, QStringLiteral("host"));
        // The exec went through /proc/self/fd/4: the process names itself and has closed that file
        QCOMPARE(hello->name, QStringLiteral("kensa-helper"));
        QCOMPARE(hello->ownFile, QStringLiteral("closed"));
        QCOMPARE(hello->hostPath, QStringLiteral("same"));
        QCOMPARE(hello->build, QStringLiteral("abc123"));
        QCOMPARE(qint64(launcher.hostPid()), hello->pid);

        const QList<FakeFlatpakDevelopment::Call> calls = fixture.fake->calls();
        QCOMPARE(calls.size(), 1);
        const FakeFlatpakDevelopment::Call &call = calls.constFirst();
        QCOMPARE(call.argv.value(0), QStringLiteral("/proc/self/fd/4"));
        QCOMPARE(call.argv.mid(1),
                 QStringList({QStringLiteral("serve"), QStringLiteral("--fd=3"),
                              QStringLiteral("--build=abc123"),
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
        QCOMPARE(launcher.hello()->mode, QStringLiteral("sandboxed"));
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
        const std::optional<HelperLink::Hello> hello = launcher.hello();
        QVERIFY(hello);
        QCOMPARE(hello->mode, QStringLiteral("sandboxed"));
        QCOMPARE(hello->ownFile, QStringLiteral("absent"));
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
        QCOMPARE(launcher.hello()->mode, QStringLiteral("sandboxed"));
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
        QCOMPARE(launcher.hello()->ownFile, QStringLiteral("absent"));
        QCOMPARE(launcher.hello()->hostPath, QStringLiteral("same"));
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
        QVERIFY(!launcher.link());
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

    void aLineWithoutAnEndEndsTheLinkAndTheHelperStartsAgain()
    {
        host::Fixture fixture;
        fixture.helperModes("flood", "normal", 1);
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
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
        QObject::connect(&launcher, &HostLauncher::sampleReceived,
                         [&] { lastSample = clock.elapsed(); });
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
        QSignalSpy samples(&launcher, &HostLauncher::sampleReceived);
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

    void anAppWithoutASandboxRunsTheHelperItself()
    {
        host::Fixture fixture;
        // No session helper is needed, and none is there
        HostLauncher launcher(fixture.nativeConfig());
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        QCOMPARE(launcher.failure(), Failure::None);
        QCOMPARE(launcher.hello()->mode, QStringLiteral("host"));
        QCOMPARE(launcher.hello()->ownFile, QStringLiteral("absent"));
        QCOMPARE(launcher.hello()->hostPath, QStringLiteral("unchecked"));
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
};

QTEST_MAIN(TestHostLauncher)
#include "test_host_launcher.moc"
