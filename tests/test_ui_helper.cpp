// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// UI tests of the helper's state on the start page: the state line and the message box, against the fake session helper (tests/fakes)
#include "UiHarness.h"
#include "fakes/HostFixture.h"

#include <KFormat>

using host::scaledMs;
using host::waitForState;
using State = HostLauncher::State;
using Failure = HostLauncher::Failure;

namespace {
QQuickItem *retryButton(const Ui &ui)
{
    for (QQuickItem *candidate : allItems(ui.window->contentItem())) {
        if (candidate->inherits("QQuickAbstractButton") && candidate->isVisible()
            && candidate->property("text").toString() == QLatin1String("Retry"))
            return candidate;
    }
    return nullptr;
}

// What the page draws, as one list of texts
QStringList shownTexts(const Ui &ui)
{
    QStringList shown;
    for (QQuickItem *candidate : allItems(ui.currentPage())) {
        if (showsText(candidate) && candidate->isVisible() && candidate->width() > 0
            && candidate->height() > 0)
            shown << candidate->property("text").toString();
    }
    return shown;
}
} // namespace

class TestUiHelper : public UiTestCase {
    Q_OBJECT

  private:
    static QString stateLine(const Ui &ui)
    {
        QQuickItem *label = ui.item(QStringLiteral("helperState"));
        return label && label->isVisible() ? label->property("text").toString() : QString();
    }

    static bool messageShows(const Ui &ui)
    {
        QQuickItem *box = ui.item(QStringLiteral("helperMessage"));
        return box && box->isVisible();
    }

    static bool totalsShow(const Ui &ui)
    {
        QQuickItem *totals = ui.item(QStringLiteral("systemTotals"));
        return totals && totals->isVisible();
    }

  private Q_SLOTS:
    void aHelperOnTheHostShowsItsStateAndNoMessage()
    {
        host::Fixture fixture;
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        Ui ui;
        QVERIFY(ui.load(&launcher));
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        // A state that lasts has no line of its own: the page shows the helper's failures through its message box only
        QCOMPARE(stateLine(ui), QString());
        QVERIFY(!messageShows(ui));
        QVERIFY(!retryButton(ui));
        QVERIFY(ui.layoutProblems().isEmpty());
    }

    void thePlaceholderPageShowsCpuAndMemoryFromTheHelper()
    {
        host::Fixture fixture;
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        Ui ui;
        QVERIFY(ui.load(&launcher));
        // No helper serves yet
        QVERIFY(!totalsShow(ui));
        launcher.start();
        QVERIFY(waitForState(launcher, State::Host));
        QTRY_VERIFY(totalsShow(ui));
        const KFormat format;
        const QString memory = QStringLiteral("%1 of %2")
                                   .arg(format.formatByteSize(4.0 * 1024 * 1024 * 1024, 1),
                                        format.formatByteSize(16.0 * 1024 * 1024 * 1024, 1));
        QCOMPARE(ui.item(QStringLiteral("cpuTotal"))->property("text").toString(),
                 QStringLiteral("25%"));
        QCOMPARE(ui.item(QStringLiteral("memoryTotal"))->property("text").toString(), memory);
        // The totals are drawn, not only set
        QTRY_VERIFY2(shownTexts(ui).contains(memory), qPrintable(shownTexts(ui).join(u'|')));
        QVERIFY(ui.layoutProblems().isEmpty());
    }

    void theTotalsStayInTheDegradedMode()
    {
        host::Fixture fixture;
        fixture.fake->failWith(QStringLiteral("org.freedesktop.DBus.Error.ServiceUnknown"),
                               QStringLiteral("unknown"));
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        Ui ui;
        QVERIFY(ui.load(&launcher));
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QTRY_VERIFY(messageShows(ui));
        QTRY_VERIFY(totalsShow(ui));
        QCOMPARE(ui.item(QStringLiteral("cpuTotal"))->property("text").toString(),
                 QStringLiteral("25%"));
    }

    void aMissingGrantShowsWhatIsMissingAndTheCommandThatRestoresIt()
    {
        host::Fixture fixture;
        fixture.fake->failWith(QStringLiteral("org.freedesktop.DBus.Error.ServiceUnknown"),
                               QStringLiteral("unknown"));
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        Ui ui;
        QVERIFY(ui.load(&launcher));
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QTRY_VERIFY(messageShows(ui));
        QCOMPARE(stateLine(ui), QString());
        QQuickItem *box = ui.item(QStringLiteral("helperMessage"));
        const QString text = box->property("text").toString();
        QVERIFY(text.contains(QStringLiteral("flatpak override --user "
                                             "--talk-name=org.freedesktop.Flatpak "
                                             "io.github.the_beper.Kensa")));
        QVERIFY(text.contains(QStringLiteral("processes")));
        QVERIFY(!text.endsWith(QLatin1Char('.')));
        // The command is drawn, not only set
        QTRY_VERIFY2(
            !shownTexts(ui).filter(QStringLiteral("talk-name=org.freedesktop.Flatpak")).isEmpty(),
            qPrintable(shownTexts(ui).join(QLatin1Char('|'))));
        // A retry cannot restore a grant that an override changes only for the next start
        QVERIFY(!retryButton(ui));
    }

    void aFailedHostStartShowsARetryThatStartsAgain()
    {
        host::Fixture fixture;
        fixture.fake->failWith(QStringLiteral("org.freedesktop.DBus.Error.Failed"),
                               QStringLiteral("No such file or directory"), 2);
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        Ui ui;
        QVERIFY(ui.load(&launcher));
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QCOMPARE(launcher.failure(), Failure::SpawnFailed);
        QTRY_VERIFY(messageShows(ui));
        QTRY_VERIFY(retryButton(ui));
        QVERIFY(!ui.item(QStringLiteral("helperMessage"))
                     ->property("text")
                     .toString()
                     .endsWith(QLatin1Char('.')));

        QQuickItem *button = retryButton(ui);
        QTRY_VERIFY(button->isEnabled() && button->width() > 0);
        const QPoint center =
            button->mapToScene(QPointF(button->width() / 2, button->height() / 2)).toPoint();
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, center);
        QVERIFY(waitForState(launcher, State::Host));
        QTRY_VERIFY(!messageShows(ui));
        QCOMPARE(stateLine(ui), QString());
    }

    void noHelperAtAllShowsAnErrorBoxWithARetry()
    {
        host::Fixture fixture;
        HostLauncher::Config config = fixture.nativeConfig();
        config.helperPath = fixture.dir.filePath(QStringLiteral("none"));
        HostLauncher launcher(config);
        Ui ui;
        QVERIFY(ui.load(&launcher));
        launcher.start();
        QVERIFY(waitForState(launcher, State::Unavailable));
        QTRY_VERIFY(messageShows(ui));
        QCOMPARE(stateLine(ui), QString());
        const QString text = ui.item(QStringLiteral("helperMessage"))->property("text").toString();
        QVERIFY(text.contains(QStringLiteral("Reinstall Kensa")));
        QVERIFY(text.contains(QStringLiteral("https://github.com/the-beper/Kensa/issues")));
        QTRY_VERIFY(retryButton(ui));
        // Kirigami.MessageType.Error
        QCOMPARE(ui.item(QStringLiteral("helperMessage"))->property("type").toInt(), 3);
        // No helper serves, so there is nothing to total
        QVERIFY(!totalsShow(ui));
    }

    void theStateLineSaysThatTheHelperIsRestarting()
    {
        host::Fixture fixture;
        fixture.helperModes("exit-early");
        QVERIFY(fixture.fake->registerService());
        HostLauncher::Config config = fixture.config();
        // Long enough to look at the page
        config.timing.backoffMs = {scaledMs(3000), scaledMs(3000), scaledMs(3000), scaledMs(3000)};
        HostLauncher launcher(config);
        Ui ui;
        QVERIFY(ui.load(&launcher));
        launcher.start();
        QVERIFY(waitForState(launcher, State::Restarting));
        QTRY_COMPARE(stateLine(ui), QStringLiteral("Reconnecting to the system"));
        QVERIFY(!messageShows(ui));
    }

    void theTotalsHideWhileTheHelperRestarts()
    {
        host::Fixture fixture;
        fixture.helperModes("hang", "normal");
        QVERIFY(fixture.fake->registerService());
        HostLauncher::Config config = fixture.config();
        // Long enough to look at the page between two helpers
        config.timing.backoffMs = {scaledMs(3000), scaledMs(3000), scaledMs(3000), scaledMs(3000)};
        HostLauncher launcher(config);
        Ui ui;
        QVERIFY(ui.load(&launcher));
        launcher.start();
        QTRY_VERIFY_WITH_TIMEOUT(totalsShow(ui), scaledMs(8000));
        QVERIFY(waitForState(launcher, State::Restarting));
        QTRY_VERIFY(!totalsShow(ui));
    }

    void theMessageAndTheStateFitTheWindowAtAnySize_data()
    {
        QTest::addColumn<QSize>("size");
        QTest::newRow("minimum") << QSize();
        QTest::newRow("800x600") << QSize(800, 600);
    }

    void theMessageAndTheStateFitTheWindowAtAnySize()
    {
        QFETCH(QSize, size);
        host::Fixture fixture;
        fixture.fake->failWith(QStringLiteral("org.freedesktop.DBus.Error.ServiceUnknown"),
                               QStringLiteral("unknown"));
        QVERIFY(fixture.fake->registerService());
        HostLauncher launcher(fixture.config());
        Ui ui;
        QVERIFY(ui.load(&launcher));
        launcher.start();
        QVERIFY(waitForState(launcher, State::Sandboxed));
        QTRY_VERIFY(messageShows(ui));
        if (size.isEmpty())
            size = ui.window->minimumSize();
        QVERIFY(ui.opensWindowOfSize(size.width(), size.height()));
        QTRY_VERIFY2(pageWidthProblems(ui).isEmpty(),
                     qPrintable(pageWidthProblems(ui).join(QLatin1Char('\n'))));
        // Nothing of the box, the placeholder and the state line lies over another
        const QQuickItem *box = ui.item(QStringLiteral("helperMessage"));
        const QQuickItem *placeholder = ui.item(QStringLiteral("startPlaceholder"));
        const QQuickItem *state = ui.item(QStringLiteral("helperState"));
        QVERIFY(box && placeholder && state);
        QTRY_VERIFY(!placeholder->isVisible()
                    || !sceneRect(box).intersects(sceneRect(placeholder)));
        QVERIFY(!placeholder->isVisible() || !sceneRect(state).intersects(sceneRect(placeholder)));
        QVERIFY(!sceneRect(state).intersects(sceneRect(box)));
        // The totals stay in the degraded mode: inside the window, clear of the box, the state line and the placeholder
        QTRY_VERIFY(totalsShow(ui));
        const QQuickItem *totals = ui.item(QStringLiteral("systemTotals"));
        const QRectF window(QPointF(0, 0), QSizeF(ui.window->size()));
        QTRY_VERIFY2(window.contains(sceneRect(totals)), "the totals do not fit the window");
        QVERIFY(!sceneRect(totals).intersects(sceneRect(box)));
        QVERIFY(!sceneRect(totals).intersects(sceneRect(state)));
        QVERIFY(!placeholder->isVisible() || !sceneRect(totals).intersects(sceneRect(placeholder)));
    }
};

int main(int argc, char *argv[])
{
    return runUiTests<TestUiHelper>(argc, argv);
}
#include "moc_UiHarness.cpp"
#include "test_ui_helper.moc"
