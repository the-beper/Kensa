// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The helper that cargo built, run natively through the launcher as the app runs it outside a sandbox: both ends of the contract in one process pair. KENSA_HELPER names the file, which build/check.sh sets after the Rust tests; the test fails in CI when it is not set and skips elsewhere
#include "core/HostLauncher.h"
#include "protocol/SampleStore.h"
#include "protocol/SchemaId.h"

#include <QSignalSpy>
#include <QtTest/QtTest>

#include <algorithm>

namespace {
int scaledMs(int milliseconds)
{
    static const int scale =
        std::clamp(qEnvironmentVariableIntValue("KENSA_TEST_TIMEOUT_SCALE"), 1, 10);
    return milliseconds * scale;
}
} // namespace

class TestHelperReal : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void theRealHelperAgreesOnTheSchemaAndSamples()
    {
        const QString helper = qEnvironmentVariable("KENSA_HELPER");
        if (helper.isEmpty()) {
            if (!qEnvironmentVariableIsEmpty("CI"))
                QFAIL("KENSA_HELPER does not name the helper that cargo built");
            QSKIP("KENSA_HELPER does not name the helper that cargo built");
        }
        HostLauncher::Config config;
        config.helperPath = helper;
        // Not a Flatpak sandbox: the helper is a child of this process
        config.flatpakInfo = QStringLiteral("/nonexistent/flatpak-info");
        // The shortest interval the helper accepts
        config.timing.intervalMs = 100;
        config.timing.helloMs = scaledMs(5000);
        HostLauncher launcher(config);
        QSignalSpy applied(&launcher, &HostLauncher::sampleApplied);
        launcher.start();
        QTRY_COMPARE_WITH_TIMEOUT(launcher.state(), HostLauncher::State::Host, scaledMs(10000));
        QCOMPARE(launcher.failure(), HostLauncher::Failure::None);

        const std::optional<kensa::v1::Hello> hello = launcher.hello();
        QVERIFY(hello);
        QVERIFY(hello->schemaId() == kensa::SchemaId);
        QCOMPARE(hello->helperVersion(), QStringLiteral(KENSA_VERSION));
        QVERIFY(!hello->capabilities().sandboxed());

        // Each sample is applied and acknowledged before the helper sends the next
        QTRY_VERIFY_WITH_TIMEOUT(applied.count() >= 3, scaledMs(10000));
        for (int i = 0; i < 3; ++i)
            QCOMPARE(applied.at(i).at(0).toULongLong(), quint64(i + 1));
        QVERIFY(launcher.store().update().seq >= 3);
        QCOMPARE(launcher.state(), HostLauncher::State::Host);
    }
};

QTEST_GUILESS_MAIN(TestHelperReal)
#include "test_helper_real.moc"
