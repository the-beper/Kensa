// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// A stand-in for kensa-helper that speaks the same line protocol (helper/src/serve.rs) and misbehaves on request. The mode comes from KENSA_FAKE_HOST, or from KENSA_FAKE_SANDBOX when it was started with --sandboxed: normal, silent (never says hello), exit-early, bad-hello, flood (a line that never ends), crash (aborts after the first request) or hang (stops reading and answering after KENSA_FAKE_SAMPLES samples, 2 by default, and ignores the end of the socket). KENSA_FAKE_COUNTER names a file that counts the starts, and only the first KENSA_FAKE_BAD_STARTS of them (all by default) take the mode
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

namespace {
using Clock = std::chrono::steady_clock;

std::string env(const char *name, const char *fallback = "")
{
    const char *value = std::getenv(name);
    return value ? value : fallback;
}

void writeAll(int fd, const std::string &text)
{
    for (size_t done = 0; done < text.size();) {
        const ssize_t n = ::write(fd, text.data() + done, text.size() - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            _exit(0);
        done += size_t(n);
    }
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

std::string hostPathState(const std::string &path)
{
    if (path.empty())
        return "unchecked";
    struct stat wanted;
    if (::stat(path.c_str(), &wanted) != 0)
        return "missing";
    struct stat running;
    if (::stat("/proc/self/exe", &running) == 0 && running.st_dev == wanted.st_dev
        && running.st_ino == wanted.st_ino)
        return "same";
    return "different";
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
    std::string build = "unknown";
    std::string hostPath;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--sandboxed")
            sandboxed = true;
        else if (arg.rfind("--fd=", 0) == 0)
            fd = std::atoi(arg.c_str() + 5);
        else if (arg.rfind("--build=", 0) == 0)
            build = arg.substr(8);
        else if (arg.rfind("--host-path=", 0) == 0)
            hostPath = arg.substr(12);
    }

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
        writeAll(fd, "hello nonsense\n");
        drain(fd);
        return 0;
    }
    char name[16] = {};
    ::prctl(PR_GET_NAME, name);
    writeAll(fd, "hello version=" + version + " build=" + build + " mode="
                     + (sandboxed ? "sandboxed" : "host") + " pid=" + std::to_string(::getpid())
                     + " comm=" + name + " fd4=" + (closed ? "closed" : "absent")
                     + " host_path=" + hostPathState(hostPath) + "\n");
    if (mode == "flood") {
        writeAll(fd, std::string(200 * 1024, 'x'));
        drain(fd);
        return 0;
    }

    const int hangAfter = std::atoi(env("KENSA_FAKE_SAMPLES", "2").c_str());
    int intervalMs = 0;
    Clock::time_point next;
    long sequence = 0;
    long unacked = 0;
    std::string pending;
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
            pending.append(buffer, size_t(n));
            for (size_t newline; (newline = pending.find('\n')) != std::string::npos;) {
                const std::string line = pending.substr(0, newline);
                pending.erase(0, newline + 1);
                if (mode == "crash")
                    ::abort();
                if (line.rfind("configure ", 0) == 0) {
                    intervalMs = std::atoi(line.c_str() + 10);
                    next = Clock::now() + std::chrono::milliseconds(intervalMs);
                } else if (line.rfind("ack ", 0) == 0) {
                    if (std::atol(line.c_str() + 4) == unacked)
                        unacked = 0;
                } else {
                    writeAll(fd, "error NotAllowed\n");
                }
            }
        } else if (intervalMs > 0) {
            if (mode == "hang" && sequence >= hangAfter)
                hang();
            if (unacked == 0) {
                unacked = ++sequence;
                writeAll(fd, "sample " + std::to_string(sequence) + "\n");
            }
            next = Clock::now() + std::chrono::milliseconds(intervalMs);
        }
    }
}
