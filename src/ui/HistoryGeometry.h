// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The vertices of the series of a HistoryGraph, from plain data: no scene graph objects, so a test or a benchmark runs it without a window
#pragma once

#include <QColor>
#include <QList>
#include <QRectF>
#include <QSGGeometry>
#include <QSizeF>

// Everything the geometry depends on besides the samples; the graph copies it in updatePolish() together with them
struct HistoryParams {
    QSizeF size;
    // Device pixels per logical pixel: the feathered edge is one device pixel wide
    qreal pixelRatio = 1;
    // Samples per series that the width shows, newest at the right edge
    int points = 120;
    int seriesCount = 0;
    // Cells per row of the grid, or 0 for all series on top of each other in the whole item
    int columns = 0;
    qreal cellSpacing = 4;
    float maximum = 1;
    qreal lineWidth = 1.5;
    qreal fillOpacity = 0.25;
    // Soft edges on the line through vertices with an alpha ramp, instead of leaving them to multisampling
    bool feathered = true;
    // Series i uses colors[i % colors.size()]
    QList<QColor> colors;
    QColor cellBackground = Qt::transparent;

    bool operator==(const HistoryParams &) const = default;
};

namespace HistoryGeometry {
using Vertex = QSGGeometry::ColoredPoint2D;

// Vertices and 16-bit indices one series takes. They depend on the parameters and not on the samples, so a graph allocates them once and only the vertex values change per tick: a missing sample (NaN) collapses the vertices around it, so that its segments draw nothing and the line breaks there
int vertexCount(const HistoryParams &params);
int indexCount(const HistoryParams &params);

// The area one series draws in: its cell of the grid, or the whole item
QRectF cellOf(const HistoryParams &params, int series);

// Writes the indices of one series, relative to its first vertex plus base
void writeIndices(const HistoryParams &params, quint16 base, quint16 *indices);

// Writes the vertices of one series from params.points samples, oldest first, NaN for the missing ones, which break the line
void writeVertices(const HistoryParams &params, int series, const float *samples, Vertex *vertices);
} // namespace HistoryGeometry
