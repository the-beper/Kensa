// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/HistoryGraph.h"

#include <QElapsedTimer>
#include <QQuickWindow>
#include <QSGGeometryNode>
#include <QSGVertexColorMaterial>

#include <algorithm>

Q_LOGGING_CATEGORY(lcGraph, "kensa.graph", QtWarningMsg)

namespace {
// What a node takes on the render thread
class HistoryNode : public QSGNode {
  public:
    explicit HistoryNode(std::shared_ptr<HistoryStats> stats) : m_stats(std::move(stats))
    {
        setFlag(UsePreprocess);
    }

    // Called by updatePaintNode() while the GUI thread waits: sizes the nodes and takes the copy
    void sync(const HistorySnapshot &snapshot)
    {
        const HistoryParams &params = snapshot.params;
        const int vertices = HistoryGeometry::vertexCount(params);
        const int indices = HistoryGeometry::indexCount(params);
        // 16-bit indices reach 65,536 vertices a node
        const int most = std::max(1, 65535 / std::max(vertices, 1));
        const int perNode =
            snapshot.seriesPerNode <= 0 ? most : std::min(snapshot.seriesPerNode, most);
        const bool sameLayout = m_vertices == vertices && m_indices == indices
                                && m_perNode == perNode && m_seriesCount == params.seriesCount
                                && m_background == (params.cellBackground.alpha() > 0);
        m_snapshot = snapshot;
        m_dirty = true;
        if (sameLayout)
            return;
        // The topology depends on the layout alone, so the indices are written here and never again
        while (QSGNode *child = firstChild())
            delete child;
        for (int first = 0; first < params.seriesCount; first += perNode) {
            const int count = std::min(perNode, params.seriesCount - first);
            auto *geometry =
                new QSGGeometry(QSGGeometry::defaultAttributes_ColoredPoint2D(), count * vertices,
                                count * indices, QSGGeometry::UnsignedShortType);
            geometry->setDrawingMode(QSGGeometry::DrawTriangles);
            geometry->setVertexDataPattern(QSGGeometry::DynamicPattern);
            geometry->setIndexDataPattern(QSGGeometry::StaticPattern);
            for (int i = 0; i < count; ++i)
                HistoryGeometry::writeIndices(params, static_cast<quint16>(i * vertices),
                                              geometry->indexDataAsUShort() + i * indices);
            auto *node = new QSGGeometryNode;
            node->setGeometry(geometry);
            node->setMaterial(new QSGVertexColorMaterial);
            node->setFlags(QSGNode::OwnsGeometry | QSGNode::OwnsMaterial);
            appendChildNode(node);
        }
        m_vertices = vertices;
        m_indices = indices;
        m_perNode = perNode;
        m_seriesCount = params.seriesCount;
        m_background = params.cellBackground.alpha() > 0;
    }

    // On the render thread, before the frame: writes the vertex values
    void preprocess() override
    {
        if (!m_dirty)
            return;
        m_dirty = false;
        QElapsedTimer timer;
        timer.start();
        const HistoryParams &params = m_snapshot.params;
        const float *samples = m_snapshot.samples.constData();
        int series = 0;
        for (QSGNode *child = firstChild(); child; child = child->nextSibling()) {
            auto *node = static_cast<QSGGeometryNode *>(child);
            QSGGeometry *geometry = node->geometry();
            HistoryGeometry::Vertex *vertices = geometry->vertexDataAsColoredPoint2D();
            const int count = geometry->vertexCount() / m_vertices;
            for (int i = 0; i < count; ++i, ++series)
                HistoryGeometry::writeVertices(
                    params, series, samples + static_cast<qsizetype>(series) * params.points,
                    vertices + i * m_vertices);
            geometry->markVertexDataDirty();
            node->markDirty(QSGNode::DirtyGeometry);
        }
        const qint64 nanoseconds = timer.nsecsElapsed();
        m_stats->lastRebuildNanoseconds = nanoseconds;
        m_stats->vertices = m_vertices * m_seriesCount;
        if (++m_stats->rebuilds % 60 == 0)
            qCDebug(lcGraph, "rebuild %lld us, %d vertices",
                    static_cast<long long>(nanoseconds / 1000), m_vertices * m_seriesCount);
    }

  private:
    std::shared_ptr<HistoryStats> m_stats;
    HistorySnapshot m_snapshot;
    bool m_dirty = false;
    int m_vertices = 0;
    int m_indices = 0;
    int m_perNode = 0;
    int m_seriesCount = 0;
    bool m_background = false;
};
} // namespace

HistoryGraph::HistoryGraph(QQuickItem *parent) : QQuickItem(parent)
{
    setFlag(ItemHasContents);
    // The soft edge is the default; the item's antialiasing property switches it off, for a layer with multisampling
    setAntialiasing(true);
    connect(this, &QQuickItem::antialiasingChanged, this, [this] { polish(); });
}

HistoryGraph::~HistoryGraph() = default;

template <typename T>
void HistoryGraph::assign(T &field, const T &value, void (HistoryGraph::*signal)())
{
    if (field == value)
        return;
    field = value;
    (this->*signal)();
    polish();
}

void HistoryGraph::setStore(HistoryStore *store)
{
    if (store == m_store)
        return;
    if (m_store)
        disconnect(m_store, nullptr, this, nullptr);
    m_store = store;
    if (store)
        connect(store, &HistoryStore::changed, this, [this] { polish(); });
    Q_EMIT storeChanged();
    polish();
}

void HistoryGraph::setPoints(int points)
{
    // A line needs two points to be a line, and 16-bit indices bound a series
    assign(m_params.points, std::clamp(points, 2, 4000), &HistoryGraph::pointsChanged);
}

void HistoryGraph::setColumns(int columns)
{
    assign(m_params.columns, std::max(columns, 0), &HistoryGraph::columnsChanged);
}

void HistoryGraph::setCellSpacing(qreal spacing)
{
    assign(m_params.cellSpacing, std::max(spacing, 0.0), &HistoryGraph::cellSpacingChanged);
}

void HistoryGraph::setMaximum(qreal maximum)
{
    assign(m_params.maximum, static_cast<float>(maximum), &HistoryGraph::maximumChanged);
}

void HistoryGraph::setLineWidth(qreal width)
{
    assign(m_params.lineWidth, std::max(width, 0.0), &HistoryGraph::lineWidthChanged);
}

void HistoryGraph::setFillOpacity(qreal opacity)
{
    assign(m_params.fillOpacity, std::clamp(opacity, 0.0, 1.0), &HistoryGraph::fillOpacityChanged);
}

void HistoryGraph::setColors(const QList<QColor> &colors)
{
    assign(m_params.colors, colors, &HistoryGraph::colorsChanged);
}

void HistoryGraph::setCellBackground(const QColor &color)
{
    assign(m_params.cellBackground, color, &HistoryGraph::cellBackgroundChanged);
}

void HistoryGraph::setSeriesPerNode(int count)
{
    assign(m_seriesPerNode, std::max(count, 0), &HistoryGraph::seriesPerNodeChanged);
}

qreal HistoryGraph::rebuildMicroseconds() const
{
    return static_cast<qreal>(m_stats->lastRebuildNanoseconds) / 1000;
}

void HistoryGraph::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry)
{
    QQuickItem::geometryChange(newGeometry, oldGeometry);
    if (newGeometry.size() != oldGeometry.size())
        polish();
}

void HistoryGraph::itemChange(ItemChange change, const ItemChangeData &value)
{
    QQuickItem::itemChange(change, value);
    if (change == ItemSceneChange || change == ItemDevicePixelRatioHasChanged)
        polish();
}

void HistoryGraph::updatePolish()
{
    HistorySnapshot snapshot;
    snapshot.params = m_params;
    snapshot.params.size = size();
    snapshot.params.pixelRatio = window() ? window()->effectiveDevicePixelRatio() : 1;
    snapshot.params.feathered = antialiasing();
    snapshot.params.seriesCount = m_store ? m_store->seriesCount() : 0;
    snapshot.seriesPerNode = m_seriesPerNode;
    const int points = snapshot.params.points;
    snapshot.samples.resize(static_cast<qsizetype>(snapshot.params.seriesCount) * points);
    for (int series = 0; series < snapshot.params.seriesCount; ++series)
        m_store->copyWindow(series, points,
                            snapshot.samples.data() + static_cast<qsizetype>(series) * points);
    m_snapshot = std::move(snapshot);
    m_snapshotValid = true;
    update();
}

QSGNode *HistoryGraph::updatePaintNode(QSGNode *old, UpdatePaintNodeData *)
{
    auto *node = static_cast<HistoryNode *>(old);
    // The software adaptation draws nothing but its own kinds of nodes: a graph shows up blank there
    const QSGRendererInterface *renderer = window() ? window()->rendererInterface() : nullptr;
    const bool software = renderer && renderer->graphicsApi() == QSGRendererInterface::Software;
    if (!m_snapshotValid || m_snapshot.params.seriesCount <= 0 || width() <= 0 || height() <= 0
        || software) {
        delete node;
        return nullptr;
    }
    if (!node)
        node = new HistoryNode(m_stats);
    node->sync(m_snapshot);
    return node;
}
