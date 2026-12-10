// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// UI tests of the keyboard: what Return and Enter do in the window
#include "UiHarness.h"

#include <QQmlComponent>

class TestUiKeyboard : public UiTestCase {
    Q_OBJECT

    // Creates the item from QML in front of the page and gives the keyboard to it, or to the item below it named focusName: that item, null when it failed
    static QQuickItem *probe(Ui &ui, const QString &qml, std::unique_ptr<QObject> &owner,
                             const QString &focusName = QString())
    {
        QQmlComponent component(&ui.engine);
        component.setData(
            (QStringLiteral("import QtQuick\nimport QtQuick.Controls\n") + qml).toUtf8(), QUrl());
        owner.reset(component.create());
        if (!owner) {
            qWarning("%s", qPrintable(component.errorString()));
            return nullptr;
        }
        auto *root = qobject_cast<QQuickItem *>(owner.get());
        if (!root)
            return nullptr;
        root->setParentItem(ui.window->contentItem());
        root->setZ(1000);
        QQuickItem *control = root;
        for (QQuickItem *candidate : allItems(root)) {
            if (!focusName.isEmpty() && candidate->objectName() == focusName)
                control = candidate;
        }
        control->forceActiveFocus();
        return qWaitForScaled([control] { return control->hasActiveFocus(); }) ? control : nullptr;
    }

  private Q_SLOTS:
    void returnPressesAFocusedButtonOnly_data()
    {
        QTest::addColumn<QString>("type");
        QTest::addColumn<bool>("pressed");
        QTest::newRow("button") << QStringLiteral("Button") << true;
        QTest::newRow("tool button") << QStringLiteral("ToolButton") << true;
        QTest::newRow("round button") << QStringLiteral("RoundButton") << true;
        QTest::newRow("item delegate") << QStringLiteral("ItemDelegate") << true;
        QTest::newRow("checkable tool button")
            << QStringLiteral("ToolButton|checkable: true") << false;
        QTest::newRow("check box") << QStringLiteral("CheckBox") << false;
        QTest::newRow("switch") << QStringLiteral("Switch") << false;
        QTest::newRow("radio button") << QStringLiteral("RadioButton") << false;
        QTest::newRow("check delegate") << QStringLiteral("CheckDelegate") << false;
    }

    // Return and the keypad's Enter press a focused button once, as Space does, and a held Return presses it no more; a check box, a switch, a radio button or a checkable button stays on Space
    void returnPressesAFocusedButtonOnly()
    {
        QFETCH(QString, type);
        QFETCH(bool, pressed);
        Ui ui;
        QVERIFY(ui.load());
        // "Type|property: value" gives the probe a property of its own
        const QStringList parts = type.split(QLatin1Char('|'));
        std::unique_ptr<QObject> object;
        QQuickItem *control =
            probe(ui,
                  QStringLiteral("%1 { property int clicks: 0; %2; text: \"Probe\"; "
                                 "onClicked: clicks++ }")
                      .arg(parts.at(0), parts.value(1, QStringLiteral("objectName: \"probe\""))),
                  object);
        QVERIFY(control);
        const auto clicks = [control] { return control->property("clicks").toInt(); };

        QTest::keyClick(ui.window, Qt::Key_Return);
        QTRY_COMPARE(clicks(), pressed ? 1 : 0);
        QTest::keyClick(ui.window, Qt::Key_Enter, Qt::KeypadModifier);
        QTRY_COMPARE(clicks(), pressed ? 2 : 0);
        // A held key: its repeats press nothing more
        QKeyEvent repeat(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, QStringLiteral("\r"),
                         true);
        QCoreApplication::sendEvent(ui.window, &repeat);
        QTest::qWait(200);
        QCOMPARE(clicks(), pressed ? 2 : 0);
        // A modifier combination keeps its own meaning
        QTest::keyClick(ui.window, Qt::Key_Return, Qt::ControlModifier);
        QTest::qWait(200);
        QCOMPARE(clicks(), pressed ? 2 : 0);
        if (!pressed) {
            // The key of a toggle is Space, and it still works
            QVERIFY(!control->property("checked").toBool());
            QTest::keyClick(ui.window, Qt::Key_Space);
            QTRY_VERIFY(control->property("checked").toBool());
        }
    }

    // A Return that the button's own handler took is used: the button is not pressed on top of it
    void aReturnTheButtonHandlesIsNotPressedAgain()
    {
        Ui ui;
        QVERIFY(ui.load());
        std::unique_ptr<QObject> object;
        QQuickItem *button =
            probe(ui,
                  QStringLiteral("Button { property int clicks: 0; property int used: 0; "
                                 "text: \"Probe\"; onClicked: clicks++; "
                                 "Keys.onReturnPressed: used++ }"),
                  object);
        QVERIFY(button);
        QTest::keyClick(ui.window, Qt::Key_Return);
        QTRY_COMPARE(button->property("used").toInt(), 1);
        QTest::qWait(200);
        QCOMPARE(button->property("clicks").toInt(), 0);
    }

    // A view around the button would take Return without using it on the button: the button is pressed, and the view's own handler does not run
    void aViewAroundTheButtonDoesNotTakeTheReturn()
    {
        Ui ui;
        QVERIFY(ui.load());
        std::unique_ptr<QObject> object;
        QQuickItem *button =
            probe(ui,
                  QStringLiteral("Flickable { width: 200; height: 100; property int used: 0; "
                                 "Keys.onReturnPressed: used++; "
                                 "Button { objectName: \"inner\"; property int clicks: 0; "
                                 "text: \"Probe\"; onClicked: clicks++ } }"),
                  object, QStringLiteral("inner"));
        QVERIFY(button);
        QTest::keyClick(ui.window, Qt::Key_Return);
        QTRY_COMPARE(button->property("clicks").toInt(), 1);
        QCOMPARE(object->property("used").toInt(), 0);
    }
};

int main(int argc, char *argv[])
{
    return runUiTests<TestUiKeyboard>(argc, argv);
}
#include "moc_UiHarness.cpp"
#include "test_ui_keyboard.moc"
