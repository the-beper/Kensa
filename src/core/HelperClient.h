// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The link to the helper: the frames of protocol/kensa.proto on the app's end of the socket pair. It reads, splits, checks and decodes the frames on a thread of its own and writes from there, so that a stalled GUI thread never blocks the socket; every call and signal is for the GUI thread
#pragma once

#include <QObject>
#include <QString>
#include <QThread>

#include "kensa.qpb.h"

class HelperClientWorker;

class HelperClient : public QObject {
    Q_OBJECT

  public:
    // The package of the schema this app speaks: kensa.v1
    static constexpr quint32 ProtocolMajor = 1;

    // Why a request will get no reply; the value never travels on the wire
    enum class RequestError { HelperGone };
    Q_ENUM(RequestError)

    // Takes the descriptor of the app's end of the socket pair
    explicit HelperClient(int descriptor, QObject *parent = nullptr);
    ~HelperClient() override;

    void configure(const kensa::v1::Configure &configure);
    // The sample with this seq has been applied
    void acknowledge(quint64 seq);
    // Numbers the request 1, 2, 3 per connection, sends it and returns its id; its reply, or requestFailed when the link ends first, follows
    quint32 request(kensa::v1::Request request);
    // Ends the link without a signal; the helper sees the end of its socket
    void close();

  Q_SIGNALS:
    // The first frame of the helper: of this protocol, with limits that can be used and now in force; of another, the client reads nothing after it and leaves the verdict to the caller
    void hello(const kensa::v1::Hello &hello);
    // The next sample, once the previous one has been acknowledged
    void sample(const kensa::v1::Sample &sample);
    void reply(const kensa::v1::Reply &reply);
    void requestFailed(quint32 id, HelperClient::RequestError error);
    // The link is dead: the helper ended its socket or broke the protocol. The reason is for the log
    void closed(const QString &reason);

  private:
    QThread m_thread;
    HelperClientWorker *m_worker;
    quint32 m_lastId = 0;
    bool m_detached = false;
};
