// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Decode plus diff of a steady sample at 1,000 and 5,000 processes, synthetic and tiled from the sample recorded on a host (protocol/golden), through QtProtobuf; the criterion is under 2 ms at 1,000 rows. QBENCHMARK reports the mean and runs only with KENSA_BENCH_FULL set; the percentiles test prints the median and p95 per configuration (KENSA_BENCH_ROUNDS rounds, 200 by default) and checks the criterion only when KENSA_BENCH_ENFORCE is set, since a debug build or a shared runner says nothing about it
#include <QElapsedTimer>
#include <QFile>
#include <QtTest>

#include <algorithm>
#include <vector>

#include "protocol/Frame.h"
#include "protocol/ProtobufApply.h"
#include "protocol/SampleStore.h"

namespace {
constexpr int SteadyFrames = 8;

bool fullRun()
{
    return qEnvironmentVariableIsSet("KENSA_BENCH_FULL");
}

// One process's values; a table is a list of these and a sample is built from two of them
struct Values {
    quint32 cpu = 0;
    uint64_t rss = 0;
    uint64_t swap = 0;
    uint64_t ioRead = 0;
    uint64_t ioWrite = 0;
    quint32 threads = 1;
    char state = 'S';
    qint32 nice = 0;
};

struct Series {
    // the first sample, with every string, and the steady samples after it, cycled by the benchmark
    QByteArray first;
    QList<QByteArray> steady;
};

uint64_t splitmix(uint64_t x)
{
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

kensa::v1::Columns columnsOf(const std::vector<Values> &values)
{
    kensa::v1::Columns c;
    QtProtobuf::uint32List slot, cpu, threads;
    QtProtobuf::uint64List rss, swap;
    QtProtobuf::sint32List nice;
    QByteArray state;
    for (size_t i = 0; i < values.size(); ++i) {
        const Values &v = values[i];
        slot.append(quint32(i));
        cpu.append(v.cpu);
        rss.append(v.rss);
        swap.append(v.swap);
        threads.append(v.threads);
        state.append(v.state);
        nice.append(v.nice);
    }
    c.setSlot(slot);
    c.setCpuPermille(cpu);
    c.setPrivateKib(rss);
    c.setSwapKib(swap);
    c.setThreads(threads);
    c.setState(state);
    c.setNice(nice);
    return c;
}

kensa::v1::IoColumns ioOf(const std::vector<Values> &values)
{
    kensa::v1::IoColumns io;
    QtProtobuf::uint32List slot;
    QtProtobuf::uint64List read, write;
    for (size_t i = 0; i < values.size(); ++i) {
        slot.append(quint32(i));
        read.append(values[i].ioRead);
        write.append(values[i].ioWrite);
    }
    io.setSlot(slot);
    io.setReadBps(read);
    io.setWriteBps(write);
    return io;
}

QByteArray envelopeOf(const QList<kensa::v1::ProcessInfo> &processes,
                      const std::vector<Values> &values, uint64_t seq)
{
    kensa::v1::Sample sample;
    sample.setSeq(seq);
    sample.setMonotonicNs(seq * 1000000000ULL);
    sample.setAdded(processes);
    sample.setColumns(columnsOf(values));
    sample.setIo(ioOf(values));
    kensa::v1::Envelope envelope;
    envelope.setSample(sample);
    QProtobufSerializer serializer;
    return envelope.serialize(&serializer);
}

// The shape of a desktop: the static fields never change; about a third of the CPU values and a fifth of the memory values change from one tick to the next
Series syntheticSeries(int rows)
{
    QList<kensa::v1::ProcessInfo> processes;
    for (int i = 0; i < rows; ++i) {
        kensa::v1::ProcessInfo p;
        p.setSlot(quint32(i));
        p.setPid(1000 + i);
        p.setStartTime(100 + i);
        p.setPpid(i == 0 ? 0 : 1);
        p.setUid(i % 7 == 0 ? 0 : 1000);
        const QByteArray name = "proc" + QByteArray::number(i);
        p.setComm(name);
        p.setExe("/usr/bin/" + name);
        p.setCmdline("/usr/bin/" + name + QByteArray(1, '\0')
                     + QByteArray(int(20 + splitmix(i) % 200), 'x') + QByteArray(1, '\0'));
        p.setCgroup("/user.slice/user-1000.slice/app-" + QByteArray::number(i) + ".scope");
        processes.append(p);
    }
    auto valuesAt = [rows](uint64_t tick) {
        std::vector<Values> values(rows);
        for (int i = 0; i < rows; ++i) {
            const uint64_t r = splitmix(uint64_t(i) * 7919 + tick * 104729);
            Values &v = values[i];
            v.cpu = r % 10 < 3 ? quint32((r >> 8) % 300) : 0;
            v.rss = 1000 + uint64_t(i) * 13 + (r % 5 == 0 ? (r >> 16) % 500 : 0);
            v.ioRead = r % 20 == 0 ? (r >> 24) % 100000 : 0;
            v.threads = 1 + i % 5;
        }
        return values;
    };
    Series series;
    series.first = envelopeOf(processes, valuesAt(0), 1);
    for (int tick = 1; tick <= SteadyFrames; ++tick) {
        series.steady.append(envelopeOf({}, valuesAt(tick), 1 + tick));
    }
    return series;
}

QByteArray goldenBody(const QString &name)
{
    QFile file(QStringLiteral(KENSA_SOURCE_DIR "/protocol/golden/%1.bin").arg(name));
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    const QByteArray frame = file.readAll();
    return QByteArray(kensa::nextFrame(frame, kensa::LocalFrameCap).body.toByteArray());
}

kensa::v1::Sample sampleOf(const QByteArray &envelope)
{
    kensa::v1::Envelope decoded;
    QProtobufSerializer serializer;
    return decoded.deserialize(&serializer, envelope) ? decoded.sample() : kensa::v1::Sample();
}

Values valuesOf(const kensa::v1::Columns &c, const kensa::v1::IoColumns &io, qsizetype i)
{
    Values v;
    for (qsizetype j = 0; j < io.slot().size(); ++j) {
        if (io.slot().at(j) == c.slot().at(i)) {
            v.ioRead = io.readBps().at(j);
            v.ioWrite = io.writeBps().at(j);
        }
    }
    v.cpu = c.cpuPermille().at(i);
    v.rss = c.privateKib().at(i);
    v.swap = c.swapKib().at(i);
    v.threads = c.threads().at(i);
    v.state = c.state().at(i);
    v.nice = c.nice().at(i);
    return v;
}

// The recorded host, repeated until it has `rows` processes with new slots and PIDs: the first sample is the recording's first, the steady ones alternate its two tables, so each step moves the values the way the second between two real samples did
Series recordedSeries(int rows)
{
    const kensa::v1::Sample first = sampleOf(goldenBody(QStringLiteral("sample-host-first")));
    const kensa::v1::Sample steady = sampleOf(goldenBody(QStringLiteral("sample-host-steady")));
    const qsizetype base = first.added().size();
    if (base == 0 || first.columns().slot().size() != base) {
        return {};
    }
    QHash<quint32, qsizetype> steadyIndex;
    for (qsizetype i = 0; i < steady.columns().slot().size(); ++i) {
        steadyIndex.insert(steady.columns().slot().at(i), i);
    }
    std::vector<Values> before(base), after(base);
    for (qsizetype i = 0; i < base; ++i) {
        before[i] = valuesOf(first.columns(), first.io(), i);
        const auto at = steadyIndex.constFind(first.columns().slot().at(i));
        after[i] =
            at == steadyIndex.cend() ? before[i] : valuesOf(steady.columns(), steady.io(), *at);
    }
    QList<kensa::v1::ProcessInfo> processes;
    std::vector<Values> a(rows), b(rows);
    for (int r = 0; r < rows; ++r) {
        kensa::v1::ProcessInfo p = first.added().at(r % base);
        p.setSlot(quint32(r));
        p.setPid(p.pid() + quint32(r / base) * 4000000);
        processes.append(p);
        a[r] = before[r % base];
        b[r] = after[r % base];
    }
    Series series;
    series.first = envelopeOf(processes, a, 1);
    for (int tick = 1; tick <= SteadyFrames; ++tick) {
        series.steady.append(envelopeOf({}, tick % 2 ? b : a, 1 + tick));
    }
    return series;
}

Series makeSeries(const QString &source, int rows)
{
    return source == QLatin1String("synthetic") ? syntheticSeries(rows) : recordedSeries(rows);
}

double percentile(std::vector<qint64> &ns, double p)
{
    std::sort(ns.begin(), ns.end());
    return double(ns[size_t(p * double(ns.size() - 1))]) / 1000.0;
}

template <typename F> std::pair<double, double> timed(int rounds, F &&work)
{
    std::vector<qint64> ns;
    for (int i = 0; i < rounds; ++i) {
        QElapsedTimer timer;
        timer.start();
        work(i);
        ns.push_back(timer.nsecsElapsed());
    }
    return {percentile(ns, 0.5), percentile(ns, 0.95)};
}
} // namespace

class ProtocolBench : public QObject {
    Q_OBJECT

  private Q_SLOTS:
    void initTestCase() { QVERIFY(!goldenBody(QStringLiteral("sample-host-first")).isEmpty()); }

    void decodeAndApply_data()
    {
        QTest::addColumn<QString>("source");
        QTest::addColumn<int>("rows");
        for (const QString &source : {QStringLiteral("synthetic"), QStringLiteral("recorded")}) {
            for (const int rows : {1000, 5000}) {
                QTest::newRow(qPrintable(QStringLiteral("%1 %2").arg(source).arg(rows)))
                    << source << rows;
            }
        }
    }

    void decodeAndApply()
    {
        if (!fullRun()) {
            QSKIP("set KENSA_BENCH_FULL to run the QBENCHMARK tests");
        }
        QFETCH(QString, source);
        QFETCH(int, rows);
        const Series series = makeSeries(source, rows);
        QVERIFY2(!series.first.isEmpty(), "the series could not be built");
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(decoder.applyEnvelope(store, series.first));
        QCOMPARE(store.liveCount(), rows);
        // cppcheck-suppress variableScope ; the counter is used inside the QBENCHMARK macro, which cppcheck does not expand
        int i = 0;
        QBENCHMARK
        {
            decoder.applyEnvelope(store, series.steady.at(i++ % SteadyFrames));
        }
    }

    void decodeOnly_data() { decodeAndApply_data(); }

    void decodeOnly()
    {
        if (!fullRun()) {
            QSKIP("set KENSA_BENCH_FULL to run the QBENCHMARK tests");
        }
        QFETCH(QString, source);
        QFETCH(int, rows);
        const Series series = makeSeries(source, rows);
        QVERIFY2(!series.first.isEmpty(), "the series could not be built");
        // cppcheck-suppress variableScope ; the counter is used inside the QBENCHMARK macro, which cppcheck does not expand
        int i = 0;
        QBENCHMARK
        {
            sampleOf(series.steady.at(i++ % SteadyFrames));
        }
    }

    void applyOnly_data() { decodeAndApply_data(); }

    void applyOnly()
    {
        if (!fullRun()) {
            QSKIP("set KENSA_BENCH_FULL to run the QBENCHMARK tests");
        }
        QFETCH(QString, source);
        QFETCH(int, rows);
        const Series series = makeSeries(source, rows);
        QVERIFY2(!series.first.isEmpty(), "the series could not be built");
        kensa::SampleStore store;
        kensa::ProtobufDecoder decoder;
        QVERIFY(decoder.applyEnvelope(store, series.first));
        QList<kensa::v1::Sample> decoded;
        for (const QByteArray &envelope : series.steady) {
            decoded.append(sampleOf(envelope));
        }
        // cppcheck-suppress variableScope ; the counter is used inside the QBENCHMARK macro, which cppcheck does not expand
        int i = 0;
        QBENCHMARK
        {
            kensa::applySample(store, decoded.at(i++ % SteadyFrames));
        }
    }

    // The first sample decodes once per connection: its cost is the strings and the allocations, not a per-tick one
    void firstSample_data() { decodeAndApply_data(); }

    void firstSample()
    {
        if (!fullRun()) {
            QSKIP("set KENSA_BENCH_FULL to run the QBENCHMARK tests");
        }
        QFETCH(QString, source);
        QFETCH(int, rows);
        const Series series = makeSeries(source, rows);
        QVERIFY2(!series.first.isEmpty(), "the series could not be built");
        kensa::ProtobufDecoder decoder;
        QBENCHMARK
        {
            kensa::SampleStore store;
            decoder.applyEnvelope(store, series.first);
        }
    }

    void percentiles()
    {
        const bool enforce = qEnvironmentVariableIsSet("KENSA_BENCH_ENFORCE");
        int rounds = qEnvironmentVariableIntValue("KENSA_BENCH_ROUNDS");
        if (rounds <= 0) {
            rounds = 200;
        }
        for (const QString &source : {QStringLiteral("synthetic"), QStringLiteral("recorded")}) {
            for (const int rows : {1000, 5000}) {
                const Series series = makeSeries(source, rows);
                QVERIFY2(!series.first.isEmpty(), "the series could not be built");
                kensa::SampleStore store;
                kensa::ProtobufDecoder decoder;
                QVERIFY(decoder.applyEnvelope(store, series.first));
                QList<kensa::v1::Sample> decoded;
                for (const QByteArray &envelope : series.steady) {
                    decoded.append(sampleOf(envelope));
                }
                // warm-up, then the measured rounds
                timed(50, [&](int i) {
                    decoder.applyEnvelope(store, series.steady.at(i % SteadyFrames));
                });
                const auto both = timed(rounds, [&](int i) {
                    decoder.applyEnvelope(store, series.steady.at(i % SteadyFrames));
                });
                const auto decode =
                    timed(rounds, [&](int i) { sampleOf(series.steady.at(i % SteadyFrames)); });
                const auto apply = timed(rounds, [&](int i) {
                    kensa::applySample(store, decoded.at(i % SteadyFrames));
                });
                qInfo("%s %d rows: first %lld B, steady %lld B | decode+apply median %.0f us p95 "
                      "%.0f us | decode median %.0f us p95 %.0f us | apply median %.0f us p95 %.0f "
                      "us",
                      qPrintable(source), rows, qint64(series.first.size()),
                      qint64(series.steady.first().size()), both.first, both.second, decode.first,
                      decode.second, apply.first, apply.second);
                if (enforce && rows == 1000) {
                    QVERIFY2(both.first < 2000.0 && both.second < 2000.0,
                             "decode plus diff is not under 2 ms at 1,000 rows");
                }
            }
        }
    }
};

QTEST_GUILESS_MAIN(ProtocolBench)
#include "test_protocol_bench.moc"
