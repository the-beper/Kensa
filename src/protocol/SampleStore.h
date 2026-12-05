// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QByteArrayView>
#include <QHash>

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace kensa {

// The roles of a row that a sample changed, one bit each; the models turn them into the roles of dataChanged
enum ColumnRole : quint16 {
    CpuRole = 1 << 0,
    MemoryRole = 1 << 1,
    SwapRole = 1 << 2,
    IoReadRole = 1 << 3,
    IoWriteRole = 1 << 4,
    ThreadsRole = 1 << 5,
    StateRole = 1 << 6,
    NiceRole = 1 << 7,
    GpuRole = 1 << 8,
};

// One process: the static fields come with its first sample, the values with every sample
struct ProcessRow {
    bool live = false;
    quint32 pid = 0;
    uint64_t startTime = 0;
    quint32 ppid = 0;
    quint32 uid = 0;
    bool kernelThread = false;
    quint32 appSlot = 0;
    QByteArray comm;
    QByteArray cmdline;
    QByteArray exe;
    QByteArray cgroup;
    quint32 cpuPermille = 0;
    uint64_t rssKib = 0;
    uint64_t swapKib = 0;
    uint64_t ioReadBps = 0;
    uint64_t ioWriteBps = 0;
    quint32 threads = 0;
    char state = 0;
    qint32 nice = 0;
    uint64_t gpuEngineNs = 0;

    bool operator==(const ProcessRow &) const = default;
};

struct AppInfo {
    QByteArray appId;
    QByteArray desktopId;
    QByteArray name;
    QByteArray iconName;

    bool operator==(const AppInfo &) const = default;
};

struct SystemCounters {
    quint32 cpuTotalPermille = 0;
    quint32 cpuKernelPermille = 0;
    std::vector<quint32> cpuCorePermille;
    std::vector<quint32> cpuCoreKernelPermille;
    uint64_t memTotalKib = 0;
    uint64_t memFreeKib = 0;
    uint64_t memAvailableKib = 0;
    uint64_t memBuffersKib = 0;
    uint64_t memCachedKib = 0;
    uint64_t memShmemKib = 0;
    uint64_t swapTotalKib = 0;
    uint64_t swapFreeKib = 0;
    quint32 load1Centi = 0;
    quint32 load5Centi = 0;
    quint32 load15Centi = 0;
    quint32 tasksRunning = 0;
    quint32 tasksTotal = 0;

    bool operator==(const SystemCounters &) const = default;
};

// The static fields of a process seen for the first time
struct NewRow {
    quint32 slot = 0;
    quint32 pid = 0;
    uint64_t startTime = 0;
    quint32 ppid = 0;
    quint32 uid = 0;
    bool kernelThread = false;
    quint32 appSlot = 0;
    QByteArray comm;
    QByteArray cmdline;
    QByteArray exe;
    QByteArray cgroup;
};

// The packed columns of a sample, as views of the decoded arrays; a column that is not sent is empty
struct ColumnSpans {
    std::span<const quint32> slot;
    std::span<const quint32> cpuPermille;
    std::span<const uint64_t> rssKib;
    std::span<const uint64_t> swapKib;
    std::span<const uint64_t> ioReadBps;
    std::span<const uint64_t> ioWriteBps;
    std::span<const quint32> threads;
    QByteArrayView state;
    std::span<const qint32> nice;
    std::span<const uint64_t> gpuEngineNs;
};

struct SlotChange {
    quint32 slot = 0;
    quint16 roles = 0;

    bool operator==(const SlotChange &) const = default;
};

struct UserEntry {
    quint32 uid = 0;
    QByteArray name;
};

struct AppEntry {
    quint32 slot = 0;
    AppInfo info;
};

// A decoded sample in the terms of the store, whatever decoder made it; the store moves the text out of the new rows
struct SampleInput {
    uint64_t seq = 0;
    uint64_t monotonicNs = 0;
    quint32 skipped = 0;
    std::optional<SystemCounters> system;
    std::span<UserEntry> users;
    std::span<AppEntry> apps;
    std::span<const quint32> gone;
    std::span<NewRow> news;
    ColumnSpans columns;
};

// What one sample did to the store, in the order the models need it: one update per sample, never one signal per row
struct SampleUpdate {
    uint64_t seq = 0;
    uint64_t monotonicNs = 0;
    quint32 skipped = 0;
    std::vector<quint32> removed;
    std::vector<quint32> inserted;
    std::vector<SlotChange> changed;
};

// The rows of the process table as a vector indexed by slot, and the diff of every sample against it; the helper is a peer, so a sample is checked whole before anything changes
class SampleStore {
  public:
    // Slots are dense integers; a larger one is a protocol error, not a reason to allocate
    static constexpr quint32 MaxSlots = 65536;
    static constexpr size_t MaxUsers = 4096;
    static constexpr size_t MaxApps = 4096;
    // Text beyond these lengths is cut, as the helper cuts it before it sends
    static constexpr qsizetype MaxComm = 64;
    static constexpr qsizetype MaxPath = 4096;
    static constexpr qsizetype MaxCmdline = 32 * 1024;
    static constexpr qsizetype MaxName = 256;
    static constexpr qsizetype MaxAppText = 1024;

    // Applies the sample, or returns false and leaves the store and its last update as they were: a gone for a slot that is not live or listed twice, a new row on a slot that stays live or listed twice, a slot at or beyond MaxSlots or beyond the rows plus the new ones, a column of the wrong length, a state above 127, a column slot that is not live or listed twice, too many users or apps
    bool apply(SampleInput &input);

    const std::vector<ProcessRow> &rows() const { return m_rows; }
    qsizetype liveCount() const { return m_live; }
    const SampleUpdate &update() const { return m_update; }
    const SystemCounters &system() const { return m_system; }
    const QHash<quint32, QByteArray> &users() const { return m_users; }
    const QHash<quint32, AppInfo> &apps() const { return m_apps; }

  private:
    std::vector<ProcessRow> m_rows;
    qsizetype m_live = 0;
    SampleUpdate m_update;
    SystemCounters m_system;
    QHash<quint32, QByteArray> m_users;
    QHash<quint32, AppInfo> m_apps;
    // marks of one apply, reused so that a steady sample allocates nothing
    std::vector<quint8> m_marks;
};

} // namespace kensa
