// SPDX-FileCopyrightText: 2026 Kensa contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Random input for the tests that feed noise to decoders: a fixed seed that KENSA_FUZZ_SEED changes for a new run (the same value gives the same inputs, so that a failure repeats), and rounds that KENSA_FUZZ_ROUNDS multiplies for a long run
#pragma once

#include <QByteArray>
#include <QString>
#include <QtGlobal>

#include <algorithm>
#include <cstdint>

// The optional KENSA_FUZZ_SEED of a run: 0 when it is unset or not a whole number, which leaves the fixed seed as it is (the multiplier is the one in Noise::seeded of helper/src/noise.rs)
inline uint64_t fuzzSeed()
{
    return qEnvironmentVariable("KENSA_FUZZ_SEED").toULongLong();
}

struct Noise {
    uint64_t state = 0x9e3779b97f4a7c15ULL ^ (fuzzSeed() * 0x9e3779b97f4a7c15ULL);

    uint64_t next()
    {
        state = state * 6364136223846793005ULL + 1442695040888963407ULL;
        return state >> 33;
    }

    int below(int bound) { return bound > 1 ? int(next() % uint64_t(bound)) : 0; }

    QByteArray bytes(int count)
    {
        QByteArray out(count, '\0');
        for (char &byte : out) {
            byte = char(next() >> 8);
        }
        return out;
    }
};

// A few bytes changed, dropped, added or truncated, or a slice repeated, which makes a field twice; with `mayStayWhole` an eighth of the calls (and an empty input) return the bytes as they are
inline QByteArray mutated(Noise &noise, QByteArray bytes, bool mayStayWhole = false)
{
    if (mayStayWhole && (bytes.isEmpty() || noise.below(8) == 0)) {
        return bytes;
    }
    for (int changes = 1 + noise.below(3); changes > 0 && !bytes.isEmpty(); --changes) {
        const int at = noise.below(int(bytes.size()));
        switch (noise.below(6)) {
        case 0:
            bytes[at] = char(bytes.at(at) ^ (1 << noise.below(8)));
            break;
        case 1:
            bytes[at] = char(noise.next() >> 8);
            break;
        case 2:
            bytes.remove(at, 1 + noise.below(3));
            break;
        case 3:
            bytes.insert(at, noise.bytes(1 + noise.below(4)));
            break;
        case 4:
            bytes.truncate(at);
            break;
        default:
            bytes.insert(at, bytes.mid(noise.below(int(bytes.size())), noise.below(16)));
            break;
        }
    }
    return bytes;
}

// The rounds of a random-input test: the base count times KENSA_FUZZ_ROUNDS (an integer, 1 by default)
inline int fuzzRounds(int base)
{
    return base * std::clamp(qEnvironmentVariableIntValue("KENSA_FUZZ_ROUNDS"), 1, 10000);
}
