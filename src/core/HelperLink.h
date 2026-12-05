// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The socket to the helper, with the line protocol of the start (the `serve` mode of helper/src/serve.rs documents it): the helper says hello, sends a sample on each tick of the interval it is configured with. It is a stand-in that the protobuf frames replace; the start and the supervision of the helper do not depend on more than this
#pragma once

#include <QByteArray>
#include <QLocalSocket>
#include <QObject>
#include <QString>

#include <optional>

class HelperLink : public QObject {
    Q_OBJECT

  public:
    // What the helper reports about itself; `host` is the mode of a helper on the host, `sandboxed` of one in the sandbox
    struct Hello {
        QString version;
        QString build;
        QString mode;
        qint64 pid = 0;
        QString name;
        // Whether the helper closed its own file, which the fd start leaves open: closed, absent or failed
        QString ownFile;
        // Whether the path the app gave is the file the helper runs from: same, different, missing or unchecked
        QString hostPath;

        bool operator==(const Hello &) const = default;
    };

    // Takes the descriptor of the app's end of the socket pair
    explicit HelperLink(int descriptor, QObject *parent = nullptr);

    // Parses a hello line; nothing for anything that is not one with every required key
    static std::optional<Hello> parseHello(const QByteArray &line);

    void configure(int intervalMs);
    void acknowledge(quint64 sequence);
    void close();

  Q_SIGNALS:
    void hello(const HelperLink::Hello &hello);
    void sample(quint64 sequence);
    // The helper refused a request, or sent a line the link does not know
    void unexpected();
    // The socket ended or the helper broke the protocol: the link is dead
    void closed();

  private:
    void readLines();
    void send(const QByteArray &line);
    void end();

    QLocalSocket m_socket;
    bool m_helloSeen = false;
    bool m_closed = false;
};
