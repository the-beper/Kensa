// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The frames from the helper of tests/fixtures/hostile/frames, which helper/tests/hostile_frames.rs builds and feeds to the helper in the other direction: each stream of expect.tsv is written to a HelperClient on a socket pair, and the link ends (on the wire, or at a sample the store refuses, as HelperRun ends it), the frame is ignored or it is accepted, as the file says
#include "core/HelperClient.h"
#include "protocol/Frame.h"
#include "protocol/ProtobufApply.h"
#include "protocol/SampleStore.h"

#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QLoggingCategory>
#include <QProtobufSerializer>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtProtobuf/qprotobufregistration.h>
#include <QtTest/QtTest>

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

namespace {
// Every wait scales with KENSA_TEST_TIMEOUT_SCALE (integer 1 to 10, default 1), as in tests/UiHarness.h
int scaledMs(int milliseconds)
{
    static const int scale =
        std::clamp(qEnvironmentVariableIntValue("KENSA_TEST_TIMEOUT_SCALE"), 1, 10);
    return milliseconds * scale;
}

QString corpusDir()
{
    return QStringLiteral(KENSA_SOURCE_DIR "/tests/fixtures/hostile/frames");
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// The whole frames of a stream, each with its length prefix; `tail` is what follows the last one
QByteArrayList framesOf(const QByteArray &stream, QByteArray &tail)
{
    QByteArrayList frames;
    qsizetype used = 0;
    for (;;) {
        const kensa::FrameView view =
            kensa::nextFrame(QByteArrayView(stream).sliced(used), kensa::LocalFrameCap);
        if (view.status != kensa::FrameStatus::Complete)
            break;
        frames.append(stream.mid(used, view.size));
        used += view.size;
    }
    tail = stream.mid(used);
    return frames;
}

// The first byte of an Envelope that holds one field: the key of a Sample (field 3), an Ack (field 4) or a Request (field 5)
constexpr uchar SampleKey = 0x1a;
constexpr uchar AckKey = 0x22;
constexpr uchar RequestKey = 0x2a;

bool startsWith(const QByteArray &frame, uchar key)
{
    return frame.size() > 4 && uchar(frame.at(4)) == key;
}

// The first Sample of a stream with nothing in it: a link that still works delivers it
QByteArray firstSample()
{
    kensa::v1::Sample sample;
    sample.setSeq(1);
    kensa::v1::Envelope envelope;
    envelope.setSample(sample);
    QProtobufSerializer serializer;
    const QByteArray body = envelope.serialize(&serializer);
    QByteArray frame(4, '\0');
    qToLittleEndian<quint32>(quint32(body.size()), frame.data());
    return frame + body;
}

std::pair<int, int> makePair()
{
    int descriptors[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, descriptors) != 0)
        qFatal("cannot create a socket pair");
    return {descriptors[0], descriptors[1]};
}

// A client on one end of a socket pair, the test on the other, a spy on the signals that matter, and a store that applies every sample the client delivers and then acknowledges it; a sample the store refuses ends the link, as in HelperRun
class Link {
  public:
    Link() : Link(makePair()) {}
    ~Link()
    {
        client.reset();
        closePeer();
    }

    // False when the client has closed its end, which a case that ends the link may cause
    bool send(const QByteArray &bytes) const
    {
        for (qsizetype done = 0; done < bytes.size();) {
            const ssize_t n =
                ::send(peer, bytes.constData() + done, size_t(bytes.size() - done), MSG_NOSIGNAL);
            if (n <= 0)
                return false;
            done += n;
        }
        return true;
    }

    // The helper ends: the client reads the end of the stream
    void closePeer()
    {
        if (peer >= 0)
            ::close(std::exchange(peer, -1));
    }

    // Waits until the client has written `count` frames that begin with `key`
    bool waitForFrames(uchar key, int count)
    {
        QElapsedTimer clock;
        clock.start();
        while (seen[key] < count && !clock.hasExpired(scaledMs(8000))) {
            pollfd waiting{peer, POLLIN, 0};
            if (::poll(&waiting, 1, 20) <= 0)
                continue;
            char buffer[4096];
            const ssize_t n = ::read(peer, buffer, sizeof buffer);
            if (n <= 0)
                return false;
            pending.append(buffer, n);
            for (;;) {
                const kensa::FrameView view = kensa::nextFrame(pending, 64 * 1024);
                if (view.status != kensa::FrameStatus::Complete)
                    break;
                if (!view.body.isEmpty())
                    ++seen[uchar(view.body.at(0))];
                pending.remove(0, view.size);
            }
        }
        return seen[key] >= count;
    }

    int peer;
    std::unique_ptr<HelperClient> client;
    QSignalSpy hello;
    QSignalSpy sample;
    QSignalSpy reply;
    // Only the helper's end of the stream or a protocol fault emits it: the end that the app asks for does not
    QSignalSpy closed;
    kensa::SampleStore store;
    // What the store said of each sample, in order
    std::vector<bool> applied;
    // True once the store has refused a sample and the app has ended the link
    bool refused = false;

  private:
    explicit Link(std::pair<int, int> descriptors)
        : peer(descriptors.second), client(std::make_unique<HelperClient>(descriptors.first)),
          hello(client.get(), &HelperClient::hello), sample(client.get(), &HelperClient::sample),
          reply(client.get(), &HelperClient::reply), closed(client.get(), &HelperClient::closed)
    {
        QObject::connect(client.get(), &HelperClient::sample, client.get(),
                         [this](const kensa::v1::Sample &delivered) {
                             const bool accepted = kensa::applySample(store, delivered);
                             applied.push_back(accepted);
                             if (accepted) {
                                 client->acknowledge(delivered.seq());
                             } else {
                                 refused = true;
                                 client->close();
                             }
                         });
    }

    QByteArray pending;
    QHash<uchar, int> seen;
};
} // namespace

class TestHostileFrames : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void initTestCase()
    {
        // QtProtobuf warns about every frame it cannot decode
        QLoggingCategory::setFilterRules(QStringLiteral("qt.protobuf.warning=false"));
        qRegisterProtobufTypes();
    }

    void hostileFramesFromTheHelperEndAsListed_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QString>("outcome");
        const QByteArray table = readFile(corpusDir() + QStringLiteral("/expect.tsv"));
        QVERIFY2(!table.isEmpty(), "tests/fixtures/hostile/frames/expect.tsv is missing");
        const QList<QByteArray> lines = table.split('\n');
        QCOMPARE(lines.value(0), QByteArray("name\tdirection\toutcome\tcase"));
        int rows = 0;
        for (const QByteArray &line : lines.mid(1)) {
            const QList<QByteArray> columns = line.split('\t');
            if (columns.size() != 4 || columns.at(1) != "from-helper")
                continue;
            QTest::newRow(columns.at(0).constData())
                << QString::fromLatin1(columns.at(0)) << QString::fromLatin1(columns.at(2));
            ++rows;
        }
        QVERIFY(rows > 0);
    }

    void hostileFramesFromTheHelperEndAsListed()
    {
        QFETCH(QString, name);
        QFETCH(QString, outcome);
        const QByteArray stream =
            readFile(corpusDir() + QLatin1Char('/') + name + QStringLiteral(".bin"));
        QVERIFY2(!stream.isEmpty(), qPrintable(name + QStringLiteral(".bin is missing")));
        QByteArray tail;
        const QByteArrayList frames = framesOf(stream, tail);
        const int sampleFrames =
            int(std::count_if(frames.cbegin(), frames.cend(), [](const QByteArray &frame) {
                return startsWith(frame, SampleKey);
            }));

        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Link link;
        // A case about a capture needs request 1 pending: it is asked for first and awaited on the wire
        const bool capture = name.startsWith(QStringLiteral("capture_"));
        if (capture) {
            link.client->capture(dir.filePath(QStringLiteral("capture.tar")));
            QVERIFY(link.waitForFrames(RequestKey, 1));
        }
        // A sample is sent once the one before it has been applied and acknowledged, as the helper sends them; nothing follows a sample the store refuses, since the app has ended the link
        int samples = 0;
        for (const QByteArray &frame : frames) {
            link.send(frame);
            if (!startsWith(frame, SampleKey))
                continue;
            ++samples;
            QTRY_VERIFY_WITH_TIMEOUT(int(link.applied.size()) == samples || link.closed.count() > 0,
                                     scaledMs(8000));
            if (link.closed.count() > 0 || link.refused)
                break;
            QVERIFY(link.waitForFrames(AckKey, samples));
        }
        if (!tail.isEmpty() && link.closed.count() == 0 && !link.refused)
            link.send(tail);

        const bool byStore = outcome == QLatin1String("close:store");
        if (outcome == QLatin1String("close") || byStore) {
            // The link ends on the wire, or the app ends it at a sample the store refuses
            QTRY_VERIFY_WITH_TIMEOUT(link.closed.count() == 1 || link.refused, scaledMs(8000));
            // Which side ends it is part of the case: a frame the wire scan or the client refuses never reaches the store
            QCOMPARE(link.refused, byStore);
            if (link.refused) {
                // It is the last sample of the stream, and the ones before it were valid
                QCOMPARE(samples, sampleFrames);
                QCOMPARE(int(link.applied.size()), samples);
                for (int i = 0; i < samples - 1; ++i) {
                    QVERIFY2(link.applied[size_t(i)],
                             qPrintable(QStringLiteral("sample %1 was refused").arg(i + 1)));
                }
                QVERIFY(!link.applied.back());
                // The end that the app asks for emits no signal
                QCOMPARE(link.closed.count(), 0);
            } else {
                QCOMPARE(link.closed.count(), 1);
            }
            if (capture) {
                // The capture of the case is answered before the chunk that follows its reply ends the link, and not at all when its reply is the fault
                const bool answered = name == QLatin1String("capture_chunk_after_reply");
                QCOMPARE(int(link.reply.count()), answered ? 1 : 0);
                if (answered) {
                    const auto done = link.reply.at(0).at(0).value<kensa::v1::Reply>();
                    QCOMPARE(done.id_proto(), 1u);
                    QVERIFY(done.hasCapture());
                }
            }
            return;
        }
        QTRY_COMPARE_WITH_TIMEOUT(link.hello.count(), 1, scaledMs(8000));
        QVERIFY(!link.refused);
        if (outcome == QLatin1String("ignore")) {
            QCOMPARE(samples, 0);
            // The frame changed nothing: the next sample, a valid one, is delivered, applied and acknowledged
            QVERIFY(link.send(firstSample()));
            QTRY_COMPARE_WITH_TIMEOUT(int(link.sample.count()), 1, scaledMs(8000));
            QVERIFY(link.waitForFrames(AckKey, 1));
            QCOMPARE(int(link.applied.size()), 1);
            QVERIFY(link.applied.front());
        } else {
            QVERIFY(outcome == QLatin1String("accept"));
            QVERIFY(samples > 0);
            QCOMPARE(int(link.applied.size()), samples);
            QCOMPARE(int(link.sample.count()), samples);
            for (int i = 0; i < samples; ++i) {
                QVERIFY2(link.applied[size_t(i)],
                         qPrintable(QStringLiteral("sample %1 was refused").arg(i + 1)));
            }
        }
        QCOMPARE(link.closed.count(), 0);
        if (name == QLatin1String("from_comm_1_mib")) {
            // The store cuts the text it keeps
            QCOMPARE(link.store.rows().at(0).comm, QByteArray(kensa::SampleStore::MaxComm, 'c'));
        }
    }

    void aFrameFromTheHelperCutAtAnyByteEndsTheLinkWhenTheStreamEnds()
    {
        // The Hello and the first Sample of a valid stream
        const QByteArray stream = readFile(corpusDir() + QStringLiteral("/from_sample_valid.bin"));
        QByteArray tail;
        const QByteArrayList frames = framesOf(stream, tail);
        QVERIFY(frames.size() >= 2);
        QVERIFY(tail.isEmpty());
        const QByteArray &sampleFrame = frames.at(1);
        QVERIFY(startsWith(sampleFrame, SampleKey));
        for (qsizetype cut = 0; cut <= sampleFrame.size(); ++cut) {
            Link link;
            QVERIFY(link.send(frames.at(0)));
            QTRY_COMPARE_WITH_TIMEOUT(link.hello.count(), 1, scaledMs(8000));
            QVERIFY(link.send(sampleFrame.left(cut)));
            link.closePeer();
            QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
            // A cut inside the frame delivers nothing; the whole frame is delivered before the end
            const int delivered = cut == sampleFrame.size() ? 1 : 0;
            QVERIFY2(link.sample.count() == delivered,
                     qPrintable(QStringLiteral("cut at byte %1").arg(cut)));
        }
    }
};

QTEST_GUILESS_MAIN(TestHostileFrames)
#include "test_hostile_frames.moc"
