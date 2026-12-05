// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QStringList>
#include <QTextStream>

#include "kensa.qpb.h"

// The text rendering of the golden frames of protocol/golden: the Rust test (helper/src/golden.rs) renders the same way and writes the .txt files, so a frame that decodes to other text fails here
namespace golden {

// Printable ASCII as it is, any other byte, the quote and the backslash as \xNN
inline QString text(const QByteArray &bytes)
{
    QString out = QStringLiteral("\"");
    for (const char c : bytes) {
        const uchar b = uchar(c);
        if (b >= ' ' && b <= '~' && b != '"' && b != '\\') {
            out += QChar(char16_t(b));
        } else {
            out += QStringLiteral("\\x%1").arg(b, 2, 16, QLatin1Char('0'));
        }
    }
    return out + QLatin1Char('"');
}

template <typename List> QString list(const List &items)
{
    QStringList parts;
    for (const auto &item : items) {
        parts.append(QString::number(qint64(item)));
    }
    return QLatin1Char('[') + parts.join(QLatin1Char(',')) + QLatin1Char(']');
}

inline QString flag(bool value)
{
    return value ? QStringLiteral("1") : QStringLiteral("0");
}

inline void renderColumns(QTextStream &s, const kensa::v1::Columns &c)
{
    const qsizetype rows = c.slot().size();
    s << "columns rows=" << rows << '\n';
    for (const qsizetype length : {c.cpuPermille().size(), c.rssKib().size(), c.swapKib().size(),
                                   c.ioReadBps().size(), c.ioWriteBps().size(), c.threads().size(),
                                   c.state().size(), c.nice().size(), c.gpuEngineNs().size()}) {
        if (length != 0 && length != rows) {
            s << "columns_invalid\n";
            return;
        }
    }
    for (qsizetype i = 0; i < rows; ++i) {
        s << "row slot=" << c.slot().at(i);
        if (!c.cpuPermille().isEmpty()) {
            s << " cpu_permille=" << c.cpuPermille().at(i);
        }
        if (!c.rssKib().isEmpty()) {
            s << " rss_kib=" << c.rssKib().at(i);
        }
        if (!c.swapKib().isEmpty()) {
            s << " swap_kib=" << c.swapKib().at(i);
        }
        if (!c.ioReadBps().isEmpty()) {
            s << " io_read_bps=" << c.ioReadBps().at(i);
        }
        if (!c.ioWriteBps().isEmpty()) {
            s << " io_write_bps=" << c.ioWriteBps().at(i);
        }
        if (!c.threads().isEmpty()) {
            s << " threads=" << c.threads().at(i);
        }
        if (!c.state().isEmpty()) {
            s << " state=" << text(QByteArray(1, c.state().at(i)));
        }
        if (!c.nice().isEmpty()) {
            s << " nice=" << c.nice().at(i);
        }
        if (!c.gpuEngineNs().isEmpty()) {
            s << " gpu_engine_ns=" << c.gpuEngineNs().at(i);
        }
        s << '\n';
    }
}

inline void renderSample(QTextStream &s, const kensa::v1::Sample &sample)
{
    s << "sample seq=" << sample.seq() << " monotonic_ns=" << sample.monotonicNs()
      << " skipped=" << sample.skipped() << '\n';
    if (sample.hasSystem()) {
        const kensa::v1::System &sys = sample.system();
        s << "system cpu_total_permille=" << sys.cpuTotalPermille()
          << " cpu_kernel_permille=" << sys.cpuKernelPermille()
          << " cpu_core_permille=" << list(sys.cpuCorePermille())
          << " cpu_core_kernel_permille=" << list(sys.cpuCoreKernelPermille())
          << " load1_centi=" << sys.load1Centi() << " load5_centi=" << sys.load5Centi()
          << " load15_centi=" << sys.load15Centi() << " tasks_running=" << sys.tasksRunning()
          << " tasks_total=" << sys.tasksTotal() << '\n';
        if (sys.hasMemory()) {
            const kensa::v1::Memory &m = sys.memory();
            s << "memory total_kib=" << m.totalKib() << " free_kib=" << m.freeKib()
              << " available_kib=" << m.availableKib() << " buffers_kib=" << m.buffersKib()
              << " cached_kib=" << m.cachedKib() << " shmem_kib=" << m.shmemKib()
              << " swap_total_kib=" << m.swapTotalKib() << " swap_free_kib=" << m.swapFreeKib()
              << '\n';
        }
    }
    for (const kensa::v1::User &u : sample.users()) {
        s << "user uid=" << u.uid() << " name=" << text(u.name()) << '\n';
    }
    for (const kensa::v1::App &a : sample.apps()) {
        s << "app slot=" << a.slot() << " app_id=" << text(a.appId())
          << " desktop_id=" << text(a.desktopId()) << " name=" << text(a.name())
          << " icon_name=" << text(a.iconName()) << '\n';
    }
    if (!sample.gone().isEmpty()) {
        s << "gone slots=" << list(sample.gone()) << '\n';
    }
    for (const kensa::v1::NewProcess &p : sample.newProcesses()) {
        s << "new slot=" << p.slot() << " pid=" << p.pid() << " start_time=" << p.startTime()
          << " ppid=" << p.ppid() << " uid=" << p.uid()
          << " kernel_thread=" << flag(p.kernelThread()) << " app_slot=" << p.appSlot()
          << " comm=" << text(p.comm()) << " cmdline=" << text(p.cmdline())
          << " exe=" << text(p.exe()) << " cgroup=" << text(p.cgroup()) << '\n';
    }
    if (sample.hasColumns()) {
        renderColumns(s, sample.columns());
    }
}

inline QString render(const kensa::v1::Envelope &envelope)
{
    QString out;
    QTextStream s(&out);
    if (envelope.hasHello()) {
        const kensa::v1::Hello &h = envelope.hello();
        s << "hello version=" << h.versionMajor() << '.' << h.versionMinor()
          << " version_string=" << text(h.version().toUtf8())
          << " build=" << text(h.build().toUtf8())
          << " max_frame_to_helper=" << h.maxFrameToHelper()
          << " max_frame_from_helper=" << h.maxFrameFromHelper() << " pid=" << h.pid()
          << " process_name=" << text(h.processName()) << " fd4_closed=" << flag(h.fd4Closed())
          << " host_path_check=" << int(h.hostPathCheck()) << '\n';
        if (h.hasCapabilities()) {
            const kensa::v1::Capabilities &c = h.capabilities();
            QStringList controllers;
            for (const QByteArray &controller : c.cgroupControllers()) {
                controllers.append(text(controller));
            }
            s << "capabilities sandboxed=" << flag(c.sandboxed()) << " euid=" << c.euid()
              << " cgroup_v2=" << flag(c.cgroupV2())
              << " cgroup_user_subtree=" << text(c.cgroupUserSubtree()) << " cgroup_controllers=["
              << controllers.join(QLatin1Char(',')) << ']' << " hidepid=" << flag(c.hidepid())
              << " pidfd=" << flag(c.pidfd()) << " userdb=" << flag(c.userdb())
              << " system_bus=" << flag(c.systemBus()) << " user_bus=" << flag(c.userBus())
              << " journalctl=" << flag(c.journalctl()) << " udevadm=" << flag(c.udevadm())
              << " pkexec=" << flag(c.pkexec()) << " page_size=" << c.pageSize()
              << " user_hz=" << c.userHz() << " cpus_possible=" << c.cpusPossible()
              << " cpus_online=" << c.cpusOnline() << " boot_time=" << c.bootTime()
              << " kernel_release=" << text(c.kernelRelease()) << '\n';
        }
    } else if (envelope.hasConfigure()) {
        const kensa::v1::Configure &c = envelope.configure();
        QList<int> columns;
        for (const auto column : c.processColumns()) {
            columns.append(int(column));
        }
        s << "configure interval_ms=" << c.intervalMs() << " profile=" << int(c.profile())
          << " process_columns=" << list(columns) << " locale=" << text(c.locale().toUtf8())
          << '\n';
    } else if (envelope.hasAck()) {
        s << "ack seq=" << envelope.ack().seq() << '\n';
    } else if (envelope.hasSample()) {
        renderSample(s, envelope.sample());
    } else {
        s << "empty\n";
    }
    s.flush();
    return out;
}

} // namespace golden
