// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// bench_test.cpp -- core bookkeeping cost per frame (session calls only: AdvanceFrame, Poll, SynchronizeState,
// SetChecksum, including packet encode/decode; host save/load/simulation excluded) for 4 PCs x 4 players at 100 ms RTT,
// 2 % loss, and for the 2 PC x 2 pads layout. Target: < 50 us per frame per PC. Build with /O2.

#include "check.h"
#include "harness.h"

using namespace JStars::Netcore;

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    double worst = 0;
    for (int layout = 0; layout < 2; ++layout) {
        Harness::RunConfig rc;
        rc.peers = layout == 0 ? 4 : 2;
        rc.players = 4;
        rc.frames = Check::g_long ? 20000 : 6000;
        rc.seed = 123;
        rc.link_fwd = Harness::Link(100, 8, 0.02);
        rc.link_back = Harness::Link(100, 8, 0.02);
        rc.base.initial_delay = 0;
        rc.base.adaptive_delay = false; // worst case: delay 0 = most prediction and re-runs
        rc.base.min_delay = 0;
        rc.measure_overhead = true;
        const auto r = Harness::Run(rc);
        CHECK(r.ok, "bench run correct: %s", r.why.c_str());
        double mean = 0;
        for (const auto& p : r.peers)
            mean += p.overhead_us_per_frame;
        mean /= double(r.peers.size());
        std::printf("  %d PCs x 4 players: max %.2f us/frame, mean %.2f us/frame, resim %.2f/frame, depth %.2f\n",
                    rc.peers, r.Overhead(), mean, r.ResimPerFrame(), r.AvgDepth());
        worst = std::max(worst, r.Overhead());
        RESULT(layout == 0 ? "overhead_us_per_frame_4pc_max" : "overhead_us_per_frame_2pc4p_max", "%.2f", r.Overhead());
        RESULT(layout == 0 ? "overhead_us_per_frame_4pc_mean" : "overhead_us_per_frame_2pc4p_mean", "%.2f", mean);
    }
    CHECK(worst < 50.0, "bookkeeping < 50 us per frame (worst %.2f)", worst);
    return Check::Finish("bench_test");
}
