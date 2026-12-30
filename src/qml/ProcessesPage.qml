// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.kde.kensa

// The process tree fed by a fake feed, to look at the models at 1,000 rows
Kirigami.Page {
    id: page

    objectName: "processesPage"
    // Milliseconds between samples
    property alias interval: helper.interval
    property alias helper: helper
    property alias tree: tree
    property alias proxy: proxy
    property alias view: processView

    readonly property var columnTitles: [
        KI18n.i18nc("@title:column", "Name"),
        KI18n.i18nc("@title:column", "PID"),
        KI18n.i18nc("@title:column", "CPU"),
        KI18n.i18nc("@title:column", "Memory"),
        KI18n.i18nc("@title:column", "Disk")
    ]
    readonly property int numberWidth: Kirigami.Units.gridUnit * 7

    function columnWidthOf(column: int): real {
        if (column === AppTreeModel.NameColumn)
            return Math.max(Kirigami.Units.gridUnit * 12, processView.width - numberWidth * 4);
        return numberWidth;
    }

    function groupTitle(group: int): string {
        switch (group) {
        case 0:
            return KI18n.i18nc("@title:group", "Apps");
        case 1:
            return KI18n.i18nc("@title:group", "Background processes");
        default:
            return KI18n.i18nc("@title:group", "System processes");
        }
    }

    function cellText(column: int, kind: int, group: int, display: var): string {
        if (column === AppTreeModel.NameColumn)
            return kind === AppTreeModel.GroupRow ? groupTitle(group) : display;
        if (display === undefined || display === null)
            return "";
        switch (column) {
        case AppTreeModel.PidColumn:
            return display;
        case AppTreeModel.CpuColumn:
            return KI18n.i18nc("@item:intable percent of the processor", "%1 %", Qt.locale().toString(display, "f", 1));
        case AppTreeModel.MemoryColumn:
            return KI18n.i18nc("@item:intable mebibytes", "%1 MiB", Qt.locale().toString(display / 1048576, "f", 1));
        default:
            return KI18n.i18nc("@item:intable mebibytes per second", "%1 MiB/s", Qt.locale().toString(display / 1048576, "f", 1));
        }
    }

    title: KI18n.i18nc("@title", "Processes")
    padding: 0

    AppTreeModel {
        id: tree
    }

    SortProxy {
        id: proxy
        sourceModel: tree
        keepTopLevel: true
        sortColumn: AppTreeModel.CpuColumn
        sortOrder: Qt.DescendingOrder
        // No row moves under the pointer
        hold: hover.hovered
    }

    PrototypeFeed {
        id: helper
        model: tree
        processCount: 1000
        interval: 1000
        running: true
    }

    ColumnLayout {
        anchors.fill: parent
        spacing: 0

        Row {
            id: header
            Layout.fillWidth: true
            Layout.leftMargin: -processView.contentX

            Repeater {
                model: page.columnTitles

                QQC2.ToolButton {
                    required property int index
                    required property string modelData

                    objectName: "header" + index
                    width: page.columnWidthOf(index)
                    text: modelData
                    flat: true
                    font.bold: proxy.sortColumn === index
                    onClicked: {
                        const ascending = proxy.sortColumn === index && proxy.sortOrder === Qt.DescendingOrder;
                        proxy.sortBy(index, ascending ? Qt.AscendingOrder : Qt.DescendingOrder);
                    }
                }
            }
        }

        TreeView {
            id: processView

            objectName: "processTree"
            Layout.fillWidth: true
            Layout.fillHeight: true
            clip: true
            model: proxy
            columnWidthProvider: column => page.columnWidthOf(column)
            QQC2.ScrollBar.vertical: QQC2.ScrollBar {}

            delegate: Item {
                id: cell

                required property TreeView treeView
                required property bool isTreeNode
                required property bool expanded
                required property bool hasChildren
                required property int depth
                required property int row
                required property int column
                required property var model

                readonly property int indentation: Kirigami.Units.gridUnit * 1.5
                readonly property bool bold: model.kind !== AppTreeModel.ProcessRow

                implicitWidth: label.implicitWidth + Kirigami.Units.largeSpacing
                implicitHeight: label.implicitHeight + Kirigami.Units.smallSpacing * 2

                Kirigami.Icon {
                    visible: cell.isTreeNode && cell.hasChildren
                    x: cell.depth * cell.indentation
                    anchors.verticalCenter: parent.verticalCenter
                    width: Kirigami.Units.iconSizes.small
                    height: width
                    source: cell.expanded ? "go-down-symbolic" : "go-next-symbolic"
                }

                QQC2.Label {
                    id: label

                    x: cell.isTreeNode ? (cell.depth + 1) * cell.indentation : 0
                    width: cell.width - x - Kirigami.Units.smallSpacing
                    anchors.verticalCenter: parent.verticalCenter
                    horizontalAlignment: cell.column === AppTreeModel.NameColumn ? Text.AlignLeft : Text.AlignRight
                    elide: Text.ElideRight
                    // Names and command lines are other processes' text
                    textFormat: Text.PlainText
                    font.bold: cell.bold
                    text: page.cellText(cell.column, cell.model.kind, cell.model.group, cell.model.display)
                }

                TapHandler {
                    onTapped: cell.treeView.toggleExpanded(cell.row)
                }
            }

            HoverHandler {
                id: hover
            }

            // The groups open once the rows are there, the apps stay closed
            property bool opened: false
            onRowsChanged: {
                if (!opened && rows >= 3) {
                    opened = true;
                    Qt.callLater(openGroups);
                }
            }

            function openGroups(): void {
                for (let row = 2; row >= 0; --row)
                    expand(row);
            }
        }

        QQC2.Label {
            Layout.fillWidth: true
            Layout.margins: Kirigami.Units.smallSpacing
            textFormat: Text.PlainText
            text: KI18n.i18nc("@info:status %1 is a number of processes such as '1 process', %2 a time in microseconds", "%1, last update took %2 µs", KI18n.i18ncp("@info:status", "%1 process", "%1 processes", tree.processCount), Qt.locale().toString(helper.lastApplyMicroseconds, "f", 0))
        }
    }
}
