// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host tests for cri_clock.h: CRI's clocks computed from the frame clock agree on every PC whatever its TSC
// frequency and CRI's own base, are constant within a frame and step by one frame per released game frame.

#include <algorithm>
#include <cstdint>
#include <cstdio>

#include "jstars/net/cri_clock.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net::CriClock;

int main() {
    // switch
    CHECK(!ParseOn(nullptr, "1") && !ParseOn("0", "1") && !ParseOn("", "1"), "off without netplay");
    CHECK(!ParseOn("host", nullptr) && !ParseOn("host", "0") && !ParseOn("host", ""), "off by default");
    CHECK(ParseOn("host", "1") && ParseOn("join:abc", "1"), "on with =1");

    // CRI's millisecond clock and AtomEx timer step on two PCs with different TSC frequencies and bases
    const uint64_t freqs[] = {1'594'000'000ull, 2'133'000'000ull, 3'192'609'123ull, 2'899'999'997ull, 10'000'000ull};
    const uint64_t bases[] = {0ull, 123'456'789ull, 98'765'432'101ull, 7ull};
    bool ms_exact = true, ms_same = true, step_clamped = true, step_whole = true;
    uint64_t worst_step = 0, best_step = UINT64_MAX;
    for (const uint64_t f : freqs) {
        for (const uint64_t b : bases) {
            uint64_t prev_ticks = 0;
            for (uint64_t u = 0; u < 20000; u += (u < 200 ? 1 : 37)) {
                const uint64_t t = TicksFor(b, f, FrameUs(u));
                const uint64_t ms = CriMs(t, b, f);
                const uint64_t want = FrameUs(u) / 1000;
                if (ms != want) {
                    if (ms_exact)
                        std::printf("  f=%llu b=%llu u=%llu: ms %llu, want %llu\n", (unsigned long long)f,
                                    (unsigned long long)b, (unsigned long long)u, (unsigned long long)ms,
                                    (unsigned long long)want);
                    ms_exact = false;
                }
                ms_same = ms_same && uint32_t(ms) == uint32_t(want);
                if (u > 0 && u < 200) {
                    const uint64_t step = CriUsStep(t, prev_ticks, f);
                    worst_step = step < worst_step || worst_step == 0 ? step : worst_step;
                    best_step = std::max(best_step == UINT64_MAX ? 0 : best_step, step);
                    // CRI clamps the step at 2 x parallel_freq x 1e6 / server_freq = 33 333 us (60 Hz, 1)
                    step_clamped = step_clamped && step >= 33333;
                    const uint64_t dms = CriMs(t, b, f) - CriMs(prev_ticks, b, f);
                    step_whole = step_whole && (dms == 33 || dms == 34);
                }
                prev_ticks = t;
            }
        }
    }
    CHECK(ms_exact, "CRI's ms clock is exactly the frame clock's ms for every frequency and base");
    CHECK(ms_same, "same 32-bit ms value (the random seed) on every PC");
    CHECK(step_clamped, "AtomEx timer step reaches its 33333 us clamp every frame (smallest %llu, largest %llu)",
          (unsigned long long)worst_step, (unsigned long long)best_step);
    CHECK(step_whole, "the tween clock moves 33 or 34 ms per frame");

    // 30 frames = one second of fade (500 ms fade-out + 500 ms end delay ends on frame 30 after the Stop)
    {
        const uint64_t f = 1'594'000'000ull, b = 555;
        uint64_t acc = 0;
        int frames = 0;
        uint64_t last = CriMs(TicksFor(b, f, FrameUs(11248)), b, f);
        for (uint64_t u = 11249; acc < 1000; ++u, ++frames) {
            const uint64_t now = CriMs(TicksFor(b, f, FrameUs(u)), b, f);
            acc += now - last;
            last = now;
        }
        CHECK(frames == 30, "a 1000 ms fade completes on the 30th frame after the Stop (%d)", frames);
    }

    // a rewind gives the same values again (a function of the released frames only)
    CHECK(TicksFor(9, 2'133'000'000ull, FrameUs(500)) == TicksFor(9, 2'133'000'000ull, FrameUs(500)) &&
              TicksFor(9, 2'133'000'000ull, FrameUs(499)) < TicksFor(9, 2'133'000'000ull, FrameUs(500)),
          "pure function of the frame count, increasing");
    // the switch from real time is a step forward: base far above any real uptime before netplay starts
    CHECK(FrameUs(0) == 3600ull * 1000000ull, "base is an hour");

    std::printf("RESULT cri_clock steps %llu..%llu us\n", (unsigned long long)worst_step,
                (unsigned long long)best_step);
    return Check::Finish("cri_clock_test");
}
