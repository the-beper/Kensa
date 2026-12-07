// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The helper that cargo built, run natively through the launcher as the app runs it outside a sandbox, on the fixture host of tests/fixtures/hosts/minimal: both ends of the contract in one process pair. KENSA_HELPER names the file, which build/check.sh sets after the Rust tests; the test fails in CI when it is not set and skips elsewhere
#include "core/HelperClient.h"
#include "core/HostLauncher.h"
#include "protocol/SampleStore.h"
#include "protocol/SchemaId.h"

#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <algorithm>

namespace {
int scaledMs(int milliseconds)
{
    static const int scale =
        std::clamp(qEnvironmentVariableIntValue("KENSA_TEST_TIMEOUT_SCALE"), 1, 10);
    return milliseconds * scale;
}

constexpr qsizetype Block = 512;

// The regular files of a ustar archive, by the name the headers give them (the prefix field and the name field joined); fails when the archive does not end with two zero blocks or a header is not a ustar one
bool memberNames(const QByteArray &archive, QStringList &names)
{
    if (archive.size() < 2 * Block || archive.size() % Block != 0
        || archive.last(2 * Block) != QByteArray(2 * Block, '\0'))
        return false;
    const auto text = [&archive](qsizetype offset, qsizetype length) {
        return QString::fromLatin1(archive.constData() + offset,
                                   qstrnlen(archive.constData() + offset, length));
    };
    for (qsizetype at = 0; at + 2 * Block <= archive.size();) {
        if (archive.mid(at, Block) == QByteArray(Block, '\0'))
            return true;
        if (text(at + 257, 5) != QLatin1String("ustar"))
            return false;
        bool ok = false;
        const qsizetype size = text(at + 124, 12).trimmed().toLongLong(&ok, 8);
        if (!ok)
            return false;
        const QString prefix = text(at + 345, 155);
        const QString name = prefix.isEmpty() ? text(at, 100) : prefix + u'/' + text(at, 100);
        const char type = archive.at(at + 156);
        if (type == '0' || type == '\0')
            names.append(name);
        at += Block + (size + Block - 1) / Block * Block;
    }
    return false;
}

// The settings that run the helper that cargo built natively, on the fixture host
HostLauncher::Config nativeConfig(const QString &helper)
{
    HostLauncher::Config config;
    config.helperPath = helper;
    // The helper reads this folder as the system's root
    config.helperRoot = QStringLiteral(KENSA_SOURCE_DIR "/tests/fixtures/hosts/minimal");
    // Not a Flatpak sandbox: the helper is a child of this process
    config.flatpakInfo = QStringLiteral("/nonexistent/flatpak-info");
    // The shortest interval the helper accepts
    config.timing.intervalMs = 100;
    config.timing.helloMs = scaledMs(5000);
    return config;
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
        HostLauncher launcher(nativeConfig(helper));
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
        // The system part of the fixture host
        const kensa::v1::System &system = launcher.store().system();
        QCOMPARE(system.memory().totalKib(), quint64(16318464));
        QCOMPARE(system.memory().availableKib(), quint64(12582912));
        QCOMPARE(system.processes(), 3u);
        QCOMPARE(system.cpuTotalPermille(), 0u);
        QCOMPARE(launcher.state(), HostLauncher::State::Host);
    }

    void theRealHelperCapturesTheHostFilesIntoAnArchive()
    {
        const QString helper = qEnvironmentVariable("KENSA_HELPER");
        if (helper.isEmpty()) {
            if (!qEnvironmentVariableIsEmpty("CI"))
                QFAIL("KENSA_HELPER does not name the helper that cargo built");
            QSKIP("KENSA_HELPER does not name the helper that cargo built");
        }
        HostLauncher launcher(nativeConfig(helper));
        launcher.start();
        QTRY_COMPARE_WITH_TIMEOUT(launcher.state(), HostLauncher::State::Host, scaledMs(10000));
        HelperClient *client = launcher.client();
        QVERIFY(client);
        QSignalSpy replies(client, &HelperClient::reply);
        QSignalSpy failures(client, &HelperClient::requestFailed);

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("capture.tar"));
        const quint32 id = client->capture(path);
        QTRY_COMPARE_WITH_TIMEOUT(replies.count(), 1, scaledMs(20000));
        QCOMPARE(failures.count(), 0);
        const kensa::v1::Reply reply = replies.at(0).at(0).value<kensa::v1::Reply>();
        QCOMPARE(reply.id_proto(), id);
        QVERIFY(reply.error() == kensa::v1::ErrorGadget::Error::ERROR_NONE);
        QVERIFY(reply.hasCapture());

        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray archive = file.readAll();
        QCOMPARE(quint64(archive.size()), reply.capture().totalBytes());
        // The fixture host has only the comm files under its PID folders, which are not on the list, so no PID is in the archive
        QStringList names;
        QVERIFY2(memberNames(archive, names),
                 "the archive is not a ustar one that ends with two zero blocks");
        names.sort();
        QCOMPARE(names,
                 (QStringList{QStringLiteral("proc/loadavg"), QStringLiteral("proc/meminfo"),
                              QStringLiteral("proc/stat"), QStringLiteral("proc/sys/fs/file-nr"),
                              QStringLiteral("proc/uptime")}));
        QCOMPARE(launcher.state(), HostLauncher::State::Host);
    }
};

QTEST_GUILESS_MAIN(TestHelperReal)
#include "test_helper_real.moc"
