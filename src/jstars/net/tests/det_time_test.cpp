// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// det_time_test.cpp -- frame-derived main-thread time (det_time.h): two copies that read the clock at different real
// moments but in the same per-frame call pattern see identical values; values never go backwards; other threads and
// the time before the first boundary keep the real clock; TSC conversion does not overflow.

#include <cstdio>
#include <thread>
#include <vector>

#include "jstars/net/det_time.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;

int main(int argc, char** argv) {
    Check::Init(argc, argv);

    { // two copies, same call pattern, different real time: same values
        DetTime::Clock a, b;
        std::vector<uint64_t> va, vb;
        for (uint64_t f = 1; f < 2000; ++f) {
            const int calls = 1 + int(f % 3);
            for (int k = 0; k < calls; ++k) {
                va.push_back(a.Now(f, 1'000'000 + f * 40'000));
                vb.push_back(b.Now(f, 3'000'000 + f * 29'000 + (f % 7) * 5000));
            }
        }
        CHECK(va == vb, "copies agree");
        bool mono = true;
        for (size_t i = 1; i < va.size(); ++i)
            mono &= va[i] > va[i - 1];
        CHECK(mono, "strictly increasing");
        CHECK(va.front() == DetTime::kDefaultBaseUs + 33333, "frame 1 = base + one period (%llu)",
              (unsigned long long)va.front());
    }
    { // calls within a frame advance 1 us each; a polling loop passes the frame's end, the next frame stays monotonic
        DetTime::Clock c(1000, 0);
        uint64_t last = 0;
        for (int k = 0; k < 5000; ++k)
            last = c.Now(10);
        CHECK(last == 10 * 1000 + 4999, "a polling loop keeps advancing (%llu)", (unsigned long long)last);
        CHECK(c.Now(11) == last + 1, "next frame after a long poll: still increasing");
        CHECK(c.Now(20) == 20 * 1000, "later frames start on their period again");
        DetTime::Clock d(1000, 0);
        for (int k = 0; k < 5000; ++k)
            d.Now(10);
        CHECK(d.Now(11) == last + 1, "same call pattern, same values");
    }
    { // real time before the takeover already past the base: base moves up, still monotonic
        DetTime::Clock c(33333, 60'000'000);
        const uint64_t v = c.Now(5, 75'000'000);
        CHECK(c.BaseMoves() == 1 && c.Base() == 120'000'000 && v > 75'000'000, "base moved to %llu",
              (unsigned long long)c.Base());
        DetTime::Clock d(33333, 60'000'000);
        d.Now(5, 59'000'000);
        CHECK(d.BaseMoves() == 0, "no move below the base");
    }
    { // TSC conversion
        CHECK(DetTime::UsToTicks(1'000'000, 1'594'000'000) == 1'594'000'000ULL, "1 s");
        CHECK(DetTime::UsToTicks(33333, 1'000'000'000) == 33'333'000ULL, "one frame");
        const uint64_t big = DetTime::UsToTicks(10'000'000'000'000ULL, 2'133'000'000ULL); // 115 days
        CHECK(big == 10'000'000ULL * 2'133'000'000ULL, "no overflow at 115 days");
    }
    { // process-wide switch: off -> nothing; on -> only the boundary thread, from its first boundary
        uint64_t out = 0;
        DetTime::Configure(false, 33333, DetTime::kDefaultBaseUs);
        DetTime::OnBoundary(5);
        CHECK(!DetTime::ProcessTimeUs(123, out) && !DetTime::Tsc(0, 1'000'000'000, out), "off: real clock");
        CHECK(DetTime::FrameTimeUs() == 0, "off: no frame time");

        DetTime::Configure(true, 33333, DetTime::kDefaultBaseUs);
        std::vector<uint64_t> main_vals;
        bool before_ok = false, other_ok = false;
        std::thread main_thread([&] {
            uint64_t v = 0;
            before_ok = !DetTime::ProcessTimeUs(2'000'000, v); // before the first boundary: real
            for (uint64_t f = 1; f <= 30; ++f) {
                DetTime::OnBoundary(f);
                DetTime::ProcessTimeUs(9'999'999'999ULL, v); // the real value is ignored now
                main_vals.push_back(v);
                uint64_t t = 0;
                DetTime::Tsc(1'000'000, 1'000'000'000, t);
                main_vals.push_back(t);
            }
        });
        main_thread.join();
        std::thread other([&] {
            uint64_t v = 0;
            other_ok = !DetTime::ProcessTimeUs(5, v) && !DetTime::Tsc(0, 1, v);
        });
        other.join();
        CHECK(before_ok, "main thread before its first boundary: real clock");
        CHECK(other_ok, "other threads: real clock");
        CHECK(main_vals.size() == 60 && main_vals[0] == DetTime::kDefaultBaseUs + 33333,
              "frame 1 process time %llu", main_vals.empty() ? 0ULL : (unsigned long long)main_vals[0]);
        CHECK(main_vals.size() == 60 &&
                  main_vals[1] == 1'000'000 + DetTime::UsToTicks(DetTime::kDefaultBaseUs + 33333 + 1, 1'000'000'000),
              "TSC follows the same clock");
        CHECK(main_vals.size() == 60 && main_vals[58] == DetTime::kDefaultBaseUs + 30 * 33333,
              "frame 30 process time");
        CHECK(DetTime::DeterministicReads() == 60, "60 reads answered (%llu)",
              (unsigned long long)DetTime::DeterministicReads());
        CHECK(DetTime::FrameTimeUs() == DetTime::kDefaultBaseUs + 30 * 33333, "frame time for pad timestamps");
        DetTime::Configure(false, 33333, DetTime::kDefaultBaseUs);
    }
    return Check::Finish("det_time_test");
}
