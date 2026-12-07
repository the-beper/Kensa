// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// A stand-in for kensa-helper that speaks the frames of protocol/kensa.proto (helper/src/serve.rs) and misbehaves on request: it says Hello at once, sends a Sample after each Ack that carries a fixed System part (25 % processor, 16 GiB of memory with 12 GiB available) and nothing else on the interval of Configure, and answers every request with ERROR_UNSUPPORTED. The mode comes from KENSA_FAKE_HOST, or from KENSA_FAKE_SANDBOX when it was started with --sandboxed: normal, silent (never says hello), exit-early, bad-hello (a first frame that is not a Hello), sample-first (a Sample before the Hello), wrong-schema (a Hello with another schema id), wrong-major (a Hello of protocol 2), refused-sample (a Hello, then Samples whose gone lists a slot that no process holds, which the store of the app refuses), flood (a Hello, then a length prefix whose body never comes), oversized (a Hello, then a length prefix above any cap), crash (aborts at the first frame of the app) or hang (stops reading and answering after KENSA_FAKE_SAMPLES samples, 2 by default, and ignores the end of the socket). KENSA_FAKE_VERSION is the version a helper on the host reports instead of this build's. KENSA_FAKE_COUNTER names a file that counts the starts, and only the first KENSA_FAKE_BAD_STARTS of them (all by default) take the mode
#include <QByteArray>
#include <QProtobufSerializer>
#include <QtEndian>
#include <QtProtobuf/qprotobufregistration.h>

#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include "kensa.qpb.h"
#include "protocol/Frame.h"
#include "protocol/SchemaId.h"

namespace {
using Clock = std::chrono::steady_clock;

QProtobufSerializer serializer;

std::string env(const char *name, const char *fallback = "")
{
    const char *value = std::getenv(name);
    return value ? value : fallback;
}

void writeAll(int fd, const QByteArray &bytes)
{
    for (qsizetype done = 0; done < bytes.size();) {
        const ssize_t n = ::write(fd, bytes.constData() + done, size_t(bytes.size() - done));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            _exit(0);
        done += n;
    }
}

QByteArray prefixOf(quint32 length)
{
    QByteArray prefix(4, '\0');
    qToLittleEndian<quint32>(length, prefix.data());
    return prefix;
}

void sendFrame(int fd, const kensa::v1::Envelope &envelope)
{
    const QByteArray body = envelope.serialize(&serializer);
    writeAll(fd, prefixOf(quint32(body.size())) + body);
}

// The number of starts before this one, counted in the file the test names
int countStart()
{
    const std::string path = env("KENSA_FAKE_COUNTER");
    if (path.empty())
        return 0;
    int count = 0;
    if (FILE *in = std::fopen(path.c_str(), "r")) {
        if (std::fscanf(in, "%d", &count) != 1)
            count = 0;
        std::fclose(in);
    }
    if (FILE *out = std::fopen(path.c_str(), "w")) {
        std::fprintf(out, "%d\n", count + 1);
        std::fclose(out);
    }
    return count;
}

kensa::v1::HostPathCheckGadget::HostPathCheck hostPathState(const std::string &path)
{
    using Check = kensa::v1::HostPathCheckGadget::HostPathCheck;
    if (path.empty())
        return Check::HOST_PATH_CHECK_UNCHECKED;
    struct stat wanted;
    if (::stat(path.c_str(), &wanted) != 0)
        return Check::HOST_PATH_CHECK_MISSING;
    struct stat running;
    if (::stat("/proc/self/exe", &running) == 0 && running.st_dev == wanted.st_dev
        && running.st_ino == wanted.st_ino)
        return Check::HOST_PATH_CHECK_SAME;
    return Check::HOST_PATH_CHECK_DIFFERENT;
}

kensa::v1::Hello makeHello(bool sandboxed, const std::string &version, quint64 schemaId,
                           bool ownFileClosed, const std::string &hostPath)
{
    char name[16] = {};
    ::prctl(PR_GET_NAME, name);
    // The limits of the real helper, but for a shorter interval, so that the tests do not wait
    kensa::v1::Limits limits;
    limits.setMaxFrameToHelper(64 * 1024);
    limits.setMaxFrameFromHelper(16 * 1024 * 1024);
    limits.setMinIntervalMs(10);
    limits.setMaxIntervalMs(10000);
    limits.setMaxProcesses(65536);
    limits.setMaxUsers(4096);
    limits.setMaxApps(4096);
    limits.setMaxActionsInFlight(4);
    limits.setMaxSignalTargets(1024);
    limits.setMaxReadsInFlight(8);
    limits.setMaxUnits(16384);
    kensa::v1::Capabilities capabilities;
    capabilities.setSandboxed(sandboxed);
    capabilities.setEuid(::geteuid());
    capabilities.setUserHz(100);
    kensa::v1::Hello hello;
    hello.setVersionMajor(1);
    hello.setHelperVersion(QString::fromStdString(version));
    hello.setSchemaId(schemaId);
    hello.setLimits(limits);
    hello.setCapabilities(capabilities);
    hello.setPid(quint32(::getpid()));
    hello.setProcessName(QByteArray(name));
    hello.setOwnFile(ownFileClosed ? kensa::v1::OwnFileGadget::OwnFile::OWN_FILE_CLOSED
                                   : kensa::v1::OwnFileGadget::OwnFile::OWN_FILE_ABSENT);
    hello.setHostPathCheck(hostPathState(hostPath));
    return hello;
}

// Reads until the end of the socket
void drain(int fd)
{
    char buffer[256];
    while (::read(fd, buffer, sizeof buffer) > 0) {
    }
}

[[noreturn]] void hang()
{
    // Deaf and mute, whatever happens to the socket
    for (;;)
        ::pause();
}
} // namespace

int main(int argc, const char *const argv[])
{
    int fd = 3;
    bool sandboxed = false;
    std::string hostPath;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--sandboxed")
            sandboxed = true;
        else if (arg.rfind("--fd=", 0) == 0)
            fd = std::atoi(arg.c_str() + 5);
        else if (arg.rfind("--host-path=", 0) == 0)
            hostPath = arg.substr(12);
    }
    qRegisterProtobufTypes();

    // The version a helper on the host reports, unless a test says another; the sandbox one is always this build's
    const std::string version =
        sandboxed ? std::string(KENSA_VERSION) : env("KENSA_FAKE_VERSION", KENSA_VERSION);
    const int before = countStart();
    const std::string badStarts = env("KENSA_FAKE_BAD_STARTS");
    const bool bad = badStarts.empty() || before < std::atoi(badStarts.c_str());
    const std::string mode =
        bad ? env(sandboxed ? "KENSA_FAKE_SANDBOX" : "KENSA_FAKE_HOST", "normal")
            : std::string("normal");
    if (mode == "exit-early")
        return 3;

    const bool closed = ::close(4) == 0;
    ::prctl(PR_SET_NAME, "kensa-helper");

    if (mode == "silent") {
        drain(fd);
        return 0;
    }
    if (mode == "bad-hello") {
        kensa::v1::Reply reply;
        reply.setId_proto(1);
        kensa::v1::Envelope envelope;
        envelope.setReply(reply);
        sendFrame(fd, envelope);
        drain(fd);
        return 0;
    }
    if (mode == "sample-first") {
        kensa::v1::Sample sample;
        sample.setSeq(1);
        kensa::v1::Envelope envelope;
        envelope.setSample(sample);
        sendFrame(fd, envelope);
        drain(fd);
        return 0;
    }
    kensa::v1::Envelope helloFrame;
    helloFrame.setHello(makeHello(sandboxed, version,
                                  mode == "wrong-schema" ? kensa::SchemaId ^ 1 : kensa::SchemaId,
                                  closed, hostPath));
    if (mode == "wrong-major") {
        kensa::v1::Hello hello = helloFrame.hello();
        hello.setVersionMajor(2);
        helloFrame.setHello(hello);
    }
    sendFrame(fd, helloFrame);
    if (mode == "flood") {
        // A frame of 1 MiB with 100 bytes of it
        writeAll(fd, prefixOf(1024 * 1024) + QByteArray(100, '\0'));
        drain(fd);
        return 0;
    }
    if (mode == "oversized") {
        writeAll(fd, prefixOf(0xffffffffu));
        drain(fd);
        return 0;
    }

    const int hangAfter = std::atoi(env("KENSA_FAKE_SAMPLES", "2").c_str());
    int intervalMs = 0;
    Clock::time_point next;
    quint64 sequence = 0;
    // Whether the last sample is still waiting for its Ack
    bool unacked = false;
    quint32 skipped = 0;
    QByteArray pending;
    for (;;) {
        int timeout = -1;
        if (intervalMs > 0) {
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(next - Clock::now());
            timeout = int(std::max<long long>(0, left.count()));
        }
        pollfd waiting{fd, POLLIN, 0};
        const int ready = ::poll(&waiting, 1, timeout);
        if (ready < 0 && errno != EINTR)
            return 1;
        if (ready > 0) {
            char buffer[4096];
            const ssize_t n = ::read(fd, buffer, sizeof buffer);
            if (n <= 0)
                return 0;
            pending.append(buffer, n);
            for (;;) {
                const kensa::FrameView view = kensa::nextFrame(pending, 64 * 1024);
                if (view.status == kensa::FrameStatus::TooLarge)
                    return 1;
                if (view.status != kensa::FrameStatus::Complete)
                    break;
                if (mode == "crash")
                    ::abort();
                kensa::v1::Envelope envelope;
                const bool decoded = envelope.deserialize(&serializer, view.body);
                pending.remove(0, view.size);
                if (!decoded)
                    return 1;
                if (envelope.hasConfigure()) {
                    intervalMs = int(envelope.configure().intervalMs());
                    next = Clock::now() + std::chrono::milliseconds(intervalMs);
                } else if (envelope.hasAck()) {
                    unacked = unacked && envelope.ack().seq() != sequence;
                } else if (envelope.hasRequest()) {
                    kensa::v1::Reply reply;
                    reply.setId_proto(envelope.request().id_proto());
                    reply.setError(kensa::v1::ErrorGadget::Error::ERROR_UNSUPPORTED);
                    kensa::v1::Envelope answer;
                    answer.setReply(reply);
                    sendFrame(fd, answer);
                }
            }
        } else if (intervalMs > 0) {
            if (mode == "hang" && sequence >= quint64(hangAfter))
                hang();
            if (!unacked) {
                kensa::v1::Sample sample;
                sample.setSeq(++sequence);
                sample.setMonotonicNs(quint64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  Clock::now().time_since_epoch())
                                                  .count()));
                sample.setSkipped(std::exchange(skipped, 0));
                if (mode == "refused-sample")
                    sample.setGone({3});
                kensa::v1::Memory memory;
                memory.setTotalKib(16777216);
                memory.setAvailableKib(12582912);
                kensa::v1::System system;
                system.setCpuTotalPermille(250);
                system.setMemory(memory);
                sample.setSystem(system);
                kensa::v1::Envelope envelope;
                envelope.setSample(sample);
                sendFrame(fd, envelope);
                unacked = true;
            } else {
                ++skipped;
            }
            next = Clock::now() + std::chrono::milliseconds(intervalMs);
        }
    }
}
