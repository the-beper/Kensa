// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// UI test of the translation catalogs: the compiled Italian catalog reaches C++ and the QML labels through the KI18n singleton
#include "UiHarness.h"

#include <KLocalizedString>

#include <clocale>

class TestUiTranslation : public UiTestCase {
    Q_OBJECT

  private Q_SLOTS:
    // glibc ignores the language list under the C locale, so the build image needs the it_IT.UTF-8 locale (CMakeLists.txt sets LC_ALL for this test)
    void localeIsInstalled()
    {
        QVERIFY2(setlocale(LC_MESSAGES, "it_IT.UTF-8") != nullptr,
                 "the locale it_IT.UTF-8 is not installed in this image");
    }

    // Tells a catalog that is not found from a QML label that does not use it
    void catalogLoadsInCpp()
    {
        QCOMPARE(i18nc("@info", "Task manager and system monitor for KDE Plasma"),
                 QStringLiteral("Gestione attività e monitor di sistema per KDE Plasma"));
    }

    // The explanation of the start page is English in the template and Italian in it.po
    void startPageExplanationIsItalian()
    {
        Ui ui;
        QVERIFY(ui.load());
        const QQuickItem *placeholder = ui.item(QStringLiteral("startPlaceholder"));
        QVERIFY(placeholder);
        QCOMPARE(
            placeholder->property("explanation").toString(),
            QStringLiteral("Gestione attività e monitor di sistema, in fase iniziale di sviluppo"));
    }
};

// The catalogs are those of the build tree; set once the application exists, as the language of the application does, and read by this area only
static void useItalianCatalogs()
{
    KLocalizedString::setApplicationDomain("kensa");
    KLocalizedString::addDomainLocaleDir("kensa", QStringLiteral(KENSA_LOCALE_DIR));
    KLocalizedString::setLanguages({QStringLiteral("it")});
}
// cppcheck-suppress unknownMacro ; Qt's startup-function macro, which the qt library of cppcheck does not define
Q_COREAPP_STARTUP_FUNCTION(useItalianCatalogs)

int main(int argc, char *argv[])
{
    return runUiTests<TestUiTranslation>(argc, argv);
}
#include "moc_UiHarness.cpp"
#include "test_ui_translation.moc"
