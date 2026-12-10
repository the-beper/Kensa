// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.coreaddons as KCoreAddons
import org.kde.kirigami as Kirigami
import org.kde.ki18n

Kirigami.ApplicationWindow {
    id: window

    // Starts and supervises the helper; the application creates it
    required property HostLauncher helper

    // The processor and memory totals of the helper's last sample, which the start page shows
    required property SystemTotals totals

    readonly property string overrideCommand: "flatpak override --user --talk-name=org.freedesktop.Flatpak io.github.the_beper.Kensa"

    readonly property string issuesUrl: "https://github.com/the-beper/Kensa/issues"

    // What is going on while the helper starts or restarts, empty otherwise: a state that lasts has its message box
    readonly property string stateText: {
        switch (helper.state) {
        case HostLauncher.State.Starting:
            return KI18n.i18nc("@info:status", "Connecting to the system");
        case HostLauncher.State.Restarting:
            return KI18n.i18nc("@info:status", "Reconnecting to the system");
        default:
            return "";
        }
    }

    // Why the system's processes are not shown: what the user can do first, then what Kensa shows meanwhile. "The program that reads them" is the helper, which the user has no need to know by name. Texts never end with a period
    readonly property string failureText: {
        switch (helper.failure) {
        case HostLauncher.Failure.NoGrant:
            return KI18n.i18nc("@info %1 is a command to run in a terminal", "Run %1 and start Kensa again to see processes, apps, and services. Until then, Kensa shows system-wide counters only", overrideCommand);
        case HostLauncher.Failure.SpawnFailed:
            return KI18n.i18nc("@info", "Select Retry to see processes, apps, and services: Kensa could not start the program that reads them. Until then, it shows system-wide counters only");
        case HostLauncher.Failure.Exited:
            return KI18n.i18nc("@info", "Select Retry to see processes, apps, and services: the program that reads them keeps stopping. Until then, Kensa shows system-wide counters only");
        case HostLauncher.Failure.NoHello:
            return KI18n.i18nc("@info", "Select Retry to see processes, apps, and services: the program that reads them did not answer when it started. Until then, Kensa shows system-wide counters only");
        case HostLauncher.Failure.Hung:
            return KI18n.i18nc("@info", "Select Retry to see processes, apps, and services: the program that reads them stopped responding. Until then, Kensa shows system-wide counters only");
        case HostLauncher.Failure.VersionMismatch:
            return KI18n.i18nc("@info", "Start Kensa again to see processes, apps, and services: the program that reads them is from another version of Kensa, probably after an update. Until then, it shows system-wide counters only");
        case HostLauncher.Failure.NoHelper:
            return KI18n.i18nc("@info %1 is the address of the issue tracker", "Kensa could not start the program that reads system data. Reinstall Kensa, and if the problem remains, report it at %1", issuesUrl);
        default:
            return "";
        }
    }

    width: Kirigami.Units.gridUnit * 50
    height: Kirigami.Units.gridUnit * 35
    minimumWidth: Kirigami.Units.gridUnit * 20
    minimumHeight: Kirigami.Units.gridUnit * 15
    visible: true
    title: KI18n.i18nc("@title:window", "Kensa")

    // Return and Enter press the focused button when nothing else takes them; check boxes, switches and radio buttons stay on Space
    ReturnPressesButtons {
        objectName: "returnPressesButtons"
        target: window
    }

    // The development page to open instead of the start page, from the hidden --prototype option: processes or cores
    property string prototype

    // A page made here is placed in the window first, so that the engine does not warn about a graphical object outside the scene
    function openPage(file: string): void {
        const page = Qt.createComponent(Qt.resolvedUrl(file)).createObject(contentItem);
        pageStack.replace(page);
    }

    Component.onCompleted: {
        // The start page is in the stack once the window is complete
        if (prototype === "processes")
            Qt.callLater(openPage, "ProcessesPage.qml");
        else if (prototype === "cores")
            Qt.callLater(openPage, "GraphsPage.qml");
    }

    // The start page has no title and no actions, so a header bar above it would stay empty
    pageStack.globalToolBar.style: Kirigami.ApplicationHeaderStyle.None

    pageStack.initialPage: Kirigami.Page {
        objectName: "startPage"

        Kirigami.Action {
            id: retryAction

            objectName: "retryAction"
            text: KI18n.i18nc("@action:button", "Retry")
            icon.name: "view-refresh"
            onTriggered: window.helper.retry()
        }

        ColumnLayout {
            anchors.fill: parent
            spacing: Kirigami.Units.largeSpacing

            MessageBox {
                objectName: "helperMessage"

                Layout.topMargin: Kirigami.Units.largeSpacing
                visible: window.helper.failure !== HostLauncher.Failure.None
                type: window.helper.state === HostLauncher.State.Unavailable ? Kirigami.MessageType.Error : Kirigami.MessageType.Warning
                text: window.failureText
                actions: window.helper.canRetry ? [retryAction] : []
            }

            Item {
                Layout.fillWidth: true
                Layout.fillHeight: true

                ColumnLayout {
                    id: startGroup

                    anchors.centerIn: parent
                    width: parent.width
                    spacing: Kirigami.Units.gridUnit

                    Kirigami.PlaceholderMessage {
                        objectName: "startPlaceholder"

                        // A message box above it can leave less room than the page needs at the smallest window: the box and the totals matter more
                        visible: startGroup.parent.height >= implicitHeight + (totalsForm.visible ? totalsForm.implicitHeight + startGroup.spacing : 0)
                        Layout.fillWidth: true
                        icon.name: "io.github.the_beper.Kensa"
                        text: KI18n.i18nc("@title the application name, shown above its description", "Kensa")
                        explanation: KI18n.i18nc("@info", "Task manager and system monitor, in early development")
                    }

                    Kirigami.FormLayout {
                        id: totalsForm

                        objectName: "systemTotals"

                        Layout.fillWidth: true
                        visible: window.totals.known

                        QQC2.Label {
                            objectName: "cpuTotal"

                            textFormat: Text.PlainText
                            Kirigami.FormData.label: KI18n.i18nc("@label the share of the processor in use", "Processor:")
                            Layout.fillWidth: true
                            wrapMode: Text.Wrap
                            text: KI18n.i18nc("@item the share of the processor in use, from 0 to 100, as in 25%", "%1%", Math.round(window.totals.cpuPermille / 10))
                        }

                        QQC2.Label {
                            objectName: "memoryTotal"

                            textFormat: Text.PlainText
                            Kirigami.FormData.label: KI18n.i18nc("@label the memory in use", "Memory:")
                            Layout.fillWidth: true
                            wrapMode: Text.Wrap
                            text: KI18n.i18nc("@item %1 is the memory in use and %2 the total memory, each with its unit, as in 4.0 GiB of 16.0 GiB", "%1 of %2", KCoreAddons.Format.formatByteSize(window.totals.memoryUsedBytes, 1), KCoreAddons.Format.formatByteSize(window.totals.memoryTotalBytes, 1))
                        }
                    }
                }
            }

            QQC2.Label {
                objectName: "helperState"

                Layout.alignment: Qt.AlignHCenter
                Layout.fillWidth: true
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                visible: text !== ""
                text: window.stateText
            }
        }
    }
}
