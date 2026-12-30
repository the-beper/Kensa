// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.ki18n
import org.kde.kensa

// One load graph per core from a fake feed, to look at the graph item with 256 series
Kirigami.Page {
    id: page

    objectName: "graphsPage"
    property alias helper: helper
    property alias graph: graph
    property alias history: historyStore
    // What the render thread last reported, read once a second
    property real rebuild: 0
    property int vertices: 0

    title: KI18n.i18nc("@title", "Cores")

    HistoryStore {
        id: historyStore
    }

    PrototypeFeed {
        id: helper
        history: historyStore
        coreCount: 256
        interval: 1000
        running: true
    }

    ColumnLayout {
        anchors.fill: parent

        RowLayout {
            Layout.fillWidth: true

            QQC2.Label {
                text: KI18n.i18nc("@label:listbox", "Edges")
            }

            QQC2.ComboBox {
                id: edges
                objectName: "edgesBox"
                model: [
                    KI18n.i18nc("@item:inlistbox soft edges drawn with the vertices", "Soft edges"),
                    KI18n.i18nc("@item:inlistbox multisampling of the graph's layer", "Multisampling"),
                    KI18n.i18nc("@item:inlistbox no antialiasing", "None")
                ]
            }

            Item {
                Layout.fillWidth: true
            }
        }

        HistoryGraph {
            id: graph

            objectName: "coreGraph"
            Layout.fillWidth: true
            Layout.fillHeight: true
            store: historyStore
            columns: 16
            points: 120
            colors: [Kirigami.Theme.highlightColor]
            cellBackground: Qt.alpha(Kirigami.Theme.textColor, 0.06)
            antialiasing: edges.currentIndex === 0
            layer.enabled: edges.currentIndex === 1
            layer.samples: 4
        }

        QQC2.Label {
            Layout.fillWidth: true
            textFormat: Text.PlainText
            text: KI18n.i18nc("@info:status %1 is a number of vertices, %2 a time in microseconds", "%1 vertices, last rebuild %2 µs", Qt.locale().toString(page.vertices), Qt.locale().toString(page.rebuild, "f", 0))
        }
    }

    // The graph's statistics do not signal, since the render thread writes them
    Timer {
        interval: 1000
        running: true
        repeat: true
        onTriggered: {
            page.rebuild = graph.rebuildMicroseconds;
            page.vertices = graph.vertexCount;
        }
    }
}
