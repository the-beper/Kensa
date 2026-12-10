// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// What the tests of the host start share: a folder laid out like an installed app, the fake session helper with its helper (fake_helper), and a launcher configuration with short, scaled times
#pragma once

#include "FakeFlatpakDevelopment.h"
#include "core/HostLauncher.h"

#include <QFile>
#include <QTemporaryDir>
#include <QtTest/QtTest>

#include <algorithm>
#include <memory>

namespace host {
// Every wait scales with KENSA_TEST_TIMEOUT_SCALE (integer 1 to 10, default 1), as in tests/UiHarness.h
inline int scaledMs(int milliseconds)
{
    static const int scale =
        std::clamp(qEnvironmentVariableIntValue("KENSA_TEST_TIMEOUT_SCALE"), 1, 10);
    return milliseconds * scale;
}

inline const char *const FakeVariables[] = {"KENSA_FAKE_HOST",       "KENSA_FAKE_SANDBOX",
                                            "KENSA_FAKE_BAD_STARTS", "KENSA_FAKE_COUNTER",
                                            "KENSA_FAKE_VERSION",    "KENSA_FAKE_SAMPLES"};

struct Fixture {
    Fixture()
    {
        if (!dir.isValid())
            qFatal("cannot create the test folder: %s", qPrintable(dir.errorString()));
        static int number = 0;
        fake = std::make_unique<FakeFlatpakDevelopment>(
            QStringLiteral("fake-flatpak-%1").arg(number++));
        for (const char *name : FakeVariables)
            qunsetenv(name);
        qputenv("KENSA_FAKE_COUNTER", dir.filePath(QStringLiteral("starts")).toUtf8());
        // The helper as the sandbox sees it, and as the host sees the same file: two links to one program
        for (const QString &folder :
             {QStringLiteral("sandbox/libexec"), QStringLiteral("host/libexec")})
            if (!QDir().mkpath(dir.filePath(folder)))
                qFatal("cannot create %s", qPrintable(dir.filePath(folder)));
        for (const QString &link : {helperPath(), hostHelperPath()}) {
            QFile target(QStringLiteral(KENSA_FAKE_HELPER));
            if (!target.link(link))
                qFatal("cannot link %s: %s", qPrintable(link), qPrintable(target.errorString()));
        }
        QFile info(flatpakInfo());
        if (!info.open(QIODevice::WriteOnly))
            qFatal("cannot write %s: %s", qPrintable(flatpakInfo()),
                   qPrintable(info.errorString()));
        const QByteArray text =
            "[Application]\nname=io.github.the_beper.Kensa\n\n[Instance]\napp-path="
            + dir.filePath(QStringLiteral("host")).toUtf8() + "\napp-commit=abc123\n";
        if (info.write(text) != text.size() || !info.flush())
            qFatal("cannot write %s: %s", qPrintable(flatpakInfo()),
                   qPrintable(info.errorString()));
    }

    ~Fixture()
    {
        for (const char *name : FakeVariables)
            qunsetenv(name);
    }

    // The mode of the fake helper when it runs on the host and in the sandbox, and how many of its starts take it (all by default)
    void helperModes(const char *host, const char *sandbox = "normal", int badStarts = -1)
    {
        qputenv("KENSA_FAKE_HOST", host);
        qputenv("KENSA_FAKE_SANDBOX", sandbox);
        if (badStarts >= 0)
            qputenv("KENSA_FAKE_BAD_STARTS", QByteArray::number(badStarts));
    }

    QString helperPath() const
    {
        return dir.filePath(QStringLiteral("sandbox/libexec/kensa-helper"));
    }
    QString hostHelperPath() const
    {
        return dir.filePath(QStringLiteral("host/libexec/kensa-helper"));
    }
    QString flatpakInfo() const { return dir.filePath(QStringLiteral("flatpak-info")); }

    // A launcher that talks to the fake on the session bus. Times are short; the sample interval and the watchdog follow from the interval
    HostLauncher::Config config() const
    {
        HostLauncher::Config config;
        config.helperPath = helperPath();
        config.sandboxAppDir = dir.filePath(QStringLiteral("sandbox"));
        config.flatpakInfo = flatpakInfo();
        config.bus = QDBusConnection::sessionBus();
        HostLauncher::Timing &timing = config.timing;
        timing.helloMs = scaledMs(2000);
        timing.intervalMs = scaledMs(50);
        timing.silenceIntervals = 4;
        timing.minSilenceMs = 0;
        timing.backoffMs = {scaledMs(20), scaledMs(20), scaledMs(20), scaledMs(20)};
        timing.callMs = scaledMs(5000);
        // Out of reach of a test that is not about the probes
        timing.probeMs = {3600 * 1000};
        return config;
    }

    // The same without a Flatpak sandbox around it: the helper is a child of the app
    HostLauncher::Config nativeConfig() const
    {
        HostLauncher::Config native = config();
        native.flatpakInfo = dir.filePath(QStringLiteral("no-flatpak-info"));
        native.helperPath = hostHelperPath();
        return native;
    }

    QTemporaryDir dir;
    std::unique_ptr<FakeFlatpakDevelopment> fake;
};

inline bool waitForState(const HostLauncher &launcher, HostLauncher::State state,
                         int milliseconds = 8000)
{
    return QTest::qWaitFor([&] { return launcher.state() == state; }, scaledMs(milliseconds));
}
} // namespace host
