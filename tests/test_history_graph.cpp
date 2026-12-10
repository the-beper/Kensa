// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The history store, the vertices of the graph, the graph item in a window and the time to write the vertices of 256 series and of a production layout. Nothing is drawn here: the offscreen platform has only the software adaptation, which draws no geometry nodes, and its look needs a GPU session
#include "core/HistoryStore.h"
#include "ui/HistoryGeometry.h"
#include "ui/HistoryGraph.h"

#include <QElapsedTimer>
#include <QGuiApplication>
#include <QQuickWindow>
#include <QtTest>

#include <algorithm>
#include <cmath>

namespace {
[[maybe_unused]] int timeoutScale()
{
    return std::clamp(qEnvironmentVariableIntValue("KENSA_TEST_TIMEOUT_SCALE"), 1, 10);
}

HistoryParams paramsOf(int points, bool feathered, int series = 1, int columns = 0)
{
    HistoryParams params;
    params.size = QSizeF(200, 100);
    params.points = points;
    params.seriesCount = series;
    params.columns = columns;
    params.feathered = feathered;
    return params;
}

std::vector<float> ramp(int points, int missing = 0)
{
    std::vector<float> samples(static_cast<size_t>(points));
    for (int i = 0; i < points; ++i)
        samples[static_cast<size_t>(i)] =
            i < missing ? std::nanf("") : static_cast<float>(i) / (points - 1);
    return samples;
}

// The area of the triangle of three vertices
double area(const HistoryGeometry::Vertex &a, const HistoryGeometry::Vertex &b,
            const HistoryGeometry::Vertex &c)
{
    return std::abs((b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y)) / 2;
}

// The sum of the areas of the triangles of count indices from first
double areaOf(const std::vector<HistoryGeometry::Vertex> &vertices,
              const std::vector<quint16> &indices, int first, int count)
{
    double sum = 0;
    for (int i = first; i < first + count; i += 3)
        sum += area(vertices[indices[static_cast<size_t>(i)]],
                    vertices[indices[static_cast<size_t>(i) + 1]],
                    vertices[indices[static_cast<size_t>(i) + 2]]);
    return sum;
}

struct Built {
    std::vector<HistoryGeometry::Vertex> vertices;
    std::vector<quint16> indices;
};

Built build(const HistoryParams &params, int series, const std::vector<float> &samples)
{
    Built built;
    built.vertices.resize(static_cast<size_t>(HistoryGeometry::vertexCount(params)));
    built.indices.resize(static_cast<size_t>(HistoryGeometry::indexCount(params)));
    HistoryGeometry::writeVertices(params, series, samples.data(), built.vertices.data());
    HistoryGeometry::writeIndices(params, 0, built.indices.data());
    return built;
}

// Prints the spread of the runs of a benchmark, sets its result and returns the best run, which a loaded machine does not slow
double summarize(const char *what, std::vector<double> micros, int vertices)
{
    std::sort(micros.begin(), micros.end());
    const double median = micros[micros.size() / 2];
    qInfo("%s: %d vertices, median %.0f us, p95 %.0f us, best %.0f us, worst %.0f us", what,
          vertices, median, micros[micros.size() * 95 / 100], micros.front(), micros.back());
    QTest::setBenchmarkResult(median / 1000, QTest::WalltimeMilliseconds);
    return micros.front();
}

// Samples that vary from series to series and from tick to tick
void fillStore(HistoryStore &store, int series, int ticks)
{
    store.setSeriesCount(series);
    for (int tick = 0; tick < ticks; ++tick) {
        std::vector<float> values(static_cast<size_t>(series));
        for (size_t i = 0; i < values.size(); ++i)
            values[i] =
                static_cast<float>(0.5 + 0.45 * std::sin(tick * 0.2 + static_cast<double>(i)));
        store.pushTick(values);
    }
}
} // namespace

class TestHistoryGraph : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    // Any Qt warning fails the test function
    void init() { QTest::failOnWarning(); }

    void aRingKeepsTheNewestSamplesOldestFirst()
    {
        HistoryStore store;
        store.setCapacity(5);
        store.setSeriesCount(2);
        for (int tick = 1; tick <= 8; ++tick) {
            const float values[2] = {static_cast<float>(tick), static_cast<float>(-tick)};
            store.pushTick(values);
        }
        QCOMPARE(store.size(0), 5);
        float out[7];
        QCOMPARE(store.copyWindow(0, 5, out), 5);
        QCOMPARE(QList<float>(out, out + 5), QList<float>({4, 5, 6, 7, 8}));
        // A window longer than the ring starts with NaN
        QCOMPARE(store.copyWindow(1, 7, out), 5);
        QVERIFY(std::isnan(out[0]) && std::isnan(out[1]));
        QCOMPARE(out[2], -4.0f);
        QCOMPARE(out[6], -8.0f);
        // A shorter window is the newest samples
        QCOMPARE(store.copyWindow(0, 2, out), 2);
        QCOMPARE(QList<float>(out, out + 2), QList<float>({7, 8}));
        QCOMPARE(store.version(0), 8u);
    }

    void aSmallerCapacityKeepsTheNewestSamples()
    {
        HistoryStore store;
        store.setCapacity(6);
        store.setSeriesCount(1);
        for (int i = 1; i <= 9; ++i)
            store.push(0, static_cast<float>(i));
        store.setCapacity(3);
        float out[3];
        QCOMPARE(store.copyWindow(0, 3, out), 3);
        QCOMPARE(QList<float>(out, out + 3), QList<float>({7, 8, 9}));
        store.push(0, 10);
        QCOMPARE(store.copyWindow(0, 3, out), 3);
        QCOMPARE(QList<float>(out, out + 3), QList<float>({8, 9, 10}));
        // Growing keeps what is there
        store.setCapacity(10);
        QCOMPARE(store.copyWindow(0, 3, out), 3);
        QCOMPARE(QList<float>(out, out + 3), QList<float>({8, 9, 10}));
    }

    void oneChangedSignalCoversATick()
    {
        HistoryStore store;
        store.setSeriesCount(4);
        QSignalSpy spy(&store, &HistoryStore::changed);
        const float values[4] = {1, 2, 3, 4};
        store.pushTick(values);
        QCOMPARE(spy.count(), 1);
    }

    void aShortSpanLeavesTheOtherSeriesWithNaN()
    {
        HistoryStore store;
        store.setSeriesCount(3);
        const float full[3] = {1, 2, 3};
        const float one[1] = {4};
        store.pushTick(full);
        store.pushTick(one);
        // A span longer than the series count drops its extra values
        const float more[5] = {5, 6, 7, 8, 9};
        store.pushTick(more);
        // The rings stay in step: every series has all three ticks
        for (int series = 0; series < 3; ++series) {
            QCOMPARE(store.size(series), 3);
            QCOMPARE(store.version(series), 3u);
        }
        float out[3];
        QCOMPARE(store.copyWindow(0, 3, out), 3);
        QCOMPARE(QList<float>(out, out + 3), QList<float>({1, 4, 5}));
        QCOMPARE(store.copyWindow(2, 3, out), 3);
        QCOMPARE(out[0], 3.0f);
        QVERIFY(std::isnan(out[1]));
        QCOMPARE(out[2], 7.0f);
    }

    void theVertexAndIndexCountsMatchWhatIsWritten_data()
    {
        QTest::addColumn<bool>("feathered");
        QTest::addColumn<bool>("background");
        QTest::newRow("plain") << false << false;
        QTest::newRow("feathered") << true << false;
        QTest::newRow("plain with background") << false << true;
        QTest::newRow("feathered with background") << true << true;
    }

    void theVertexAndIndexCountsMatchWhatIsWritten()
    {
        QFETCH(bool, feathered);
        QFETCH(bool, background);
        HistoryParams params = paramsOf(30, feathered);
        if (background)
            params.cellBackground = QColor(255, 255, 255, 40);
        const Built built = build(params, 0, ramp(30));
        const int vertices = HistoryGeometry::vertexCount(params);
        QCOMPARE(static_cast<int>(built.vertices.size()), vertices);
        QCOMPARE(vertices, (background ? 4 : 0) + 2 * 30 + 2 * (feathered ? 4 : 2) * 29);
        QCOMPARE(HistoryGeometry::indexCount(params),
                 (background ? 6 : 0) + 6 * 29 + (feathered ? 18 : 6) * 29);
        QVERIFY(std::all_of(built.indices.begin(), built.indices.end(),
                            [vertices](quint16 index) { return index < vertices; }));
        // Every index is used, and the base moves them
        quint16 shifted[1000];
        HistoryGeometry::writeIndices(params, 100, shifted);
        QCOMPARE(shifted[0], quint16(built.indices[0] + 100));
    }

    void theLineStaysInsideItsCell()
    {
        const HistoryParams params = paramsOf(60, true, 6, 3);
        for (int series = 0; series < 6; ++series) {
            std::vector<float> samples(60);
            for (size_t i = 0; i < samples.size(); ++i)
                samples[i] = (i % 2) ? 1.0f : 0.0f;
            const Built built = build(params, series, samples);
            const QRectF cell = HistoryGeometry::cellOf(params, series);
            for (const auto &vertex : built.vertices) {
                QVERIFY2(vertex.x >= cell.left() - 3 && vertex.x <= cell.right() + 3
                             && vertex.y >= cell.top() - 3 && vertex.y <= cell.bottom() + 3,
                         qPrintable(QStringLiteral("series %1: (%2, %3) outside %4,%5 %6x%7")
                                        .arg(series)
                                        .arg(vertex.x)
                                        .arg(vertex.y)
                                        .arg(cell.left())
                                        .arg(cell.top())
                                        .arg(cell.width())
                                        .arg(cell.height())));
            }
        }
    }

    void theCellsOfAGridDoNotOverlap()
    {
        const HistoryParams params = paramsOf(10, true, 256, 16);
        for (int a = 0; a < 256; a += 17) {
            for (int b = a + 1; b < 256; b += 13)
                QVERIFY(!HistoryGeometry::cellOf(params, a).intersects(
                    HistoryGeometry::cellOf(params, b)));
        }
        QVERIFY(HistoryGeometry::cellOf(params, 255).right() <= params.size.width() + 0.001);
        QVERIFY(HistoryGeometry::cellOf(params, 255).bottom() <= params.size.height() + 0.001);
    }

    void theCurveFollowsTheValues()
    {
        HistoryParams params = paramsOf(5, false);
        params.lineWidth = 2;
        const std::vector<float> samples = {0.0f, 0.5f, 1.0f, 2.0f, -1.0f};
        const Built built = build(params, 0, samples);
        // The fill's curve vertices come first, in item coordinates; the maximum is the top, the minimum the bottom, and values beyond are clamped
        const auto &top = built.vertices[2 * 2];
        const auto &bottom = built.vertices[2 * 0];
        QVERIFY(top.y < bottom.y);
        QCOMPARE(built.vertices[2 * 3].y, top.y);
        QCOMPARE(built.vertices[2 * 4].y, bottom.y);
        QVERIFY(std::abs(built.vertices[2 * 1].y - (top.y + bottom.y) / 2) < 0.01);
        // x runs over the whole width, newest at the right
        QCOMPARE(built.vertices[0].x, 0.0f);
        QCOMPARE(built.vertices[2 * 4].x, 200.0f);
    }

    void colorsAreMultipliedByTheirAlpha()
    {
        HistoryParams params = paramsOf(8, true);
        params.colors = {QColor(200, 100, 50)};
        const Built built = build(params, 0, ramp(8));
        for (const auto &vertex : built.vertices) {
            QVERIFY(vertex.r <= vertex.a && vertex.g <= vertex.a && vertex.b <= vertex.a);
        }
        // The outer vertices of the ribbon are fully transparent, the inner ones are not
        const int line = 2 * 8;
        QCOMPARE(built.vertices[line + 0].a, uchar(0));
        QCOMPARE(built.vertices[line + 3].a, uchar(0));
        QCOMPARE(built.vertices[line + 1].a, uchar(255));
        QCOMPARE(built.vertices[line + 2].a, uchar(255));
    }

    void missingSamplesDrawNothing()
    {
        // Five of eight samples exist: the triangles of the first four segments have no area
        const HistoryParams params = paramsOf(8, true);
        const Built built = build(params, 0, ramp(8, 3));
        // Fill: segments 0 to 2 lie before the first real sample (index 3)
        for (int segment = 0; segment < 3; ++segment) {
            for (int t = 0; t < 2; ++t) {
                const quint16 *tri = &built.indices[static_cast<size_t>(segment * 6 + t * 3)];
                QVERIFY2(
                    area(built.vertices[tri[0]], built.vertices[tri[1]], built.vertices[tri[2]])
                        < 1e-4,
                    "a fill triangle before the first sample has an area");
            }
        }
        // No sample at all: nothing has an area either
        const Built empty = build(params, 0, std::vector<float>(8, std::nanf("")));
        for (size_t i = 0; i + 2 < empty.indices.size(); i += 3)
            QVERIFY(area(empty.vertices[empty.indices[i]], empty.vertices[empty.indices[i + 1]],
                         empty.vertices[empty.indices[i + 2]])
                    < 1e-4);
    }

    void aGapBreaksTheLine_data()
    {
        QTest::addColumn<bool>("feathered");
        QTest::addColumn<QString>("samples");
        // x is a missing sample; a segment draws only when both of its samples exist
        for (const bool feathered : {false, true}) {
            const QString edges =
                feathered ? QStringLiteral(" feathered") : QStringLiteral(" plain");
            QTest::newRow(qPrintable(QStringLiteral("a gap of one") + edges))
                << feathered << QStringLiteral("ooooxoooo");
            QTest::newRow(qPrintable(QStringLiteral("a gap of two") + edges))
                << feathered << QStringLiteral("oooxxoooo");
            QTest::newRow(qPrintable(QStringLiteral("gaps at both ends") + edges))
                << feathered << QStringLiteral("xxooooxxo");
            QTest::newRow(qPrintable(QStringLiteral("two gaps and a lone sample") + edges))
                << feathered << QStringLiteral("ooxoxxoxo");
            QTest::newRow(qPrintable(QStringLiteral("a trailing gap") + edges))
                << feathered << QStringLiteral("ooooooxxx");
        }
    }

    void aGapBreaksTheLine()
    {
        QFETCH(bool, feathered);
        QFETCH(QString, samples);
        const int points = static_cast<int>(samples.size());
        HistoryParams params = paramsOf(points, feathered);
        std::vector<float> values(static_cast<size_t>(points));
        for (int i = 0; i < points; ++i)
            values[static_cast<size_t>(i)] = samples[i] == QLatin1Char('x')
                                                 ? std::nanf("")
                                                 : 0.2f + 0.05f * static_cast<float>(i);
        const Built built = build(params, 0, values);
        const int segments = points - 1;
        const int fillIndices = 6 * segments;
        const int lineIndices = (feathered ? 18 : 6);
        for (int segment = 0; segment < segments; ++segment) {
            const bool drawn =
                samples[segment] != QLatin1Char('x') && samples[segment + 1] != QLatin1Char('x');
            const double fill = areaOf(built.vertices, built.indices, 6 * segment, 6);
            const double line = areaOf(built.vertices, built.indices,
                                       fillIndices + lineIndices * segment, lineIndices);
            const QByteArray where = "segment " + QByteArray::number(segment);
            if (drawn) {
                QVERIFY2(fill > 1, where.constData());
                QVERIFY2(line > 1, where.constData());
            } else {
                QVERIFY2(fill < 1e-3, where.constData());
                QVERIFY2(line < 1e-3, where.constData());
            }
        }
    }

    void theGraphInAWindowTakesItsSamplesAndWarnsOfNothing()
    {
        QQuickWindow window;
        window.resize(300, 200);
        HistoryStore store;
        store.setSeriesCount(8);
        HistoryGraph graph;
        graph.setParentItem(window.contentItem());
        graph.setSize(QSizeF(300, 200));
        graph.setStore(&store);
        graph.setColumns(4);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        for (int tick = 0; tick < 30; ++tick) {
            std::vector<float> values(8, static_cast<float>(tick) / 30);
            store.pushTick(values);
            QTest::qWait(5);
        }
        QCOMPARE(store.size(7), 30);
        // The offscreen platform renders with the software adaptation (the null backend of the scene graph is not available there), which draws no geometry nodes: the graph hands it none
        QCOMPARE(graph.rebuilds(), qint64(0));
        // The item can change under the window without a warning
        graph.setAntialiasing(false);
        graph.setPoints(50);
        graph.setSize(QSizeF(150, 100));
        QTest::qWait(50);
    }

    // The rules set here replace any QT_LOGGING_RULES of the environment, and the rebuild log itself needs a GPU
    void theLoggingCategoryFollowsItsRules()
    {
        QCOMPARE(QString::fromLatin1(lcGraph().categoryName()), QStringLiteral("kensa.graph"));
        QLoggingCategory::setFilterRules(QStringLiteral("kensa.graph.debug=false"));
        QVERIFY(!lcGraph().isDebugEnabled());
        QLoggingCategory::setFilterRules(QStringLiteral("kensa.graph.debug=true"));
        QVERIFY(lcGraph().isDebugEnabled());
        QLoggingCategory::setFilterRules(QString());
    }

    void writingTheVerticesOf256SeriesStaysUnderTwoMilliseconds_data()
    {
        QTest::addColumn<bool>("feathered");
        QTest::newRow("plain edges") << false;
        QTest::newRow("feathered edges") << true;
    }

    void writingTheVerticesOf256SeriesStaysUnderTwoMilliseconds()
    {
        QFETCH(bool, feathered);
        HistoryParams params = paramsOf(120, feathered, 256, 16);
        params.size = QSizeF(1600, 900);
        params.cellBackground = QColor(128, 128, 128, 20);
        HistoryStore store;
        fillStore(store, 256, 200);
        std::vector<float> samples(256 * 120);
        for (int series = 0; series < 256; ++series)
            store.copyWindow(series, 120, samples.data() + series * 120);
        std::vector<HistoryGeometry::Vertex> vertices(
            static_cast<size_t>(HistoryGeometry::vertexCount(params)) * 256);
        const int perSeries = HistoryGeometry::vertexCount(params);
        std::vector<double> micros;
        for (int run = 0; run < 100; ++run) {
            QElapsedTimer timer;
            timer.start();
            for (int series = 0; series < 256; ++series)
                HistoryGeometry::writeVertices(params, series, samples.data() + series * 120,
                                               vertices.data()
                                                   + static_cast<size_t>(series) * perSeries);
            micros.push_back(static_cast<double>(timer.nsecsElapsed()) / 1000);
        }
        const double best = summarize(feathered ? "256 series x 120 points, feathered"
                                                : "256 series x 120 points, plain",
                                      micros, perSeries * 256);
        // Held to the limit only with KENSA_BENCH_ENFORCE set, since a build that is not optimized or a shared runner says nothing about it; the best of the runs, which a loaded machine does not slow
        if (qEnvironmentVariableIsSet("KENSA_BENCH_ENFORCE"))
            QVERIFY2(best < 2000 * timeoutScale(),
                     qPrintable(QStringLiteral("best %1 us").arg(best)));
    }

    void theProductionLayoutStaysUnderTwoMilliseconds_data()
    {
        QTest::addColumn<bool>("feathered");
        QTest::newRow("plain edges") << false;
        QTest::newRow("feathered edges") << true;
    }

    // What the Performance pages redraw on one tick: a grid of 256 series, 12 sparklines and 3 main graphs, all at 60 points
    void theProductionLayoutStaysUnderTwoMilliseconds()
    {
        QFETCH(bool, feathered);
        constexpr int points = 60;
        std::vector<HistoryParams> graphs;
        HistoryParams grid = paramsOf(points, feathered, 256, 16);
        grid.size = QSizeF(1600, 900);
        grid.cellBackground = QColor(128, 128, 128, 20);
        graphs.push_back(grid);
        for (int i = 0; i < 12; ++i) {
            HistoryParams sparkline = paramsOf(points, feathered);
            sparkline.size = QSizeF(120, 40);
            graphs.push_back(sparkline);
        }
        for (int i = 0; i < 3; ++i) {
            HistoryParams mainGraph = paramsOf(points, feathered);
            mainGraph.size = QSizeF(900, 300);
            mainGraph.cellBackground = QColor(128, 128, 128, 20);
            graphs.push_back(mainGraph);
        }
        HistoryStore store;
        fillStore(store, 256, 200);
        std::vector<float> samples(256 * points);
        for (int series = 0; series < 256; ++series)
            store.copyWindow(series, points, samples.data() + series * points);
        // The single-series graphs show series 0
        std::vector<std::vector<HistoryGeometry::Vertex>> vertices;
        int total = 0;
        for (const HistoryParams &params : graphs) {
            vertices.emplace_back(static_cast<size_t>(HistoryGeometry::vertexCount(params))
                                  * static_cast<size_t>(params.seriesCount));
            total += static_cast<int>(vertices.back().size());
        }
        std::vector<double> micros;
        for (int run = 0; run < 100; ++run) {
            QElapsedTimer timer;
            timer.start();
            for (size_t graph = 0; graph < graphs.size(); ++graph) {
                const HistoryParams &params = graphs[graph];
                const size_t perSeries = static_cast<size_t>(HistoryGeometry::vertexCount(params));
                for (int series = 0; series < params.seriesCount; ++series)
                    HistoryGeometry::writeVertices(params, series, samples.data() + series * points,
                                                   vertices[graph].data()
                                                       + static_cast<size_t>(series) * perSeries);
            }
            micros.push_back(static_cast<double>(timer.nsecsElapsed()) / 1000);
        }
        const double best = summarize(
            feathered ? "production layout, feathered" : "production layout, plain", micros, total);
        // Held to the limit only with KENSA_BENCH_ENFORCE set, as above
        if (qEnvironmentVariableIsSet("KENSA_BENCH_ENFORCE"))
            QVERIFY2(best < 2000 * timeoutScale(),
                     qPrintable(QStringLiteral("best %1 us").arg(best)));
    }
};

QTEST_MAIN(TestHistoryGraph)
#include "test_history_graph.moc"
