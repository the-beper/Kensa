// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/HelperClient.h"

#include <QProtobufSerializer>
#include <QSet>
#include <QSocketNotifier>
#include <QtEndian>
#include <QtProtobuf/qprotobufregistration.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

#include "protocol/Frame.h"
#include "protocol/ProtobufApply.h"

namespace {
// What the app holds back for a helper that has stopped reading: past this the link ends
constexpr qsizetype MaxOutgoing = 1024 * 1024;
// The cap on a frame toward the helper until its Hello announces another
constexpr quint32 DefaultFrameToHelper = 64 * 1024;
constexpr qsizetype ReadChunk = 64 * 1024;
constexpr qsizetype PrefixSize = 4;

QString errnoText()
{
    return QString::fromLocal8Bit(std::strerror(errno));
}
} // namespace

// Lives on the thread of the client: everything that touches the socket happens here
class HelperClientWorker : public QObject {
    Q_OBJECT

  public:
    explicit HelperClientWorker(int descriptor) : m_fd(descriptor) {}
    ~HelperClientWorker() override
    {
        if (m_fd >= 0)
            ::close(m_fd);
    }

    void open()
    {
        const int flags = m_fd >= 0 ? ::fcntl(m_fd, F_GETFL) : -1;
        if (flags < 0 || ::fcntl(m_fd, F_SETFL, flags | O_NONBLOCK) < 0) {
            end(QStringLiteral("the descriptor of the helper cannot be used"));
            return;
        }
        m_reader = new QSocketNotifier(m_fd, QSocketNotifier::Read, this);
        connect(m_reader, &QSocketNotifier::activated, this, &HelperClientWorker::readable);
        m_writer = new QSocketNotifier(m_fd, QSocketNotifier::Write, this);
        m_writer->setEnabled(false);
        connect(m_writer, &QSocketNotifier::activated, this, &HelperClientWorker::flush);
    }

    void configure(const kensa::v1::Configure &configure)
    {
        kensa::v1::Envelope envelope;
        envelope.setConfigure(configure);
        write(envelope);
    }

    void acknowledge(quint64 seq)
    {
        m_unacknowledged = false;
        kensa::v1::Ack ack;
        ack.setSeq(seq);
        kensa::v1::Envelope envelope;
        envelope.setAck(ack);
        write(envelope);
    }

    // The id is the one the caller was given; the request counts as pending until its reply or the end of the link
    void request(const kensa::v1::Request &request)
    {
        if (m_ended) {
            Q_EMIT requestFailed(request.id_proto(), HelperClient::RequestError::HelperGone);
            return;
        }
        m_pending.insert(request.id_proto());
        kensa::v1::Envelope envelope;
        envelope.setRequest(request);
        write(envelope);
    }

    // The end that the app asked for: no signal, and the thread stops
    void shutdown()
    {
        release();
        QThread::currentThread()->quit();
    }

  Q_SIGNALS:
    void hello(const kensa::v1::Hello &hello);
    void sample(const kensa::v1::Sample &sample);
    void reply(const kensa::v1::Reply &reply);
    void requestFailed(quint32 id, HelperClient::RequestError error);
    void closed(const QString &reason);

  private:
    void readable()
    {
        if (m_ended || m_foreign)
            return;
        // The buffer never holds more than the cap and a length prefix: whatever it holds is a prefix of a frame that fits, once the whole frames are taken off it
        const qsizetype room = qsizetype(m_readCap) + PrefixSize - m_in.size();
        const qsizetype before = m_in.size();
        m_in.resizeForOverwrite(before + std::clamp<qsizetype>(room, 1, ReadChunk));
        const ssize_t count = ::read(m_fd, m_in.data() + before, size_t(m_in.size() - before));
        if (count > 0) {
            m_in.resize(before + count);
            takeFrames();
            return;
        }
        m_in.resize(before);
        if (count == 0) {
            end(m_in.isEmpty() ? QStringLiteral("the helper closed the socket")
                               : QStringLiteral("the stream ended inside a frame"));
        } else if (errno != EAGAIN && errno != EINTR) {
            end(QStringLiteral("reading from the helper failed: ") + errnoText());
        }
    }

    void takeFrames()
    {
        qsizetype used = 0;
        while (!m_ended && !m_foreign) {
            const kensa::FrameView view =
                kensa::nextFrame(QByteArrayView(m_in).sliced(used), m_readCap);
            if (view.status == kensa::FrameStatus::NeedMore)
                break;
            if (view.status == kensa::FrameStatus::TooLarge) {
                end(QStringLiteral("a frame above the cap of %1 bytes").arg(m_readCap));
                break;
            }
            used += view.size;
            takeFrame(view.body);
        }
        if (!m_ended)
            m_in.remove(0, used);
    }

    void takeFrame(QByteArrayView body)
    {
        if (!kensa::withinLimits(body)) {
            end(QStringLiteral("a frame outside the limits"));
            return;
        }
        kensa::v1::Envelope envelope;
        if (!envelope.deserialize(&m_serializer, body)) {
            end(QStringLiteral("a frame that does not decode"));
            return;
        }
        if (envelope.hasHello()) {
            takeHello(envelope.hello());
        } else if (envelope.hasSample()) {
            takeSample(envelope.sample());
        } else if (envelope.hasReply()) {
            takeReply(envelope.reply());
        } else if (envelope.hasEvent()) {
            end(QStringLiteral("an event, which no request that the app sends can cause"));
        }
        // An envelope with no body that the app knows is ignored
    }

    // The frames that come before the Hello are checked here too: the first one must be it
    bool afterHello(const char *what)
    {
        if (!m_helloSeen)
            end(QStringLiteral("a %1 before the Hello").arg(QLatin1String(what)));
        return m_helloSeen;
    }

    void takeHello(const kensa::v1::Hello &hello)
    {
        if (m_helloSeen) {
            end(QStringLiteral("a second Hello"));
            return;
        }
        m_helloSeen = true;
        if (hello.versionMajor() == 0) {
            end(QStringLiteral("a Hello without a protocol version"));
            return;
        }
        // A helper of another protocol is the caller's to judge (a version mismatch, not a broken link); nothing after its Hello is read, since it may not be kensa.v1
        if (hello.versionMajor() != HelperClient::ProtocolMajor) {
            m_foreign = true;
            m_reader->setEnabled(false);
            Q_EMIT this->hello(hello);
            return;
        }
        const kensa::v1::Limits limits = hello.limits();
        if (limits.maxFrameToHelper() == 0 || limits.maxFrameFromHelper() == 0
            || limits.minIntervalMs() > limits.maxIntervalMs() || limits.maxIntervalMs() == 0) {
            end(QStringLiteral("a Hello with limits that cannot be used"));
            return;
        }
        m_readCap = kensa::frameCap(limits.maxFrameFromHelper());
        m_writeCap = limits.maxFrameToHelper();
        Q_EMIT this->hello(hello);
    }

    void takeSample(const kensa::v1::Sample &sample)
    {
        if (!afterHello("Sample"))
            return;
        if (m_unacknowledged) {
            end(QStringLiteral("a Sample before the Ack of the previous one"));
            return;
        }
        if (sample.seq() != m_lastSeq + 1) {
            end(QStringLiteral("a Sample with seq %1 after %2").arg(sample.seq()).arg(m_lastSeq));
            return;
        }
        m_lastSeq = sample.seq();
        m_unacknowledged = true;
        Q_EMIT this->sample(sample);
    }

    void takeReply(const kensa::v1::Reply &answer)
    {
        if (!afterHello("Reply"))
            return;
        if (!m_pending.remove(answer.id_proto())) {
            end(QStringLiteral("a Reply for id %1, which is not pending").arg(answer.id_proto()));
            return;
        }
        Q_EMIT reply(answer);
    }

    void write(const kensa::v1::Envelope &envelope)
    {
        if (m_ended)
            return;
        const QByteArray body = envelope.serialize(&m_serializer);
        if (quint32(body.size()) > m_writeCap) {
            end(QStringLiteral("a frame above the cap of %1 bytes toward the helper")
                    .arg(m_writeCap));
            return;
        }
        QByteArray prefix(PrefixSize, Qt::Uninitialized);
        qToLittleEndian<quint32>(quint32(body.size()), prefix.data());
        m_out += prefix;
        m_out += body;
        flush();
        if (!m_ended && m_out.size() > MaxOutgoing)
            end(QStringLiteral("the helper has stopped reading: the outgoing buffer is full"));
    }

    void flush()
    {
        // MSG_NOSIGNAL: a write after the helper closed is an error here, not a SIGPIPE for the app
        while (!m_ended && !m_out.isEmpty()) {
            const ssize_t count =
                ::send(m_fd, m_out.constData(), size_t(m_out.size()), MSG_NOSIGNAL);
            if (count > 0) {
                m_out.remove(0, count);
            } else if (errno == EAGAIN) {
                break;
            } else if (errno != EINTR) {
                end(QStringLiteral("writing to the helper failed: ") + errnoText());
            }
        }
        if (!m_ended)
            m_writer->setEnabled(!m_out.isEmpty());
    }

    // Closes the socket for good; the notifiers go first, since the descriptor is about to be reused by the process
    void release()
    {
        m_ended = true;
        for (QSocketNotifier *notifier : {m_reader, m_writer}) {
            if (notifier)
                notifier->setEnabled(false);
        }
        if (m_fd >= 0)
            ::close(std::exchange(m_fd, -1));
        m_in.clear();
        m_out.clear();
    }

    void end(const QString &reason)
    {
        if (m_ended)
            return;
        release();
        QList<quint32> unanswered(m_pending.cbegin(), m_pending.cend());
        std::sort(unanswered.begin(), unanswered.end());
        m_pending.clear();
        for (const quint32 id : std::as_const(unanswered))
            Q_EMIT requestFailed(id, HelperClient::RequestError::HelperGone);
        Q_EMIT closed(reason);
    }

    int m_fd;
    QSocketNotifier *m_reader = nullptr;
    QSocketNotifier *m_writer = nullptr;
    QProtobufSerializer m_serializer;
    QByteArray m_in;
    QByteArray m_out;
    quint32 m_readCap = kensa::HelloFrameCap;
    quint32 m_writeCap = DefaultFrameToHelper;
    bool m_helloSeen = false;
    bool m_foreign = false;
    bool m_unacknowledged = false;
    quint64 m_lastSeq = 0;
    bool m_ended = false;
    QSet<quint32> m_pending;
};

HelperClient::HelperClient(int descriptor, QObject *parent)
    : QObject(parent), m_worker(new HelperClientWorker(descriptor))
{
    // The generated registrars run before or after qtprotoreg's own call depending on the link order, so the types are registered here too
    qRegisterProtobufTypes();
    // The messages and the error cross to the GUI thread in queued signals
    qRegisterMetaType<kensa::v1::Hello>();
    qRegisterMetaType<kensa::v1::Sample>();
    qRegisterMetaType<kensa::v1::Reply>();
    qRegisterMetaType<RequestError>();
    m_thread.setObjectName(QStringLiteral("kensa-helper-link"));
    m_worker->moveToThread(&m_thread);
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    // After close() nothing the worker still has in flight reaches the caller
    connect(m_worker, &HelperClientWorker::hello, this, [this](const kensa::v1::Hello &hello) {
        if (!m_detached)
            Q_EMIT this->hello(hello);
    });
    connect(m_worker, &HelperClientWorker::sample, this, [this](const kensa::v1::Sample &sample) {
        if (!m_detached)
            Q_EMIT this->sample(sample);
    });
    connect(m_worker, &HelperClientWorker::reply, this, [this](const kensa::v1::Reply &reply) {
        if (!m_detached)
            Q_EMIT this->reply(reply);
    });
    connect(m_worker, &HelperClientWorker::requestFailed, this,
            [this](quint32 id, HelperClient::RequestError error) {
                if (!m_detached)
                    Q_EMIT requestFailed(id, error);
            });
    connect(m_worker, &HelperClientWorker::closed, this, [this](const QString &reason) {
        if (!m_detached)
            Q_EMIT closed(reason);
    });
    m_thread.start();
    QMetaObject::invokeMethod(m_worker, &HelperClientWorker::open);
}

HelperClient::~HelperClient()
{
    close();
    m_thread.wait();
}

void HelperClient::configure(const kensa::v1::Configure &configure)
{
    if (!m_detached) {
        QMetaObject::invokeMethod(m_worker,
                                  [worker = m_worker, configure] { worker->configure(configure); });
    }
}

void HelperClient::acknowledge(quint64 seq)
{
    if (!m_detached)
        QMetaObject::invokeMethod(m_worker, [worker = m_worker, seq] { worker->acknowledge(seq); });
}

quint32 HelperClient::request(kensa::v1::Request request)
{
    const quint32 id = ++m_lastId;
    request.setId_proto(id);
    if (!m_detached) {
        QMetaObject::invokeMethod(m_worker,
                                  [worker = m_worker, request] { worker->request(request); });
    }
    return id;
}

void HelperClient::close()
{
    if (!std::exchange(m_detached, true))
        QMetaObject::invokeMethod(m_worker, &HelperClientWorker::shutdown);
}

#include "HelperClient.moc"
