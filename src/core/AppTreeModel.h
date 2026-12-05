// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/ProcessStore.h"

#include <QAbstractItemModel>
#include <QHash>
#include <QtQml/qqmlregistration.h>

#include <memory>
#include <unordered_map>
#include <vector>

// The tree of the Processes page for a QML TreeView: three group rows (Apps, Background processes, System processes), under Apps one row per app, under every app and group the processes. The rows carry their slot as identity, so persistent indexes, selection and expansion survive every update, and an update inserts or removes runs of rows and emits dataChanged for runs of changed rows, never a reset
class AppTreeModel : public QAbstractItemModel {
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(int processCount READ processCount NOTIFY processCountChanged)

  public:
    enum Column { NameColumn, PidColumn, CpuColumn, MemoryColumn, DiskColumn, ColumnCount };
    Q_ENUM(Column)

    enum Kind { GroupRow, AppRow, ProcessRow };
    Q_ENUM(Kind)

    enum Role {
        KindRole = Qt::UserRole + 1,
        // ProcessGroup of the row
        GroupRole,
        PidRole,
        CpuRole,
        MemoryRole,
        DiskRole,
        // Child rows of a group or an app
        ProcessCountRole,
    };
    Q_ENUM(Role)

    explicit AppTreeModel(QObject *parent = nullptr);
    ~AppTreeModel() override;

    // Applies one update, in one go: removals, then insertions, then values
    void apply(const ProcessUpdate &update);

    // The row of a live slot; invalid for a slot that is not in the tree
    QModelIndex indexOfSlot(quint32 slot) const;
    int processCount() const { return m_processes; }

    QModelIndex index(int row, int column, const QModelIndex &parent = {}) const override;
    QModelIndex parent(const QModelIndex &child) const override;
    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    bool hasChildren(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

  Q_SIGNALS:
    void processCountChanged();

  private:
    struct Node {
        Kind kind = ProcessRow;
        Node *parent = nullptr;
        int row = 0;
        // The group of a group row and of every row below it
        ProcessGroup group = ProcessGroup::System;
        quint32 slot = 0;
        // What a process row shows, and the sums of what a group or app row shows
        qint32 pid = 0;
        QString name;
        ProcessValues values;
        std::vector<std::unique_ptr<Node>> children;
    };

    Node *nodeOf(const QModelIndex &index) const;
    QModelIndex indexOf(const Node *node, int column = 0) const;
    void removeRows(Node *parent, int first, int last);
    void insertRows(Node *parent, std::vector<std::unique_ptr<Node>> &&rows);
    void forgetSlots(const Node *node);
    void emitValueRuns(Node *parent, const std::vector<std::pair<int, quint8>> &rows);
    void updateSums();

    std::unique_ptr<Node> m_root;
    std::vector<Node *> m_groups;
    std::vector<Node *> m_nodeBySlot;
    QHash<QString, Node *> m_apps;
    int m_processes = 0;
};
