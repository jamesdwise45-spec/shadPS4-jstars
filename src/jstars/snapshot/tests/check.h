// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <cstdio>

// Minimal check harness for the snapshot host tests. A test with zero checks fails.
namespace JStars::Snapshot::Test {

inline std::uint64_t g_checks = 0;
inline std::uint64_t g_failures = 0;

inline void Check(bool ok, const char* expr, const char* file, int line) {
    ++g_checks;
    if (!ok) {
        if (++g_failures <= 50) {
            std::printf("FAIL %s:%d: %s\n", file, line, expr);
        }
    }
}

inline int Finish(const char* name) {
    std::printf("%s: %llu checks, %llu failures\n", name, (unsigned long long)g_checks,
                (unsigned long long)g_failures);
    return (g_failures || g_checks == 0) ? 1 : 0;
}

/// xorshift64* - deterministic test randomness.
struct Rng {
    std::uint64_t s;
    explicit Rng(std::uint64_t seed) : s(seed ? seed : 0x9e3779b97f4a7c15ULL) {}
    std::uint64_t Next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 0x2545f4914f6cdd1dULL;
    }
    std::uint64_t Below(std::uint64_t n) {
        return n ? Next() % n : 0;
    }
};

} // namespace JStars::Snapshot::Test

#define CHECK(c) ::JStars::Snapshot::Test::Check(static_cast<bool>(c), #c, __FILE__, __LINE__)
