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

#include "kensa.qpb.h"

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
    // the static fields a changed record rewrites
    NameRole = 1 << 9,
    ParentRole = 1 << 10,
    UserRole = 1 << 11,
    AppRole = 1 << 12,
    TextRole = 1 << 13,
};

// How a ProcessInfo carries cmdline, exe and cgroup; the values are those of the schema's TextState
enum class TextState : quint8 {
    Present = 0,
    Pending = 1,
    Unchanged = 2,
    Unavailable = 3,
};

// What a row holds of cmdline, exe and cgroup: the text, or why there is none
enum class RowText : quint8 {
    Present,
    Pending,
    Unavailable,
};

// One process: the static fields come with its first sample and change with a changed record, the values come with every sample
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
    RowText text = RowText::Present;
    quint32 cpuPermille = 0;
    uint64_t privateKib = 0;
    uint64_t swapKib = 0;
    quint32 threads = 0;
    char state = 0;
    qint32 nice = 0;
    // the sparse blocks: a row the block does not list has no value
    bool hasIo = false;
    uint64_t ioReadBps = 0;
    uint64_t ioWriteBps = 0;
    bool hasGpu = false;
    quint32 gpuBusyPermille = 0;

    bool operator==(const ProcessRow &) const = default;
};

struct AppInfo {
    QByteArray appId;
    QByteArray desktopId;
    QByteArray name;
    QByteArray iconName;
    bool iconFile = false;

    bool operator==(const AppInfo &) const = default;
};

// An added or a changed record: the identity, the static fields and the text with its state
struct ProcessRecord {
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
    TextState text = TextState::Present;
};

// The packed columns of a sample, as views of the decoded arrays; a column that is not sent is empty
struct ColumnSpans {
    std::span<const quint32> slot;
    std::span<const quint32> cpuPermille;
    std::span<const uint64_t> privateKib;
    std::span<const uint64_t> swapKib;
    std::span<const quint32> threads;
    QByteArrayView state;
    std::span<const qint32> nice;
};

// A sparse block: present says that the sample carries it, so a row it does not list has no value; an absent block changes nothing
struct IoSpans {
    bool present = false;
    std::span<const quint32> slot;
    std::span<const uint64_t> readBps;
    std::span<const uint64_t> writeBps;
};

struct GpuSpans {
    bool present = false;
    std::span<const quint32> slot;
    std::span<const quint32> busyPermille;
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

// A decoded sample in the terms of the store, whatever decoder made it; the store moves the text out of the records. The decoded System and Devices are shared, so holding them copies nothing
struct SampleInput {
    uint64_t seq = 0;
    uint64_t monotonicNs = 0;
    quint32 skipped = 0;
    std::optional<v1::System> system;
    std::span<UserEntry> users;
    std::span<AppEntry> apps;
    std::span<const quint32> appsGone;
    std::span<const quint32> gone;
    std::span<ProcessRecord> added;
    std::span<ProcessRecord> changed;
    ColumnSpans columns;
    IoSpans io;
    GpuSpans gpu;
    std::optional<v1::Devices> devices;
};

// What one sample did to the store, in the order the models need it: one update per sample, never one signal per row; a slot appears once in changed, with every role the sample touched
struct SampleUpdate {
    uint64_t seq = 0;
    uint64_t monotonicNs = 0;
    quint32 skipped = 0;
    std::vector<quint32> removed;
    std::vector<quint32> inserted;
    std::vector<SlotChange> changed;
};

// The state a stream of samples builds: the rows of the process table as a vector indexed by slot, the apps and users, the device info and the last system values, and the diff of every sample against it; the helper is a peer, so a sample is checked whole before anything changes
class SampleStore {
  public:
    // The most the store holds of each kind, whatever Hello announces: the local bounds of the app
    static constexpr quint32 MaxSlots = 65536;
    static constexpr size_t MaxUsers = 4096;
    // App slots run from 1 to MaxApps - 1
    static constexpr size_t MaxApps = 4096;
    static constexpr size_t MaxDevices = 1024;
    static constexpr size_t MaxCpus = 16384;
    static constexpr size_t MaxCaches = 16;
    static constexpr size_t MaxAddresses = 16;
    // Text beyond these lengths is cut, as the helper cuts it before it sends
    static constexpr qsizetype MaxComm = 64;
    static constexpr qsizetype MaxPath = 4096;
    static constexpr qsizetype MaxCmdline = 32 * 1024;
    static constexpr qsizetype MaxName = 256;
    static constexpr qsizetype MaxAppText = 1024;
    static constexpr qsizetype MaxCpuModel = 256;
    static constexpr qsizetype MaxDeviceName = 32;
    static constexpr qsizetype MaxDiskModel = 128;
    static constexpr qsizetype MaxNetName = 16;

    // Applies the sample, or returns false and leaves the store and its last update as they were. It refuses a sample in which: a gone slot is not live or listed twice; an added slot is live after gone, at or beyond the rows plus the added records or listed twice; an added record has TextState Unchanged; a changed record names a slot that is not live after added, another pid or start time than the row, or a slot an added record has; a live process names an app slot that is not live after apps_gone and apps, or an app slot is 0 or at or beyond MaxApps; a column array has another length than slot, a state byte is above 127, or a slot of the columns or of a sparse block is not live or listed twice; users, apps or devices pass their limits once applied, or a device id is gone and described in the same sample
    bool apply(SampleInput &input);

    const std::vector<ProcessRow> &rows() const { return m_rows; }
    qsizetype liveCount() const { return m_live; }
    const SampleUpdate &update() const { return m_update; }
    const v1::System &system() const { return m_system; }
    const QHash<quint32, QByteArray> &users() const { return m_users; }
    const QHash<quint32, AppInfo> &apps() const { return m_apps; }
    const v1::CpuInfo &cpu() const { return m_cpu; }
    const QHash<quint32, v1::DiskInfo> &disks() const { return m_disks; }
    const QHash<quint32, v1::NetInfo> &nets() const { return m_nets; }
    const QHash<quint32, v1::GpuInfo> &gpus() const { return m_gpus; }

  private:
    // Adds roles to a slot's entry of the update, which a slot has once
    void touch(quint32 slot, quint16 roles);

    std::vector<ProcessRow> m_rows;
    qsizetype m_live = 0;
    SampleUpdate m_update;
    v1::System m_system;
    QHash<quint32, QByteArray> m_users;
    QHash<quint32, AppInfo> m_apps;
    v1::CpuInfo m_cpu;
    QHash<quint32, v1::DiskInfo> m_disks;
    QHash<quint32, v1::NetInfo> m_nets;
    QHash<quint32, v1::GpuInfo> m_gpus;
    // marks and the index into the update's changed list, per slot, of one apply: reused so that a steady sample allocates nothing
    std::vector<quint8> m_marks;
    std::vector<qint32> m_changeAt;
};

} // namespace kensa
