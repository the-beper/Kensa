// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The C++ side of the contract: every golden frame of protocol/golden decodes and serialises back to the bytes the Rust side wrote, the schema id is the hash of the schema file, the frames split with their caps, and the store applies the samples as the diff the models need and refuses what is inconsistent
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QtTest>

#include <algorithm>
#include <iterator>

#include "Noise.h"
#include "protocol/Frame.h"
#include "protocol/ProtobufApply.h"
#include "protocol/SampleStore.h"
#include "protocol/SchemaId.h"

namespace {
using TextStateValue = kensa::v1::TextStateGadget::TextState;

QString goldenDir()
{
    return QStringLiteral(KENSA_SOURCE_DIR "/protocol/golden");
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QByteArray readGolden(const QString &name)
{
    return readFile(goldenDir() + QLatin1Char('/') + name);
}

// The Envelope bytes of a golden frame, with the frame's own length prefix checked against the cap
QByteArray body(const QString &name, quint32 cap = kensa::LocalFrameCap)
{
    const QByteArray frame = readGolden(name + QStringLiteral(".bin"));
    const kensa::FrameView view = kensa::nextFrame(frame, cap);
    return view.status == kensa::FrameStatus::Complete && view.size == frame.size()
               ? QByteArray(view.body.toByteArray())
               : QByteArray();
}

QByteArray frameOf(const QByteArray &envelope)
{
    QByteArray frame(4, '\0');
    qToLittleEndian<quint32>(quint32(envelope.size()), frame.data());
    return frame + envelope;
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
QByteArray lenField(char tag, const QByteArray &content)
{
    return QByteArray(1, tag) + varint(quint64(content.size())) + content;
}

// The scan on a whole envelope; a string builder does not convert to a view
bool scan(const QByteArray &envelope)
{
    return kensa::withinLimits(envelope);
}

QByteArray tagOf(quint32 field, int wire)
{
    return varint((quint64(field) << 3) | quint64(wire));
}

QByteArray fieldOf(quint32 field, const QByteArray &content)
{
    return tagOf(field, 2) + varint(quint64(content.size())) + content;
}

// The Envelope bytes of a Sample that holds `content` in the message the fields of `path` lead to
QByteArray atPath(const QList<quint32> &path, const QByteArray &content)
{
    QByteArray out = content;
    for (auto it = path.crbegin(); it != path.crend(); ++it) {
        out = fieldOf(*it, out);
    }
    return fieldOf(3, out);
}

// A sample in an envelope: the bytes of its fields in a field 3 of the envelope
QByteArray sampleBytes(const QByteArray &fields)
{
    return lenField(0x1a, fields);
}

kensa::v1::ProcessInfo info(quint32 slot, quint32 pid, const char *comm = "p")
{
    kensa::v1::ProcessInfo process;
    process.setSlot(slot);
    process.setPid(pid);
    process.setStartTime(pid + 1000u);
    process.setComm(comm);
    return process;
}

kensa::v1::ProcessInfo withText(kensa::v1::ProcessInfo process, TextStateValue state,
                                const char *cmdline = "")
{
    process.setText(state);
    process.setCmdline(cmdline);
    return process;
}

kensa::v1::App app(quint32 slot, const char *id = "a")
{
    kensa::v1::App out;
    out.setSlot(slot);
    out.setAppId(id);
    return out;
}

kensa::v1::Columns columnsOf(const QList<quint32> &rows)
{
    kensa::v1::Columns c;
    c.setSlot(rows);
    return c;
}

kensa::v1::IoColumns ioOf(const QList<quint32> &rows, quint64 value)
{
    kensa::v1::IoColumns io;
    io.setSlot(rows);
    QtProtobuf::uint64List reads;
    QtProtobuf::uint64List writes;
    for (qsizetype i = 0; i < rows.size(); ++i) {
        reads.append(value);
        writes.append(value + 1);
    }
    io.setReadBps(reads);
    io.setWriteBps(writes);
    return io;
}

// Applies a golden frame to the store
bool applyGolden(kensa::ProtobufDecoder &decoder, kensa::SampleStore &store, const char *name)
{
    return decoder.applyEnvelope(store, body(QString::fromLatin1(name)));
}

// The bytes of a message of random fields: mostly the numbers and the wire types of the schema, now and then a field 0, a large number or a group, and below the top level length-delimited fields that hold a message, a run of varints or bytes
QByteArray randomMessage(Noise &noise, int depth)
{
    static constexpr int wires[] = {0, 0, 0, 2, 2, 2, 2, 1, 5, 3, 7};
    QByteArray out;
    for (int fields = noise.below(7); fields > 0; --fields) {
        quint32 field = quint32(1 + noise.below(17));
        if (noise.below(12) == 0) {
            field = quint32(noise.below(4) == 0 ? noise.below(1 << 20) : noise.below(40));
        }
        const int wire = wires[noise.below(int(std::size(wires)))];
        out += tagOf(field, wire);
        switch (wire) {
        case 0:
            // a varint, now and then one that never ends
            out += noise.below(8) == 0 ? noise.bytes(noise.below(12))
                                       : varint(noise.next() >> noise.below(33));
            break;
        case 1:
            out += noise.bytes(8);
            break;
        case 5:
            out += noise.bytes(4);
            break;
        case 2: {
            QByteArray content;
            switch (noise.below(3)) {
            case 0:
                content = depth > 0 ? randomMessage(noise, depth - 1) : QByteArray();
                break;
            case 1:
                for (int n = noise.below(8); n > 0; --n) {
                    content += varint(noise.next() >> noise.below(33));
                }
                break;
            default:
                content = noise.bytes(noise.below(24));
                break;
            }
            out += varint(quint64(content.size())) + content;
            break;
        }
        default:
            out += noise.bytes(noise.below(6));
            break;
        }
    }
    return out;
}

// An envelope with a body of the helper's kinds or of the app's, and now and then a second field: the outer tag is the one the client reads, the inner bytes are noise
QByteArray taggedNoise(Noise &noise, quint32 &outer)
{
    static constexpr quint32 tags[] = {1, 3, 6, 7, 1, 3, 6, 7, 2, 4, 5, 8, 9, 30};
    outer = tags[noise.below(int(std::size(tags)))];
    QByteArray out = fieldOf(outer, noise.below(4) == 0 ? noise.bytes(noise.below(60))
                                                        : randomMessage(noise, 3));
    if (noise.below(4) == 0) {
        out += fieldOf(tags[noise.below(int(std::size(tags)))], randomMessage(noise, 2));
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

    void goldenFramesDecodeAndReserializeToTheRustBytes_data()
    {
        QTest::addColumn<QString>("name");
        const QStringList files =
            QDir(goldenDir()).entryList({QStringLiteral("*.bin")}, QDir::Files, QDir::Name);
        QVERIFY(files.size() >= 30);
        for (const QString &file : files) {
            QTest::newRow(qPrintable(file)) << file.chopped(4);
        }
    }

    // QtProtobuf writes every envelope back to the very bytes prost wrote
    void goldenFramesDecodeAndReserializeToTheRustBytes()
    {
        QFETCH(QString, name);
        const QByteArray envelope = body(name);
        QVERIFY2(!envelope.isEmpty(), "the frame is not a complete frame within the cap");
        kensa::v1::Envelope decoded;
        QProtobufSerializer serializer;
        QVERIFY(decoded.deserialize(&serializer, envelope));
        QCOMPARE(decoded.serialize(&serializer), envelope);
        // the scan lets every sample and hello of the helper through, a reply that has no body or a capture's, a chunk of a capture, and no other body until the client reads it
        QCOMPARE(scan(envelope), name.startsWith(QLatin1String("sample-"))
                                     || name.startsWith(QLatin1String("hello"))
                                     || name == QLatin1String("reply-busy")
                                     || name == QLatin1String("reply-capture")
                                     || name == QLatin1String("event-capture-chunk"));
    }

    void theHelloGoldenCarriesTheLimitsTheAppUses()
    {
        kensa::v1::Envelope decoded;
        QProtobufSerializer serializer;
        QVERIFY(
            decoded.deserialize(&serializer, body(QStringLiteral("hello"), kensa::HelloFrameCap)));
        QVERIFY(decoded.hasHello());
        const kensa::v1::Hello hello = decoded.hello();
        QCOMPARE(hello.versionMajor(), 1u);
        QCOMPARE(hello.limits().maxFrameFromHelper(), 16u * 1024 * 1024);
        QCOMPARE(kensa::frameCap(hello.limits().maxFrameFromHelper()), kensa::LocalFrameCap);
        QCOMPARE(hello.limits().maxFrameToHelper(), 65536u);
        // the limits the store applies on its own are the ones the helper announces
        QCOMPARE(hello.limits().maxProcesses(), kensa::SampleStore::MaxSlots);
        QCOMPARE(size_t(hello.limits().maxUsers()), kensa::SampleStore::MaxUsers);
        QCOMPARE(size_t(hello.limits().maxApps()), kensa::SampleStore::MaxApps);
        QVERIFY(!hello.capabilities().sandboxed());
        QCOMPARE(hello.processName(), QByteArray("kensa-helper"));
        decoded = {};
        QVERIFY(decoded.deserialize(&serializer, body(QStringLiteral("hello-sandboxed"))));
        QVERIFY(decoded.hello().capabilities().sandboxed());
    }

    void theSchemaIdIsTheFnvOfTheProtoFile()
    {
        const QByteArray file = readFile(QStringLiteral(KENSA_SOURCE_DIR "/protocol/kensa.proto"));
        QVERIFY(!file.isEmpty());
        const auto *bytes = reinterpret_cast<const unsigned char *>(file.constData());
        QCOMPARE(kensa::SchemaId, kensa::fnv1a64(bytes, size_t(file.size())));
        // the published values of the function, so that a wrong function cannot agree with itself
        QCOMPARE(kensa::fnv1a64(nullptr, 0), uint64_t(0xcbf29ce484222325ULL));
        QCOMPARE(kensa::fnv1a64(reinterpret_cast<const unsigned char *>("a"), 1),
                 uint64_t(0xaf63dc4c8601ec8cULL));
        QCOMPARE(kensa::fnv1a64(reinterpret_cast<const unsigned char *>("foobar"), 6),
                 uint64_t(0x85944171f73967e8ULL));
    }

    void framesSplitWithTheirCap()
    {
        const QByteArray ack = frameOf(QByteArray("\x22\x02\x08\x02", 4));
        QCOMPARE(ack, readGolden(QStringLiteral("ack.bin")));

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
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;

        QVERIFY(applyGolden(decoder, store, "sample-small-first"));
        QCOMPARE(store.liveCount(), 11);
        QCOMPARE(store.update().inserted.size(), size_t(11));
        QVERIFY(store.update().removed.empty());
        // the user's own processes come first, in the lowest slots
        QCOMPARE(store.rows().at(0).pid, 300u);
        QCOMPARE(store.rows().at(0).comm, QByteArray("we\"ird\\na\xffme"));
        QCOMPARE(store.rows().at(0).cmdline,
                 QByteArray("/usr/bin/we\"ird\0line\nbreak\0\xff\xfe\0", 30));
        QCOMPARE(store.rows().at(0).cpuPermille, 120u);
        QCOMPARE(store.rows().at(0).state, 'R');
        QCOMPARE(store.rows().at(0).appSlot, 1u);
        QCOMPARE(store.rows().at(9).pid, 1u);
        QVERIFY(store.rows().at(10).kernelThread);
        QCOMPARE(store.rows().at(10).nice, -20);
        QVERIFY(store.rows().at(0).hasIo);
        QVERIFY(!store.rows().at(9).hasIo);
        QVERIFY(store.rows().at(3).hasGpu);
        QCOMPARE(store.rows().at(3).gpuBusyPermille, 250u);
        QVERIFY(!store.rows().at(0).hasGpu);
        QCOMPARE(store.rows().at(4).text, kensa::RowText::Pending);
        QCOMPARE(store.users().value(1000), QByteArray("user1000"));
        QCOMPARE(store.apps().size(), 2);
        QCOMPARE(store.apps().value(1).name, QByteArray("Example \xc3\xa8"
                                                        "ditor"));
        QVERIFY(store.apps().value(2).iconFile);
        QCOMPARE(store.system().cpuCorePermille().size(), qsizetype(4));
        QCOMPARE(store.system().memory().totalKib(), quint64(16000000));
        QCOMPARE(store.system().threadsTotal(), 410u);

        // the same sample again names slots that are live: refused, and nothing moves
        QVERIFY(!applyGolden(decoder, store, "sample-small-first"));
        QCOMPARE(store.update().seq, uint64_t(1));
        QCOMPARE(store.liveCount(), 11);

        QVERIFY(applyGolden(decoder, store, "sample-small-steady"));
        QCOMPARE(store.update().seq, uint64_t(2));
        QCOMPARE(store.update().removed, (std::vector<quint32>{0, 2, 3}));
        QCOMPARE(store.update().inserted, (std::vector<quint32>{0, 2}));
        QCOMPARE(store.liveCount(), 10);
        QCOMPARE(store.rows().at(0).pid, 900u);
        QCOMPARE(store.rows().at(0).comm, QByteArray("python3"));
        QCOMPARE(store.rows().at(2).pid, 901u);
        QCOMPARE(store.system().cpuTotalPermille(), 480u);
        // app 2 went with its last processes, and app 1 stays
        QCOMPARE(store.apps().size(), 1);
        QVERIFY(store.apps().contains(1));
        // the player is gone with its sparse values
        QVERIFY(!store.rows().at(3).live);
    }

    void eachTextStateDoesWhatItSays()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(applyGolden(decoder, store, "sample-small-first"));
        QCOMPARE(store.rows().at(8).cmdline, QByteArray("child\0", 6));
        QVERIFY(applyGolden(decoder, store, "sample-small-steady"));
        // present replaces
        QCOMPARE(store.rows().at(5).comm, QByteArray("editor"));
        QCOMPARE(store.rows().at(5).cmdline, QByteArray("editor\0notes.txt\0", 17));
        QCOMPARE(store.rows().at(5).text, kensa::RowText::Present);
        // pending clears, and the name moves
        QCOMPARE(store.rows().at(6).comm, QByteArray("python3"));
        QVERIFY(store.rows().at(6).cmdline.isEmpty() && store.rows().at(6).exe.isEmpty());
        QCOMPARE(store.rows().at(6).text, kensa::RowText::Pending);
        // unavailable clears
        QVERIFY(store.rows().at(7).cmdline.isEmpty());
        QCOMPARE(store.rows().at(7).text, kensa::RowText::Unavailable);
        // unchanged keeps the text, though the parent moved
        QCOMPARE(store.rows().at(8).ppid, 1u);
        QCOMPARE(store.rows().at(8).cmdline, QByteArray("child\0", 6));
        // the text of a row that went out pending is delivered
        QCOMPARE(store.rows().at(4).text, kensa::RowText::Present);
        QCOMPARE(store.rows().at(4).cmdline, QByteArray("worker\0--queue\0", 15));
    }

    void aChangedRecordKeepsTheRowAndRaisesItsRoles()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(applyGolden(decoder, store, "sample-small-first"));
        QVERIFY(applyGolden(decoder, store, "sample-small-steady"));
        // no remove and no insert for the rows that were changed
        for (const quint32 slot : {4u, 5u, 6u, 7u, 8u}) {
            QVERIFY(std::find(store.update().removed.begin(), store.update().removed.end(), slot)
                    == store.update().removed.end());
            QVERIFY(std::find(store.update().inserted.begin(), store.update().inserted.end(), slot)
                    == store.update().inserted.end());
        }
        QHash<quint32, quint16> roles;
        for (const kensa::SlotChange &change : store.update().changed) {
            QVERIFY2(!roles.contains(change.slot), "a slot appears once in the update");
            roles.insert(change.slot, change.roles);
        }
        QVERIFY(roles.value(5) & kensa::NameRole);
        QVERIFY(roles.value(5) & kensa::TextRole);
        QCOMPARE(roles.value(8) & (kensa::ParentRole | kensa::NameRole | kensa::TextRole),
                 int(kensa::ParentRole));
        QVERIFY(roles.value(4) & kensa::TextRole);
    }

    void hiddenHeartbeatAndDeviceSamplesApply()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(applyGolden(decoder, store, "sample-devices-first"));
        QCOMPARE(store.disks().size(), 2);
        QCOMPARE(store.nets().size(), 2);
        QCOMPARE(store.gpus().size(), 1);
        QCOMPARE(store.cpu().online().size(), qsizetype(4));
        QCOMPARE(store.disks().value(1).name(), QByteArray("nvme0n1"));
        QCOMPARE(store.nets().value(3).addresses().size(), qsizetype(2));
        QCOMPARE(store.system().disks().size(), qsizetype(2));
        QVERIFY(applyGolden(decoder, store, "sample-devices-change"));
        QCOMPARE(store.disks().size(), 1);
        QVERIFY(!store.disks().contains(2));
        QCOMPARE(store.nets().size(), 3);
        QVERIFY(!store.nets().value(3).up());
        QVERIFY(store.nets().value(3).addresses().isEmpty());
        QCOMPARE(store.cpu().online().size(), qsizetype(4));
        QCOMPARE(store.system().cpuTotalPermille(), 340u);

        // a hidden sample carries the system and no process part, a heartbeat the header only
        kensa::SampleStore processes;
        QVERIFY(applyGolden(decoder, processes, "sample-small-first"));
        QVERIFY(applyGolden(decoder, processes, "sample-hidden"));
        QCOMPARE(processes.update().seq, uint64_t(3));
        QCOMPARE(processes.liveCount(), 11);
        QVERIFY(processes.update().changed.empty() && processes.update().inserted.empty());
        QCOMPARE(processes.system().cpuTotalPermille(), 77u);
        QVERIFY(applyGolden(decoder, processes, "sample-heartbeat"));
        QCOMPARE(processes.update().seq, uint64_t(4));
        QCOMPARE(processes.update().skipped, 2u);
        QCOMPARE(processes.system().cpuTotalPermille(), 77u);
        QCOMPARE(processes.liveCount(), 11);
    }

    void storeReplaysTheHostFrames()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(applyGolden(decoder, store, "sample-host-first"));
        QCOMPARE(store.liveCount(), 554);
        QCOMPARE(qsizetype(store.update().inserted.size()), store.liveCount());
        QVERIFY(!store.update().changed.empty());
        QVERIFY(applyGolden(decoder, store, "sample-host-steady"));
        QCOMPARE(store.liveCount(), 549);
        QVERIFY(!store.update().removed.empty());
        QVERIFY(!store.update().inserted.empty());
    }

    void storeRefusesWhatIsInconsistent()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        kensa::v1::Sample first;
        first.setSeq(1);
        kensa::v1::ProcessInfo named = info(0, 10);
        named.setAppSlot(1);
        first.setAdded({named, info(1, 11), info(2, 12)});
        first.setApps({app(1)});
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(first)));
        // slot 1 is dead below the end of the rows
        kensa::v1::Sample second;
        second.setSeq(2);
        second.setGone({1});
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(second)));
        QCOMPARE(store.liveCount(), 2);

        // each of these carries a valid added row and user besides the fault, so that a partial apply would show
        auto refused = [&](const char *what, auto &&mutate) {
            kensa::v1::Sample sample;
            sample.setSeq(3);
            sample.setAdded({info(3, 77)});
            kensa::v1::User user;
            user.setUid(5);
            sample.setUsers({user});
            mutate(sample);
            QVERIFY2(!decoder.applyEnvelope(store, envelopeOf(sample)), what);
            QCOMPARE(store.liveCount(), 2);
            QCOMPARE(store.update().seq, uint64_t(2));
            QCOMPARE(store.rows().size(), size_t(3));
            QVERIFY(store.users().isEmpty());
            QCOMPARE(store.apps().size(), 1);
        };
        refused("gone of a slot that is not live", [](kensa::v1::Sample &s) { s.setGone({1}); });
        refused("gone of a slot beyond the rows", [](kensa::v1::Sample &s) { s.setGone({99}); });
        refused("gone listed twice", [](kensa::v1::Sample &s) { s.setGone({2, 2}); });
        refused("added on a live slot",
                [](kensa::v1::Sample &s) { s.setAdded({info(3, 77), info(0, 78)}); });
        refused("added listed twice",
                [](kensa::v1::Sample &s) { s.setAdded({info(3, 77), info(3, 78)}); });
        refused("slot beyond the rows plus the added",
                [](kensa::v1::Sample &s) { s.setAdded({info(3, 77), info(1000, 78)}); });
        refused("slot at the cap", [](kensa::v1::Sample &s) {
            s.setAdded({info(3, 77), info(kensa::SampleStore::MaxSlots, 78)});
        });
        refused("added with unchanged text", [](kensa::v1::Sample &s) {
            s.setAdded({withText(info(3, 77), TextStateValue::TEXT_STATE_UNCHANGED)});
        });
        refused("changed for a slot that is not live", [](kensa::v1::Sample &s) {
            s.setChanged({withText(info(1, 11), TextStateValue::TEXT_STATE_UNCHANGED)});
        });
        refused("changed for another pid", [](kensa::v1::Sample &s) {
            s.setChanged({withText(info(0, 99), TextStateValue::TEXT_STATE_UNCHANGED)});
        });
        refused("changed for another start time", [](kensa::v1::Sample &s) {
            kensa::v1::ProcessInfo record = info(0, 10);
            record.setStartTime(5);
            s.setChanged({record});
        });
        refused("changed on the slot of an added record", [](kensa::v1::Sample &s) {
            s.setAdded({info(1, 77)});
            s.setChanged({withText(info(1, 77), TextStateValue::TEXT_STATE_UNCHANGED)});
        });
        refused("changed for a slot that goes", [](kensa::v1::Sample &s) {
            s.setGone({0});
            s.setChanged({withText(info(0, 10), TextStateValue::TEXT_STATE_UNCHANGED)});
        });
        refused("an added process names an app that is not live", [](kensa::v1::Sample &s) {
            kensa::v1::ProcessInfo record = info(3, 77);
            record.setAppSlot(2);
            s.setAdded({record});
        });
        refused("a changed record names an app that is not live", [](kensa::v1::Sample &s) {
            kensa::v1::ProcessInfo record =
                withText(info(0, 10), TextStateValue::TEXT_STATE_UNCHANGED);
            record.setAppSlot(7);
            s.setChanged({record});
        });
        refused("app slot 0", [](kensa::v1::Sample &s) { s.setApps({app(0)}); });
        refused("app slot at the cap", [](kensa::v1::Sample &s) {
            s.setApps({app(quint32(kensa::SampleStore::MaxApps))});
        });
        refused("column of the wrong length", [](kensa::v1::Sample &s) {
            kensa::v1::Columns c = columnsOf({0, 2});
            c.setCpuPermille({5});
            s.setColumns(c);
        });
        refused("column slot that is not live",
                [](kensa::v1::Sample &s) { s.setColumns(columnsOf({0, 1})); });
        refused("column slot at the cap", [](kensa::v1::Sample &s) {
            s.setColumns(columnsOf({kensa::SampleStore::MaxSlots}));
        });
        refused("column slot listed twice",
                [](kensa::v1::Sample &s) { s.setColumns(columnsOf({2, 2})); });
        refused("state above 127", [](kensa::v1::Sample &s) {
            kensa::v1::Columns c = columnsOf({0});
            c.setState(QByteArray("\xc8", 1));
            s.setColumns(c);
        });
        refused("io slot that is not live", [](kensa::v1::Sample &s) { s.setIo(ioOf({1}, 5)); });
        refused("io slot listed twice", [](kensa::v1::Sample &s) { s.setIo(ioOf({2, 2}, 5)); });
        refused("io value arrays of the wrong length", [](kensa::v1::Sample &s) {
            kensa::v1::IoColumns io = ioOf({0, 2}, 5);
            io.setWriteBps({1});
            s.setIo(io);
        });
        refused("gpu slot that is not live", [](kensa::v1::Sample &s) {
            kensa::v1::GpuColumns gpu;
            gpu.setSlot({1});
            gpu.setBusyPermille({5});
            s.setGpu(gpu);
        });
        refused("gpu value array of the wrong length", [](kensa::v1::Sample &s) {
            kensa::v1::GpuColumns gpu;
            gpu.setSlot({0, 2});
            gpu.setBusyPermille({5});
            s.setGpu(gpu);
        });
        refused("a device both gone and described", [](kensa::v1::Sample &s) {
            kensa::v1::DiskInfo disk;
            disk.setId_proto(4);
            kensa::v1::Devices devices;
            devices.setDisks({disk});
            devices.setDisksGone({4});
            s.setDevices(devices);
        });
        refused("the app still named by a process goes",
                [](kensa::v1::Sample &s) { s.setAppsGone({1}); });
        refused("more users than the limit", [](kensa::v1::Sample &s) {
            QList<kensa::v1::User> users;
            for (quint32 uid = 0; uid <= kensa::SampleStore::MaxUsers; ++uid) {
                kensa::v1::User user;
                user.setUid(uid);
                users.append(user);
            }
            s.setUsers(users);
        });
        refused("more devices than the limit", [](kensa::v1::Sample &s) {
            QList<kensa::v1::DiskInfo> disks;
            for (quint32 id = 1; id <= kensa::SampleStore::MaxDevices + 1; ++id) {
                kensa::v1::DiskInfo disk;
                disk.setId_proto(id);
                disks.append(disk);
            }
            kensa::v1::Devices devices;
            devices.setDisks(disks);
            s.setDevices(devices);
        });

        // a slot freed and taken again in one sample, and a dead slot taken, are fine, and the store still works after the refusals
        kensa::v1::Sample reuse;
        reuse.setSeq(4);
        reuse.setGone({2});
        reuse.setAdded({info(2, 500), info(1, 501)});
        kensa::v1::Columns columns = columnsOf({2, 1});
        columns.setCpuPermille({9, 8});
        reuse.setColumns(columns);
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(reuse)));
        QCOMPARE(store.liveCount(), 3);
        QCOMPARE(store.rows().at(2).pid, 500u);
        QCOMPARE(store.rows().at(1).cpuPermille, 8u);
    }

    void aRenamedUserOrReplacedAppCountsOnce()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        kensa::v1::Sample full;
        QList<kensa::v1::User> users;
        for (quint32 uid = 0; uid < kensa::SampleStore::MaxUsers; ++uid) {
            kensa::v1::User user;
            user.setUid(uid);
            user.setName("u");
            users.append(user);
        }
        QList<kensa::v1::App> apps;
        for (quint32 slot = 1; slot < kensa::SampleStore::MaxApps; ++slot) {
            apps.append(app(slot));
        }
        full.setUsers(users);
        full.setApps(apps);
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(full)));
        QCOMPARE(size_t(store.users().size()), kensa::SampleStore::MaxUsers);
        QCOMPARE(size_t(store.apps().size()), kensa::SampleStore::MaxApps - 1);

        // renamed and replaced records are not new entries, so a full table takes them
        kensa::v1::Sample again;
        users[7].setName("renamed");
        again.setUsers({users[7], users[8]});
        again.setApps({app(3, "other"), app(4, "other")});
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(again)));
        QCOMPARE(store.users().value(7), QByteArray("renamed"));
        QCOMPARE(store.apps().value(3).appId, QByteArray("other"));

        // a new user does not fit
        kensa::v1::User extra;
        extra.setUid(kensa::SampleStore::MaxUsers);
        kensa::v1::Sample over;
        over.setUsers({extra});
        QVERIFY(!decoder.applyEnvelope(store, envelopeOf(over)));
        QCOMPARE(size_t(store.users().size()), kensa::SampleStore::MaxUsers);

        // an app that goes frees its slot for a new one in the same sample
        kensa::v1::Sample swap;
        swap.setAppsGone({5});
        swap.setApps({app(5, "new")});
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(swap)));
        QCOMPARE(store.apps().value(5).appId, QByteArray("new"));
    }

    void rowsMissingFromTheIoBlockHaveNoIoValue()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        kensa::v1::Sample first;
        first.setAdded({info(0, 10), info(1, 11), info(2, 12)});
        first.setIo(ioOf({0, 2}, 100));
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(first)));
        QVERIFY(store.rows().at(0).hasIo);
        QVERIFY(!store.rows().at(1).hasIo);
        QCOMPARE(store.rows().at(2).ioReadBps, uint64_t(100));
        QCOMPARE(store.rows().at(2).ioWriteBps, uint64_t(101));

        // a sample without the block changes nothing, an empty block takes every value away
        kensa::v1::Sample none;
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(none)));
        QVERIFY(store.rows().at(0).hasIo);
        QVERIFY(store.update().changed.empty());
        kensa::v1::Sample shrink;
        shrink.setIo(ioOf({2}, 100));
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(shrink)));
        QVERIFY(!store.rows().at(0).hasIo);
        QCOMPARE(store.rows().at(0).ioReadBps, uint64_t(0));
        QCOMPARE(store.update().changed.size(), size_t(1));
        QCOMPARE(store.update().changed.front().slot, 0u);
        QCOMPARE(store.update().changed.front().roles,
                 quint16(kensa::IoReadRole | kensa::IoWriteRole));
        kensa::v1::Sample empty;
        empty.setIo(ioOf({}, 0));
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(empty)));
        QVERIFY(!store.rows().at(2).hasIo);
    }

    // Every bound of the wire scan, asserted on the scan itself: at its limit a field passes and one more fails, wherever the entries come from, so a renumbered field or a missing row of the table fails here
    void everyRepeatedFieldIsCountedOnTheWireFirst()
    {
        enum Shape { Entries, Nested, Packed32, Packed64, Bytes };
        struct Row {
            QList<quint32> path;
            quint32 field = 0;
            Shape shape = Entries;
            size_t max = 0;
        };
        const size_t slots = kensa::SampleStore::MaxSlots;
        const size_t apps = kensa::SampleStore::MaxApps;
        const size_t cpus = kensa::SampleStore::MaxCpus;
        const size_t devices = kensa::SampleStore::MaxDevices;
        const QList<Row> rows = {
            {{}, 4, Nested, 1},
            {{}, 5, Entries, kensa::SampleStore::MaxUsers},
            {{}, 6, Entries, apps},
            {{}, 7, Entries, slots},
            {{}, 8, Packed32, slots},
            {{}, 9, Nested, 1},
            {{}, 10, Entries, slots},
            {{}, 11, Packed32, apps},
            {{}, 12, Nested, 1},
            {{}, 13, Nested, 1},
            {{}, 14, Nested, 1},
            {{9}, 1, Packed32, slots},
            {{9}, 2, Packed32, slots},
            {{9}, 3, Packed64, slots},
            {{9}, 4, Packed64, slots},
            {{9}, 5, Packed32, slots},
            {{9}, 6, Bytes, slots},
            {{9}, 7, Packed32, slots},
            {{12}, 1, Packed32, slots},
            {{12}, 2, Packed64, slots},
            {{12}, 3, Packed64, slots},
            {{13}, 1, Packed32, slots},
            {{13}, 2, Packed32, slots},
            {{4}, 3, Packed32, cpus},
            {{4}, 4, Packed32, cpus},
            {{4}, 5, Nested, 1},
            {{4}, 11, Packed32, cpus},
            {{4}, 15, Entries, devices},
            {{4}, 16, Entries, devices},
            {{4}, 17, Entries, devices},
            {{14}, 1, Nested, 1},
            {{14}, 2, Entries, devices},
            {{14}, 3, Packed32, devices},
            {{14}, 4, Entries, devices},
            {{14}, 5, Packed32, devices},
            {{14}, 6, Entries, devices},
            {{14}, 7, Packed32, devices},
            {{14, 1}, 2, Packed32, cpus},
            {{14, 1}, 6, Entries, kensa::SampleStore::MaxCaches},
            // the addresses of one adapter
            {{14, 4}, 7, Entries, kensa::SampleStore::MaxAddresses},
        };
        QCOMPARE(rows.size(), 40);

        for (const Row &row : rows) {
            const QByteArray what = QByteArray::number(row.field) + " of "
                                    + QByteArray::number(row.path.isEmpty() ? 0 : row.path.last());
            auto passes = [&](const QByteArray &content) {
                return scan(atPath(row.path, content));
            };
            const size_t max = row.max;
            // a field arrives only with a wire type it can have; fixed-width values do not exist in a Sample
            const QByteArray fixed32 = tagOf(row.field, 5) + QByteArray(4, '\0');
            const QByteArray fixed64 = tagOf(row.field, 1) + QByteArray(8, '\0');
            QVERIFY2(!passes(fixed32), what.constData());
            QVERIFY2(!passes(fixed64), what.constData());
            switch (row.shape) {
            case Entries: {
                const QByteArray entry = fieldOf(row.field, QByteArray());
                QVERIFY2(passes(entry.repeated(qsizetype(max))), what.constData());
                QVERIFY2(!passes(entry.repeated(qsizetype(max) + 1)), what.constData());
                // entries split by other fields count together
                const QByteArray other = fieldOf(row.field == 99 ? 98 : 99, QByteArray());
                QVERIFY2(!passes(entry.repeated(qsizetype(max) / 2 + 1) + other
                                 + entry.repeated(qsizetype(max) / 2 + 1)),
                         what.constData());
                break;
            }
            case Nested:
                QVERIFY2(passes(fieldOf(row.field, QByteArray())), what.constData());
                QVERIFY2(
                    !passes(fieldOf(row.field, QByteArray()) + fieldOf(row.field, QByteArray())),
                    what.constData());
                // as a varint it is not a message
                QVERIFY2(!passes(tagOf(row.field, 0) + QByteArray(1, '\0')), what.constData());
                break;
            case Packed32:
            case Packed64: {
                const size_t perEntry = row.shape == Packed32 ? 5 : 10;
                QVERIFY2(passes(fieldOf(row.field, QByteArray(qsizetype(max), '\0'))),
                         what.constData());
                QVERIFY2(!passes(fieldOf(row.field, QByteArray(qsizetype(max) + 1, '\0'))),
                         what.constData());
                // chunks of one field count together
                const QByteArray half =
                    fieldOf(row.field, QByteArray(qsizetype(max) / 2 + 1, '\0'));
                QVERIFY2(!passes(half + half), what.constData());
                // so do the bytes: the entries of this chunk are within the limit and their bytes are not
                if (row.shape == Packed32) {
                    const QByteArray wide("\x80\x80\x80\x80\x80\x00", 6);
                    QVERIFY2(!passes(fieldOf(row.field, wide.repeated(qsizetype(max)))),
                             what.constData());
                    QVERIFY2(passes(fieldOf(row.field, wide.repeated(qsizetype(max) / 6))),
                             what.constData());
                }
                // a chunk that ends inside a varint, and a varint of more than 10 bytes
                QVERIFY2(!passes(fieldOf(row.field, QByteArray("\x80", 1))), what.constData());
                QVERIFY2(!passes(fieldOf(row.field, QByteArray("\x00\x81", 2))), what.constData());
                QVERIFY2(!passes(fieldOf(row.field, QByteArray(10, '\x80') + QByteArray(1, '\0'))),
                         what.constData());
                QVERIFY2(passes(fieldOf(row.field, QByteArray(9, '\x80') + QByteArray(1, '\x01'))),
                         what.constData());
                QVERIFY2(
                    !passes(fieldOf(row.field, QByteArray(qsizetype(perEntry * max) + 1, '\x80'))),
                    what.constData());
                const QByteArray unpacked = tagOf(row.field, 0) + QByteArray(1, '\0');
                QVERIFY2(passes(unpacked.repeated(qsizetype(max))), what.constData());
                QVERIFY2(!passes(unpacked.repeated(qsizetype(max) + 1)), what.constData());
                // one chunk and unpacked entries count together
                QVERIFY2(!passes(fieldOf(row.field, QByteArray(qsizetype(max), '\0')) + unpacked),
                         what.constData());
                break;
            }
            case Bytes: {
                QVERIFY2(passes(fieldOf(row.field, QByteArray(qsizetype(max), 'S'))),
                         what.constData());
                QVERIFY2(!passes(fieldOf(row.field, QByteArray(qsizetype(max) + 1, 'S'))),
                         what.constData());
                const QByteArray half = fieldOf(row.field, QByteArray(qsizetype(max) / 2 + 1, 'S'));
                QVERIFY2(!passes(half + half), what.constData());
                break;
            }
            }
        }

        // the envelope's singular Sample
        QVERIFY(scan(fieldOf(3, QByteArray())));
        QVERIFY(!scan(fieldOf(3, QByteArray()) + fieldOf(3, QByteArray())));
        // the sample's own scalars need no bound, a hello, a reply and an event are read, and the other bodies are refused whole
        QVERIFY(scan(atPath({}, QByteArray("\x08\x01\x08\x02", 4))));
        for (const quint32 field : {1u, 6u, 7u}) {
            QVERIFY(scan(fieldOf(field, QByteArray())));
            QVERIFY(!scan(fieldOf(field, QByteArray()) + fieldOf(field, QByteArray())));
        }
        for (const quint32 field : {2u, 4u, 5u}) {
            QVERIFY(!scan(fieldOf(field, QByteArray())));
        }
        QVERIFY(!scan(fieldOf(4, QByteArray("\x08\x02", 2))));
    }

    void theHelloAndTheReplyAreBoundedOnTheWire()
    {
        const auto hello = [](const QByteArray &content) { return scan(fieldOf(1, content)); };
        QVERIFY(hello(fieldOf(3, QByteArray(32, 'v'))));
        QVERIFY(!hello(fieldOf(3, QByteArray(33, 'v'))));
        QVERIFY(hello(fieldOf(8, QByteArray(16, 'n'))));
        QVERIFY(!hello(fieldOf(8, QByteArray(17, 'n'))));
        QVERIFY(hello(fieldOf(6, fieldOf(12, QByteArray(256, 'k')))));
        QVERIFY(!hello(fieldOf(6, fieldOf(12, QByteArray(257, 'k')))));
        // texts split over several occurrences count together
        QVERIFY(!hello(fieldOf(3, QByteArray(17, 'v')) + fieldOf(3, QByteArray(16, 'v'))));
        // the schema id is a fixed-width value, the other scalars are varints, and a message comes once
        QVERIFY(hello(tagOf(4, 1) + QByteArray(8, '\0')));
        QVERIFY(!hello(tagOf(4, 0) + QByteArray(1, '\0')));
        QVERIFY(!hello(tagOf(1, 1) + QByteArray(8, '\0')));
        QVERIFY(!hello(fieldOf(7, QByteArray())));
        QVERIFY(hello(fieldOf(5, QByteArray("\x08\x01", 2))));
        QVERIFY(!hello(fieldOf(5, QByteArray()) + fieldOf(5, QByteArray())));
        QVERIFY(!hello(fieldOf(6, QByteArray()) + fieldOf(6, QByteArray())));
        QVERIFY(!hello(fieldOf(5, tagOf(1, 1) + QByteArray(8, '\0'))));

        // a reply with an id and an error passes, and so does one with the CaptureDone of a capture; no other body does
        const auto reply = [](const QByteArray &content) { return scan(fieldOf(6, content)); };
        QVERIFY(reply(QByteArray("\x08\x09\x10\x0b", 4)));
        QVERIFY(reply(fieldOf(6, QByteArray("\x08\x80\x80\x04", 4))));
        QVERIFY(reply(fieldOf(6, QByteArray())));
        for (const quint32 field : {3u, 4u, 5u, 7u}) {
            QVERIFY(!reply(fieldOf(field, QByteArray())));
        }
        // the CaptureDone comes once, and its count is a varint
        QVERIFY(!reply(fieldOf(6, QByteArray()) + fieldOf(6, QByteArray())));
        QVERIFY(!reply(fieldOf(6, fieldOf(1, QByteArray("\x01", 1)))));
        QVERIFY(!reply(fieldOf(6, tagOf(1, 1) + QByteArray(8, '\0'))));
    }

    void anEventHoldsOnlyACaptureChunkWithinItsBound()
    {
        const auto event = [](const QByteArray &content) { return scan(fieldOf(7, content)); };
        const auto chunk = [](const QByteArray &data) {
            return fieldOf(2, QByteArray("\x08\x06", 2) + fieldOf(2, data));
        };
        const int most = 1024 * 1024;
        QVERIFY(event(chunk(QByteArray(most, 'x'))));
        QVERIFY(event(chunk(QByteArray())));
        QVERIFY(!event(chunk(QByteArray(most + 1, 'x'))));
        // data split over several occurrences counts together
        const QByteArray half = fieldOf(2, QByteArray(600 * 1024, 'x'));
        QVERIFY(event(fieldOf(2, half)));
        QVERIFY(!event(fieldOf(2, half + half)));
        // the chunk comes once, its request id is a varint, and the units delta is not read yet
        QVERIFY(!event(chunk(QByteArray()) + chunk(QByteArray())));
        QVERIFY(!event(fieldOf(2, fieldOf(1, QByteArray("\x06", 1)))));
        QVERIFY(!event(fieldOf(1, QByteArray())));
        QVERIFY(!scan(fieldOf(7, chunk(QByteArray())) + fieldOf(7, chunk(QByteArray()))));
    }

    void theWireScanRefusesWhatQtProtobufWouldReadDifferently()
    {
        // a tag that does not fit 32 bits would be field 7 to a decoder that truncates it, and field 0x20000007 to a scan that does not
        QVERIFY(!scan(QByteArray("\xba\x80\x80\x80\x10\x00", 6)));
        QVERIFY(!scan(sampleBytes(QByteArray("\xba\x80\x80\x80\x10\x00", 6))));
        QVERIFY(
            !scan(sampleBytes(QByteArray("\xba\x80\x80\x80\x10\x00", 6) + QByteArray(1, '\0'))));
        // field 2^29 has a tag of 2^32
        QVERIFY(!scan(tagOf(1u << 29, 0) + QByteArray(1, '\0')));
        // field 2^29 - 1 is the last one, and an unknown field there is counted
        QVERIFY(scan(tagOf((1u << 29) - 1, 0) + QByteArray(1, '\0')));
        // field 0 is not a field
        QVERIFY(!scan(QByteArray("\x00\x00", 2)));
        QVERIFY(!scan(sampleBytes(QByteArray("\x02\x00", 2))));
        // wire types that do not exist, and a tag that never ends
        QVERIFY(!scan(sampleBytes(QByteArray("\x43", 1))));
        QVERIFY(!scan(QByteArray(11, '\xff')));

        // the unknown fields of a frame are few, wherever they are
        const QByteArray unknown = tagOf(100, 0) + QByteArray(1, '\0');
        QVERIFY(scan(sampleBytes(unknown.repeated(16))));
        QVERIFY(!scan(sampleBytes(unknown.repeated(17))));
        const QByteArray user = fieldOf(5, unknown);
        QVERIFY(scan(sampleBytes(user.repeated(16))));
        QVERIFY(!scan(sampleBytes(user.repeated(17))));
        QVERIFY(!scan(unknown.repeated(8) + sampleBytes(unknown.repeated(9))));
        // a frame of unknown fields has the size of a frame and not the cost of one
        QVERIFY(!scan(sampleBytes(unknown.repeated(100000))));

        // a decoder that is not asked never sees a hostile frame
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(!decoder.applyEnvelope(store, sampleBytes(unknown.repeated(17))));
        QVERIFY(!decoder.applyEnvelope(store, QByteArray("\xba\x80\x80\x80\x10\x00", 6)));
        QCOMPARE(store.liveCount(), 0);
    }

    // QtProtobuf reads a packed array with an iterator that ends with the frame, so a chunk that ends inside a varint must not reach it: the bytes after it would be read as entries
    void aPackedChunkThatEndsInsideAVarintIsRefusedBeforeDecoding()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        const QByteArray hostile =
            fieldOf(9, fieldOf(3, QByteArray("\x80", 1)))
            + fieldOf(7, fieldOf(8, QByteArray(qsizetype(kensa::LocalFrameCap) - 4096, '\0')));
        QVERIFY(hostile.size() < qsizetype(kensa::LocalFrameCap));
        QVERIFY(!scan(fieldOf(3, hostile)));
        QElapsedTimer timer;
        timer.start();
        QVERIFY(!decoder.applyEnvelope(store, fieldOf(3, hostile)));
        // refused on the wire, without a pass over the megabytes that follow
        QVERIFY2(timer.elapsed() < 500, qPrintable(QString::number(timer.elapsed())));
        QCOMPARE(store.liveCount(), 0);
        QVERIFY(store.rows().empty());
        // a varint of 11 bytes in a packed array of a sample
        QVERIFY(!decoder.applyEnvelope(
            store,
            fieldOf(3, fieldOf(9, fieldOf(3, QByteArray(10, '\x80') + QByteArray(1, '\0'))))));
        // and whole varints pass to a store that applies them
        kensa::v1::Sample sample;
        sample.setAdded({info(0, 1)});
        kensa::v1::Columns columns = columnsOf({0});
        columns.setPrivateKib({1ULL << 63});
        sample.setColumns(columns);
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(sample)));
        QCOMPARE(store.rows().at(0).privateKib, uint64_t(1) << 63);
    }

    // A known field with another wire type than its own would be skipped by a scan that took it for opaque, and read as fields by a decoder that did not check the type
    void aKnownFieldArrivesOnlyWithItsOwnWireType()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        const QByteArray added = fieldOf(7, fieldOf(1, QByteArray("\x01", 1)));
        const QByteArray many = added.repeated(qsizetype(kensa::SampleStore::MaxSlots) + 1);
        // the Sample's seq (a varint) as a length-delimited field that holds more entries than the limit
        QVERIFY(!scan(atPath({}, fieldOf(1, many))));
        QVERIFY(!decoder.applyEnvelope(store, atPath({}, fieldOf(1, many))));
        QVERIFY(!scan(atPath({}, tagOf(1, 5) + QByteArray(4, '\0'))));
        QVERIFY(!scan(atPath({}, tagOf(2, 1) + QByteArray(8, '\0'))));
        // the scalars of a message with no row, as the wrong type, in every kind of message of the table
        const QList<QPair<QList<quint32>, quint32>> scalars = {
            {{}, 1},      {{}, 3},      {{4}, 1},     {{4}, 14},    {{4, 5}, 1},  {{14, 2}, 1},
            {{14, 2}, 4}, {{14, 4}, 1}, {{14, 4}, 3}, {{14, 6}, 1}, {{14, 1}, 3}, {{14, 1}, 5},
        };
        for (const auto &scalar : scalars) {
            QVERIFY2(!scan(atPath(scalar.first, fieldOf(scalar.second, QByteArray()))),
                     qPrintable(QString::number(scalar.second)));
        }
        // an entry's text (bytes) as a varint, and its numbers as bytes
        for (const quint32 list : {7u, 10u}) {
            QVERIFY(scan(atPath({}, fieldOf(list, fieldOf(7, QByteArray("p", 1))))));
            QVERIFY(!scan(atPath({}, fieldOf(list, tagOf(7, 0) + QByteArray(1, '\0')))));
            QVERIFY(!scan(atPath({}, fieldOf(list, fieldOf(1, QByteArray("\x01", 1))))));
            QVERIFY(!scan(atPath({}, fieldOf(list, tagOf(2, 5) + QByteArray(4, '\0')))));
        }
        QVERIFY(!scan(atPath({}, fieldOf(5, tagOf(2, 0) + QByteArray(1, '\0')))));
        QVERIFY(!scan(
            atPath({}, fieldOf(6, fieldOf(1, QByteArray()) + tagOf(1, 1) + QByteArray(8, '\0')))));
        QCOMPARE(store.liveCount(), 0);
    }

    void aTextStateTheSchemaDoesNotHaveIsRefused()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        kensa::v1::ProcessInfo process = info(0, 1);
        process.setText(static_cast<TextStateValue>(7));
        kensa::v1::Sample sample;
        sample.setAdded({process});
        QVERIFY(!decoder.applyEnvelope(store, envelopeOf(sample)));
        QCOMPARE(store.liveCount(), 0);
        sample.setAdded({info(0, 1)});
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(sample)));
        sample = {};
        sample.setChanged({process});
        QVERIFY(!decoder.applyEnvelope(store, envelopeOf(sample)));
    }

    void hostileFramesAreRefusedCheaply()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;

        // an inner length that runs past the end of the frame
        QVERIFY(!decoder.applyEnvelope(store, QByteArray("\x1a\x7f\x08\x01", 4)));
        QVERIFY(!decoder.applyEnvelope(store, lenField(0x1a, QByteArray("\x3a\x05\x08", 3))));
        // a wire type that does not exist, and a varint that never ends
        QVERIFY(!decoder.applyEnvelope(store, sampleBytes(QByteArray("\x43", 1))));
        QVERIFY(!decoder.applyEnvelope(store, sampleBytes(QByteArray(11, '\xff'))));
        QCOMPARE(store.liveCount(), 0);
        QVERIFY(store.rows().empty());
    }

    void textBeyondTheCapsIsCut()
    {
        kensa::v1::ProcessInfo process = info(0, 1);
        process.setComm(QByteArray(100, 'c'));
        process.setCmdline(QByteArray(40000, 'a'));
        process.setExe(QByteArray(5000, 'e'));
        process.setCgroup(QByteArray(5000, 'g'));
        kensa::v1::Sample sample;
        sample.setAdded({process});
        kensa::v1::DiskInfo disk;
        disk.setId_proto(1);
        disk.setName(QByteArray(100, 'n'));
        disk.setModel(QByteArray(500, 'm'));
        kensa::v1::Devices devices;
        devices.setDisks({disk});
        sample.setDevices(devices);
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(sample)));
        QCOMPARE(store.rows().at(0).comm.size(), kensa::SampleStore::MaxComm);
        QCOMPARE(store.rows().at(0).cmdline.size(), kensa::SampleStore::MaxCmdline);
        QCOMPARE(store.rows().at(0).exe.size(), kensa::SampleStore::MaxPath);
        QCOMPARE(store.rows().at(0).cgroup.size(), kensa::SampleStore::MaxPath);
        QCOMPARE(store.disks().value(1).name().size(), kensa::SampleStore::MaxDeviceName);
        QCOMPARE(store.disks().value(1).model().size(), kensa::SampleStore::MaxDiskModel);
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
        Noise noise;
        const int rounds = fuzzRounds(3000);
        int accepted = 0;
        for (int round = 0; round < rounds; ++round) {
            accepted += decoder.applyEnvelope(store, noise.bytes(round % 96)) ? 1 : 0;
        }
        // an envelope with a sample is rare in noise, and an accepted one must leave a store that still works
        QVERIFY(accepted < rounds / 10);
        QVERIFY(store.liveCount() >= 0);
    }

    // Envelopes whose outer tag is right and whose inner bytes are noise, and golden bodies with a few bytes changed, so that the scan reaches the Hello, Sample, Reply and Event branches: no crash, what the scan refuses by its tag is refused, and what it lets through decodes
    void randomBodiesNeverPassTheLimitsWrongly()
    {
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        Noise noise;
        const int rounds = fuzzRounds(3000);

        QMap<quint32, int> acceptedByTag;
        for (int round = 0; round < rounds; ++round) {
            quint32 outer = 0;
            const QByteArray envelope =
                noise.below(10) == 0 ? noise.bytes(noise.below(120)) : taggedNoise(noise, outer);
            // the bodies that only the app sends are refused whatever they hold
            const bool refused = outer == 2 || outer == 4 || outer == 5;
            bool accepted = false;
            checkLimits(envelope, refused, accepted);
            if (QTest::currentTestFailed()) {
                return;
            }
            acceptedByTag[outer] += accepted ? 1 : 0;
            decoder.applyEnvelope(store, envelope);
        }
        for (const quint32 tag : {1u, 3u, 6u, 7u}) {
            QVERIFY2(acceptedByTag.value(tag) > 0, qPrintable(QString::number(tag)));
        }

        QList<QByteArray> goldens;
        for (const QString &file :
             QDir(goldenDir()).entryList({QStringLiteral("*.bin")}, QDir::Files, QDir::Name)) {
            const QByteArray frame = readGolden(file);
            QVERIFY(frame.size() > 4);
            goldens.append(frame.mid(4));
        }
        QVERIFY(goldens.size() >= 30);
        QMap<char, int> acceptedByFirstByte;
        for (int round = 0; round < rounds; ++round) {
            const QByteArray &golden = goldens.at(noise.below(int(goldens.size())));
            const QByteArray envelope = mutated(noise, golden, true);
            bool accepted = false;
            checkLimits(envelope, false, accepted);
            if (QTest::currentTestFailed()) {
                return;
            }
            // the field of the original: 0x0a a Hello, 0x1a a Sample, 0x32 a Reply, 0x3a an Event
            acceptedByFirstByte[golden.at(0)] += accepted ? 1 : 0;
            decoder.applyEnvelope(store, envelope);
        }
        for (const char first : {'\x0a', '\x1a', '\x32', '\x3a'}) {
            QVERIFY2(acceptedByFirstByte.value(first) > 0, qPrintable(QString::number(int(first))));
        }
        QVERIFY(store.liveCount() >= 0);
    }

    // a sample built here goes through the same path as one from the helper
    void aSampleBuiltInCodeAppliesLikeTheOneFromTheWire()
    {
        kensa::v1::Sample sample;
        sample.setSeq(9);
        sample.setAdded({info(0, 42, "sh")});
        kensa::v1::Columns columns = columnsOf({0});
        columns.setCpuPermille({77});
        sample.setColumns(columns);

        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(decoder.applyEnvelope(store, envelopeOf(sample)));
        QCOMPARE(store.rows().at(0).pid, 42u);
        QCOMPARE(store.rows().at(0).cpuPermille, 77u);
    }

  private:
    // The scan refuses `refuse` for sure, and whatever it lets through decodes
    void checkLimits(const QByteArray &envelope, bool refuse, bool &accepted)
    {
        accepted = kensa::withinLimits(envelope);
        const QByteArray shown = envelope.toHex();
        QVERIFY2(!(refuse && accepted), shown.constData());
        if (accepted) {
            kensa::v1::Envelope decoded;
            QProtobufSerializer serializer;
            QVERIFY2(decoded.deserialize(&serializer, envelope), shown.constData());
        }
    }
};

QTEST_GUILESS_MAIN(ProtocolTest)
#include "test_protocol.moc"
