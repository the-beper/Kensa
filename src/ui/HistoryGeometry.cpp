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

// Each segment of the ribbon has the vertices of both its ends, so that one next to a missing sample collapses without moving its neighbours
int lineSegments(const HistoryParams &params)
{
    return std::max(params.points - 1, 0);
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
    return lineStart(params) + 2 * lineStride(params) * lineSegments(params);
}

int indexCount(const HistoryParams &params)
{
    const int segments = lineSegments(params);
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
    const int segments = lineSegments(params);
    const int fill = fillStart(params);
    for (int i = 0; i < segments; ++i)
        quad(out, base, fill + 2 * i, fill + 2 * i + 1, fill + 2 * i + 2, fill + 2 * i + 3);
    const int line = lineStart(params);
    const int stride = lineStride(params);
    for (int i = 0; i < segments; ++i) {
        const int here = line + 2 * stride * i;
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

    // A NaN sample is missing: before the first one that exists, after the last, or in a gap between two
    const auto exists = [&](int i) { return !std::isnan(samples[i]); };
    if (std::all_of(samples, samples + points, [](float value) { return std::isnan(value); })) {
        const int count = vertexCount(params) - static_cast<int>(out - vertices);
        for (int i = 0; i < count; ++i)
            put(*out++, left, bottom, clear);
        return;
    }

    const float dx =
        points > 1 ? static_cast<float>(cell.width()) / static_cast<float>(points - 1) : 0;
    const float top = static_cast<float>(cell.top()) + outer;
    const float plot = std::max(static_cast<float>(cell.height()) - 2 * outer, 1.0f);
    const float maximum = params.maximum > 0 ? params.maximum : 1.0f;
    std::vector<float> ys(static_cast<size_t>(points));
    for (int i = 0; i < points; ++i) {
        const float value =
            std::isfinite(samples[i]) ? std::clamp(samples[i] / maximum, 0.0f, 1.0f) : 0.0f;
        ys[static_cast<size_t>(i)] = top + plot * (1.0f - value);
    }
    const auto xOf = [&](int i) { return left + dx * static_cast<float>(i); };

    // Fill: each sample's point on the curve and the point below it on the bottom of the cell. The two vertices of a missing sample are placed so that the triangles on both sides of it have no area: before the first sample both sit on it, after the last both sit on the last, and in a gap the first sits at the bottom under the sample before and the second on the sample after
    std::vector<int> after(static_cast<size_t>(points) + 1, points);
    for (int i = points - 1; i >= 0; --i)
        after[static_cast<size_t>(i)] = exists(i) ? i : after[static_cast<size_t>(i) + 1];
    const Rgba fillColor =
        premultiplied(color, static_cast<float>(color.alphaF() * params.fillOpacity));
    int before = -1;
    for (int i = 0; i < points; ++i) {
        if (exists(i)) {
            before = i;
            put(*out++, xOf(i), ys[static_cast<size_t>(i)], fillColor);
            put(*out++, xOf(i), bottom, fillColor);
            continue;
        }
        const int next = after[static_cast<size_t>(i)];
        if (before < 0 || next >= points) {
            const int at = before < 0 ? next : before;
            put(*out++, xOf(at), ys[static_cast<size_t>(at)], fillColor);
            put(*out++, xOf(at), ys[static_cast<size_t>(at)], fillColor);
        } else {
            put(*out++, xOf(before), bottom, fillColor);
            put(*out++, xOf(next), ys[static_cast<size_t>(next)], fillColor);
        }
    }

    // Line: a ribbon along the curve. A segment joins two samples that both exist; each sample offsets its vertices along the miter of the segments that meet there
    const auto joined = [&](int segment) { return exists(segment) && exists(segment + 1); };
    std::vector<float> normals(static_cast<size_t>(points) * 2);
    for (int segment = 0; segment + 1 < points; ++segment) {
        if (!joined(segment))
            continue;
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
    // The cross section of the ribbon at each sample that has a segment next to it, one after the other: the two of a segment are then side by side
    const size_t stride = static_cast<size_t>(lineStride(params));
    std::vector<Vertex> sections(static_cast<size_t>(points) * stride);
    for (int i = 0; i < points; ++i) {
        const bool hasBefore = i > 0 && joined(i - 1);
        const bool hasAfter = i < points - 1 && joined(i);
        if (!hasBefore && !hasAfter)
            continue;
        const float x = xOf(i);
        const float y = ys[static_cast<size_t>(i)];
        float nx = 0;
        float ny = 1;
        if (hasBefore && hasAfter) {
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
        } else if (hasBefore) {
            normalOf(i - 1, nx, ny);
        } else {
            normalOf(i, nx, ny);
        }
        Vertex *section = sections.data() + static_cast<size_t>(i) * stride;
        if (params.feathered) {
            put(section[0], x - nx * outer, y - ny * outer, clear);
            put(section[1], x - nx * inner, y - ny * inner, lineColor);
            put(section[2], x + nx * inner, y + ny * inner, lineColor);
            put(section[3], x + nx * outer, y + ny * outer, clear);
        } else {
            put(section[0], x - nx * outer, y - ny * outer, lineColor);
            put(section[1], x + nx * outer, y + ny * outer, lineColor);
        }
    }
    for (int segment = 0; segment + 1 < points; ++segment) {
        if (joined(segment)) {
            out = std::copy_n(sections.data() + static_cast<size_t>(segment) * stride, 2 * stride,
                              out);
        } else {
            for (size_t i = 0; i < 2 * stride; ++i)
                put(*out++, left, bottom, clear);
        }
    }
}
} // namespace HistoryGeometry
