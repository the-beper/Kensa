// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The C++ side of the contract: every golden frame of protocol/golden decodes to the text the Rust side wrote, the frames split with their caps, and the store applies the samples as the diff the models need
#include <QDir>
#include <QFile>
#include <QtTest>

#include "GoldenText.h"
#include "protocol/Frame.h"
#include "protocol/ProtobufApply.h"
#include "protocol/SampleStore.h"

namespace {
QString goldenDir()
{
    return QStringLiteral(KENSA_SOURCE_DIR "/protocol/golden");
}

QByteArray readFile(const QString &name)
{
    QFile file(goldenDir() + QLatin1Char('/') + name);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// The first line where two texts differ, for a failure message that is not a megabyte
QString firstDifference(const QString &actual, const QString &expected)
{
    const QStringList a = actual.split(u'\n');
    const QStringList b = expected.split(u'\n');
    for (qsizetype i = 0; i < qMax(a.size(), b.size()); ++i) {
        if (a.value(i) != b.value(i)) {
            return QStringLiteral("line %1\n actual:   %2\n expected: %3")
                .arg(i + 1)
                .arg(a.value(i).left(300), b.value(i).left(300));
        }
    }
    return {};
}

// The Envelope bytes of a golden frame, with the frame's own length prefix checked against the cap its Hello announces
QByteArray body(const QString &name, quint32 cap)
{
    const QByteArray frame = readFile(name + QStringLiteral(".bin"));
    const kensa::FrameView view = kensa::nextFrame(frame, cap);
    return view.status == kensa::FrameStatus::Complete && view.size == frame.size()
               ? QByteArray(view.body.toByteArray())
               : QByteArray();
}

quint32 helperCap()
{
    kensa::v1::Envelope hello;
    QProtobufSerializer serializer;
    const QByteArray frame = readFile(QStringLiteral("hello.bin"));
    const kensa::FrameView view = kensa::nextFrame(frame, std::numeric_limits<quint32>::max());
    return hello.deserialize(&serializer, view.body) && hello.hasHello()
               ? hello.hello().maxFrameFromHelper()
               : 0;
}

QByteArray frameOf(const QByteArray &envelope)
{
    QByteArray frame(4, '\0');
    qToLittleEndian<quint32>(quint32(envelope.size()), frame.data());
    return frame + envelope;
}

kensa::v1::Sample decodeSample(const QByteArray &envelope)
{
    kensa::v1::Envelope decoded;
    QProtobufSerializer serializer;
    if (!decoded.deserialize(&serializer, envelope) || !decoded.hasSample()) {
        return {};
    }
    return decoded.sample();
}
} // namespace

class ProtocolTest : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void initTestCase()
    {
        // QtProtobuf warns about every malformed input, and the random-bytes test sends thousands
        QLoggingCategory::setFilterRules(QStringLiteral("qt.protobuf.warning=false"));
        kensa::ProtobufDecoder registers;
    }

    void goldenFramesDecodeToTheirText_data()
    {
        QTest::addColumn<QString>("name");
        const QStringList files =
            QDir(goldenDir()).entryList({QStringLiteral("*.bin")}, QDir::Files, QDir::Name);
        QVERIFY(files.size() >= 7);
        for (const QString &file : files) {
            QTest::newRow(qPrintable(file)) << file.chopped(4);
        }
    }

    void goldenFramesDecodeToTheirText()
    {
        QFETCH(QString, name);
        const quint32 cap = helperCap();
        QCOMPARE(cap, quint32(16 * 1024 * 1024));
        const QByteArray envelope = body(name, cap);
        QVERIFY2(!envelope.isEmpty(), "the frame is not a complete frame within the cap");
        kensa::v1::Envelope decoded;
        QProtobufSerializer serializer;
        QVERIFY(decoded.deserialize(&serializer, envelope));
        const QString actual = golden::render(decoded);
        const QString expected = QString::fromUtf8(readFile(name + QStringLiteral(".txt")));
        QVERIFY2(actual == expected, qPrintable(firstDifference(actual, expected)));
    }

    // QtProtobuf writes the Envelope back to the very bytes prost wrote
    void reserializingGivesTheRustBytes_data() { goldenFramesDecodeToTheirText_data(); }

    void reserializingGivesTheRustBytes()
    {
        QFETCH(QString, name);
        const QByteArray envelope = body(name, helperCap());
        kensa::v1::Envelope decoded;
        QProtobufSerializer serializer;
        QVERIFY(decoded.deserialize(&serializer, envelope));
        QCOMPARE(decoded.serialize(&serializer), envelope);
    }

    void framesSplitWithTheirCap()
    {
        const QByteArray ack = frameOf(QByteArray("\x22\x02\x08\x02", 4));
        QCOMPARE(ack, readFile(QStringLiteral("ack.bin")));

        QCOMPARE(kensa::nextFrame(ack.first(3), 1000).status, kensa::FrameStatus::NeedMore);
        QCOMPARE(kensa::nextFrame(ack.first(7), 1000).status, kensa::FrameStatus::NeedMore);
        QByteArray twice = ack;
        twice += ack;
        const kensa::FrameView complete = kensa::nextFrame(twice, 1000);
        QCOMPARE(complete.status, kensa::FrameStatus::Complete);
        QCOMPARE(complete.size, ack.size());
        QCOMPARE(complete.body.size(), 4);

        // the cap is checked on the prefix alone, before the body is there
        const QByteArray huge =
            frameOf(QByteArray()).replace(0, 4, QByteArray("\xff\xff\xff\xff", 4));
        QCOMPARE(kensa::nextFrame(huge, 1000).status, kensa::FrameStatus::TooLarge);
        QCOMPARE(kensa::nextFrame(ack, 3).status, kensa::FrameStatus::TooLarge);
        QCOMPARE(kensa::nextFrame(ack, 4).status, kensa::FrameStatus::Complete);
        QCOMPARE(kensa::nextFrame(frameOf(QByteArray()), 0).status, kensa::FrameStatus::Complete);
    }

    void storeAppliesTheSmallSamples()
    {
        const quint32 cap = helperCap();
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;

        QVERIFY(decoder.applyEnvelope(store, body(QStringLiteral("sample-small-first"), cap)));
        QCOMPARE(store.liveCount(), 5);
        QCOMPARE(store.update().inserted, (std::vector<quint32>{0, 1, 2, 3, 4}));
        QVERIFY(store.update().removed.empty());
        QCOMPARE(store.update().ignored, 0u);
        QCOMPARE(store.rows().at(2).comm, QByteArray("we\"ird\\na\xffme"));
        QCOMPARE(store.rows().at(2).cmdline,
                 QByteArray("/usr/bin/we\"ird\0line\nbreak\0\xff\xfe\0", 30));
        QVERIFY(store.rows().at(1).kernelThread);
        QCOMPARE(store.rows().at(2).cpuPermille, 120u);
        QCOMPARE(store.rows().at(2).state, 'R');
        QCOMPARE(store.rows().at(1).nice, -20);
        QCOMPARE(store.users().value(1000), QByteArray("user1000"));
        QCOMPARE(store.apps().value(1).name, QByteArray("Example \xc3\xa8"
                                                        "ditor"));
        QCOMPARE(store.system().cpuCorePermille.size(), size_t(4));
        QCOMPARE(store.system().memTotalKib, uint64_t(16000000));

        QVERIFY(decoder.applyEnvelope(store, body(QStringLiteral("sample-small-steady"), cap)));
        QCOMPARE(store.update().seq, uint64_t(2));
        QCOMPARE(store.update().removed, (std::vector<quint32>{2, 4}));
        QCOMPARE(store.update().inserted, (std::vector<quint32>{2, 5}));
        QCOMPARE(store.liveCount(), 5);
        QVERIFY(!store.rows().at(4).live);
        QCOMPARE(store.rows().at(2).pid, 900u);
        QCOMPARE(store.rows().at(2).comm, QByteArray("python3"));
        QCOMPARE(store.rows().at(5).pid, 901u);
        QCOMPARE(store.system().cpuTotalPermille, 480u);

        // the changed list holds the slots whose values moved, with the roles that moved
        bool sawSlotZero = false;
        for (const kensa::SlotChange &change : store.update().changed) {
            if (change.slot == 0) {
                sawSlotZero = true;
                QCOMPARE(change.roles, quint16(kensa::CpuRole | kensa::MemoryRole));
            }
            // slot 1 and slot 3 kept every value
            QVERIFY(change.slot != 1 && change.slot != 3);
        }
        QVERIFY(sawSlotZero);

        // the same values again change nothing
        QVERIFY(decoder.applyEnvelope(store, body(QStringLiteral("sample-small-steady"), cap)));
        // only the two slots that arrive as new again are rebuilt, and they take their values again
        for (const kensa::SlotChange &change : store.update().changed) {
            QVERIFY(change.slot == 2 || change.slot == 5);
        }
        QCOMPARE(store.update().inserted.size(), size_t(2));
    }

    void storeReplaysTheHostFrames()
    {
        const quint32 cap = helperCap();
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        const QString first = QString::fromUtf8(readFile(QStringLiteral("sample-host-first.txt")));
        const QString steady =
            QString::fromUtf8(readFile(QStringLiteral("sample-host-steady.txt")));

        QVERIFY(decoder.applyEnvelope(store, body(QStringLiteral("sample-host-first"), cap)));
        QCOMPARE(store.liveCount(), first.count(QStringLiteral("\nnew ")));
        QCOMPARE(qsizetype(store.update().inserted.size()), store.liveCount());
        QVERIFY(!store.update().changed.empty());
        QCOMPARE(store.update().ignored, 0u);

        QVERIFY(decoder.applyEnvelope(store, body(QStringLiteral("sample-host-steady"), cap)));
        QCOMPARE(store.liveCount(), steady.count(QStringLiteral("\nrow ")));
        QCOMPARE(qsizetype(store.update().inserted.size()), steady.count(QStringLiteral("\nnew ")));
        QVERIFY(!store.update().removed.empty());
        QCOMPARE(store.update().ignored, 0u);
    }

    void storeRefusesWhatIsInconsistent()
    {
        kensa::SampleStore store;
        store.begin(1, 0, 0);
        kensa::NewRow row;
        row.slot = kensa::SampleStore::MaxSlots;
        QVERIFY(!store.insert(std::move(row)));
        QCOMPARE(store.liveCount(), 0);

        row = {};
        row.slot = 3;
        QVERIFY(store.insert(std::move(row)));
        QVERIFY(!store.remove(2));
        QVERIFY(!store.remove(99));

        const std::vector<quint32> slotIds{3, 7};
        const std::vector<quint32> cpu{5};
        kensa::ColumnSpans columns;
        columns.slot = slotIds;
        columns.cpuPermille = cpu;
        QVERIFY(!store.applyColumns(columns));

        const std::vector<quint32> cpuTwo{5, 6};
        columns.cpuPermille = cpuTwo;
        QVERIFY(store.applyColumns(columns));
        QCOMPARE(store.update().ignored, 1u);
        QCOMPARE(store.rows().at(3).cpuPermille, 5u);
    }

    void randomBytesNeverCrashTheDecoder()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        uint64_t state = 0x9e3779b97f4a7c15ULL;
        int accepted = 0;
        for (int round = 0; round < 3000; ++round) {
            QByteArray bytes(round % 96, '\0');
            for (char &byte : bytes) {
                state = state * 6364136223846793005ULL + 1442695040888963407ULL;
                byte = char(state >> 56);
            }
            accepted += decoder.applyEnvelope(store, bytes) ? 1 : 0;
        }
        // an envelope with a sample is rare in noise, and an accepted one must leave a store that still works
        QVERIFY(accepted < 300);
        QVERIFY(store.liveCount() >= 0);
    }

    // a sample built here goes through the same path as one from the helper
    void aSampleBuiltInCodeAppliesLikeTheOneFromTheWire()
    {
        kensa::v1::Sample sample;
        sample.setSeq(9);
        kensa::v1::NewProcess process;
        process.setSlot(1);
        process.setPid(42);
        process.setComm("sh");
        sample.setNewProcesses({process});
        kensa::v1::Columns columns;
        columns.setSlot({1});
        columns.setCpuPermille({77});
        sample.setColumns(columns);
        kensa::v1::Envelope envelope;
        envelope.setSample(sample);
        QProtobufSerializer serializer;

        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(decoder.applyEnvelope(store, envelope.serialize(&serializer)));
        QCOMPARE(store.rows().at(1).pid, 42u);
        QCOMPARE(store.rows().at(1).cpuPermille, 77u);
        QCOMPARE(decodeSample(envelope.serialize(&serializer)).seq(), uint64_t(9));
    }
};

QTEST_GUILESS_MAIN(ProtocolTest)
#include "test_protocol.moc"
