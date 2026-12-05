// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// A fake of org.freedesktop.Flatpak.Development on a session bus: it runs HostCommand on this machine, applies the file descriptor map, signals the end of the process, and can fail, answer late or refuse as the real session helper and its proxy do. It lives in the process of the test, on a connection of its own, so the caller sees another sender
#pragma once

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusVirtualObject>
#include <QHash>
#include <QList>
#include <QPointer>
#include <QProcess>
#include <QString>
#include <QStringList>

class FakeFlatpakDevelopment : public QDBusVirtualObject {
  public:
    struct Call {
        QStringList argv;
        // The numbers the process was to get its descriptors as
        QList<uint> descriptors;
        uint flags = 0;
        QString sender;
    };
    struct SignalCall {
        uint pid = 0;
        int signal = 0;
        bool toGroup = false;
        QString sender;
        // False when the call was refused because the sender never started the process
        bool accepted = false;
    };

    explicit FakeFlatpakDevelopment(const QString &connectionName);
    ~FakeFlatpakDevelopment() override;

    // Owns org.freedesktop.Flatpak; false when the name is taken
    bool registerService();
    void unregisterService();

    // Every HostCommand fails with this D-Bus error (the first `times` of them, or all with -1)
    void failWith(const QString &errorName, const QString &message, int times = -1);
    // Only a start whose argv[0] is the descriptor link fails, as a refused exec of it does
    void failThroughDescriptor(const QString &errorName, const QString &message);
    // HostCommand answers this long after it has started the process
    void delayReplies(int milliseconds) { m_delayMs = milliseconds; }
    // HostCommand starts the process, then fails with this error after this long, as a call that runs out of time does
    void failAfterStart(const QString &errorName, int milliseconds)
    {
        m_lateError = errorName;
        m_lateErrorMs = milliseconds;
    }
    // Sends a signal to the process group of every process that is still running
    void signalAll(int signal);
    // The number of started processes that have not ended
    int running() const;

    QList<Call> calls() const { return m_calls; }
    QList<SignalCall> signalCalls() const { return m_signalCalls; }

    bool handleMessage(const QDBusMessage &message, const QDBusConnection &connection) override;
    QString introspect(const QString &) const override { return {}; }

  private:
    struct Failure {
        QString name;
        QString message;
        bool onlyThroughDescriptor = false;
        int remaining = -1;
    };
    struct Child {
        QPointer<QProcess> process;
        QString sender;
    };

    void hostCommand(const QDBusMessage &message, const QDBusConnection &connection);
    void hostCommandSignal(const QDBusMessage &message, const QDBusConnection &connection);
    void emitExited(uint pid, QProcess::ExitStatus status, int code);

    QString m_connectionName;
    QDBusConnection m_connection;
    int m_delayMs = 0;
    QString m_lateError;
    int m_lateErrorMs = 0;
    QList<Failure> m_failures;
    QHash<uint, Child> m_children;
    QList<Call> m_calls;
    QList<SignalCall> m_signalCalls;
};
