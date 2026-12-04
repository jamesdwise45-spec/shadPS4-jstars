// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// media_gate_test.cpp -- the movie frame clock (media_gate.h): the switch, frames -> ms, and the controller windows
// with real threads: a controller's work happens only inside a window, the boundary waits for every live
// controller, a stuck controller costs one bounded wait, controllers come and go. Two "copies" whose controllers run
// at different real speeds see their events between the same two boundaries.

#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "jstars/net/media_gate.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;

namespace {

// One copy: a main thread with `frames` boundaries; a controller that sees an event queued at frame `queued_at` and
// "delivers" it in its next window, after `work_us` of real work. Returns the frame on which the event was seen.
uint64_t RunCopy(uint64_t frames, uint64_t queued_at, int work_us) {
    MediaGate::Gate gate;
    std::atomic<uint64_t> frame{0};
    std::atomic<bool> queued{false}, delivered{false}, stop{false};
    std::atomic<uint64_t> seen_at{0};
    std::thread controller([&] {
        const int slot = gate.Register();
        while (!stop.load()) {
            uint64_t gen = 0;
            if (!gate.WaitWindow(slot, gen, 2000)) {
                continue;
            }
            if (queued.load() && !delivered.load()) {
                std::this_thread::sleep_for(std::chrono::microseconds(work_us));
                delivered.store(true);
            }
            gate.Done(slot, gen);
        }
        gate.Unregister(slot);
    });
    while (gate.Live() == 0) {
        std::this_thread::yield();
    }
    for (uint64_t f = 1; f <= frames; ++f) {
        gate.Open(1'000'000); // boundary
        frame.store(f);
        // the frame runs: the game queues the event mid-frame and polls the delivered flag
        if (f == queued_at) {
            queued.store(true);
        }
        if (delivered.load() && seen_at.load() == 0) {
            seen_at.store(f);
        }
        std::this_thread::sleep_for(std::chrono::microseconds(300));
    }
    stop.store(true);
    controller.join();
    return seen_at.load();
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);

    { // switch and clock
        CHECK(!MediaGate::ParseOn(nullptr, nullptr), "no netplay: off");
        CHECK(!MediaGate::ParseOn("0", nullptr), "JSTARS_NETPLAY=0: off");
        CHECK(MediaGate::ParseOn("host", nullptr) && MediaGate::ParseOn("join:X", nullptr), "netplay: on");
        CHECK(!MediaGate::ParseOn("host", "0"), "JSTARS_NETPLAY_DET_MOVIE=0: off");
        CHECK(MediaGate::FramesToMs(30, 33333) == 999, "30 frames = 999 ms (%llu)",
              (unsigned long long)MediaGate::FramesToMs(30, 33333));
        CHECK(MediaGate::FramesToMs(0, 33333) == 0, "frame 0");
        CHECK(MediaGate::FramesToMs(600000, 33333) == 19'999'800, "5.5 h without overflow (%llu)",
              (unsigned long long)MediaGate::FramesToMs(600000, 33333));
        MediaGate::Configure(true);
        CHECK(MediaGate::On(), "Configure(true)");
        MediaGate::Configure(false);
        CHECK(!MediaGate::On(), "Configure(false)");
        MediaGate::SetFrame(42, 16667);
        CHECK(MediaGate::Frame() == 42 && MediaGate::PeriodUs() == 16667, "frame and period");
        MediaGate::SetFrame(43, 0);
        CHECK(MediaGate::Frame() == 43 && MediaGate::PeriodUs() == 16667, "period 0 keeps the period");
    }
    { // no controller: a boundary does not wait
        MediaGate::Gate g;
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(g.Open(1'000'000), "open with nobody registered");
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(50), "and returns at once");
        CHECK(g.Windows() == 0, "no window counted");
    }
    { // events land between the same boundaries whatever the controller's speed
        const uint64_t fast = RunCopy(40, 10, 50);
        const uint64_t slow = RunCopy(40, 10, 4000);
        const uint64_t slower = RunCopy(40, 10, 12000);
        CHECK(fast == 11 && slow == 11 && slower == 11, "event seen on frame 11 in every copy (%llu %llu %llu)",
              (unsigned long long)fast, (unsigned long long)slow, (unsigned long long)slower);
    }
    { // a stuck controller: the boundary waits once, bounded, and counts a timeout
        MediaGate::Gate g;
        const int slot = g.Register();
        CHECK(slot >= 0 && g.Live() == 1, "registered");
        const auto t0 = std::chrono::steady_clock::now();
        CHECK(!g.Open(20'000), "times out");
        const auto waited = std::chrono::steady_clock::now() - t0;
        CHECK(waited >= std::chrono::milliseconds(19) && waited < std::chrono::milliseconds(500), "bounded wait");
        CHECK(g.Timeouts() == 1, "timeout counted");
        uint64_t gen = 0;
        CHECK(g.WaitWindow(slot, gen, 0) && gen == 1, "the stuck controller still sees the window later");
        g.Done(slot, gen);
        CHECK(!g.WaitWindow(slot, gen, 1000), "served: nothing newer");
        g.Unregister(slot);
        CHECK(g.Live() == 0 && g.Open(1000), "unregistered: no wait");
    }
    { // a controller registering mid-run starts with the next window; slots run out cleanly
        MediaGate::Gate g;
        const int a = g.Register();
        std::thread t([&] {
            uint64_t gen = 0;
            while (!g.WaitWindow(a, gen, 1000)) {
            }
            g.Done(a, gen);
        });
        CHECK(g.Open(1'000'000), "window served");
        t.join();
        const int b = g.Register();
        uint64_t gen = 0;
        CHECK(!g.WaitWindow(b, gen, 1000), "new slot does not serve an old window");
        g.Unregister(a);
        g.Unregister(b);
        std::vector<int> slots;
        for (int i = 0; i < MediaGate::Gate::kMaxSlots + 2; ++i) {
            slots.push_back(g.Register());
        }
        CHECK(slots[MediaGate::Gate::kMaxSlots] == -1 && slots[MediaGate::Gate::kMaxSlots - 1] >= 0,
              "slots run out with -1");
        for (int s : slots) {
            g.Unregister(s);
        }
        CHECK(g.Live() == 0, "all released");
    }
    return Check::Finish("media_gate_test");
}
