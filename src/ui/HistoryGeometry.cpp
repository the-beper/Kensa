// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui/HistoryGeometry.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace HistoryGeometry {
namespace {
bool hasBackground(const HistoryParams &params)
{
    return params.cellBackground.alpha() > 0;
}

// The vertices of the three parts of a series come one after the other
int fillStart(const HistoryParams &params)
{
    return hasBackground(params) ? 4 : 0;
}

int lineStart(const HistoryParams &params)
{
    return fillStart(params) + 2 * params.points;
}

int lineStride(const HistoryParams &params)
{
    return params.feathered ? 4 : 2;
}

// Colors travel premultiplied: the vertex color material blends with (1, 1 - alpha)
struct Rgba {
    uchar r;
    uchar g;
    uchar b;
    uchar a;
};

Rgba premultiplied(const QColor &color, float alpha)
{
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    return {static_cast<uchar>(color.redF() * a * 255.0f + 0.5f),
            static_cast<uchar>(color.greenF() * a * 255.0f + 0.5f),
            static_cast<uchar>(color.blueF() * a * 255.0f + 0.5f),
            static_cast<uchar>(a * 255.0f + 0.5f)};
}

void put(Vertex &vertex, float x, float y, Rgba color)
{
    vertex.set(x, y, color.r, color.g, color.b, color.a);
}

// A quad of two vertices per side as two triangles: a and b at one end, c and d at the other
void quad(quint16 *&out, quint16 base, int a, int b, int c, int d)
{
    *out++ = static_cast<quint16>(base + a);
    *out++ = static_cast<quint16>(base + b);
    *out++ = static_cast<quint16>(base + c);
    *out++ = static_cast<quint16>(base + c);
    *out++ = static_cast<quint16>(base + b);
    *out++ = static_cast<quint16>(base + d);
}

QColor colorOf(const HistoryParams &params, int series)
{
    if (params.colors.isEmpty())
        return QColor(0x3d, 0xae, 0xe9);
    return params.colors.at(series % params.colors.size());
}
} // namespace

int vertexCount(const HistoryParams &params)
{
    return lineStart(params) + lineStride(params) * params.points;
}

int indexCount(const HistoryParams &params)
{
    const int segments = std::max(params.points - 1, 0);
    return (hasBackground(params) ? 6 : 0) + 6 * segments + (params.feathered ? 18 : 6) * segments;
}

QRectF cellOf(const HistoryParams &params, int series)
{
    if (params.columns <= 0)
        return QRectF(QPointF(), params.size);
    const int columns = params.columns;
    const int rows = (std::max(params.seriesCount, 1) + columns - 1) / columns;
    const qreal width = (params.size.width() - (columns - 1) * params.cellSpacing) / columns;
    const qreal height = (params.size.height() - (rows - 1) * params.cellSpacing) / rows;
    return QRectF((series % columns) * (width + params.cellSpacing),
                  (series / columns) * (height + params.cellSpacing), width, height);
}

void writeIndices(const HistoryParams &params, quint16 base, quint16 *indices)
{
    quint16 *out = indices;
    if (hasBackground(params)) {
        // Top left, top right, bottom left, bottom right
        quad(out, base, 0, 1, 2, 3);
    }
    const int segments = std::max(params.points - 1, 0);
    const int fill = fillStart(params);
    for (int i = 0; i < segments; ++i)
        quad(out, base, fill + 2 * i, fill + 2 * i + 1, fill + 2 * i + 2, fill + 2 * i + 3);
    const int line = lineStart(params);
    const int stride = lineStride(params);
    for (int i = 0; i < segments; ++i) {
        const int here = line + stride * i;
        const int next = here + stride;
        // One quad between the two vertices of each side of the ribbon, three when it has soft edges
        for (int side = 0; side < stride - 1; ++side)
            quad(out, base, here + side, here + side + 1, next + side, next + side + 1);
    }
}

void writeVertices(const HistoryParams &params, int series, const float *samples, Vertex *vertices)
{
    const QRectF cell = cellOf(params, series);
    const QColor color = colorOf(params, series);
    const int points = params.points;
    const float feather = static_cast<float>(1.0 / std::max(params.pixelRatio, 0.1));
    const float half = static_cast<float>(params.lineWidth) / 2;
    // The edge ramp is one feather wide and centered on the line's edge: the line reaches half + feather / 2 from its center, and the full-alpha core is half - feather / 2 on each side
    const float outer = params.feathered ? half + feather / 2 : half;
    const float inner = params.feathered ? std::max(half - feather / 2, 0.0f) : half;
    const float left = static_cast<float>(cell.left());
    const float bottom = static_cast<float>(cell.bottom());

    const Rgba clear{0, 0, 0, 0};
    Vertex *out = vertices;
    if (hasBackground(params)) {
        const Rgba background = premultiplied(params.cellBackground,
                                              static_cast<float>(params.cellBackground.alphaF()));
        const float right = static_cast<float>(cell.right());
        const float top = static_cast<float>(cell.top());
        put(*out++, left, top, background);
        put(*out++, right, top, background);
        put(*out++, left, bottom, background);
        put(*out++, right, bottom, background);
    }

    // The samples before the first one that exists are NaN, and every vertex of theirs sits on that first one, so that the triangles they make have no area
    int first = 0;
    while (first < points && std::isnan(samples[first]))
        ++first;
    if (first >= points) {
        for (int i = 0, count = 2 * points + lineStride(params) * points; i < count; ++i)
            put(*out++, left, bottom, clear);
        return;
    }

    const float dx =
        points > 1 ? static_cast<float>(cell.width()) / static_cast<float>(points - 1) : 0;
    const float top = static_cast<float>(cell.top()) + outer;
    const float plot = std::max(static_cast<float>(cell.height()) - 2 * outer, 1.0f);
    const float maximum = params.maximum > 0 ? params.maximum : 1.0f;
    std::vector<float> ys(static_cast<size_t>(points));
    for (int i = first; i < points; ++i) {
        const float value =
            std::isfinite(samples[i]) ? std::clamp(samples[i] / maximum, 0.0f, 1.0f) : 0.0f;
        ys[static_cast<size_t>(i)] = top + plot * (1.0f - value);
    }

    // Fill: each sample's point on the curve and the point below it on the bottom of the cell
    const Rgba fillColor =
        premultiplied(color, static_cast<float>(color.alphaF() * params.fillOpacity));
    for (int i = 0; i < points; ++i) {
        const int at = std::max(i, first);
        const float x = left + dx * static_cast<float>(at);
        const float y = ys[static_cast<size_t>(at)];
        put(*out++, x, y, fillColor);
        put(*out++, x, i >= first ? bottom : y, fillColor);
    }

    // Line: a ribbon along the curve. Each sample offsets its vertices along the miter of the two segments that meet there
    std::vector<float> normals(static_cast<size_t>(points) * 2);
    for (int segment = first; segment + 1 < points; ++segment) {
        const float rise = ys[static_cast<size_t>(segment + 1)] - ys[static_cast<size_t>(segment)];
        const float length = std::sqrt(dx * dx + rise * rise);
        normals[static_cast<size_t>(segment) * 2] = length > 0 ? -rise / length : 0;
        normals[static_cast<size_t>(segment) * 2 + 1] = length > 0 ? dx / length : 1;
    }
    const Rgba lineColor = premultiplied(color, static_cast<float>(color.alphaF()));
    const auto normalOf = [&](int segment, float &nx, float &ny) {
        nx = normals[static_cast<size_t>(segment) * 2];
        ny = normals[static_cast<size_t>(segment) * 2 + 1];
    };
    for (int i = 0; i < points; ++i) {
        const int at = std::max(i, first);
        const float x = left + dx * static_cast<float>(at);
        const float y = ys[static_cast<size_t>(at)];
        float nx = 0;
        float ny = 1;
        if (i > first && i < points - 1) {
            float ax = 0;
            float ay = 0;
            float bx = 0;
            float by = 0;
            normalOf(i - 1, ax, ay);
            normalOf(i, bx, by);
            float mx = ax + bx;
            float my = ay + by;
            const float length = std::sqrt(mx * mx + my * my);
            if (length > 1e-4f) {
                // The miter of a sharp turn would reach far beyond the line's width: at most twice as long
                const float scale = 1.0f / std::max((mx * ax + my * ay) / length, 0.5f);
                nx = mx / length * scale;
                ny = my / length * scale;
            } else {
                nx = ax;
                ny = ay;
            }
        } else if (i > first) {
            normalOf(i - 1, nx, ny);
        } else if (i < points - 1) {
            normalOf(i, nx, ny);
        }
        const float outerReach = i >= first ? outer : 0;
        const float innerReach = i >= first ? inner : 0;
        if (params.feathered) {
            put(*out++, x - nx * outerReach, y - ny * outerReach, clear);
            put(*out++, x - nx * innerReach, y - ny * innerReach, lineColor);
            put(*out++, x + nx * innerReach, y + ny * innerReach, lineColor);
            put(*out++, x + nx * outerReach, y + ny * outerReach, clear);
        } else {
            put(*out++, x - nx * outerReach, y - ny * outerReach, lineColor);
            put(*out++, x + nx * outerReach, y + ny * outerReach, lineColor);
        }
    }
}
} // namespace HistoryGeometry
