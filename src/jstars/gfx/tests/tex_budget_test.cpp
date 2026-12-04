// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// VRAM ledger: limit accounting, LRU order, eviction only of entries the GPU is done with and that sat idle, no
// partial eviction, and the per-bind Touch cost.

#include <chrono>
#include <cstdint>
#include <vector>

#include "jstars/gfx/tests/check.h"
#include "jstars/gfx/tex_budget.h"

using namespace JStars::Gfx;

int main() {
    constexpr std::uint64_t MB = 1ull << 20;
    const auto all_done = [](std::uint64_t) { return true; };

    {
        Budget b(300 * MB);
        CHECK(b.Fits(300 * MB) && !b.Fits(300 * MB + 1), "empty fits limit");
        b.Add(1, 100 * MB, 10);
        b.Add(2, 100 * MB, 11);
        b.Add(3, 90 * MB, 12);
        CHECK(b.Used() == 290 * MB && b.Count() == 3, "used %llu", static_cast<unsigned long long>(b.Used()));
        CHECK(b.Fits(10 * MB) && !b.Fits(11 * MB), "remaining space");
        // Re-adding a key replaces its size instead of double counting.
        b.Add(3, 80 * MB, 13);
        CHECK(b.Used() == 280 * MB && b.Count() == 3, "re-add");

        // Nothing to evict when it already fits.
        CHECK(b.PickVictims(20 * MB, 1000, 64, all_done).empty(), "fits: no victims");

        // Coldest first: key 1 (tick 10).
        auto v = b.PickVictims(50 * MB, 1000, 64, all_done);
        CHECK(v.size() == 1 && v[0] == 1, "coldest is 1");

        // Touch 1, now 2 is coldest.
        CHECK(b.Touch(1, 500), "touch");
        v = b.PickVictims(50 * MB, 1000, 64, all_done);
        CHECK(v.size() == 1 && v[0] == 2, "coldest is 2 after touch");

        // Need 130 MB beyond 20 free -> 110 MB: 2 (100) then 3 (80).
        v = b.PickVictims(130 * MB, 1000, 64, all_done);
        CHECK(v.size() == 2 && v[0] == 2 && v[1] == 3, "two victims");

        // Recently used entries are skipped (min idle); not enough left -> nothing at all.
        v = b.PickVictims(130 * MB, 520, 64, all_done); // 1 touched at 500: idle 20 < 64
        CHECK(v.size() == 2 && v[0] == 2 && v[1] == 3, "idle rule keeps 1");
        v = b.PickVictims(290 * MB, 520, 64, all_done);
        CHECK(v.empty(), "impossible without 1 -> empty, no partial eviction");

        // GPU not done with tick 11 -> 2 is skipped.
        v = b.PickVictims(50 * MB, 1000, 64, [](std::uint64_t t) { return t != 11; });
        CHECK(v.size() == 1 && v[0] == 3, "busy entry skipped");

        // More than the limit can never fit.
        CHECK(b.PickVictims(301 * MB, 5000, 0, all_done).empty(), "over limit");

        CHECK(b.Remove(2) && !b.Remove(2), "remove once");
        CHECK(b.Used() == 180 * MB && !b.Contains(2) && b.Contains(1), "after remove");
        CHECK(!b.Touch(2, 1), "touch removed");
        CHECK(b.Peak() == 290 * MB, "peak %llu", static_cast<unsigned long long>(b.Peak()));
    }

    // A fight-sized working set against the default budget: 260 entries of ~1.3 MB (x2 BC7 of 512x512 art plus
    // mips) fit in 300 MB; streaming in more evicts only cold entries.
    {
        Budget b(300 * MB);
        const std::uint64_t entry = 1398128; // BC7 1024x1024 full chain
        std::uint64_t tick = 0;
        int added = 0;
        for (std::uint64_t k = 1; k <= 260; ++k) {
            if (b.Fits(entry)) {
                b.Add(k, entry, ++tick);
                ++added;
            }
        }
        CHECK(added == 224, "added %d", added); // floor(300 MB / 1.333 MB)
        tick += 1000;
        // Keep the last 100 hot.
        for (std::uint64_t k = 125; k <= 224; ++k) {
            b.Touch(k, tick);
        }
        const auto v = b.PickVictims(50 * entry, tick + 10, 64, all_done);
        bool only_cold = !v.empty();
        for (auto k : v) {
            only_cold &= k < 125;
        }
        CHECK(only_cold && v.size() == 50, "evicts %zu cold entries", v.size());
    }

    // Touch cost (per bound texture per draw).
    {
        Budget b(1ull << 40);
        for (std::uint64_t k = 0; k < 4096; ++k) {
            b.Add(k, 1, 0);
        }
        const auto t0 = std::chrono::steady_clock::now();
        std::uint64_t ok = 0;
        for (std::uint64_t i = 0; i < 4000000; ++i) {
            ok += b.Touch((i * 2654435761ull) & 4095, i >> 6);
        }
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
        CHECK(ok == 4000000, "touches");
        RESULT("budget_touch_ns", "%.1f", ns / 4000000.0);
    }

    return Check::Finish("tex_budget_test");
}
