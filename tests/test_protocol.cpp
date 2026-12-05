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
    const kensa::FrameView view = kensa::nextFrame(frame, kensa::HelloFrameCap);
    return hello.deserialize(&serializer, view.body) && hello.hasHello()
               ? kensa::frameCap(hello.hello().maxFrameFromHelper())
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
kensa::v1::NewProcess newProcess(quint32 slot, quint32 pid = 1)
{
    kensa::v1::NewProcess process;
    process.setSlot(slot);
    process.setPid(pid);
    process.setComm("p");
    return process;
}

QByteArray envelopeOf(const kensa::v1::Sample &sample)
{
    kensa::v1::Envelope envelope;
    envelope.setSample(sample);
    QProtobufSerializer serializer;
    return envelope.serialize(&serializer);
}

QByteArray varint(quint64 value)
{
    QByteArray out;
    do {
        const char byte = char(value & 0x7f);
        value >>= 7;
        out.append(value ? char(byte | 0x80) : byte);
    } while (value);
    return out;
}

// A length-delimited field with a one-byte tag
QByteArray lenField(char tag, const QByteArray &body)
{
    return QByteArray(1, tag) + varint(quint64(body.size())) + body;
}

QByteArray repeated(const char *entry, size_t count)
{
    QByteArray out;
    for (size_t i = 0; i < count; ++i) {
        out.append(entry, 2);
    }
    return out;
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

        // the same sample again frees slots that are no longer live: refused, and nothing moves
        const uint64_t seq = store.update().seq;
        QVERIFY(!decoder.applyEnvelope(store, body(QStringLiteral("sample-small-steady"), cap)));
        QCOMPARE(store.update().seq, seq);
        QCOMPARE(store.liveCount(), 5);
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

        QVERIFY(decoder.applyEnvelope(store, body(QStringLiteral("sample-host-steady"), cap)));
        QCOMPARE(store.liveCount(), steady.count(QStringLiteral("\nrow ")));
        QCOMPARE(qsizetype(store.update().inserted.size()), steady.count(QStringLiteral("\nnew ")));
        QVERIFY(!store.update().removed.empty());
    }

    void storeRefusesWhatIsInconsistent()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        kensa::v1::Sample first;
        first.setSeq(1);
        first.setNewProcesses({newProcess(0), newProcess(1), newProcess(2)});
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(first)));
        // slot 1 is dead below the end of the rows
        kensa::v1::Sample second;
        second.setSeq(2);
        second.setGone({1});
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(second)));
        QCOMPARE(store.liveCount(), 2);

        // each of these carries a valid new row and user besides the fault, so that a partial apply would show
        auto refused = [&](const char *what, auto &&mutate) {
            kensa::v1::Sample sample;
            sample.setSeq(3);
            sample.setNewProcesses({newProcess(3, 77)});
            kensa::v1::User user;
            user.setUid(5);
            sample.setUsers({user});
            mutate(sample);
            QVERIFY2(!decoder.applyEnvelope(store, envelopeOf(sample)), what);
            QCOMPARE(store.liveCount(), 2);
            QCOMPARE(store.update().seq, uint64_t(2));
            QCOMPARE(store.rows().size(), size_t(3));
            QVERIFY(store.users().isEmpty());
        };
        refused("gone of a slot that is not live", [](kensa::v1::Sample &s) { s.setGone({1}); });
        refused("gone of a slot beyond the rows", [](kensa::v1::Sample &s) { s.setGone({99}); });
        refused("gone listed twice", [](kensa::v1::Sample &s) { s.setGone({2, 2}); });
        refused("new row on a live slot", [](kensa::v1::Sample &s) {
            s.setNewProcesses({newProcess(3, 77), newProcess(0, 78)});
        });
        refused("new row listed twice", [](kensa::v1::Sample &s) {
            s.setNewProcesses({newProcess(3, 77), newProcess(3, 78)});
        });
        refused("slot beyond the rows plus the new ones", [](kensa::v1::Sample &s) {
            s.setNewProcesses({newProcess(3, 77), newProcess(1000, 78)});
        });
        refused("slot at the cap", [](kensa::v1::Sample &s) {
            s.setNewProcesses({newProcess(3, 77), newProcess(kensa::SampleStore::MaxSlots)});
        });
        refused("column of the wrong length", [](kensa::v1::Sample &s) {
            kensa::v1::Columns c;
            c.setSlot({0, 2});
            c.setCpuPermille({5});
            s.setColumns(c);
        });
        refused("column slot that is not live", [](kensa::v1::Sample &s) {
            kensa::v1::Columns c;
            c.setSlot({0, 1});
            s.setColumns(c);
        });
        refused("column slot at the cap", [](kensa::v1::Sample &s) {
            kensa::v1::Columns c;
            c.setSlot({kensa::SampleStore::MaxSlots});
            s.setColumns(c);
        });
        refused("column slot listed twice", [](kensa::v1::Sample &s) {
            kensa::v1::Columns c;
            c.setSlot({2, 2});
            s.setColumns(c);
        });
        refused("state above 127", [](kensa::v1::Sample &s) {
            kensa::v1::Columns c;
            c.setSlot({0});
            c.setState(QByteArray("\xc8", 1));
            s.setColumns(c);
        });

        // a slot freed and taken again in one sample, and a dead slot taken, are fine, and the store still works after the refusals
        kensa::v1::Sample reuse;
        reuse.setSeq(4);
        reuse.setGone({2});
        reuse.setNewProcesses({newProcess(2, 500), newProcess(1, 501)});
        kensa::v1::Columns columns;
        columns.setSlot({2, 1});
        columns.setCpuPermille({9, 8});
        reuse.setColumns(columns);
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(reuse)));
        QCOMPARE(store.liveCount(), 3);
        QCOMPARE(store.rows().at(2).pid, 500u);
        QCOMPARE(store.rows().at(1).cpuPermille, 8u);
    }

    void hostileFramesAreRefusedCheaply()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;

        // an inner length that runs past the end of the frame
        QVERIFY(!decoder.applyEnvelope(store, QByteArray("\x1a\x7f\x08\x01", 4)));
        QVERIFY(!decoder.applyEnvelope(store, lenField(0x1a, QByteArray("\x3a\x05\x08", 3))));

        // many empty repeated entries: more than the cap is refused before an object is made for each, fewer fail on the duplicate slot
        QVERIFY(!decoder.applyEnvelope(
            store, lenField(0x1a, repeated("\x3a\x00", kensa::SampleStore::MaxSlots + 1))));
        QVERIFY(!decoder.applyEnvelope(store, lenField(0x1a, repeated("\x3a\x00", 5000))));
        QVERIFY(!decoder.applyEnvelope(
            store, lenField(0x1a, repeated("\x2a\x00", kensa::SampleStore::MaxUsers + 1))));
        QVERIFY(!decoder.applyEnvelope(
            store, lenField(0x1a, repeated("\x32\x00", kensa::SampleStore::MaxApps + 1))));

        // a packed array that claims more bytes than any legal sample has
        const QByteArray cpu = QByteArray(1, '\x12')
                               + varint(10u * kensa::SampleStore::MaxSlots + 1)
                               + QByteArray(10u * kensa::SampleStore::MaxSlots + 1, '\0');
        QVERIFY(!decoder.applyEnvelope(store, lenField(0x1a, lenField(0x4a, cpu))));
        QCOMPARE(store.liveCount(), 0);
        QVERIFY(store.rows().empty());
    }

    void textBeyondTheCapsIsCut()
    {
        kensa::v1::NewProcess process = newProcess(0);
        process.setComm(QByteArray(100, 'c'));
        process.setCmdline(QByteArray(40000, 'a'));
        process.setExe(QByteArray(5000, 'e'));
        process.setCgroup(QByteArray(5000, 'g'));
        kensa::v1::Sample sample;
        sample.setNewProcesses({process});
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(sample)));
        QCOMPARE(store.rows().at(0).comm.size(), kensa::SampleStore::MaxComm);
        QCOMPARE(store.rows().at(0).cmdline.size(), kensa::SampleStore::MaxCmdline);
        QCOMPARE(store.rows().at(0).exe.size(), kensa::SampleStore::MaxPath);
        QCOMPARE(store.rows().at(0).cgroup.size(), kensa::SampleStore::MaxPath);
    }

    void theCapInForceIsTheSmallerOne()
    {
        QCOMPARE(kensa::frameCap(100), 100u);
        QCOMPARE(kensa::frameCap(std::numeric_limits<quint32>::max()), kensa::LocalFrameCap);
        QCOMPARE(kensa::frameCap(0), 0u);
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
        process.setSlot(0);
        process.setPid(42);
        process.setComm("sh");
        sample.setNewProcesses({process});
        kensa::v1::Columns columns;
        columns.setSlot({0});
        columns.setCpuPermille({77});
        sample.setColumns(columns);
        kensa::v1::Envelope envelope;
        envelope.setSample(sample);
        QProtobufSerializer serializer;

        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(decoder.applyEnvelope(store, envelope.serialize(&serializer)));
        QCOMPARE(store.rows().at(0).pid, 42u);
        QCOMPARE(store.rows().at(0).cpuPermille, 77u);
        QCOMPARE(decodeSample(envelope.serialize(&serializer)).seq(), uint64_t(9));
    }
};

QTEST_GUILESS_MAIN(ProtocolTest)
#include "test_protocol.moc"
