// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The link to the helper on a socket pair whose other end the test writes by hand: which frames it passes on, and what ends it
#include "Noise.h"
#include "core/HelperClient.h"
#include "protocol/Frame.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProtobufSerializer>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtEndian>
#include <QtProtobuf/qprotobufregistration.h>
#include <QtTest/QtTest>

#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <memory>
#include <utility>

namespace {
// Every wait scales with KENSA_TEST_TIMEOUT_SCALE (integer 1 to 10, default 1), as in tests/UiHarness.h
int scaledMs(int milliseconds)
{
    static const int scale =
        std::clamp(qEnvironmentVariableIntValue("KENSA_TEST_TIMEOUT_SCALE"), 1, 10);
    return milliseconds * scale;
}

QByteArray prefixOf(quint32 length)
{
    QByteArray prefix(4, '\0');
    qToLittleEndian<quint32>(length, prefix.data());
    return prefix;
}

QByteArray frameOf(const QByteArray &body)
{
    return prefixOf(quint32(body.size())) + body;
}

QByteArray frameOf(const kensa::v1::Envelope &envelope)
{
    QProtobufSerializer serializer;
    return frameOf(envelope.serialize(&serializer));
}

kensa::v1::Hello validHello()
{
    kensa::v1::Limits limits;
    limits.setMaxFrameToHelper(64 * 1024);
    limits.setMaxFrameFromHelper(16 * 1024 * 1024);
    limits.setMinIntervalMs(100);
    limits.setMaxIntervalMs(10000);
    kensa::v1::Hello hello;
    hello.setVersionMajor(1);
    hello.setHelperVersion(QStringLiteral("0.0.1"));
    hello.setSchemaId(0x0123456789abcdefULL);
    hello.setLimits(limits);
    hello.setPid(4242);
    hello.setProcessName(QByteArray("kensa-helper"));
    return hello;
}

QByteArray helloFrame(const kensa::v1::Hello &hello = validHello())
{
    kensa::v1::Envelope envelope;
    envelope.setHello(hello);
    return frameOf(envelope);
}

QByteArray sampleFrame(quint64 seq)
{
    kensa::v1::Sample sample;
    sample.setSeq(seq);
    kensa::v1::Envelope envelope;
    envelope.setSample(sample);
    return frameOf(envelope);
}

QByteArray replyFrame(quint32 id)
{
    kensa::v1::Reply reply;
    reply.setId_proto(id);
    reply.setError(kensa::v1::ErrorGadget::Error::ERROR_UNSUPPORTED);
    kensa::v1::Envelope envelope;
    envelope.setReply(reply);
    return frameOf(envelope);
}

QByteArray chunkFrame(quint32 id, const QByteArray &data)
{
    kensa::v1::CaptureChunk chunk;
    chunk.setRequestId(id);
    chunk.setData(data);
    kensa::v1::Event event;
    event.setCaptureChunk(chunk);
    kensa::v1::Envelope envelope;
    envelope.setEvent(event);
    return frameOf(envelope);
}

QByteArray captureDoneFrame(quint32 id, quint64 totalBytes)
{
    kensa::v1::CaptureDone done;
    done.setTotalBytes(totalBytes);
    kensa::v1::Reply reply;
    reply.setId_proto(id);
    reply.setCapture(done);
    kensa::v1::Envelope envelope;
    envelope.setReply(reply);
    return frameOf(envelope);
}

kensa::v1::Request iconRequest(quint32 slot = 1)
{
    kensa::v1::GetIcon icon;
    icon.setAppSlot(slot);
    kensa::v1::Request request;
    request.setGetIcon(icon);
    return request;
}

// A failed capture leaves nothing in its folder, not even the file it was written to before it was whole
bool isEmpty(const QTemporaryDir &dir)
{
    return QDir(dir.path()).entryList(QDir::Files | QDir::Hidden).isEmpty();
}

std::pair<int, int> makePair()
{
    int descriptors[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, descriptors) != 0)
        qFatal("cannot create a socket pair");
    return {descriptors[0], descriptors[1]};
}

// A client on one end of a socket pair, the test on the other, and a spy on each of the client's signals
class Link {
  public:
    Link() : Link(makePair()) {}
    ~Link()
    {
        client.reset();
        closePeer();
    }

    void send(const QByteArray &bytes) const
    {
        for (qsizetype done = 0; done < bytes.size();) {
            const ssize_t n =
                ::send(peer, bytes.constData() + done, size_t(bytes.size() - done), MSG_NOSIGNAL);
            QVERIFY2(n > 0, "the client closed its end");
            done += n;
        }
    }

    // The helper ends: the client reads the end of the stream
    void closePeer()
    {
        if (peer >= 0)
            ::close(std::exchange(peer, -1));
    }

    // Waits until the client has written `count` frames, and returns what it wrote
    bool receive(int count)
    {
        QElapsedTimer clock;
        clock.start();
        while (received.size() < count && !clock.hasExpired(scaledMs(8000))) {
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
                kensa::v1::Envelope envelope;
                QProtobufSerializer serializer;
                if (!envelope.deserialize(&serializer, view.body))
                    return false;
                received.append(envelope);
                pending.remove(0, view.size);
            }
        }
        return received.size() >= count;
    }

    int peer;
    std::unique_ptr<HelperClient> client;
    QSignalSpy hello;
    QSignalSpy sample;
    QSignalSpy reply;
    QSignalSpy failed;
    QSignalSpy closed;
    QList<kensa::v1::Envelope> received;

  private:
    explicit Link(std::pair<int, int> descriptors)
        : peer(descriptors.second), client(std::make_unique<HelperClient>(descriptors.first)),
          hello(client.get(), &HelperClient::hello), sample(client.get(), &HelperClient::sample),
          reply(client.get(), &HelperClient::reply),
          failed(client.get(), &HelperClient::requestFailed),
          closed(client.get(), &HelperClient::closed)
    {
    }

    QByteArray pending;
};

// Writes past the limit fail while the object lives; the signal that would end the process is ignored
class FileSizeLimit {
  public:
    explicit FileSizeLimit(rlim_t bytes)
    {
        ::getrlimit(RLIMIT_FSIZE, &m_saved);
        m_handler = std::signal(SIGXFSZ, SIG_IGN);
        rlimit limit = m_saved;
        limit.rlim_cur = bytes;
        ::setrlimit(RLIMIT_FSIZE, &limit);
    }
    ~FileSizeLimit()
    {
        ::setrlimit(RLIMIT_FSIZE, &m_saved);
        std::signal(SIGXFSZ, m_handler);
    }
    FileSizeLimit(const FileSizeLimit &) = delete;
    FileSizeLimit &operator=(const FileSizeLimit &) = delete;

  private:
    rlimit m_saved{};
    void (*m_handler)(int) = SIG_DFL;
};

// Takes the Hello of the helper if that is not done yet, asks for a capture to path and reads its request off the wire
void beginCapture(Link &link, const QString &path, quint32 &id)
{
    if (link.hello.count() == 0) {
        link.send(helloFrame());
        QTRY_COMPARE_WITH_TIMEOUT(link.hello.count(), 1, scaledMs(8000));
    }
    const int before = int(link.received.size());
    id = link.client->capture(path);
    QVERIFY(link.receive(before + 1));
    QVERIFY(link.received.last().hasRequest());
    QVERIFY(link.received.last().request().hasCapture());
    QCOMPARE(link.received.last().request().id_proto(), id);
}

bool isError(const QSignalSpy &spy, int index, HelperClient::RequestError error)
{
    return spy.at(index).at(1).value<HelperClient::RequestError>() == error;
}

// How a capture that was running ends
enum Ending { ErrorReply, LinkEnds, WrongTotal, TooMuch };

// What a helper that has gone wrong could write after its Hello: random bytes, frames of the kinds the client reads (some for ids that are pending, some not), the chunk and the end of request 1's capture, a frame whose body is noise under a right length, and frames with bytes changed
QByteArray randomStream(Noise &noise)
{
    const QList<QByteArray> valid = {sampleFrame(1), replyFrame(1),
                                     chunkFrame(1, QByteArray("abc")), captureDoneFrame(1, 3),
                                     helloFrame()};
    QByteArray out;
    for (int parts = noise.below(6); parts > 0; --parts) {
        switch (noise.below(8)) {
        case 0:
            out += noise.bytes(noise.below(40));
            break;
        case 1:
            out += sampleFrame(quint64(1 + noise.below(2)));
            break;
        case 2:
            out += replyFrame(quint32(1 + noise.below(3)));
            break;
        case 3:
            out += noise.below(2)
                       ? chunkFrame(quint32(1 + noise.below(3)), noise.bytes(noise.below(20)))
                       : captureDoneFrame(quint32(1 + noise.below(3)), quint64(noise.below(20)));
            break;
        case 4:
            out += frameOf(noise.bytes(noise.below(60)));
            break;
        case 5:
            out += helloFrame();
            break;
        case 6:
            // the whole capture of request 1, which a client that has it in flight takes
            out += chunkFrame(1, QByteArray("abc")) + captureDoneFrame(1, 3);
            break;
        default:
            out += mutated(noise, valid.at(noise.below(int(valid.size()))));
            break;
        }
    }
    return out;
}

// Writes as far as the client takes it: a client that has ended the link and closed its end is what noise is meant to cause, so a failed write is no failure here
void sendUntilEnded(int peer, const QByteArray &bytes)
{
    for (qsizetype done = 0; done < bytes.size();) {
        const ssize_t n =
            ::send(peer, bytes.constData() + done, size_t(bytes.size() - done), MSG_NOSIGNAL);
        if (n <= 0) {
            return;
        }
        done += n;
    }
}
} // namespace

class TestHelperClient : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void initTestCase()
    {
        // QtProtobuf warns about every frame it cannot decode
        QLoggingCategory::setFilterRules(QStringLiteral("qt.protobuf.warning=false"));
        qRegisterProtobufTypes();
    }

    void theFirstFrameMustBeAHelloWithinItsBound_data()
    {
        QTest::addColumn<QByteArray>("bytes");
        QTest::addColumn<bool>("accepted");
        const auto with = [](auto change) {
            kensa::v1::Hello hello = validHello();
            change(hello);
            return helloFrame(hello);
        };
        QTest::newRow("a Hello") << helloFrame() << true;
        QTest::newRow("a Hello with texts at their bound") << with([](kensa::v1::Hello &hello) {
            hello.setHelperVersion(QString(32, u'v'));
            hello.setProcessName(QByteArray(16, 'n'));
        }) << true;
        QTest::newRow("a Sample") << sampleFrame(1) << false;
        QTest::newRow("a Reply") << replyFrame(1) << false;
        QTest::newRow("a version text over its bound")
            << with([](kensa::v1::Hello &hello) { hello.setHelperVersion(QString(33, u'v')); })
            << false;
        QTest::newRow("a process name over its bound")
            << with([](kensa::v1::Hello &hello) { hello.setProcessName(QByteArray(17, 'n')); })
            << false;
        QTest::newRow("no protocol version")
            << with([](kensa::v1::Hello &hello) { hello.setVersionMajor(0); }) << false;
        QTest::newRow("a minimum interval above the maximum") << with([](kensa::v1::Hello &hello) {
            kensa::v1::Limits limits = hello.limits();
            limits.setMinIntervalMs(20000);
            hello.setLimits(limits);
        }) << false;
        QTest::newRow("no frame cap from the helper") << with([](kensa::v1::Hello &hello) {
            kensa::v1::Limits limits = hello.limits();
            limits.setMaxFrameFromHelper(0);
            hello.setLimits(limits);
        }) << false;
        QTest::newRow("no frame cap toward the helper") << with([](kensa::v1::Hello &hello) {
            kensa::v1::Limits limits = hello.limits();
            limits.setMaxFrameToHelper(0);
            hello.setLimits(limits);
        }) << false;
        QTest::newRow("a length above the cap of the first frame")
            << prefixOf(kensa::HelloFrameCap + 1) << false;
    }

    void theFirstFrameMustBeAHelloWithinItsBound()
    {
        QFETCH(QByteArray, bytes);
        QFETCH(bool, accepted);
        Link link;
        link.send(bytes);
        if (accepted) {
            QTRY_COMPARE_WITH_TIMEOUT(link.hello.count(), 1, scaledMs(8000));
            QCOMPARE(link.hello.at(0).at(0).value<kensa::v1::Hello>().pid(), 4242u);
            QCOMPARE(link.closed.count(), 0);
        } else {
            QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
            QCOMPARE(link.hello.count(), 0);
        }
    }

    void aSecondHelloEndsTheLink()
    {
        Link link;
        link.send(helloFrame());
        QTRY_COMPARE_WITH_TIMEOUT(link.hello.count(), 1, scaledMs(8000));
        link.send(helloFrame());
        QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
        QCOMPARE(link.hello.count(), 1);
    }

    void aSampleBeforeItsAckEndsTheLink()
    {
        Link link;
        link.send(helloFrame());
        link.send(sampleFrame(1));
        QTRY_COMPARE_WITH_TIMEOUT(link.sample.count(), 1, scaledMs(8000));
        // The Ack lets the next one through; the test waits for the Ack to be on the wire, which is after the client took it
        link.client->acknowledge(1);
        QVERIFY(link.receive(1));
        QVERIFY(link.received.at(0).hasAck());
        QCOMPARE(link.received.at(0).ack().seq(), 1ull);
        link.send(sampleFrame(2));
        QTRY_COMPARE_WITH_TIMEOUT(link.sample.count(), 2, scaledMs(8000));
        QCOMPARE(link.closed.count(), 0);

        // A third one before the Ack of the second ends the link
        link.send(sampleFrame(3));
        QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
        QCOMPARE(link.sample.count(), 2);
    }

    void aSampleOutOfSequenceEndsTheLink()
    {
        Link link;
        link.send(helloFrame() + sampleFrame(1));
        QTRY_COMPARE_WITH_TIMEOUT(link.sample.count(), 1, scaledMs(8000));
        link.client->acknowledge(1);
        QVERIFY(link.receive(1));
        link.send(sampleFrame(3));
        QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
        QCOMPARE(link.sample.count(), 1);
    }

    void framesSplitAcrossReadsOrJoinedInOneAreTaken()
    {
        // A sample larger than one read of the client, with the end of the Hello in front of it
        QtProtobuf::uint32List khz;
        for (int i = 0; i < 16384; ++i)
            khz.append(4000000u + quint32(i));
        kensa::v1::System system;
        system.setCpuCoreKhz(khz);
        kensa::v1::Sample sample;
        sample.setSeq(1);
        sample.setSystem(system);
        kensa::v1::Envelope envelope;
        envelope.setSample(sample);
        const QByteArray big = frameOf(envelope);
        QVERIFY(big.size() > 64 * 1024);

        Link link;
        const QByteArray hello = helloFrame();
        link.send(hello.first(5));
        QTest::qWait(scaledMs(50));
        QCOMPARE(link.hello.count(), 0);
        link.send(hello.sliced(5) + big);
        QTRY_COMPARE_WITH_TIMEOUT(link.sample.count(), 1, scaledMs(8000));
        QCOMPARE(link.hello.count(), 1);
        QCOMPARE(link.sample.at(0).at(0).value<kensa::v1::Sample>().system().cpuCoreKhz(), khz);
        QCOMPARE(link.closed.count(), 0);
    }

    void aHelloOfAnotherProtocolIsPassedOnAndNothingAfterItIsRead()
    {
        Link link;
        kensa::v1::Hello hello = validHello();
        hello.setVersionMajor(2);
        link.send(helloFrame(hello));
        QTRY_COMPARE_WITH_TIMEOUT(link.hello.count(), 1, scaledMs(8000));
        QCOMPARE(link.hello.at(0).at(0).value<kensa::v1::Hello>().versionMajor(), 2u);
        // A length above any cap and the end of the stream would each end a kensa.v1 link
        link.send(prefixOf(0xffffffffu));
        link.closePeer();
        QTest::qWait(scaledMs(200));
        QCOMPARE(link.closed.count(), 0);
    }

    void aReplyOrChunkForAnAnsweredIdEndsTheLink()
    {
        {
            Link link;
            link.send(helloFrame());
            link.send(replyFrame(7));
            QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
            QCOMPARE(link.reply.count(), 0);
        }
        {
            Link link;
            link.send(helloFrame());
            QCOMPARE(link.client->request(iconRequest()), 1u);
            // The reply comes after the client has the request on the wire, and so has recorded it
            QVERIFY(link.receive(1));
            link.send(replyFrame(1));
            QTRY_COMPARE_WITH_TIMEOUT(link.reply.count(), 1, scaledMs(8000));
            QCOMPARE(link.reply.at(0).at(0).value<kensa::v1::Reply>().id_proto(), 1u);
            QCOMPARE(link.closed.count(), 0);
            link.send(replyFrame(1));
            QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
            QCOMPARE(link.reply.count(), 1);
        }
        // A chunk for an id that was never sent
        {
            Link link;
            link.send(helloFrame());
            link.send(chunkFrame(7, QByteArray("x")));
            QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
        }
        // A chunk for a request that is not a capture, and a capture's body in the reply to one
        for (const bool chunk : {true, false}) {
            Link link;
            link.send(helloFrame());
            QCOMPARE(link.client->request(iconRequest()), 1u);
            QVERIFY(link.receive(1));
            link.send(chunk ? chunkFrame(1, QByteArray("x")) : captureDoneFrame(1, 0));
            QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
            QCOMPARE(link.reply.count(), 0);
            QTRY_COMPARE_WITH_TIMEOUT(link.failed.count(), 1, scaledMs(8000));
            QVERIFY(isError(link.failed, 0, HelperClient::RequestError::HelperGone));
        }
        // A chunk and a second reply after the reply of a capture; the finished file stays
        for (const bool chunk : {true, false}) {
            QTemporaryDir dir;
            QVERIFY(dir.isValid());
            const QString path = dir.filePath(QStringLiteral("capture.tar"));
            Link link;
            quint32 id = 0;
            beginCapture(link, path, id);
            link.send(chunkFrame(id, QByteArray("abc")) + captureDoneFrame(id, 3));
            QTRY_COMPARE_WITH_TIMEOUT(link.reply.count(), 1, scaledMs(8000));
            QCOMPARE(link.closed.count(), 0);
            link.send(chunk ? chunkFrame(id, QByteArray("d")) : captureDoneFrame(id, 3));
            QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
            QCOMPARE(link.reply.count(), 1);
            QCOMPARE(link.failed.count(), 0);
            QCOMPARE(QFileInfo(path).size(), qint64(3));
        }
    }

    void anEventEndsTheLink()
    {
        Link link;
        link.send(helloFrame());
        QTRY_COMPARE_WITH_TIMEOUT(link.hello.count(), 1, scaledMs(8000));
        // An Event with a body of no kind: field 7 of the Envelope, empty
        link.send(frameOf(QByteArray("\x3a\x00", 2)));
        QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
    }

    void pendingRequestsFailWithHelperGoneWhenTheLinkEnds()
    {
        Link link;
        link.send(helloFrame());
        QTRY_COMPARE_WITH_TIMEOUT(link.hello.count(), 1, scaledMs(8000));
        QCOMPARE(link.client->request(iconRequest()), 1u);
        QCOMPARE(link.client->request(iconRequest()), 2u);
        QVERIFY(link.receive(2));
        link.closePeer();
        QTRY_COMPARE_WITH_TIMEOUT(link.failed.count(), 2, scaledMs(8000));
        QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
        for (int i = 0; i < 2; ++i) {
            QCOMPARE(link.failed.at(i).at(0).toUInt(), quint32(i + 1));
            QVERIFY(link.failed.at(i).at(1).value<HelperClient::RequestError>()
                    == HelperClient::RequestError::HelperGone);
        }
        // A request after the end fails at once
        QCOMPARE(link.client->request(iconRequest()), 3u);
        QTRY_COMPARE_WITH_TIMEOUT(link.failed.count(), 3, scaledMs(8000));
        QCOMPARE(link.failed.at(2).at(0).toUInt(), 3u);
        QCOMPARE(link.closed.count(), 1);
    }

    void theOutgoingBufferIsBounded()
    {
        Link link;
        // 1000 targets are about 16 KiB, so a few hundred requests pass the socket buffer and the 1 MiB behind it, with a peer that never reads
        QList<kensa::v1::ProcessKey> targets;
        for (quint32 pid = 1; pid <= 1000; ++pid) {
            kensa::v1::ProcessKey key;
            key.setPid(pid + 100000);
            key.setStartTime(pid + 1000000ull);
            targets.append(key);
        }
        kensa::v1::SignalProcesses signal;
        signal.setTargets(targets);
        kensa::v1::Request request;
        request.setSignalProcesses(signal);
        const int count = 300;
        for (int i = 0; i < count; ++i)
            link.client->request(request);
        QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(20000));
        // Every request is reported once, those the buffer held and those after the end
        QTRY_COMPARE_WITH_TIMEOUT(link.failed.count(), count, scaledMs(20000));
    }

    void aWriteAfterTheHelperClosedDoesNotKillTheApp()
    {
        Link link;
        link.send(helloFrame());
        QTRY_COMPARE_WITH_TIMEOUT(link.hello.count(), 1, scaledMs(8000));
        link.closePeer();
        // Whether the client reads the end of the stream or writes to the closed socket first, SIGPIPE must not come of it: the test process would be gone
        for (int i = 0; i < 20; ++i) {
            link.client->acknowledge(quint64(i + 1));
            link.client->request(iconRequest());
        }
        QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
        QTRY_COMPARE_WITH_TIMEOUT(link.failed.count(), 20, scaledMs(8000));
    }

    void anEnvelopeWithoutABodyIsIgnored()
    {
        Link link;
        // A frame with no bytes, and one with a field that the schema does not have: no body that the app knows, before and after the Hello
        const QByteArray unknown = frameOf(QByteArray("\x78\x00", 2));
        link.send(frameOf(QByteArray()));
        link.send(unknown);
        link.send(helloFrame());
        link.send(frameOf(QByteArray()));
        link.send(unknown);
        link.send(sampleFrame(1));
        QTRY_COMPARE_WITH_TIMEOUT(link.sample.count(), 1, scaledMs(8000));
        QCOMPARE(link.hello.count(), 1);
        QCOMPARE(link.closed.count(), 0);
    }

    void aCaptureWritesItsChunksToItsFile()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("capture.tar"));
        // A file that is there already is replaced, not appended to
        {
            QFile old(path);
            QVERIFY(old.open(QIODevice::WriteOnly));
            old.write(QByteArray(100, 'o'));
        }
        Link link;
        quint32 id = 0;
        beginCapture(link, path, id);
        QCOMPARE(id, 1u);
        const QByteArray first(1024 * 1024, 'a');
        const QByteArray second("the end");
        link.send(chunkFrame(id, first) + chunkFrame(id, QByteArray()) + chunkFrame(id, second)
                  + captureDoneFrame(id, quint64(first.size() + second.size())));
        QTRY_COMPARE_WITH_TIMEOUT(link.reply.count(), 1, scaledMs(8000));
        const kensa::v1::Reply reply = link.reply.at(0).at(0).value<kensa::v1::Reply>();
        QCOMPARE(reply.id_proto(), id);
        QVERIFY(reply.hasCapture());
        QCOMPARE(reply.capture().totalBytes(), quint64(first.size() + second.size()));
        // The file is complete and closed when the reply is delivered
        QFile written(path);
        QVERIFY(written.open(QIODevice::ReadOnly));
        QCOMPARE(written.readAll(), first + second);
        QCOMPARE(link.failed.count(), 0);
        QCOMPARE(link.closed.count(), 0);
    }

    void aFailedCaptureLeavesNoFile_data()
    {
        QTest::addColumn<int>("ending");
        QTest::newRow("an error reply") << int(ErrorReply);
        QTest::newRow("the end of the link") << int(LinkEnds);
        QTest::newRow("a total that does not match") << int(WrongTotal);
        QTest::newRow("more than 64 MiB") << int(TooMuch);
    }

    void aFailedCaptureLeavesNoFile()
    {
        QFETCH(int, ending);
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("capture.tar"));
        Link link;
        quint32 id = 0;
        beginCapture(link, path, id);
        // The chunk is taken before the frames behind it on the socket, and the target does not appear while the capture runs
        link.send(chunkFrame(id, QByteArray(1000, 'a')));
        QVERIFY(!QFileInfo::exists(path));

        switch (ending) {
        case ErrorReply:
            link.send(replyFrame(id));
            QTRY_COMPARE_WITH_TIMEOUT(link.reply.count(), 1, scaledMs(8000));
            // The error reply is delivered as it is, with no file behind it and the link kept
            QCOMPARE(link.reply.at(0).at(0).value<kensa::v1::Reply>().id_proto(), id);
            QVERIFY(isEmpty(dir));
            QCOMPARE(link.closed.count(), 0);
            QCOMPARE(link.failed.count(), 0);
            return;
        case LinkEnds:
            link.closePeer();
            break;
        case WrongTotal:
            link.send(captureDoneFrame(id, 1001));
            break;
        case TooMuch: {
            const QByteArray chunk = chunkFrame(id, QByteArray(1024 * 1024, 'b'));
            for (int i = 0; i < 64; ++i)
                link.send(chunk);
            break;
        }
        }
        QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(20000));
        QTRY_COMPARE_WITH_TIMEOUT(link.failed.count(), 1, scaledMs(8000));
        QCOMPARE(link.failed.at(0).at(0).toUInt(), id);
        QVERIFY(isError(link.failed, 0, HelperClient::RequestError::HelperGone));
        QCOMPARE(link.reply.count(), 0);
        QVERIFY(isEmpty(dir));
    }

    void aFailedCaptureLeavesAFileThatWasThereAsItWas()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("capture.tar"));
        QFile before(path);
        QVERIFY(before.open(QIODevice::WriteOnly));
        QCOMPARE(before.write("kept"), qint64(4));
        before.close();
        Link link;
        quint32 id = 0;
        beginCapture(link, path, id);
        link.send(chunkFrame(id, QByteArray(1000, 'a')));
        link.closePeer();
        QTRY_COMPARE_WITH_TIMEOUT(link.failed.count(), 1, scaledMs(8000));
        QFile after(path);
        QVERIFY(after.open(QIODevice::ReadOnly));
        QCOMPARE(after.readAll(), QByteArray("kept"));
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files | QDir::Hidden).size(), 1);
    }

    void aCaptureToAFileThatCannotBeOpenedSendsNothing()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        Link link;
        link.send(helloFrame());
        QTRY_COMPARE_WITH_TIMEOUT(link.hello.count(), 1, scaledMs(8000));
        // A folder that is not there, and a folder where a file should be: the folder stays
        const QString missing = dir.filePath(QStringLiteral("missing/capture.tar"));
        QCOMPARE(link.client->capture(missing), 1u);
        QCOMPARE(link.client->capture(dir.path()), 2u);
        QTRY_COMPARE_WITH_TIMEOUT(link.failed.count(), 2, scaledMs(8000));
        for (int i = 0; i < 2; ++i) {
            QCOMPARE(link.failed.at(i).at(0).toUInt(), quint32(i + 1));
            QVERIFY(isError(link.failed, i, HelperClient::RequestError::CannotWrite));
        }
        QVERIFY(!QFileInfo::exists(missing));
        QVERIFY(QFileInfo(dir.path()).isDir());
        // No request went out for either, and the link goes on
        QCOMPARE(link.client->request(iconRequest()), 3u);
        QVERIFY(link.receive(1));
        QVERIFY(link.received.at(0).hasRequest());
        QCOMPARE(link.received.at(0).request().id_proto(), 3u);
        QCOMPARE(link.closed.count(), 0);
    }

    void aFailedWriteDropsTheCaptureAndTakesItsChunksAndReply()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString path = dir.filePath(QStringLiteral("capture.tar"));
        Link link;
        quint32 id = 0;
        beginCapture(link, path, id);
        {
            FileSizeLimit limit(0);
            link.send(chunkFrame(id, QByteArray(4096, 'a')));
            QTRY_COMPARE_WITH_TIMEOUT(link.failed.count(), 1, scaledMs(8000));
        }
        QCOMPARE(link.failed.at(0).at(0).toUInt(), id);
        QVERIFY(isError(link.failed, 0, HelperClient::RequestError::CannotWrite));
        QVERIFY(isEmpty(dir));

        // The rest of the capture is taken without a word: its chunks, and a reply whose total is not the bytes that were written. The Sample behind them shows that they were read
        link.send(chunkFrame(id, QByteArray(10, 'b')) + captureDoneFrame(id, 12345)
                  + sampleFrame(1));
        QTRY_COMPARE_WITH_TIMEOUT(link.sample.count(), 1, scaledMs(8000));
        QCOMPARE(link.closed.count(), 0);
        QCOMPARE(link.reply.count(), 0);
        QCOMPARE(link.failed.count(), 1);
        QVERIFY(isEmpty(dir));

        // The next capture is let through
        const QString next = dir.filePath(QStringLiteral("next.tar"));
        QCOMPARE(link.client->capture(next), 2u);
        QVERIFY(link.receive(2));
        QVERIFY(link.received.at(1).request().hasCapture());
        QCOMPARE(link.failed.count(), 1);
    }

    void aSecondCaptureFailsWithoutARequest()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString first = dir.filePath(QStringLiteral("first.tar"));
        const QString second = dir.filePath(QStringLiteral("second.tar"));
        Link link;
        quint32 id = 0;
        beginCapture(link, first, id);
        QCOMPARE(link.client->capture(second), 2u);
        QTRY_COMPARE_WITH_TIMEOUT(link.failed.count(), 1, scaledMs(8000));
        QCOMPARE(link.failed.at(0).at(0).toUInt(), 2u);
        QVERIFY(isError(link.failed, 0, HelperClient::RequestError::CaptureRunning));
        // Nothing is made for the refused one
        QVERIFY(!QFileInfo::exists(second));
        QCOMPARE(link.client->request(iconRequest()), 3u);
        QVERIFY(link.receive(2));
        QCOMPARE(link.received.at(1).request().id_proto(), 3u);

        // Once the first one is over, another is let through
        link.send(chunkFrame(id, QByteArray("abc")) + captureDoneFrame(id, 3) + sampleFrame(1));
        QTRY_COMPARE_WITH_TIMEOUT(link.sample.count(), 1, scaledMs(8000));
        QCOMPARE(link.reply.count(), 1);
        QCOMPARE(link.client->capture(second), 4u);
        QVERIFY(link.receive(3));
        QCOMPARE(link.received.at(2).request().id_proto(), 4u);
        QCOMPARE(link.failed.count(), 1);
        QCOMPARE(link.closed.count(), 0);
    }

    void theCallsReachTheHelperAsFramesInOrder()
    {
        Link link;
        link.send(helloFrame());
        QTRY_COMPARE_WITH_TIMEOUT(link.hello.count(), 1, scaledMs(8000));
        kensa::v1::Configure configure;
        configure.setIntervalMs(250);
        configure.setLocale(QStringLiteral("it_IT"));
        link.client->configure(configure);
        QCOMPARE(link.client->request(iconRequest(3)), 1u);
        link.client->acknowledge(9);
        QVERIFY(link.receive(3));
        QVERIFY(link.received.at(0).hasConfigure());
        QCOMPARE(link.received.at(0).configure().intervalMs(), 250u);
        QCOMPARE(link.received.at(0).configure().locale(), QStringLiteral("it_IT"));
        QVERIFY(link.received.at(1).hasRequest());
        QCOMPARE(link.received.at(1).request().id_proto(), 1u);
        QCOMPARE(link.received.at(1).request().getIcon().appSlot(), 3u);
        QVERIFY(link.received.at(2).hasAck());
        QCOMPARE(link.received.at(2).ack().seq(), 9ull);
    }

    // After a valid Hello a helper writes noise: the link ends or the noise is ignored, never more than the rules allow gets through (one Sample while none is acknowledged, a Reply only for a request that is pending and once), every request is answered or failed with HelperGone, a capture in flight leaves its file only when its reply came whole, and the end of the stream always ends the link
    void randomStreamsNeverCrashTheClient()
    {
        Noise noise;
        int delivered = 0;
        int captured = 0;
        const int rounds = fuzzRounds(300);
        for (int round = 0; round < rounds; ++round) {
            const QString where = QStringLiteral("round %1").arg(round);
            QTemporaryDir dir;
            QVERIFY2(dir.isValid(), qPrintable(where));
            const QString path = dir.filePath(QStringLiteral("capture.tar"));
            Link link;
            // In half of the rounds request 1 is a capture, on the wire once its file is open, so that the stream reaches the chunks and the end of a capture in flight
            const bool capturing = noise.below(2) == 0;
            if (capturing) {
                link.client->capture(path);
                QVERIFY2(link.receive(1), qPrintable(where));
            }
            const int requests = noise.below(4);
            for (int i = 0; i < requests; ++i) {
                link.client->request(iconRequest());
            }
            sendUntilEnded(link.peer, helloFrame() + randomStream(noise));
            // the end of the stream: a link that is still up ends here
            ::shutdown(link.peer, SHUT_WR);
            if (link.closed.isEmpty()) {
                QVERIFY2(link.closed.wait(scaledMs(8000)), qPrintable(where));
            }
            QVERIFY2(link.hello.count() == 1, qPrintable(where));
            QVERIFY2(link.sample.count() <= 1, qPrintable(where));
            QVERIFY2(link.reply.count() + link.failed.count() == requests + (capturing ? 1 : 0),
                     qPrintable(where));
            QVERIFY2(link.closed.count() == 1, qPrintable(where));
            for (qsizetype i = 0; i < link.failed.count(); ++i) {
                QVERIFY2(isError(link.failed, int(i), HelperClient::RequestError::HelperGone),
                         qPrintable(where));
            }
            // The file of the capture is there only when its reply came whole, and no other file is left
            bool whole = false;
            for (qsizetype i = 0; i < link.reply.count(); ++i) {
                const kensa::v1::Reply answer = link.reply.at(i).at(0).value<kensa::v1::Reply>();
                if (!answer.hasCapture())
                    continue;
                whole = true;
                QVERIFY2(capturing && answer.id_proto() == 1, qPrintable(where));
                QVERIFY2(quint64(QFileInfo(path).size()) == answer.capture().totalBytes(),
                         qPrintable(where));
            }
            const QStringList files = QDir(dir.path()).entryList(QDir::Files | QDir::Hidden);
            QVERIFY2(files == (whole ? QStringList{QStringLiteral("capture.tar")} : QStringList()),
                     qPrintable(where + QLatin1Char(' ') + files.join(QLatin1Char(','))));
            captured += whole ? 1 : 0;
            delivered += int(link.sample.count() + link.reply.count());
        }
        // the streams do reach the Sample and the Reply branches, and some captures end whole
        QVERIFY(delivered > 0);
        QVERIFY(captured > 0);
    }
};

QTEST_GUILESS_MAIN(TestHelperClient)
#include "test_helper_client.moc"
