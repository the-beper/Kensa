// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "core/AppTreeModel.h"

#include <algorithm>
#include <set>

namespace {
// The columns and roles a changed value touches
struct ValueColumns {
    int first = AppTreeModel::ColumnCount;
    int last = 0;
    QList<int> roles;
};

ValueColumns columnsOf(quint8 mask)
{
    ValueColumns columns;
    const auto add = [&](quint8 bit, int column, int role) {
        if (!(mask & bit))
            return;
        columns.first = std::min(columns.first, column);
        columns.last = std::max(columns.last, column);
        columns.roles << role;
    };
    add(CpuChanged, AppTreeModel::CpuColumn, AppTreeModel::CpuRole);
    add(MemoryChanged, AppTreeModel::MemoryColumn, AppTreeModel::MemoryRole);
    add(DiskChanged, AppTreeModel::DiskColumn, AppTreeModel::DiskRole);
    columns.roles << Qt::DisplayRole;
    return columns;
}

quint8 changedBits(const ProcessValues &before, const ProcessValues &after)
{
    quint8 mask = 0;
    if (before.cpu != after.cpu)
        mask |= CpuChanged;
    if (before.memory != after.memory)
        mask |= MemoryChanged;
    if (before.disk != after.disk)
        mask |= DiskChanged;
    return mask;
}
} // namespace

AppTreeModel::AppTreeModel(QObject *parent)
    : QAbstractItemModel(parent), m_root(std::make_unique<Node>())
{
    m_root->kind = GroupRow;
    for (const ProcessGroup group :
         {ProcessGroup::Apps, ProcessGroup::Background, ProcessGroup::System}) {
        auto node = std::make_unique<Node>();
        node->kind = GroupRow;
        node->group = group;
        node->parent = m_root.get();
        node->row = static_cast<int>(m_root->children.size());
        m_groups.push_back(node.get());
        m_root->children.push_back(std::move(node));
    }
}

AppTreeModel::~AppTreeModel() = default;

AppTreeModel::Node *AppTreeModel::nodeOf(const QModelIndex &index) const
{
    return index.isValid() ? static_cast<Node *>(index.internalPointer()) : m_root.get();
}

QModelIndex AppTreeModel::indexOf(const Node *node, int column) const
{
    if (!node || node == m_root.get())
        return {};
    return createIndex(node->row, column, const_cast<Node *>(node));
}

QModelIndex AppTreeModel::indexOfSlot(quint32 slot) const
{
    return slot < m_nodeBySlot.size() ? indexOf(m_nodeBySlot[slot]) : QModelIndex();
}

QModelIndex AppTreeModel::index(int row, int column, const QModelIndex &parent) const
{
    if (!hasIndex(row, column, parent))
        return {};
    return createIndex(row, column, nodeOf(parent)->children[row].get());
}

QModelIndex AppTreeModel::parent(const QModelIndex &child) const
{
    const Node *parent = nodeOf(child)->parent;
    return indexOf(parent);
}

int AppTreeModel::rowCount(const QModelIndex &parent) const
{
    if (parent.column() > 0)
        return 0;
    return static_cast<int>(nodeOf(parent)->children.size());
}

int AppTreeModel::columnCount(const QModelIndex &) const
{
    return ColumnCount;
}

bool AppTreeModel::hasChildren(const QModelIndex &parent) const
{
    return parent.column() <= 0 && !nodeOf(parent)->children.empty();
}

QVariant AppTreeModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid())
        return {};
    const Node *node = nodeOf(index);
    const bool process = node->kind == ProcessRow;
    switch (role) {
    case Qt::DisplayRole:
        switch (index.column()) {
        case NameColumn:
            return node->name;
        case PidColumn:
            return process ? QVariant(node->pid) : QVariant();
        case CpuColumn:
            return node->values.cpu;
        case MemoryColumn:
            return QVariant::fromValue(node->values.memory);
        case DiskColumn:
            return node->values.disk;
        }
        return {};
    case KindRole:
        return node->kind;
    case GroupRole:
        return static_cast<int>(node->group);
    case PidRole:
        return node->pid;
    case CpuRole:
        return node->values.cpu;
    case MemoryRole:
        return QVariant::fromValue(node->values.memory);
    case DiskRole:
        return node->values.disk;
    case ProcessCountRole:
        return static_cast<int>(node->children.size());
    }
    return {};
}

QHash<int, QByteArray> AppTreeModel::roleNames() const
{
    return {
        {Qt::DisplayRole, "display"},
        {KindRole, "kind"},
        {GroupRole, "group"},
        {PidRole, "pid"},
        {CpuRole, "cpu"},
        {MemoryRole, "memory"},
        {DiskRole, "disk"},
        {ProcessCountRole, "processCount"},
    };
}

void AppTreeModel::forgetSlots(const Node *node)
{
    if (node->kind == ProcessRow) {
        m_nodeBySlot[node->slot] = nullptr;
        --m_processes;
    } else if (node->kind == AppRow) {
        m_apps.remove(node->name);
    }
    for (const auto &child : node->children)
        forgetSlots(child.get());
}

void AppTreeModel::removeRows(Node *parent, int first, int last)
{
    beginRemoveRows(indexOf(parent), first, last);
    for (int row = first; row <= last; ++row)
        forgetSlots(parent->children[row].get());
    parent->children.erase(parent->children.begin() + first, parent->children.begin() + last + 1);
    for (size_t row = first; row < parent->children.size(); ++row)
        parent->children[row]->row = static_cast<int>(row);
    endRemoveRows();
}

void AppTreeModel::insertRows(Node *parent, std::vector<std::unique_ptr<Node>> &&rows)
{
    const int first = static_cast<int>(parent->children.size());
    beginInsertRows(indexOf(parent), first, first + static_cast<int>(rows.size()) - 1);
    for (auto &row : rows) {
        row->parent = parent;
        row->row = static_cast<int>(parent->children.size());
        parent->children.push_back(std::move(row));
    }
    endInsertRows();
}

void AppTreeModel::emitValueRuns(Node *parent, const std::vector<std::pair<int, quint8>> &rows)
{
    // rows are ascending; a run is rows that follow each other, and it reports the union of their changes
    size_t start = 0;
    while (start < rows.size()) {
        size_t end = start;
        quint8 mask = rows[start].second;
        while (end + 1 < rows.size() && rows[end + 1].first == rows[end].first + 1)
            mask |= rows[++end].second;
        const ValueColumns columns = columnsOf(mask);
        Q_EMIT dataChanged(
            createIndex(rows[start].first, columns.first,
                        parent->children[rows[start].first].get()),
            createIndex(rows[end].first, columns.last, parent->children[rows[end].first].get()),
            columns.roles);
        start = end + 1;
    }
}

void AppTreeModel::updateSums()
{
    // Sums of the apps first, so that the group rows add up the new ones
    std::vector<std::pair<int, quint8>> changedApps;
    const auto sumOf = [](const Node *node) {
        ProcessValues sum;
        double cpu = 0;
        for (const auto &child : node->children) {
            cpu += child->values.cpu;
            sum.memory += child->values.memory;
            sum.disk += child->values.disk;
        }
        sum.cpu = static_cast<float>(cpu);
        return sum;
    };
    Node *apps = m_groups[static_cast<size_t>(ProcessGroup::Apps)];
    for (const auto &app : apps->children) {
        const ProcessValues sum = sumOf(app.get());
        if (const quint8 mask = changedBits(app->values, sum)) {
            app->values = sum;
            changedApps.emplace_back(app->row, mask);
        }
    }
    emitValueRuns(apps, changedApps);

    std::vector<std::pair<int, quint8>> changedGroups;
    for (Node *group : m_groups) {
        const ProcessValues sum = sumOf(group);
        if (const quint8 mask = changedBits(group->values, sum)) {
            group->values = sum;
            changedGroups.emplace_back(group->row, mask);
        }
    }
    emitValueRuns(m_root.get(), changedGroups);
}

void AppTreeModel::apply(const ProcessUpdate &update)
{
    const int before = m_processes;
    // Slots to remove: the ones the update lists, and the ones it inserts a process into while they are still in the tree
    std::vector<quint32> removed = update.removed;
    std::set<QString> receiving;
    for (const ProcessUpdate::Inserted &item : update.inserted) {
        const quint32 slot = item.process.slot;
        if (slot < m_nodeBySlot.size() && m_nodeBySlot[slot])
            removed.push_back(slot);
        if (item.process.group == ProcessGroup::Apps)
            receiving.insert(item.process.app);
    }
    std::sort(removed.begin(), removed.end());
    removed.erase(std::unique(removed.begin(), removed.end()), removed.end());

    // Removals. An app that loses all its processes goes as one row of its group, unless the update gives it new ones
    if (!removed.empty()) {
        std::unordered_map<Node *, std::vector<Node *>> byParent;
        for (const quint32 slot : removed) {
            if (Node *node = slot < m_nodeBySlot.size() ? m_nodeBySlot[slot] : nullptr)
                byParent[node->parent].push_back(node);
        }
        std::vector<Node *> emptied;
        for (const auto &[parent, nodes] : byParent) {
            if (parent->kind == AppRow && nodes.size() == parent->children.size()
                && !receiving.contains(parent->name))
                emptied.push_back(parent);
        }
        for (Node *app : emptied) {
            byParent.erase(app);
            byParent[app->parent].push_back(app);
        }
        for (auto &[parent, nodes] : byParent) {
            std::sort(nodes.begin(), nodes.end(),
                      [](const Node *a, const Node *b) { return a->row > b->row; });
            // From the last run of rows to the first, so that the rows still to remove keep their numbers
            size_t start = 0;
            while (start < nodes.size()) {
                size_t end = start;
                while (end + 1 < nodes.size() && nodes[end + 1]->row == nodes[end]->row - 1)
                    ++end;
                removeRows(parent, nodes[end]->row, nodes[start]->row);
                start = end + 1;
            }
        }
    }

    // Insertions: new processes go below their app or group, new apps into the Apps group, each as one run
    if (!update.inserted.empty()) {
        std::unordered_map<Node *, std::vector<std::unique_ptr<Node>>> pending;
        std::vector<Node *> parents;
        std::vector<std::unique_ptr<Node>> newApps;
        Node *appsGroup = m_groups[static_cast<size_t>(ProcessGroup::Apps)];
        const auto queue = [&](Node *parent, std::unique_ptr<Node> node) {
            auto [it, fresh] = pending.try_emplace(parent);
            if (fresh)
                parents.push_back(parent);
            it->second.push_back(std::move(node));
        };
        for (const ProcessUpdate::Inserted &item : update.inserted) {
            const NewProcess &process = item.process;
            if (process.slot >= ProcessStore::MaxSlots)
                continue;
            if (process.slot >= m_nodeBySlot.size())
                m_nodeBySlot.resize(process.slot + 1, nullptr);
            auto node = std::make_unique<Node>();
            node->kind = ProcessRow;
            node->group = process.group;
            node->slot = process.slot;
            node->pid = process.pid;
            node->name = process.name;
            node->values = item.values;
            m_nodeBySlot[process.slot] = node.get();
            ++m_processes;
            if (process.group != ProcessGroup::Apps) {
                queue(m_groups[static_cast<size_t>(process.group)], std::move(node));
                continue;
            }
            Node *app = m_apps.value(process.app);
            if (app && app->parent == appsGroup) {
                queue(app, std::move(node));
                continue;
            }
            if (!app) {
                auto created = std::make_unique<Node>();
                created->kind = AppRow;
                created->group = ProcessGroup::Apps;
                created->name = process.app;
                app = created.get();
                m_apps.insert(process.app, app);
                newApps.push_back(std::move(created));
            }
            // The app row is not in the tree yet: its first processes join it before it is inserted
            node->parent = app;
            node->row = static_cast<int>(app->children.size());
            app->children.push_back(std::move(node));
        }
        for (Node *parent : parents)
            insertRows(parent, std::move(pending[parent]));
        if (!newApps.empty())
            insertRows(appsGroup, std::move(newApps));
    }

    // Values: one dataChanged per run of rows that follow each other below the same parent
    if (!update.changed.empty()) {
        std::unordered_map<Node *, std::vector<std::pair<int, quint8>>> byParent;
        for (const ProcessUpdate::Changed &item : update.changed) {
            Node *node = item.slot < m_nodeBySlot.size() ? m_nodeBySlot[item.slot] : nullptr;
            if (!node)
                continue;
            node->values = item.values;
            byParent[node->parent].emplace_back(node->row, item.mask);
        }
        for (auto &[parent, rows] : byParent) {
            std::sort(rows.begin(), rows.end());
            emitValueRuns(parent, rows);
        }
    }
    updateSums();
    if (m_processes != before)
        Q_EMIT processCountChanged();
}
