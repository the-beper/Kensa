// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// UI tests of the two development pages, the process tree and the core graphs, on a fake helper that ticks fast: the models under churn inside a real TreeView, that no row moves under the pointer, and that the pages raise no Qt warning
#include "UiHarness.h"

#include "core/AppTreeModel.h"
#include "core/HistoryStore.h"
#include "core/SortProxy.h"
#include "ui/HistoryGraph.h"
#include "ui/PrototypeFeed.h"

#include <QSignalSpy>

namespace {
template <typename T> T *objectOf(QObject *owner, const char *property)
{
    return owner ? qobject_cast<T *>(owner->property(property).value<QObject *>()) : nullptr;
}

QList<int> pidsBelow(const SortProxy &proxy, const QModelIndex &parent)
{
    QList<int> pids;
    for (int row = 0; row < proxy.rowCount(parent); ++row)
        pids << proxy.data(proxy.index(row, 0, parent), AppTreeModel::PidRole).toInt();
    return pids;
}

bool sortedBelow(const SortProxy &proxy, const QModelIndex &parent)
{
    double previous = 0;
    for (int row = 0; row < proxy.rowCount(parent); ++row) {
        const QModelIndex child = proxy.index(row, proxy.sortColumn(), parent);
        const double key = proxy.data(child).toDouble();
        if (row > 0 && (proxy.sortOrder() == Qt::DescendingOrder ? key > previous : key < previous))
            return false;
        previous = key;
        if (proxy.rowCount(proxy.index(row, 0, parent)) > 0
            && !sortedBelow(proxy, proxy.index(row, 0, parent)))
            return false;
    }
    return true;
}

// Rows of processes anywhere below a parent
int processRows(const SortProxy &proxy, const QModelIndex &parent = {})
{
    int count = 0;
    for (int row = 0; row < proxy.rowCount(parent); ++row) {
        const QModelIndex child = proxy.index(row, 0, parent);
        count += proxy.data(child, AppTreeModel::KindRole).toInt() == AppTreeModel::ProcessRow
                     ? 1
                     : processRows(proxy, child);
    }
    return count;
}
} // namespace

class TestUiPrototypes : public UiTestCase {
    Q_OBJECT

  private:
    // Opens the process page with a helper that ticks every `interval` ms
    static bool openProcesses(Ui &ui, int interval)
    {
        if (!ui.load({{QStringLiteral("prototype"), QStringLiteral("processes")}}))
            return false;
        if (!qWaitForScaled([&ui] {
                return ui.currentPage()
                       && ui.currentPage()->objectName() == QLatin1String("processesPage");
            }))
            return false;
        ui.currentPage()->setProperty("interval", interval);
        return true;
    }

    static QPoint centerOf(const QQuickItem *item) { return sceneRect(item).center().toPoint(); }

  private Q_SLOTS:
    void theProcessPageShowsTheGroupsAndTheirProcesses()
    {
        Ui ui;
        QVERIFY(openProcesses(ui, 1000));
        auto *proxy = objectOf<SortProxy>(ui.currentPage(), "proxy");
        auto *view = ui.item(QStringLiteral("processTree"));
        QVERIFY(proxy && view);
        QCOMPARE(ui.stackDepth(), 1);
        // The groups are open: the rows of a thousand processes are there
        QTRY_VERIFY(proxy->rowCount(proxy->index(2, 0)) > 100);
        QTRY_VERIFY(view->property("rows").toInt() > 100);
        QVERIFY2(ui.layoutProblems().isEmpty(),
                 qPrintable(ui.layoutProblems().join(QLatin1Char('\n'))));
        QCOMPARE(proxy->data(proxy->index(0, 0), AppTreeModel::GroupRole).toInt(), 0);
    }

    void rowsHoldStillWhileThePointerIsOverTheList()
    {
        Ui ui;
        QVERIFY(openProcesses(ui, 40));
        auto *proxy = objectOf<SortProxy>(ui.currentPage(), "proxy");
        auto *helper = objectOf<PrototypeFeed>(ui.currentPage(), "helper");
        auto *view = ui.item(QStringLiteral("processTree"));
        QVERIFY(proxy && helper && view);
        QTRY_VERIFY(proxy->rowCount(proxy->index(1, 0)) > 50);

        QMetaObject::invokeMethod(view, "expandRecursively", Q_ARG(int, -1), Q_ARG(int, -1));
        QTest::mouseMove(ui.window, centerOf(view));
        QTRY_VERIFY(proxy->hold());
        const QModelIndex background = proxy->index(1, 0);
        const QList<int> before = pidsBelow(*proxy, background);
        const int layouts = proxy->layoutChangeCount();

        QSignalSpy ticks(helper, &PrototypeFeed::ticked);
        QTRY_VERIFY(ticks.count() >= 15);
        QCOMPARE(proxy->layoutChangeCount(), layouts);
        // Rows that survived are in the order they had, and rows born meanwhile come after them
        const QList<int> held = pidsBelow(*proxy, background);
        QList<int> survivors;
        for (const int pid : held) {
            if (before.contains(pid))
                survivors << pid;
        }
        QList<int> expected;
        for (const int pid : before) {
            if (held.contains(pid))
                expected << pid;
        }
        QCOMPARE(survivors, expected);
        QCOMPARE(held.mid(0, survivors.size()), survivors);

        // The pointer leaves: the order is sorted again
        QTest::mouseMove(ui.window, QPoint(1, 1));
        QTRY_VERIFY(!proxy->hold());
        QTRY_VERIFY(proxy->layoutChangeCount() > layouts);
        helper->setRunning(false);
        QTest::qWait(100);
        proxy->resort(true);
        for (int group = 0; group < proxy->rowCount(); ++group)
            QVERIFY(sortedBelow(*proxy, proxy->index(group, 0)));
    }

    void theTreeStaysConsistentWhileThePointerComesAndGoes()
    {
        Ui ui;
        QVERIFY(openProcesses(ui, 15));
        auto *proxy = objectOf<SortProxy>(ui.currentPage(), "proxy");
        auto *helper = objectOf<PrototypeFeed>(ui.currentPage(), "helper");
        auto *view = ui.item(QStringLiteral("processTree"));
        QVERIFY(proxy && helper && view);
        QTRY_VERIFY(proxy->rowCount(proxy->index(2, 0)) > 100);
        QMetaObject::invokeMethod(view, "expandRecursively", Q_ARG(int, -1), Q_ARG(int, -1));

        QSignalSpy ticks(helper, &PrototypeFeed::ticked);
        for (int round = 0; round < 6; ++round) {
            QTest::mouseMove(ui.window, round % 2 ? QPoint(1, 1) : centerOf(view));
            const int target = ticks.count() + 8;
            QTRY_VERIFY(ticks.count() >= target);
        }
        helper->setRunning(false);
        QTest::qWait(100);
        proxy->resort(true);
        // The proxy and the tree hold the same processes
        auto *tree = objectOf<AppTreeModel>(ui.currentPage(), "tree");
        QVERIFY(tree);
        QCOMPARE(processRows(*proxy), static_cast<int>(tree->processCount()));
    }

    void aHeaderClickSortsTheTreeByThatColumn()
    {
        Ui ui;
        QVERIFY(openProcesses(ui, 1000));
        auto *proxy = objectOf<SortProxy>(ui.currentPage(), "proxy");
        QVERIFY(proxy);
        QTRY_VERIFY(proxy->rowCount(proxy->index(2, 0)) > 100);
        QCOMPARE(proxy->sortColumn(), int(AppTreeModel::CpuColumn));
        auto *header = ui.item(QStringLiteral("header3"));
        QVERIFY(header);
        // A click on the header of a column sorts by it, largest first; a second click turns it round
        QTest::mouseClick(ui.window, Qt::LeftButton, {}, centerOf(header));
        QTRY_COMPARE(proxy->sortColumn(), int(AppTreeModel::MemoryColumn));
        QCOMPARE(proxy->sortOrder(), Qt::DescendingOrder);
        QTRY_VERIFY(sortedBelow(*proxy, proxy->index(2, 0)));
        QTest::mouseClick(ui.window, Qt::LeftButton, {}, centerOf(header));
        QTRY_COMPARE(proxy->sortOrder(), Qt::AscendingOrder);
        QTRY_VERIFY(sortedBelow(*proxy, proxy->index(2, 0)));
    }

    void theCorePageFillsTheHistoryOfEverySeries()
    {
        Ui ui;
        QVERIFY(ui.load({{QStringLiteral("prototype"), QStringLiteral("cores")}}));
        QTRY_VERIFY(ui.currentPage()
                    && ui.currentPage()->objectName() == QLatin1String("graphsPage"));
        auto *helper = objectOf<PrototypeFeed>(ui.currentPage(), "helper");
        auto *history = objectOf<HistoryStore>(ui.currentPage(), "history");
        auto *graph = ui.item(QStringLiteral("coreGraph"));
        QVERIFY(helper && history && graph);
        helper->setInterval(20);
        QTRY_VERIFY(history->size(0) >= 10);
        QCOMPARE(history->seriesCount(), 256);
        QCOMPARE(history->size(255), history->size(0));
        QVERIFY2(ui.layoutProblems().isEmpty(),
                 qPrintable(ui.layoutProblems().join(QLatin1Char('\n'))));
        QVERIFY(graph->width() > 100 && graph->height() > 100);
        // Each way to soften the edges can be chosen: soft vertices, multisampling of the layer, none
        auto *box = ui.item(QStringLiteral("edgesBox"));
        QVERIFY(box);
        auto *layer = graph->property("layer").value<QObject *>();
        QVERIFY(layer);
        for (const int index : {1, 2, 0}) {
            box->setProperty("currentIndex", index);
            QTRY_COMPARE(graph->antialiasing(), index == 0);
            QTRY_COMPARE(layer->property("enabled").toBool(), index == 1);
            QTest::qWait(60);
        }
    }
};

int main(int argc, char *argv[])
{
    return runUiTests<TestUiPrototypes>(argc, argv);
}
#include "moc_UiHarness.cpp"
#include "test_ui_prototypes.moc"
