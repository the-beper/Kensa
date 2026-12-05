// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QAbstractProxyModel>
#include <QPersistentModelIndex>
#include <QtQml/qqmlregistration.h>

#include <unordered_map>
#include <vector>

// Sorts the children of every parent of a tree model by an index vector, once per update: it emits layoutChanged only when an order changed, and while the pointer is over the list (hold) it keeps every order, so that no row moves under the cursor; rows born meanwhile join at the end of their parent and rows that die disappear. QSortFilterProxyModel's dynamic sort is not used because it moves rows on every dataChanged
// The source gives each row a unique internal id, and its DisplayRole in the sort column is the sort key: a string or a number
class SortProxy : public QAbstractProxyModel {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(int sortColumn READ sortColumn WRITE setSortColumn NOTIFY sortChanged)
    Q_PROPERTY(Qt::SortOrder sortOrder READ sortOrder WRITE setSortOrder NOTIFY sortChanged)
    Q_PROPERTY(bool hold READ hold WRITE setHold NOTIFY holdChanged)
    // True when the rows of the top level (the group rows of AppTreeModel) keep the source order
    Q_PROPERTY(bool keepTopLevel READ keepTopLevel WRITE setKeepTopLevel NOTIFY sortChanged)

  public:
    explicit SortProxy(QObject *parent = nullptr);
    ~SortProxy() override;

    int sortColumn() const { return m_column; }
    void setSortColumn(int column);
    Qt::SortOrder sortOrder() const { return m_order; }
    void setSortOrder(Qt::SortOrder order);
    Q_INVOKABLE void sortBy(int column, Qt::SortOrder order);
    bool hold() const { return m_hold; }
    void setHold(bool hold);
    bool keepTopLevel() const { return m_keepTopLevel; }
    void setKeepTopLevel(bool keep);

    // Sorts now, unless the order is held and force is false; layoutChanged follows only if a row moved. A change of the source schedules a sort by itself for the end of the event loop turn, so a benchmark or a test calls this to be exact
    void resort(bool force = false);
    // Layout changes this proxy emitted, for tests
    int layoutChangeCount() const { return m_layoutChanges; }

    void setSourceModel(QAbstractItemModel *sourceModel) override;
    QModelIndex mapToSource(const QModelIndex &proxyIndex) const override;
    QModelIndex mapFromSource(const QModelIndex &sourceIndex) const override;
    QModelIndex index(int row, int column, const QModelIndex &parent = {}) const override;
    QModelIndex parent(const QModelIndex &child) const override;
    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    // The default maps through the source with this proxy's row numbers
    QModelIndex sibling(int row, int column, const QModelIndex &index) const override;

  Q_SIGNALS:
    void sortChanged();
    void holdChanged();

  private:
    // The children of one source parent: proxy row to source row and back
    struct Order {
        QPersistentModelIndex source;
        bool top = false;
        std::vector<int> toSource;
        std::vector<int> fromSource;
    };

    Order *orderFor(const QModelIndex &sourceParent) const;
    QModelIndex sourceParentOf(const Order *order) const;
    std::vector<int> sortedOrder(const Order &order) const;
    void scheduleSort();
    void flush();
    void eraseOrders(const QModelIndex &sourceParent);
    QModelIndex proxyParent(const Order *order) const;
    static void rebuildInverse(Order &order, size_t sourceRows);
    void connectSource();
    void onRowsInserted(const QModelIndex &parent, int first, int last);
    void onRowsAboutToBeRemoved(const QModelIndex &parent, int first, int last);
    void onRowsRemoved(const QModelIndex &parent, int first, int last);
    void onDataChanged(const QModelIndex &topLeft, const QModelIndex &bottomRight,
                       const QList<int> &roles);

    mutable std::unordered_map<quintptr, Order> m_orders;
    int m_column = 0;
    Qt::SortOrder m_order = Qt::AscendingOrder;
    bool m_hold = false;
    bool m_keepTopLevel = false;
    bool m_dirty = false;
    bool m_scheduled = false;
    int m_layoutChanges = 0;
};
