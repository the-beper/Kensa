// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QGuiApplication>
#include <QIcon>
#include <QMessageBox>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTimer>
#include <KAboutData>
#include <KDBusService>
#include <KIconTheme>
#include <KLocalizedQmlContext>
#include <KLocalizedString>

#include "core/HostLauncher.h"
#include "core/SystemTotals.h"

namespace {
// build/dev-run.sh --shots: one PNG of the window per step of KENSA_DEV_STEPS in the folder KENSA_DEV_SHOTS, then the app quits. The only step is start, the page that opens
bool scheduleDevShots(QQuickWindow *window, const QString &directory)
{
    const QStringList steps =
        qEnvironmentVariable("KENSA_DEV_STEPS").split(u',', Qt::SkipEmptyParts);
    if (steps.isEmpty() || steps.count(QStringLiteral("start")) != steps.size()) {
        qCritical("KENSA_DEV_STEPS names the steps to render, and the only step is start");
        return false;
    }
    const QStringList size = qEnvironmentVariable("KENSA_DEV_SIZE").split(u'x');
    if (size.size() == 2 && size.at(0).toInt() > 0 && size.at(1).toInt() > 0)
        window->resize(size.at(0).toInt(), size.at(1).toInt());
    if (!QDir().mkpath(directory)) {
        qCritical("Cannot create the folder %s", qPrintable(directory));
        return false;
    }
    // The scene lays out and draws again after the resize
    QTimer::singleShot(2000, window, [window, steps, directory] {
        for (qsizetype i = 0; i < steps.size(); ++i) {
            const QString file = QStringLiteral("%1/%2-%3.png")
                                     .arg(directory)
                                     .arg(i + 1, 2, 10, QLatin1Char('0'))
                                     .arg(steps.at(i));
            if (!window->grabWindow().save(file)) {
                qCritical("Cannot save %s", qPrintable(file));
                QCoreApplication::exit(1);
                return;
            }
        }
        QCoreApplication::quit();
    });
    return true;
}
} // namespace

int main(int argc, char *argv[])
{
    // The icon theme setup that the KDE HIG asks for; it must run before QApplication
    KIconTheme::initTheme();
    QApplication app(argc, argv);
    // org.kde.desktop needs QApplication; an environment variable naming another style wins
    if (qEnvironmentVariableIsEmpty("QT_QUICK_CONTROLS_STYLE"))
        QQuickStyle::setStyle(QStringLiteral("org.kde.desktop"));
    // The window icon falls back to a stock one while the app icon is not installed
    QApplication::setWindowIcon(
        QIcon::fromTheme(QStringLiteral("io.github.the_beper.Kensa"),
                         QIcon::fromTheme(QStringLiteral("utilities-system-monitor"))));
    KLocalizedString::setApplicationDomain("kensa");
    KAboutData aboutData(QStringLiteral("Kensa"), QStringLiteral("Kensa"),
                         QStringLiteral(KENSA_VERSION));
    // KAboutData::setApplicationData overwrites the QCoreApplication metadata, so these are set here: KDBusService names the instance io.github.the_beper.Kensa after them, the app id
    aboutData.setOrganizationDomain(QByteArrayLiteral("the_beper.github.io"));
    aboutData.setDesktopFileName(QStringLiteral("io.github.the_beper.Kensa"));
    aboutData.setShortDescription(i18nc("@info", "Task manager and system monitor for KDE Plasma"));
    aboutData.setLicense(KAboutLicense::GPL_V3, KAboutLicense::OrLaterVersions);
    aboutData.setCopyrightStatement(QStringLiteral("© 2026 Kensa contributors"));
    aboutData.setHomepage(QStringLiteral("https://github.com/the-beper/Kensa"));
    aboutData.setBugAddress("https://github.com/the-beper/Kensa/issues");
    KAboutData::setApplicationData(aboutData);

    // --help shows the translated short description
    QCommandLineParser parser;
    aboutData.setupCommandLine(&parser);
#ifdef KENSA_PROTOTYPES
    // Opens a development page (processes or cores) in place of the start page, on a fake feed
    QCommandLineOption prototype(QStringLiteral("prototype"), QString(), QStringLiteral("page"));
    prototype.setFlags(QCommandLineOption::HiddenFromHelp);
    parser.addOption(prototype);
#endif
    parser.process(app);
    aboutData.processCommandLine(&parser);

    // A second launch only raises this window; show() keeps a minimized state, so that flag is cleared alone and fullscreen or maximized stays
    QPointer<QQuickWindow> window;
    KDBusService service(KDBusService::Unique);
    QObject::connect(&service, &KDBusService::activateRequested, &app, [&window] {
        if (!window)
            return;
        if (window->windowStates() & Qt::WindowMinimized)
            window->setWindowStates(window->windowStates() & ~Qt::WindowMinimized);
        window->show();
        window->raise();
        window->requestActivate();
    });

    // Declared before the engine, which uses it until it is gone
    HostLauncher launcher(HostLauncher::Config::forThisProcess());
    SystemTotals totals(&launcher);
    QQmlApplicationEngine engine;
    // One call: a second one would replace the first map
    QVariantMap initialProperties{{QStringLiteral("helper"), QVariant::fromValue(&launcher)},
                                  {QStringLiteral("totals"), QVariant::fromValue(&totals)}};
    // A prototype page runs on its fake feed, so the real helper does not start
    bool startHelper = true;
#ifdef KENSA_PROTOTYPES
    if (parser.isSet(prototype)) {
        initialProperties.insert(QStringLiteral("prototype"), parser.value(prototype));
        startHelper = false;
    }
#endif
    engine.setInitialProperties(initialProperties);
    // Backs the KI18n singleton the QML files import from org.kde.ki18n (KI18n.i18n() and its variants)
    KLocalization::setupLocalizedContext(&engine);
    engine.loadFromModule(QStringLiteral("org.kde.kensa"), QStringLiteral("Main"));
    if (engine.rootObjects().isEmpty()) {
        qCritical("Could not load the Kensa QML shell");
        // Only where a user can see it: the offscreen and minimal platforms (tests, headless runs) must not block on a dialog
        const QString platform = QGuiApplication::platformName();
        if (!platform.startsWith(QLatin1String("offscreen"))
            && !platform.startsWith(QLatin1String("minimal"))) {
            QMessageBox box(QMessageBox::Critical, i18nc("@title:window", "Cannot Start Kensa"),
                            i18nc("@info", "The Kensa interface could not be loaded"),
                            QMessageBox::Close);
            box.setInformativeText(i18nc("@info %1 is the address of the issue tracker",
                                         "Reinstall Kensa, and if the problem remains, report it "
                                         "at %1",
                                         aboutData.bugAddress()));
            box.exec();
        }
        return 1;
    }
    window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());
    if (!window) {
        qCritical("The QML root is not a window");
        return 1;
    }
    if (startHelper)
        launcher.start();
    if (const QString shots = qEnvironmentVariable("KENSA_DEV_SHOTS");
        !shots.isEmpty() && !scheduleDevShots(window, shots))
        return 2;
    return app.exec();
}
