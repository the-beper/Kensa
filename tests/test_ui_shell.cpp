// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// UI tests of the shell: the window and its start page
#include "UiHarness.h"

class TestUiShell : public UiTestCase {
    Q_OBJECT

  private Q_SLOTS:
    // A warning while the window loads fails the test in cleanup()
    void theWindowLoadsWithItsTitleAndTheStartPage()
    {
        Ui ui;
        QVERIFY(ui.load());
        QCOMPARE(ui.window->title(), QStringLiteral("Kensa"));
        QCOMPARE(ui.stackDepth(), 1);
        QVERIFY(ui.currentPage());
        QCOMPARE(ui.currentPage()->objectName(), QStringLiteral("startPage"));
    }

    void theStartPageShowsTheIconTheNameAndWhatKensaIs()
    {
        Ui ui;
        QVERIFY(ui.load());
        QQuickItem *placeholder = ui.item(QStringLiteral("startPlaceholder"));
        QVERIFY(placeholder);
        QTRY_VERIFY(placeholder->isVisible() && placeholder->height() > 0);
        QVERIFY2(ui.insideWindow(placeholder), qPrintable(Ui::describe(placeholder)));
        QCOMPARE(placeholder->property("text").toString(), QStringLiteral("Kensa"));
        const QString explanation = placeholder->property("explanation").toString();
        QVERIFY(!explanation.isEmpty());
        auto *icon = placeholder->property("icon").value<QObject *>();
        QVERIFY(icon);
        QCOMPARE(icon->property("name").toString(), QStringLiteral("io.github.the_beper.kensa"));
        // Both texts are drawn, not only set
        QStringList shown;
        for (QQuickItem *candidate : allItems(placeholder)) {
            if (showsText(candidate) && candidate->isVisible() && candidate->width() > 0
                && candidate->height() > 0)
                shown << candidate->property("text").toString();
        }
        const QString list = shown.join(QLatin1Char('|'));
        QVERIFY2(shown.contains(QStringLiteral("Kensa")), qPrintable(list));
        // A text area returns rich text as HTML, which holds the explanation
        QVERIFY2(!shown.filter(explanation).isEmpty(), qPrintable(list));
    }

    void theStartPageHasNoLayoutProblemAtAnySize_data()
    {
        QTest::addColumn<QSize>("size");
        // An empty size stands for the window's minimum size
        QTest::newRow("minimum") << QSize();
        QTest::newRow("800x600") << QSize(800, 600);
        QTest::newRow("1600x1000") << QSize(1600, 1000);
    }

    void theStartPageHasNoLayoutProblemAtAnySize()
    {
        QFETCH(QSize, size);
        Ui ui;
        QVERIFY(ui.load());
        if (size.isEmpty())
            size = ui.window->minimumSize();
        QVERIFY(!size.isEmpty());
        QVERIFY(ui.opensWindowOfSize(size.width(), size.height()));
        // The placeholder lays its texts out again after the resize
        QTRY_VERIFY2(pageWidthProblems(ui).isEmpty(),
                     qPrintable(pageWidthProblems(ui).join(QLatin1Char('\n'))));
    }
};

int main(int argc, char *argv[])
{
    return runUiTests<TestUiShell>(argc, argv);
}
#include "moc_UiHarness.cpp"
#include "test_ui_shell.moc"
