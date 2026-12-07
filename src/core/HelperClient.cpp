// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/HelperClient.h"

#include <QProtobufSerializer>
#include <QSaveFile>
#include <QSet>
#include <QSocketNotifier>
#include <QtEndian>
#include <QtProtobuf/qprotobufregistration.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <memory>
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
// The archive of a capture in all, as the schema bounds it
constexpr quint64 MaxCaptureBytes = quint64(64) * 1024 * 1024;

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

    // Like request(), after the file of the capture is open: a file that cannot be opened fails the capture before anything is sent
    void capture(const kensa::v1::Request &request, const QString &path)
    {
        const quint32 id = request.id_proto();
        if (m_ended) {
            Q_EMIT requestFailed(id, HelperClient::RequestError::HelperGone);
            return;
        }
        if (m_captureId != 0) {
            Q_EMIT requestFailed(id, HelperClient::RequestError::CaptureRunning);
            return;
        }
        // A file beside the target takes the chunks and replaces it only once the capture is whole, so a failed capture leaves the target as it was; unbuffered, so that a write that fails is seen at the chunk that caused it
        auto file = std::make_unique<QSaveFile>(path);
        if (!file->open(QIODevice::WriteOnly | QIODevice::Unbuffered)) {
            Q_EMIT requestFailed(id, HelperClient::RequestError::CannotWrite);
            return;
        }
        m_captureFile = std::move(file);
        m_captureId = id;
        this->request(request);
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
            takeEvent(envelope.event());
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

    // The only event that a request of the app causes is a chunk of the capture in flight
    void takeEvent(const kensa::v1::Event &event)
    {
        if (!afterHello("Event"))
            return;
        if (!event.hasCaptureChunk()) {
            end(QStringLiteral("an event that no request of the app can cause"));
            return;
        }
        const kensa::v1::CaptureChunk chunk = event.captureChunk();
        if (m_captureId == 0 || chunk.requestId() != m_captureId) {
            end(QStringLiteral("a capture chunk for id %1, which is not the capture in flight")
                    .arg(chunk.requestId()));
            return;
        }
        const QByteArray data = chunk.data();
        if (m_captureBytes + quint64(data.size()) > MaxCaptureBytes) {
            end(QStringLiteral("a capture above %1 bytes").arg(MaxCaptureBytes));
            return;
        }
        m_captureBytes += quint64(data.size());
        if (!m_captureDropped && m_captureFile->write(data) != data.size())
            dropCapture();
    }

    void takeReply(const kensa::v1::Reply &answer)
    {
        if (!afterHello("Reply"))
            return;
        const quint32 id = answer.id_proto();
        if (!m_pending.contains(id)) {
            end(QStringLiteral("a Reply for id %1, which is not pending").arg(id));
            return;
        }
        if (id == m_captureId) {
            takeCaptureReply(answer);
            return;
        }
        // The only body that the client reads is that of a capture
        if (answer.hasCapture()) {
            end(QStringLiteral("a Reply for id %1 with a body that its request cannot have")
                    .arg(id));
            return;
        }
        m_pending.remove(id);
        Q_EMIT reply(answer);
    }

    // An error comes with no body and a success with its CaptureDone, which counts the bytes that were written
    void takeCaptureReply(const kensa::v1::Reply &answer)
    {
        const quint32 id = answer.id_proto();
        const bool error = answer.error() != kensa::v1::ErrorGadget::Error::ERROR_NONE;
        if (error == answer.hasCapture()) {
            end(QStringLiteral("a Reply for the capture %1 whose body does not match its error")
                    .arg(id));
            return;
        }
        if (!error && !m_captureDropped && answer.capture().totalBytes() != m_captureBytes) {
            end(QStringLiteral("a capture of %1 bytes that the helper counted as %2")
                    .arg(m_captureBytes)
                    .arg(answer.capture().totalBytes()));
            return;
        }
        m_pending.remove(id);
        // A dropped capture was reported when its write failed, and its file removed then
        const bool dropped = m_captureDropped;
        bool unclosed = false;
        if (!error && !dropped) {
            // commit() removes the file beside the target when it cannot replace the target
            unclosed = !m_captureFile->commit();
            m_captureFile.reset();
        }
        // The file goes before anything is reported
        if (error || dropped)
            removeCaptureFile();
        endCapture();
        if (unclosed)
            Q_EMIT requestFailed(id, HelperClient::RequestError::CannotWrite);
        else if (!dropped)
            Q_EMIT reply(answer);
    }

    // The write failed: the file goes, the capture is reported, and its remaining chunks and its reply are taken and not reported
    void dropCapture()
    {
        removeCaptureFile();
        m_captureDropped = true;
        Q_EMIT requestFailed(m_captureId, HelperClient::RequestError::CannotWrite);
    }

    void removeCaptureFile()
    {
        if (const std::unique_ptr<QSaveFile> file = std::move(m_captureFile))
            file->cancelWriting();
    }

    void endCapture()
    {
        m_captureId = 0;
        m_captureBytes = 0;
        m_captureDropped = false;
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
        // A capture that the end leaves unfinished leaves no file; one that was reported already is not reported again
        removeCaptureFile();
        if (m_captureDropped)
            m_pending.remove(m_captureId);
        endCapture();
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
    // The one capture in flight: its request id (0 when there is none), the bytes taken so far, the file they go to, and whether a failed write dropped it
    quint32 m_captureId = 0;
    quint64 m_captureBytes = 0;
    bool m_captureDropped = false;
    std::unique_ptr<QSaveFile> m_captureFile;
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

quint32 HelperClient::capture(const QString &path)
{
    const quint32 id = ++m_lastId;
    kensa::v1::Request request;
    request.setCapture(kensa::v1::Capture());
    request.setId_proto(id);
    if (!m_detached) {
        QMetaObject::invokeMethod(
            m_worker, [worker = m_worker, request, path] { worker->capture(request, path); });
    }
    return id;
}

void HelperClient::close()
{
    if (!std::exchange(m_detached, true))
        QMetaObject::invokeMethod(m_worker, &HelperClientWorker::shutdown);
}

#include "HelperClient.moc"
