// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/SortProxy.h"

#include <algorithm>
#include <numeric>

namespace {
quintptr keyOf(const QModelIndex &sourceParent)
{
    return sourceParent.isValid() ? sourceParent.internalId() : 0;
}
} // namespace

SortProxy::SortProxy(QObject *parent) : QAbstractProxyModel(parent) {}

SortProxy::~SortProxy() = default;

void SortProxy::setSortColumn(int column)
{
    if (column == m_column)
        return;
    m_column = column;
    Q_EMIT sortChanged();
    resort(true);
}

void SortProxy::setSortOrder(Qt::SortOrder order)
{
    if (order == m_order)
        return;
    m_order = order;
    Q_EMIT sortChanged();
    resort(true);
}

void SortProxy::sortBy(int column, Qt::SortOrder order)
{
    const bool changed = column != m_column || order != m_order;
    m_column = column;
    m_order = order;
    if (changed)
        Q_EMIT sortChanged();
    resort(true);
}

void SortProxy::setKeepTopLevel(bool keep)
{
    if (keep == m_keepTopLevel)
        return;
    m_keepTopLevel = keep;
    Q_EMIT sortChanged();
    resort(true);
}

void SortProxy::setHold(bool hold)
{
    if (hold == m_hold)
        return;
    m_hold = hold;
    Q_EMIT holdChanged();
    if (!hold && m_dirty)
        resort();
}

void SortProxy::setSourceModel(QAbstractItemModel *source)
{
    if (source == sourceModel())
        return;
    beginResetModel();
    if (sourceModel())
        disconnect(sourceModel(), nullptr, this, nullptr);
    m_orders.clear();
    QAbstractProxyModel::setSourceModel(source);
    if (source)
        connectSource();
    endResetModel();
}

void SortProxy::connectSource()
{
    const QAbstractItemModel *source = sourceModel();
    connect(source, &QAbstractItemModel::rowsInserted, this, &SortProxy::onRowsInserted);
    connect(source, &QAbstractItemModel::rowsAboutToBeRemoved, this,
            &SortProxy::onRowsAboutToBeRemoved);
    connect(source, &QAbstractItemModel::rowsRemoved, this, &SortProxy::onRowsRemoved);
    connect(source, &QAbstractItemModel::dataChanged, this, &SortProxy::onDataChanged);
    // A source that resets or lays itself out again invalidates every order: start over
    const auto begin = [this] { beginResetModel(); };
    const auto end = [this] {
        m_orders.clear();
        endResetModel();
    };
    connect(source, &QAbstractItemModel::modelAboutToBeReset, this, begin);
    connect(source, &QAbstractItemModel::modelReset, this, end);
    connect(source, &QAbstractItemModel::layoutAboutToBeChanged, this, begin);
    connect(source, &QAbstractItemModel::layoutChanged, this, end);
}

QModelIndex SortProxy::sourceParentOf(const Order *order) const
{
    return order->top ? QModelIndex() : QModelIndex(order->source);
}

// Source rows that have no proxy row yet, or no longer, map to -1
void SortProxy::rebuildInverse(Order &order, size_t sourceRows)
{
    order.fromSource.assign(sourceRows, -1);
    for (size_t row = 0; row < order.toSource.size(); ++row)
        order.fromSource[static_cast<size_t>(order.toSource[row])] = static_cast<int>(row);
}

std::vector<int> SortProxy::sortedOrder(const Order &order) const
{
    std::vector<int> sorted = order.toSource;
    const size_t count = sorted.size();
    if (count < 2 || (order.top && m_keepTopLevel) || m_column < 0
        || m_column >= sourceModel()->columnCount())
        return sorted;
    const QModelIndex parent = sourceParentOf(&order);
    const bool descending = m_order == Qt::DescendingOrder;
    // Keys by source row, read once: a number or a case-folded string, whichever the column holds
    std::vector<double> numbers;
    std::vector<QString> strings;
    for (size_t row = 0; row < count; ++row) {
        const QVariant key =
            sourceModel()->data(sourceModel()->index(static_cast<int>(row), m_column, parent));
        if (key.typeId() == QMetaType::QString) {
            strings.resize(count);
            strings[row] = key.toString().toCaseFolded();
        } else {
            numbers.resize(count);
            numbers[row] = key.toDouble();
        }
    }
    // Rows that compare equal keep the order they had, so that a tie never makes a row jump
    if (!strings.empty()) {
        std::stable_sort(sorted.begin(), sorted.end(), [&](int a, int b) {
            return descending ? strings[b] < strings[a] : strings[a] < strings[b];
        });
    } else {
        std::stable_sort(sorted.begin(), sorted.end(), [&](int a, int b) {
            return descending ? numbers[b] < numbers[a] : numbers[a] < numbers[b];
        });
    }
    return sorted;
}

SortProxy::Order *SortProxy::orderFor(const QModelIndex &sourceParent) const
{
    const auto found = m_orders.find(keyOf(sourceParent));
    if (found != m_orders.end())
        return &found->second;
    // An order never outlives the orders above it, so that removing a subtree finds all of them
    if (sourceParent.isValid())
        orderFor(sourceParent.parent());
    Order &order = m_orders[keyOf(sourceParent)];
    order.top = !sourceParent.isValid();
    if (!order.top)
        order.source = sourceParent.siblingAtColumn(0);
    order.toSource.resize(static_cast<size_t>(sourceModel()->rowCount(sourceParent)));
    std::iota(order.toSource.begin(), order.toSource.end(), 0);
    order.toSource = sortedOrder(order);
    rebuildInverse(order, order.toSource.size());
    return &order;
}

QModelIndex SortProxy::mapToSource(const QModelIndex &proxyIndex) const
{
    if (!proxyIndex.isValid() || !sourceModel())
        return {};
    const auto *order = static_cast<const Order *>(proxyIndex.internalPointer());
    return sourceModel()->index(order->toSource[static_cast<size_t>(proxyIndex.row())],
                                proxyIndex.column(), sourceParentOf(order));
}

QModelIndex SortProxy::mapFromSource(const QModelIndex &sourceIndex) const
{
    if (!sourceIndex.isValid() || !sourceModel())
        return {};
    Order *order = orderFor(sourceIndex.parent());
    return createIndex(order->fromSource[static_cast<size_t>(sourceIndex.row())],
                       sourceIndex.column(), order);
}

QModelIndex SortProxy::proxyParent(const Order *order) const
{
    return order->top ? QModelIndex() : mapFromSource(QModelIndex(order->source));
}

QModelIndex SortProxy::index(int row, int column, const QModelIndex &parent) const
{
    if (!sourceModel() || !hasIndex(row, column, parent))
        return {};
    return createIndex(row, column, orderFor(mapToSource(parent)));
}

QModelIndex SortProxy::parent(const QModelIndex &child) const
{
    if (!child.isValid())
        return {};
    return proxyParent(static_cast<const Order *>(child.internalPointer()));
}

QModelIndex SortProxy::sibling(int row, int column, const QModelIndex &index) const
{
    return this->index(row, column, parent(index));
}

int SortProxy::rowCount(const QModelIndex &parent) const
{
    if (!sourceModel() || parent.column() > 0)
        return 0;
    return static_cast<int>(orderFor(mapToSource(parent))->toSource.size());
}

int SortProxy::columnCount(const QModelIndex &parent) const
{
    return sourceModel() ? sourceModel()->columnCount(mapToSource(parent)) : 0;
}

void SortProxy::scheduleSort()
{
    m_dirty = true;
    if (m_scheduled)
        return;
    m_scheduled = true;
    QMetaObject::invokeMethod(this, &SortProxy::flush, Qt::QueuedConnection);
}

void SortProxy::flush()
{
    m_scheduled = false;
    if (m_dirty)
        resort();
}

void SortProxy::resort(bool force)
{
    if (!sourceModel() || (m_hold && !force))
        return;
    m_dirty = false;
    std::vector<std::pair<Order *, std::vector<int>>> moved;
    for (auto &[key, order] : m_orders) {
        std::vector<int> sorted = sortedOrder(order);
        if (sorted != order.toSource)
            moved.emplace_back(&order, std::move(sorted));
    }
    if (moved.empty())
        return;

    Q_EMIT layoutAboutToBeChanged({}, QAbstractItemModel::VerticalSortHint);
    // A persistent index follows its source row to the row that row now has
    const QModelIndexList before = persistentIndexList();
    std::vector<int> sourceRows(static_cast<size_t>(before.size()));
    for (qsizetype i = 0; i < before.size(); ++i) {
        const auto *order = static_cast<const Order *>(before[i].internalPointer());
        sourceRows[static_cast<size_t>(i)] = order->toSource[static_cast<size_t>(before[i].row())];
    }
    for (auto &[order, sorted] : moved) {
        order->toSource = std::move(sorted);
        rebuildInverse(*order, order->toSource.size());
    }
    QModelIndexList after;
    after.reserve(before.size());
    for (qsizetype i = 0; i < before.size(); ++i) {
        auto *order = static_cast<Order *>(before[i].internalPointer());
        after << createIndex(
            order->fromSource[static_cast<size_t>(sourceRows[static_cast<size_t>(i)])],
            before[i].column(), order);
    }
    changePersistentIndexList(before, after);
    ++m_layoutChanges;
    Q_EMIT layoutChanged({}, QAbstractItemModel::VerticalSortHint);
}

void SortProxy::onRowsInserted(const QModelIndex &parent, int first, int last)
{
    const auto found = m_orders.find(keyOf(parent));
    if (found == m_orders.end())
        return;
    Order &order = found->second;
    const int count = last - first + 1;
    const int old = static_cast<int>(order.toSource.size());
    for (int &row : order.toSource) {
        if (row >= first)
            row += count;
    }
    // New rows join at the end of their parent; the next sort puts them in place unless the order is held
    rebuildInverse(order, static_cast<size_t>(old + count));
    beginInsertRows(proxyParent(&order), old, old + count - 1);
    for (int row = first; row <= last; ++row)
        order.toSource.push_back(row);
    rebuildInverse(order, order.toSource.size());
    endInsertRows();
    scheduleSort();
}

void SortProxy::eraseOrders(const QModelIndex &sourceParent)
{
    const auto found = m_orders.find(keyOf(sourceParent));
    if (found == m_orders.end())
        return;
    for (int row = 0; row < sourceModel()->rowCount(sourceParent); ++row)
        eraseOrders(sourceModel()->index(row, 0, sourceParent));
    m_orders.erase(found);
}

void SortProxy::onRowsAboutToBeRemoved(const QModelIndex &parent, int first, int last)
{
    const auto found = m_orders.find(keyOf(parent));
    if (found == m_orders.end())
        return;
    Order &order = found->second;
    const size_t sourceRows = order.fromSource.size();
    std::vector<int> rows;
    for (int row = first; row <= last; ++row)
        rows.push_back(order.fromSource[static_cast<size_t>(row)]);
    std::sort(rows.begin(), rows.end(), std::greater<>());
    // The removed rows are not next to each other in proxy order: remove them run by run, from the last to the first
    const QModelIndex proxyOfParent = proxyParent(&order);
    size_t start = 0;
    while (start < rows.size()) {
        size_t end = start;
        while (end + 1 < rows.size() && rows[end + 1] == rows[end] - 1)
            ++end;
        beginRemoveRows(proxyOfParent, rows[end], rows[start]);
        order.toSource.erase(order.toSource.begin() + rows[end],
                             order.toSource.begin() + rows[start] + 1);
        // The source still has its rows: the inverse keeps their numbers
        rebuildInverse(order, sourceRows);
        endRemoveRows();
        start = end + 1;
    }
    // The source rows are still there to walk, and so are the orders of what lay below them
    for (int row = first; row <= last; ++row)
        eraseOrders(sourceModel()->index(row, 0, parent));
}

void SortProxy::onRowsRemoved(const QModelIndex &parent, int first, int last)
{
    const auto found = m_orders.find(keyOf(parent));
    if (found == m_orders.end())
        return;
    Order &order = found->second;
    const int count = last - first + 1;
    for (int &row : order.toSource) {
        if (row > last)
            row -= count;
    }
    rebuildInverse(order, order.toSource.size());
}

void SortProxy::onDataChanged(const QModelIndex &topLeft, const QModelIndex &bottomRight,
                              const QList<int> &roles)
{
    if (!topLeft.isValid())
        return;
    const auto found = m_orders.find(keyOf(topLeft.parent()));
    if (found == m_orders.end())
        return;
    Order &order = found->second;
    std::vector<int> rows;
    for (int row = topLeft.row(); row <= bottomRight.row(); ++row)
        rows.push_back(order.fromSource[static_cast<size_t>(row)]);
    std::sort(rows.begin(), rows.end());
    size_t start = 0;
    while (start < rows.size()) {
        size_t end = start;
        while (end + 1 < rows.size() && rows[end + 1] == rows[end] + 1)
            ++end;
        Q_EMIT dataChanged(createIndex(rows[start], topLeft.column(), &order),
                           createIndex(rows[end], bottomRight.column(), &order), roles);
        start = end + 1;
    }
    scheduleSort();
}
