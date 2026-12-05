// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import org.kde.kirigami as Kirigami
import org.kde.ki18n

Kirigami.ApplicationWindow {
    width: Kirigami.Units.gridUnit * 50
    height: Kirigami.Units.gridUnit * 35
    minimumWidth: Kirigami.Units.gridUnit * 20
    minimumHeight: Kirigami.Units.gridUnit * 15
    visible: true
    title: KI18n.i18nc("@title:window", "Kensa")

    // The start page has no title and no actions, so a header bar above it would stay empty
    pageStack.globalToolBar.style: Kirigami.ApplicationHeaderStyle.None

    pageStack.initialPage: Kirigami.Page {
        objectName: "startPage"

        Kirigami.PlaceholderMessage {
            objectName: "startPlaceholder"
            anchors.centerIn: parent
            width: parent.width
            icon.name: "io.github.the_beper.kensa"
            text: KI18n.i18nc("@title the application name, shown above its description", "Kensa")
            explanation: KI18n.i18nc("@info", "Task manager and system monitor, in early development")
        }
    }
}
