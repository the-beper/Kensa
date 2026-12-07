// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The link to the helper on a socket pair whose other end the test writes by hand: which frames it passes on, and what ends it
#include "core/HelperClient.h"
#include "protocol/Frame.h"

#include <QElapsedTimer>
#include <QProtobufSerializer>
#include <QSignalSpy>
#include <QtEndian>
#include <QtProtobuf/qprotobufregistration.h>
#include <QtTest/QtTest>

#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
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

kensa::v1::Request iconRequest(quint32 slot = 1)
{
    kensa::v1::GetIcon icon;
    icon.setAppSlot(slot);
    kensa::v1::Request request;
    request.setGetIcon(icon);
    return request;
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

    void aReplyForAnUnsentOrAnsweredIdEndsTheLink()
    {
        {
            Link link;
            link.send(helloFrame());
            link.send(replyFrame(7));
            QTRY_COMPARE_WITH_TIMEOUT(link.closed.count(), 1, scaledMs(8000));
            QCOMPARE(link.reply.count(), 0);
        }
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
};

QTEST_GUILESS_MAIN(TestHelperClient)
#include "test_helper_client.moc"
