// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// The process store, the tree model and the sort proxy on scripted and random samples: the invariants of the tree under churn, that the proxy emits layoutChanged only when an order changed and holds the order on request, and the time of apply plus sort
#include "core/AppTreeModel.h"
#include "core/FakeProcessSource.h"
#include "core/ProcessStore.h"
#include "core/SortProxy.h"

#include <QAbstractItemModelTester>
#include <QElapsedTimer>
#include <QSignalSpy>
#include <QtTest>

#include <algorithm>
#include <memory>

namespace {
// The factor of every wait and limit that a slow runner needs, as in the UI tests
[[maybe_unused]] int timeoutScale()
{
    return std::clamp(qEnvironmentVariableIntValue("KENSA_TEST_TIMEOUT_SCALE"), 1, 10);
}

ProcessSample sampleOf(std::initializer_list<NewProcess> added, std::vector<quint32> gone,
                       std::vector<ProcessValues> values)
{
    ProcessSample sample;
    sample.added = added;
    sample.gone = std::move(gone);
    sample.values = std::move(values);
    return sample;
}

NewProcess process(quint32 slot, qint32 pid, const QString &name, ProcessGroup group,
                   const QString &app = {})
{
    NewProcess result;
    result.slot = slot;
    result.pid = pid;
    result.startTime = static_cast<quint64>(pid) * 10;
    result.name = name;
    result.group = group;
    result.app = app;
    return result;
}

// Every live slot once, in its group and below its app, and the sums of every app and group
QString treeProblems(const AppTreeModel &model, const ProcessStore &store)
{
    QString problems;
    const auto note = [&problems](const QString &text) { problems += text + QLatin1Char('\n'); };
    if (model.rowCount() != 3)
        note(QStringLiteral("the top level has %1 rows").arg(model.rowCount()));
    for (int g = 0; g < model.rowCount(); ++g) {
        const QModelIndex group = model.index(g, 0);
        double groupCpu = 0;
        quint64 groupMemory = 0;
        for (int r = 0; r < model.rowCount(group); ++r) {
            const QModelIndex child = model.index(r, 0, group);
            const int kind = model.data(child, AppTreeModel::KindRole).toInt();
            if (model.parent(child) != group)
                note(QStringLiteral("a row of group %1 has another parent").arg(g));
            if (kind != (g == 0 ? AppTreeModel::AppRow : AppTreeModel::ProcessRow))
                note(QStringLiteral("group %1 holds a row of kind %2").arg(g).arg(kind));
            if (kind == AppTreeModel::AppRow) {
                double cpu = 0;
                quint64 memory = 0;
                for (int p = 0; p < model.rowCount(child); ++p) {
                    const QModelIndex leaf = model.index(p, 0, child);
                    cpu += model.data(leaf, AppTreeModel::CpuRole).toFloat();
                    memory += model.data(leaf, AppTreeModel::MemoryRole).toULongLong();
                }
                if (model.rowCount(child) == 0)
                    note(QStringLiteral("an app without processes"));
                if (std::abs(cpu - model.data(child, AppTreeModel::CpuRole).toDouble()) > 0.01)
                    note(QStringLiteral("the cpu of an app is not the sum of its processes"));
                if (memory != model.data(child, AppTreeModel::MemoryRole).toULongLong())
                    note(QStringLiteral("the memory of an app is not the sum of its processes"));
            }
            groupCpu += model.data(child, AppTreeModel::CpuRole).toFloat();
            groupMemory += model.data(child, AppTreeModel::MemoryRole).toULongLong();
        }
        if (std::abs(groupCpu - model.data(group, AppTreeModel::CpuRole).toDouble()) > 0.05)
            note(QStringLiteral("the cpu of group %1 is not the sum of its rows").arg(g));
        if (groupMemory != model.data(group, AppTreeModel::MemoryRole).toULongLong())
            note(QStringLiteral("the memory of group %1 is not the sum of its rows").arg(g));
    }
    int inTree = 0;
    for (quint32 slot = 0; slot < store.slotCount(); ++slot) {
        const QModelIndex index = model.indexOfSlot(slot);
        if (store.isLive(slot) != index.isValid()) {
            note(QStringLiteral("slot %1: live %2 but in the tree %3")
                     .arg(slot)
                     .arg(store.isLive(slot))
                     .arg(index.isValid()));
            continue;
        }
        if (!index.isValid())
            continue;
        ++inTree;
        if (model.data(index, AppTreeModel::PidRole).toInt() != store.process(slot).pid)
            note(QStringLiteral("slot %1 shows another pid").arg(slot));
        if (model.data(index, AppTreeModel::CpuRole).toFloat() != store.values(slot).cpu)
            note(QStringLiteral("slot %1 shows an old cpu value").arg(slot));
        const bool app = store.process(slot).group == ProcessGroup::Apps;
        const QModelIndex group = app ? index.parent().parent() : index.parent();
        if (model.data(group, AppTreeModel::GroupRole).toInt()
            != static_cast<int>(store.process(slot).group))
            note(QStringLiteral("slot %1 is in the wrong group").arg(slot));
    }
    if (inTree != model.processCount() || inTree != store.liveCount())
        note(QStringLiteral("the tree shows %1 processes, counts %2, the store has %3")
                 .arg(inTree)
                 .arg(model.processCount())
                 .arg(store.liveCount()));
    return problems;
}

// The pids below a parent in the order the proxy shows them
QList<int> pidsBelow(const SortProxy &proxy, const QModelIndex &parent)
{
    QList<int> pids;
    for (int row = 0; row < proxy.rowCount(parent); ++row)
        pids << proxy.data(proxy.index(row, 0, parent), AppTreeModel::PidRole).toInt();
    return pids;
}

// True when every parent's children are in the order the proxy sorts by
bool sortedEverywhere(const SortProxy &proxy, const QModelIndex &parent = {})
{
    const bool top = !parent.isValid();
    std::vector<double> keys;
    for (int row = 0; row < proxy.rowCount(parent); ++row) {
        const QModelIndex child = proxy.index(row, proxy.sortColumn(), parent);
        keys.push_back(proxy.data(child, Qt::DisplayRole).toDouble());
        if (!sortedEverywhere(proxy, proxy.index(row, 0, parent)))
            return false;
    }
    if (top)
        return true;
    return proxy.sortOrder() == Qt::DescendingOrder
               ? std::is_sorted(keys.begin(), keys.end(), std::greater<>())
               : std::is_sorted(keys.begin(), keys.end());
}

// Opens every parent that has children, as a view that shows the whole tree does; a leaf has no children to ask for
void openParents(const SortProxy &proxy, const QModelIndex &parent = {})
{
    for (int row = 0; row < proxy.rowCount(parent); ++row) {
        const QModelIndex child = proxy.index(row, 0, parent);
        if (proxy.hasChildren(child))
            openParents(proxy, child);
    }
}

// Times the store, the model and the sort of `ticks` consecutive samples, in microseconds
struct Timings {
    double median = 0;
    double p95 = 0;
    double worst = 0;
};

Timings timeTicks(int processes, int ticks, bool allValuesChange)
{
    FakeProcessSource source(processes, 7);
    ProcessStore store;
    AppTreeModel model;
    SortProxy proxy;
    proxy.setSourceModel(&model);
    proxy.setKeepTopLevel(true);
    proxy.sortBy(AppTreeModel::CpuColumn, Qt::DescendingOrder);
    model.apply(store.apply(source.next()));
    openParents(proxy);
    proxy.resort();

    std::vector<ProcessSample> samples;
    for (int i = 0; i < ticks; ++i) {
        ProcessSample sample = source.next();
        if (allValuesChange) {
            for (size_t slot = 0; slot < sample.values.size(); ++slot) {
                sample.values[slot].cpu = static_cast<float>((slot * 37 + i * 11) % 1000) / 10;
                sample.values[slot].memory += static_cast<quint64>(i + 1) * 4096;
            }
        }
        samples.push_back(std::move(sample));
    }
    std::vector<double> micros;
    for (const ProcessSample &sample : samples) {
        QElapsedTimer timer;
        timer.start();
        model.apply(store.apply(sample));
        proxy.resort();
        micros.push_back(static_cast<double>(timer.nsecsElapsed()) / 1000);
        // The queued sort the source scheduled has nothing left to do, and the next tick starts clean
        QCoreApplication::processEvents();
    }
    std::sort(micros.begin(), micros.end());
    return {micros[micros.size() / 2], micros[micros.size() * 95 / 100], micros.back()};
}
} // namespace

// Ticks of a timing run: KENSA_BENCH_ROUNDS, or few, since a build that is not optimized is slow
int benchRounds()
{
    const int rounds = qEnvironmentVariableIntValue("KENSA_BENCH_ROUNDS");
    return rounds > 0 ? rounds : 30;
}

class TestModels : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    // Any Qt warning fails the test function
    void init() { QTest::failOnWarning(); }

    void theStoreReportsWhatASampleChanged()
    {
        ProcessStore store;
        ProcessValues idle;
        ProcessValues busy;
        busy.cpu = 12;
        busy.memory = 1000;
        ProcessUpdate first =
            store.apply(sampleOf({process(0, 100, QStringLiteral("a"), ProcessGroup::System),
                                  process(1, 101, QStringLiteral("b"), ProcessGroup::Background)},
                                 {}, {busy, idle}));
        QCOMPARE(first.inserted.size(), 2u);
        QVERIFY(first.removed.empty());
        // A birth carries its values, so it is not also a change
        QVERIFY(first.changed.empty());
        QCOMPARE(store.liveCount(), 2);

        ProcessValues busier = busy;
        busier.cpu = 30;
        ProcessUpdate second = store.apply(sampleOf({}, {}, {busier, idle}));
        QCOMPARE(second.changed.size(), 1u);
        QCOMPARE(second.changed[0].slot, 0u);
        QCOMPARE(second.changed[0].mask, quint8(CpuChanged));

        // A slot freed and taken by another process in one sample is a removal and an insertion
        ProcessUpdate third = store.apply(sampleOf(
            {process(0, 200, QStringLiteral("c"), ProcessGroup::System)}, {0}, {idle, idle}));
        QCOMPARE(third.removed.size(), 1u);
        QCOMPARE(third.inserted.size(), 1u);
        QCOMPARE(store.process(0).pid, 200);
        QCOMPARE(store.liveCount(), 2);

        // A sample without changes is an empty update
        QVERIFY(store.apply(sampleOf({}, {}, {idle, idle})).isEmpty());
    }

    void theTreeHoldsTheGroupsTheAppsAndTheirProcesses()
    {
        ProcessStore store;
        AppTreeModel model;
        QAbstractItemModelTester tester(&model);
        ProcessValues one;
        one.cpu = 1;
        one.memory = 100;
        ProcessValues two;
        two.cpu = 2;
        two.memory = 200;
        model.apply(store.apply(sampleOf(
            {process(0, 10, QStringLiteral("firefox"), ProcessGroup::Apps,
                     QStringLiteral("Firefox")),
             process(1, 11, QStringLiteral("firefox-helper"), ProcessGroup::Apps,
                     QStringLiteral("Firefox")),
             process(2, 12, QStringLiteral("kate"), ProcessGroup::Apps, QStringLiteral("Kate")),
             process(3, 13, QStringLiteral("pipewire"), ProcessGroup::Background),
             process(4, 14, QStringLiteral("systemd"), ProcessGroup::System)},
            {}, {one, two, one, two, one})));
        QCOMPARE(model.rowCount(), 3);
        QCOMPARE(model.rowCount(model.index(0, 0)), 2);
        QCOMPARE(model.rowCount(model.index(1, 0)), 1);
        QCOMPARE(model.rowCount(model.index(2, 0)), 1);
        const QModelIndex firefox = model.index(0, 0, model.index(0, 0));
        QCOMPARE(model.data(firefox, Qt::DisplayRole).toString(), QStringLiteral("Firefox"));
        QCOMPARE(model.rowCount(firefox), 2);
        QCOMPARE(model.data(firefox, AppTreeModel::CpuRole).toFloat(), 3.0f);
        QCOMPARE(model.data(firefox, AppTreeModel::MemoryRole).toULongLong(), 300ULL);
        QCOMPARE(treeProblems(model, store), QString());

        // The last process of an app takes the app row with it
        ProcessValues zero;
        model.apply(store.apply(sampleOf({}, {2}, {one, two, zero, two, one})));
        QCOMPARE(model.rowCount(model.index(0, 0)), 1);
        QCOMPARE(treeProblems(model, store), QString());
    }

    void thePersistentIndexOfAProcessSurvivesEveryUpdate()
    {
        FakeProcessSource source(300, 3);
        ProcessStore store;
        AppTreeModel model;
        model.apply(store.apply(source.next()));
        struct Kept {
            quint32 slot = 0;
            qint32 pid = 0;
            QPersistentModelIndex index;
        };
        QList<Kept> kept;
        for (quint32 slot = 0; slot < store.slotCount() && kept.size() < 60; slot += 5) {
            if (store.isLive(slot))
                kept.append({slot, store.process(slot).pid,
                             QPersistentModelIndex(model.indexOfSlot(slot))});
        }
        QVERIFY(!kept.isEmpty());
        int died = 0;
        for (int tick = 0; tick < 60; ++tick) {
            model.apply(store.apply(source.next()));
            for (const Kept &item : kept) {
                const bool alive =
                    store.isLive(item.slot) && store.process(item.slot).pid == item.pid;
                // While the process lives, its persistent index is valid and shows it
                if (alive) {
                    QVERIFY2(item.index.isValid(), "the persistent index of a live process went");
                    QCOMPARE(model.data(QModelIndex(item.index), AppTreeModel::PidRole).toInt(),
                             item.pid);
                } else {
                    // When it is gone, so is its index
                    QVERIFY2(!item.index.isValid(),
                             "the persistent index of a dead process stayed");
                }
            }
            died = 0;
            for (const Kept &item : kept)
                died += item.index.isValid() ? 0 : 1;
        }
        // The run had deaths to check
        QVERIFY(died > 0);
    }

    void theTreeStaysConsistentUnderChurn_data()
    {
        QTest::addColumn<int>("processes");
        QTest::addColumn<quint32>("seed");
        QTest::addColumn<bool>("tested");
        // The model tester walks the whole tree on every signal: too slow for a thousand rows in an unoptimized build
        QTest::newRow("300") << 300 << 1u << true;
        QTest::newRow("1000") << 1000 << 2u << false;
        QTest::newRow("40") << 40 << 3u << true;
    }

    void theTreeStaysConsistentUnderChurn()
    {
        QFETCH(int, processes);
        QFETCH(quint32, seed);
        FakeProcessSource source(processes, seed);
        ProcessStore store;
        AppTreeModel model;
        QAbstractItemModelTester tester(&model,
                                        QAbstractItemModelTester::FailureReportingMode::QtTest);
        for (int tick = 0; tick < 60; ++tick) {
            model.apply(store.apply(source.next()));
            const QString problems = treeProblems(model, store);
            QVERIFY2(problems.isEmpty(),
                     qPrintable(QStringLiteral("tick %1:\n%2").arg(tick).arg(problems)));
        }
    }

    void theProxySortsEveryParent()
    {
        FakeProcessSource source(150, 5);
        ProcessStore store;
        AppTreeModel model;
        SortProxy proxy;
        proxy.setSourceModel(&model);
        proxy.setKeepTopLevel(true);
        QAbstractItemModelTester tester(&proxy,
                                        QAbstractItemModelTester::FailureReportingMode::QtTest);
        proxy.sortBy(AppTreeModel::CpuColumn, Qt::DescendingOrder);
        for (int tick = 0; tick < 20; ++tick) {
            model.apply(store.apply(source.next()));
            openParents(proxy);
            proxy.resort();
            QVERIFY2(sortedEverywhere(proxy), qPrintable(QStringLiteral("tick %1").arg(tick)));
        }
        // The groups keep their order whatever the sort
        QCOMPARE(proxy.data(proxy.index(0, 0), AppTreeModel::GroupRole).toInt(), 0);
        QCOMPARE(proxy.data(proxy.index(2, 0), AppTreeModel::GroupRole).toInt(), 2);
        proxy.sortBy(AppTreeModel::NameColumn, Qt::AscendingOrder);
        const QModelIndex background = proxy.index(1, 0);
        QStringList names;
        for (int r = 0; r < proxy.rowCount(background); ++r)
            names << proxy.data(proxy.index(r, 0, background)).toString().toCaseFolded();
        QVERIFY(std::is_sorted(names.begin(), names.end()));
        proxy.sortBy(AppTreeModel::PidColumn, Qt::DescendingOrder);
        QVERIFY(sortedEverywhere(proxy));
    }

    void theProxyEmitsLayoutChangedOnlyWhenTheOrderChanged()
    {
        ProcessStore store;
        AppTreeModel model;
        SortProxy proxy;
        proxy.setSourceModel(&model);
        proxy.setKeepTopLevel(true);
        proxy.sortBy(AppTreeModel::CpuColumn, Qt::DescendingOrder);
        ProcessValues low;
        low.cpu = 1;
        ProcessValues high;
        high.cpu = 9;
        model.apply(store.apply(sampleOf({process(0, 1, QStringLiteral("a"), ProcessGroup::System),
                                          process(1, 2, QStringLiteral("b"), ProcessGroup::System)},
                                         {}, {high, low})));
        const QModelIndex system = proxy.index(2, 0);
        QCOMPARE(pidsBelow(proxy, system), QList<int>({1, 2}));
        proxy.resort();
        QSignalSpy layout(&proxy, &QAbstractItemModel::layoutChanged);

        // Values change, the order does not
        ProcessValues high2 = high;
        high2.cpu = 8;
        model.apply(store.apply(sampleOf({}, {}, {high2, low})));
        proxy.resort();
        QCOMPARE(layout.count(), 0);

        // Now the second overtakes the first
        ProcessValues top = low;
        top.cpu = 50;
        QPersistentModelIndex first(proxy.index(0, 0, system));
        model.apply(store.apply(sampleOf({}, {}, {high2, top})));
        proxy.resort();
        QCOMPARE(layout.count(), 1);
        QCOMPARE(pidsBelow(proxy, system), QList<int>({2, 1}));
        // The persistent index followed its row
        QCOMPARE(first.row(), 1);
        QCOMPARE(proxy.data(QModelIndex(first), AppTreeModel::PidRole).toInt(), 1);
    }

    void holdKeepsEveryRowWhereItIs()
    {
        FakeProcessSource source(120, 9);
        ProcessStore store;
        AppTreeModel model;
        SortProxy proxy;
        proxy.setSourceModel(&model);
        proxy.setKeepTopLevel(true);
        QAbstractItemModelTester tester(&proxy,
                                        QAbstractItemModelTester::FailureReportingMode::QtTest);
        proxy.sortBy(AppTreeModel::CpuColumn, Qt::DescendingOrder);
        model.apply(store.apply(source.next()));
        openParents(proxy);
        proxy.resort();
        const QModelIndex background = proxy.index(1, 0);
        const QList<int> before = pidsBelow(proxy, background);

        proxy.setHold(true);
        QSignalSpy layout(&proxy, &QAbstractItemModel::layoutChanged);
        for (int tick = 0; tick < 15; ++tick) {
            model.apply(store.apply(source.next()));
            openParents(proxy);
            proxy.resort();
            QCoreApplication::processEvents();
        }
        QCOMPARE(layout.count(), 0);
        // Rows that survived keep their relative order; the ones born meanwhile follow them
        const QList<int> held = pidsBelow(proxy, background);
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
        QVERIFY(held.size() > survivors.size());

        // Letting go sorts at once
        proxy.setHold(false);
        QVERIFY(sortedEverywhere(proxy));
        QVERIFY(layout.count() >= 1);
    }

    void proxyPersistentIndexesSurviveRemovalAndInsertionWithHoldOn()
    {
        FakeProcessSource source(200, 11);
        ProcessStore store;
        AppTreeModel model;
        SortProxy proxy;
        proxy.setSourceModel(&model);
        proxy.setKeepTopLevel(true);
        proxy.sortBy(AppTreeModel::CpuColumn, Qt::DescendingOrder);
        model.apply(store.apply(source.next()));
        openParents(proxy);
        proxy.resort();
        proxy.setHold(true);
        struct Kept {
            quint32 slot = 0;
            qint32 pid = 0;
            QPersistentModelIndex index;
        };
        QList<Kept> kept;
        for (quint32 slot = 0; slot < store.slotCount(); slot += 3) {
            if (store.isLive(slot))
                kept.append({slot, store.process(slot).pid,
                             QPersistentModelIndex(proxy.mapFromSource(model.indexOfSlot(slot)))});
        }
        QVERIFY(kept.size() > 20);
        for (int tick = 0; tick < 40; ++tick) {
            model.apply(store.apply(source.next()));
            openParents(proxy);
            proxy.resort();
            for (const Kept &item : kept) {
                const bool alive =
                    store.isLive(item.slot) && store.process(item.slot).pid == item.pid;
                if (alive) {
                    QVERIFY2(item.index.isValid(), "a live row lost its persistent index");
                    QCOMPARE(proxy.data(QModelIndex(item.index), AppTreeModel::PidRole).toInt(),
                             item.pid);
                    QCOMPARE(proxy.mapToSource(QModelIndex(item.index)),
                             model.indexOfSlot(item.slot));
                } else {
                    QVERIFY2(!item.index.isValid(), "a dead row kept its persistent index");
                }
            }
        }
    }

    void anAppThatLosesItsLastProcessAndGainsOneInTheSameUpdateKeepsItsRow()
    {
        ProcessStore store;
        AppTreeModel model;
        ProcessValues zero;
        model.apply(store.apply(sampleOf(
            {process(0, 10, QStringLiteral("a"), ProcessGroup::Apps, QStringLiteral("App"))}, {},
            {zero})));
        const QPersistentModelIndex app(model.index(0, 0, model.index(0, 0)));
        QVERIFY(app.isValid());
        // The only process goes and another joins the app in one sample
        model.apply(store.apply(sampleOf(
            {process(1, 11, QStringLiteral("b"), ProcessGroup::Apps, QStringLiteral("App"))}, {0},
            {zero, zero})));
        QVERIFY2(app.isValid(), "the app row was removed and made again");
        QCOMPARE(model.rowCount(QModelIndex(app)), 1);
        QCOMPARE(treeProblems(model, store), QString());
        // A slot still live that an added process takes counts as a removal and an insertion
        model.apply(store.apply(sampleOf(
            {process(1, 12, QStringLiteral("c"), ProcessGroup::Apps, QStringLiteral("App"))}, {},
            {zero, zero})));
        QCOMPARE(model.processCount(), 1);
        QCOMPARE(model.data(model.indexOfSlot(1), AppTreeModel::PidRole).toInt(), 12);
        QCOMPARE(treeProblems(model, store), QString());
    }

    void aSlotBeyondTheBoundIsIgnored()
    {
        ProcessStore store;
        AppTreeModel model;
        ProcessValues zero;
        const ProcessUpdate update = store.apply(
            sampleOf({process(ProcessStore::MaxSlots, 1, QStringLiteral("a"), ProcessGroup::System),
                      process(0xffffffff, 2, QStringLiteral("b"), ProcessGroup::System),
                      process(3, 3, QStringLiteral("c"), ProcessGroup::System)},
                     {0xffffffff}, {zero}));
        QCOMPARE(update.inserted.size(), 1u);
        model.apply(update);
        QCOMPARE(model.processCount(), 1);
        QCOMPARE(treeProblems(model, store), QString());
    }

    void applyPlusSortStaysUnderTwoMillisecondsAtAThousandRows_data()
    {
        QTest::addColumn<int>("processes");
        QTest::addColumn<bool>("allValuesChange");
        QTest::addColumn<int>("limitMicroseconds");
        QTest::newRow("1000 rows, a tenth of them change") << 1000 << false << 2000;
        QTest::newRow("1000 rows, every value changes") << 1000 << true << 2000;
        QTest::newRow("5000 rows, a tenth of them change") << 5000 << false << 0;
    }

    void applyPlusSortStaysUnderTwoMillisecondsAtAThousandRows()
    {
        QFETCH(int, processes);
        QFETCH(bool, allValuesChange);
        QFETCH(int, limitMicroseconds);
        const Timings timings =
            timeTicks(processes, benchRounds() / (processes > 1000 ? 3 : 1), allValuesChange);
        qInfo("apply plus sort, %d rows%s: median %.0f us, p95 %.0f us, worst %.0f us", processes,
              allValuesChange ? ", all values change" : "", timings.median, timings.p95,
              timings.worst);
        QTest::setBenchmarkResult(timings.median / 1000, QTest::WalltimeMilliseconds);
        // Held to the limit only with KENSA_BENCH_ENFORCE set, since a build that is not optimized or a shared runner says nothing about it; a limit of 0 only reports
        if (qEnvironmentVariableIsSet("KENSA_BENCH_ENFORCE") && limitMicroseconds > 0)
            QVERIFY2(timings.median < limitMicroseconds * timeoutScale(),
                     qPrintable(QStringLiteral("median %1 us").arg(timings.median)));
    }
};

QTEST_GUILESS_MAIN(TestModels)
#include "test_models.moc"
