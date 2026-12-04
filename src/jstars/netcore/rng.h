// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// rng.h -- small seeded PRNG (xoshiro256**) for the simulated network and tests. Same sequence on every platform.
#pragma once

#include <cstdint>

#include "hash.h"

namespace JStars::Netcore {

class Rng {
public:
    explicit Rng(uint64_t seed = 1) { Seed(seed); }
    void Seed(uint64_t seed) {
        uint64_t x = seed;
        for (auto& v : s_) {
            x += 0x9E3779B97F4A7C15ULL;
            v = Mix64(x);
        }
    }
    uint64_t Next() {
        const uint64_t result = Rotl(s_[1] * 5, 7) * 9;
        const uint64_t t = s_[1] << 17;
        s_[2] ^= s_[0];
        s_[3] ^= s_[1];
        s_[1] ^= s_[2];
        s_[0] ^= s_[3];
        s_[2] ^= t;
        s_[3] = Rotl(s_[3], 45);
        return result;
    }
    // [0, n)
    uint32_t Below(uint32_t n) { return n ? uint32_t((Next() >> 32) * uint64_t(n) >> 32) : 0; }
    // [0, 1)
    double Real() { return double(Next() >> 11) * (1.0 / 9007199254740992.0); }
    bool Chance(double p) { return p > 0 && Real() < p; }
    // uniform in [-a, a]
    double Sym(double a) { return (Real() * 2.0 - 1.0) * a; }

private:
    static uint64_t Rotl(uint64_t x, int k) { return (x << k) | (x >> (64 - k)); }
    uint64_t s_[4]{};
};

} // namespace JStars::Netcore
