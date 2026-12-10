// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/HistoryStore.h"
#include "ui/HistoryGeometry.h"

#include <QLoggingCategory>
#include <QPointer>
#include <QQuickItem>
#include <QtQml/qqmlregistration.h>

#include <atomic>
#include <memory>

// Off by default; QT_LOGGING_RULES=kensa.graph.debug=true logs the time and the vertex count of every 60th rebuild
Q_DECLARE_LOGGING_CATEGORY(lcGraph)

// What the render thread reports about the graph; the item reads it from the GUI thread
struct HistoryStats {
    std::atomic<qint64> lastRebuildNanoseconds{0};
    std::atomic<qint64> rebuilds{0};
    std::atomic<int> vertices{0};
};

// The plain-data copy of what one frame draws, taken in updatePolish() on the GUI thread; copies share the sample list
struct HistorySnapshot {
    HistoryParams params;
    // Series after series, params.points samples each, oldest first, NaN where a series has no sample (none yet, or a tick that left it out), which breaks its line
    QList<float> samples;
    // Series per geometry node
    int seriesPerNode = 1;
};

// Many series drawn by one item with the scene graph: a line and a faint fill each, all in one grid of cells or on top of each other. The samples are copied in updatePolish(), updatePaintNode() only hands the copy over and sizes the nodes, and the vertices are written in QSGNode::preprocess() on the render thread, into geometry that is allocated once and reused
class HistoryGraph : public QQuickItem {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(HistoryStore *store READ store WRITE setStore NOTIFY storeChanged)
    // Samples of each series that the width shows
    Q_PROPERTY(int points READ points WRITE setPoints NOTIFY pointsChanged)
    // Cells per row; 0 puts all series on top of each other
    Q_PROPERTY(int columns READ columns WRITE setColumns NOTIFY columnsChanged)
    Q_PROPERTY(qreal cellSpacing READ cellSpacing WRITE setCellSpacing NOTIFY cellSpacingChanged)
    // The value the top of a cell stands for
    Q_PROPERTY(qreal maximum READ maximum WRITE setMaximum NOTIFY maximumChanged)
    Q_PROPERTY(qreal lineWidth READ lineWidth WRITE setLineWidth NOTIFY lineWidthChanged)
    Q_PROPERTY(qreal fillOpacity READ fillOpacity WRITE setFillOpacity NOTIFY fillOpacityChanged)
    Q_PROPERTY(QList<QColor> colors READ colors WRITE setColors NOTIFY colorsChanged)
    Q_PROPERTY(QColor cellBackground READ cellBackground WRITE setCellBackground NOTIFY
                   cellBackgroundChanged)
    // Series per geometry node: 1 gives every series its own node and leaves the merging to the scene graph's renderer, 0 packs as many as 16-bit indices allow
    Q_PROPERTY(
        int seriesPerNode READ seriesPerNode WRITE setSeriesPerNode NOTIFY seriesPerNodeChanged)
    // The time the render thread took to write the vertices of the last frame, in microseconds, how many frames did, and how many vertices the graph has. They are read when asked and signal nothing
    Q_PROPERTY(qreal rebuildMicroseconds READ rebuildMicroseconds)
    Q_PROPERTY(qint64 rebuilds READ rebuilds)
    Q_PROPERTY(int vertexCount READ vertexCount)

  public:
    explicit HistoryGraph(QQuickItem *parent = nullptr);
    ~HistoryGraph() override;

    HistoryStore *store() const { return m_store.data(); }
    void setStore(HistoryStore *store);
    int points() const { return m_params.points; }
    void setPoints(int points);
    int columns() const { return m_params.columns; }
    void setColumns(int columns);
    qreal cellSpacing() const { return m_params.cellSpacing; }
    void setCellSpacing(qreal spacing);
    qreal maximum() const { return m_params.maximum; }
    void setMaximum(qreal maximum);
    qreal lineWidth() const { return m_params.lineWidth; }
    void setLineWidth(qreal width);
    qreal fillOpacity() const { return m_params.fillOpacity; }
    void setFillOpacity(qreal opacity);
    QList<QColor> colors() const { return m_params.colors; }
    void setColors(const QList<QColor> &colors);
    QColor cellBackground() const { return m_params.cellBackground; }
    void setCellBackground(const QColor &color);
    int seriesPerNode() const { return m_seriesPerNode; }
    void setSeriesPerNode(int count);

    qreal rebuildMicroseconds() const;
    qint64 rebuilds() const { return m_stats->rebuilds; }
    int vertexCount() const { return m_stats->vertices; }

  Q_SIGNALS:
    void storeChanged();
    void pointsChanged();
    void columnsChanged();
    void cellSpacingChanged();
    void maximumChanged();
    void lineWidthChanged();
    void fillOpacityChanged();
    void colorsChanged();
    void cellBackgroundChanged();
    void seriesPerNodeChanged();

  protected:
    void updatePolish() override;
    QSGNode *updatePaintNode(QSGNode *old, UpdatePaintNodeData *data) override;
    void geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) override;
    void itemChange(ItemChange change, const ItemChangeData &value) override;

  private:
    template <typename T> void assign(T &field, const T &value, void (HistoryGraph::*signal)());

    QPointer<HistoryStore> m_store;
    HistoryParams m_params;
    int m_seriesPerNode = 0;
    HistorySnapshot m_snapshot;
    bool m_snapshotValid = false;
    std::shared_ptr<HistoryStats> m_stats = std::make_shared<HistoryStats>();
};
