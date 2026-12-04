// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// audio_gate_test.cpp -- frame-paced guest audio (audio_gate.h) with simulated producer threads: the switch, the
// budget math, the boundary wait (every live writer parked at the new budget, so the audio state is frozen while the
// frame runs), two "copies" whose audio threads run at different real speeds seeing a voice end on the same frame,
// one thread writing two ports of different sizes, idle / slow writers (bounded waits, counters), rewinds (budget and
// counts restored, re-run buffers muted, the first live buffer marked as a join), the free-run valve, disengage,
// port close, the boundary thread bypass, and the CRI server pass against a fake ticker. Plus the host side effects
// held during re-runs (host_effects.h).

#include <atomic>
#include <chrono>
#include <cstdio>
#include <random>
#include <thread>
#include <vector>

#include "jstars/net/audio_gate.h"
#include "jstars/net/audio_ring.h"
#include "jstars/net/host_effects.h"
#include "jstars/net/load_sync.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;
using AudioGate::Gate;
using AudioGate::Take;

namespace {

void SleepUs(int64_t us) {
    std::this_thread::sleep_for(std::chrono::microseconds(us));
}

// Busy work: Windows sleeps round up to the timer period (often 15.6 ms), far longer than a buffer's mix.
void SpinUs(int64_t us) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < end) {
        std::this_thread::yield();
    }
}

// A simulated CRI audio output thread: mixes one buffer (`mix_us` of work, jittered), then hands it to the port.
struct Producer {
    Gate& gate;
    std::vector<int> ports;
    std::vector<uint32_t> sizes;
    int mix_us = 200;
    unsigned seed = 1;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> played{0}, muted{0}, joins{0}, offs{0};
    std::thread t;

    Producer(Gate& g, std::vector<int> p, std::vector<uint32_t> s, int mix, unsigned sd)
        : gate(g), ports(std::move(p)), sizes(std::move(s)), mix_us(mix), seed(sd) {}
    void Start() {
        t = std::thread([this] {
            std::mt19937 rng(seed);
            while (!stop.load()) {
                for (size_t i = 0; i < ports.size() && !stop.load(); ++i) {
                    if (mix_us > 0) {
                        SpinUs(mix_us / 2 + int(rng() % unsigned(mix_us)));
                    }
                    const Take k = gate.Acquire(ports[i], sizes[i]);
                    switch (k) {
                    case Take::Play:
                        ++played;
                        break;
                    case Take::PlayJoin:
                        ++played;
                        ++joins;
                        break;
                    case Take::Mute:
                        ++muted;
                        break;
                    case Take::Off:
                        ++offs;
                        SleepUs(500); // the stock path would block on the real-time timer here
                        break;
                    case Take::Closed:
                        break;
                    }
                }
            }
        });
    }
    void Stop() {
        stop.store(true);
        gate.Disengage();
        if (t.joinable()) {
            t.join();
        }
    }
};

// Engages the gate (frame 0, no budget) and waits until `writers` producer threads are parked at it.
void Prime(Gate& g, uint64_t writers) {
    g.Step(0, false, 0);
    for (int i = 0; i < 2000 && g.GetStats().writers < writers; ++i) {
        SpinUs(1000);
    }
    SpinUs(2000);
}

// One copy: `frames` boundaries; a voice of `voice_samples` on port 0 "ends" on the first frame whose boundary leaves
// done x 256 >= voice_samples. During each frame the game polls the count several times (it must not move).
struct CopyResult {
    int64_t end_frame = -1;
    uint64_t moved_mid_frame = 0;
    uint64_t timeouts = 0;
    std::vector<uint64_t> done_per_frame;
};
CopyResult RunCopy(int frames, int mix_us, unsigned seed, uint64_t voice_samples) {
    AudioGate::Config cfg;
    cfg.max_wait_us = 200000;
    Gate gate(cfg);
    Producer p(gate, {0}, {256}, mix_us, seed);
    p.Start();
    Prime(gate, 1);
    CopyResult r;
    for (int f = 1; f <= frames; ++f) {
        gate.Step(f, false, 1);
        const uint64_t d = gate.Done(0);
        r.done_per_frame.push_back(d);
        if (r.end_frame < 0 && d * 256 >= voice_samples) {
            r.end_frame = f;
        }
        for (int k = 0; k < 3; ++k) { // the frame runs; the game polls the status
            SpinUs(300);
            if (gate.Done(0) != d) {
                ++r.moved_mid_frame;
            }
        }
    }
    r.timeouts = gate.GetStats().timeouts;
    p.Stop();
    return r;
}

// Fake LoadSync probe: one ticker that finishes a pass `pass_us` after a kick, or sits blocked.
class FakeTicker final : public LoadSync::Probe {
public:
    int tickers = 1;
    bool stuck_blocked = false;
    bool deaf = false; // never wakes
    int64_t pass_us = 300;
    int64_t (*now)() = nullptr;
    uint64_t gen = 1, passed = 0;
    int64_t kicked_at = -1;
    int kicks = 0;
    LoadSync::Sample Read() override {
        LoadSync::Sample s;
        s.tickers = uint32_t(tickers);
        s.gen = gen;
        if (tickers > 0) {
            auto& t = s.ticker[0];
            if (!deaf && !stuck_blocked && kicked_at >= 0 && now() - kicked_at >= pass_us) {
                passed = gen;
            }
            t.passed_gen = passed;
            t.blocked = stuck_blocked && kicked_at >= 0;
            t.asleep = !t.blocked && (passed < gen) && (deaf || kicked_at < 0);
        }
        return s;
    }
    uint64_t Kick() override {
        ++kicks;
        ++gen;
        kicked_at = now();
        return gen;
    }
    uint64_t OrderHash(uint64_t, uint64_t) override { return 0; }
    std::string SlotName(int) override { return "CRI Server Manager"; }
};

int64_t RealNow() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);

    // ---- switch
    CHECK(!AudioGate::ParseOn(nullptr, nullptr), "off without netplay");
    CHECK(!AudioGate::ParseOn("", nullptr) && !AudioGate::ParseOn("0", nullptr), "empty / 0 netplay: off");
    CHECK(!AudioGate::ParseOn("host", nullptr) && !AudioGate::ParseOn("host", ""), "off by default under netplay");
    CHECK(AudioGate::ParseOn("join:ABCD", "1"), "on with =1");
    CHECK(!AudioGate::ParseOn("host", "0"), "=0 turns it off");
    CHECK(!AudioGate::On(), "process switch off until Configure");

    // ---- budget math (30 Hz frame of 33333 us, 48 kHz)
    {
        Gate g;
        g.Step(1, false, 0);
        CHECK(g.Allowed(0) == 0, "no size yet");
        // A writer that only waits (consume=false) registers the port sizes.
        std::thread t([&] {
            g.Acquire(0, 256, false);
            g.Acquire(1, 1024, false);
        });
        SleepUs(5000); // parked on port 0 at budget 0
        g.Step(2, false, 1);
        CHECK(g.Units() == 1, "1 unit");
        CHECK(g.Allowed(0) == 6, "1 frame = 1599.98 samples = 6 buffers of 256 (got %llu)",
              (unsigned long long)g.Allowed(0));
        g.Step(3, false, 1);
        CHECK(g.Allowed(0) == 12, "2 frames = 12 buffers (got %llu)", (unsigned long long)g.Allowed(0));
        for (int f = 4; f <= 31; ++f) {
            g.Step(f, false, 1);
        }
        CHECK(g.Units() == 30, "30 units");
        CHECK(g.Allowed(0) == 187, "30 frames = 47999.5 samples = 187 buffers (got %llu)",
              (unsigned long long)g.Allowed(0));
        CHECK(g.Allowed(1) == 46, "1024-sample port: 46 buffers (got %llu)", (unsigned long long)g.Allowed(1));
        g.Disengage();
        t.join();
    }
    {
        // Exact integer math: no drift over a long match (10 minutes = 18000 frames).
        Gate g;
        g.Step(0, false, 0);
        std::thread t([&] { g.Acquire(0, 256, false); });
        SleepUs(5000);
        g.Step(1, false, 18000);
        t.join();
        const uint64_t expect = uint64_t(18000) * 48000 * 33333 / (1000000ull * 256);
        CHECK(g.Allowed(0) == expect, "18000 frames: %llu buffers", (unsigned long long)expect);
        g.Disengage();
    }

    // ---- boundary wait: the audio state is frozen while the frame runs; equal per-frame counts across copies whose
    //      audio threads run at different speeds; the voice ends on the same frame
    {
        const uint64_t voice = 48000ull * 2 + 777; // a 2 s line
        const CopyResult a = RunCopy(90, 100, 7, voice);
        const CopyResult b = RunCopy(90, 600, 99, voice);
        CHECK(a.moved_mid_frame == 0 && b.moved_mid_frame == 0, "count frozen during the frame (%llu, %llu)",
              (unsigned long long)a.moved_mid_frame, (unsigned long long)b.moved_mid_frame);
        CHECK(a.done_per_frame == b.done_per_frame, "same count at every boundary on both copies");
        CHECK(a.end_frame == b.end_frame && a.end_frame > 0, "voice end on the same frame (%lld vs %lld)",
              (long long)a.end_frame, (long long)b.end_frame);
        CHECK(a.end_frame == 61, "2 s + 777 samples ends at frame 61 (got %lld)", (long long)a.end_frame);
        CHECK(a.timeouts == 0 && b.timeouts == 0, "no boundary timeouts");
        std::printf("RESULT audio_gate_voice_end_frame %lld\n", (long long)a.end_frame);
    }

    // ---- one thread, two ports of different sizes (MAIN 256 + BGM 512): no timeouts, deterministic
    {
        auto run = [](int mix, unsigned seed) {
            AudioGate::Config cfg;
            cfg.max_wait_us = 200000;
            Gate g(cfg);
            Producer p(g, {0, 8}, {256, 512}, mix, seed);
            p.Start();
            Prime(g, 1);
            std::vector<uint64_t> seq;
            for (int f = 1; f <= 60; ++f) {
                g.Step(f, false, 1);
                seq.push_back(g.Done(0) * 1000 + g.Done(8));
                SpinUs(200);
            }
            const auto st = g.GetStats();
            p.Stop();
            return std::make_pair(seq, st.timeouts);
        };
        const auto a = run(80, 3), b = run(400, 4);
        CHECK(a.second == 0 && b.second == 0, "two ports on one thread: no timeouts (%llu, %llu)",
              (unsigned long long)a.second, (unsigned long long)b.second);
        CHECK(a.first == b.first, "two ports on one thread: same counts on both copies");
    }

    // ---- an idle writer costs one bounded wait, then nothing; a slow writer times out (counted, bounded)
    {
        AudioGate::Config cfg;
        cfg.idle_us = 5000;
        cfg.max_wait_us = 30000;
        Gate g(cfg);
        g.Step(1, false, 0);
        std::thread once([&] {
            g.Acquire(2, 256); // no budget yet: parks until the next boundary, then goes away for good
        });
        SleepUs(3000);
        g.Step(2, false, 1);
        once.join();
        const auto t0 = RealNow();
        for (int f = 3; f <= 21; ++f) {
            g.Step(f, false, 1);
        }
        const int64_t ms = (RealNow() - t0) / 1000;
        const auto st = g.GetStats();
        CHECK(st.idle_marks == 1, "writer marked idle once (%llu)", (unsigned long long)st.idle_marks);
        CHECK(st.timeouts == 0, "no timeouts for an idle writer");
        CHECK(ms < 40, "19 boundaries after the idle mark took %lld ms", (long long)ms);
        g.Disengage();
    }
    {
        AudioGate::Config cfg;
        cfg.idle_us = 100000;
        cfg.max_wait_us = 20000;
        Gate g(cfg);
        Producer slow(g, {0}, {256}, 12000, 5); // 6 buffers x ~12 ms > 20 ms cap
        slow.Start();
        Prime(g, 1);
        const auto t0 = RealNow();
        for (int f = 1; f <= 5; ++f) {
            const auto r = g.Step(f, false, 1);
            CHECK(r.waited_us <= 20000 + 35000, "wait bounded, Windows timer slack (%lld us)", (long long)r.waited_us);
        }
        const auto st = g.GetStats();
        CHECK(st.timeouts >= 3, "slow writer: timeouts counted (%llu)", (unsigned long long)st.timeouts);
        CHECK((RealNow() - t0) / 1000 < 5 * 40, "5 boundaries bounded");
        slow.Stop();
    }

    // ---- rewind: budget and counts back to the frame's boundary; re-run buffers muted; first live one is a join
    {
        AudioGate::Config cfg;
        cfg.max_wait_us = 200000;
        Gate g(cfg);
        Producer p(g, {0}, {256}, 50, 11);
        p.Start();
        Prime(g, 1);
        std::vector<uint64_t> done_at(40, 0), units_at(40, 0);
        for (int f = 1; f <= 20; ++f) {
            g.Step(f, false, 1);
            done_at[f] = g.Done(0);
            units_at[f] = g.Units();
        }
        const uint64_t played_before = p.played.load();
        CHECK(p.muted.load() == 0, "no muted buffers before the rewind");
        // Rewind to frame 15 (its saved state is from before its Step): re-run 15..20 silently.
        for (int f = 15; f <= 20; ++f) {
            const auto r = g.Step(f, true, 1);
            CHECK(r.rewound == (f == 15), "rewound only at the first re-run frame (frame %d)", f);
            CHECK(g.Done(0) == done_at[f] && g.Units() == units_at[f],
                  "re-run frame %d: count %llu == first run %llu", f, (unsigned long long)g.Done(0),
                  (unsigned long long)done_at[f]);
        }
        CHECK(p.played.load() == played_before, "re-run frames played nothing (%llu new)",
              (unsigned long long)(p.played.load() - played_before));
        CHECK(p.muted.load() == done_at[20] - done_at[14], "re-run budget consumed as muted buffers (%llu vs %llu)",
              (unsigned long long)p.muted.load(), (unsigned long long)(done_at[20] - done_at[14]));
        g.Step(21, false, 1);
        CHECK(g.Done(0) == g.Allowed(0), "live again at the new budget");
        CHECK(p.joins.load() == 1, "first live buffer after the re-runs is a join (%llu)",
              (unsigned long long)p.joins.load());
        // Rewind to a frame older than the history: counted, left alone.
        g.Step(21 - Gate::kHistory - 5, true, 0);
        CHECK(g.GetStats().rewind_misses == 1, "rewind past the history counted");
        CHECK(g.GetStats().rewinds == 1, "one rewind");
        p.Stop();
    }

    // ---- the free-run valve: no boundary for free_run_us with the main thread outside a boundary
    {
        AudioGate::Config cfg;
        cfg.free_run_us = 20000;
        Gate g(cfg);
        g.Step(1, false, 0);
        std::atomic<int> got{0};
        std::thread a([&] {
            for (int i = 0; i < 3; ++i) {
                if (g.Acquire(0, 256) == Take::Play) {
                    ++got;
                }
            }
        });
        a.join(); // returns after ~20 ms (free run), three buffers
        CHECK(got.load() == 3 && g.GetStats().free_run == 3, "free run after 20 ms without a boundary");
        // Inside a boundary (waiting for the network): no free run.
        g.EnterBoundary();
        std::atomic<bool> done{false};
        std::thread b([&] {
            g.Acquire(0, 256);
            done = true;
        });
        SleepUs(60000);
        CHECK(!done.load(), "inside a boundary the writer stays parked");
        g.LeaveBoundary();
        g.Step(2, false, 10); // budget: 10 frames = 62 buffers, writer is 3 ahead
        b.join();
        CHECK(done.load(), "released by the next boundary");
        g.Disengage();
    }

    // ---- paced free run (pair 094318/094325: a 440 ms GPU stall granted 363k buffers in a burst). Free-run buffers
    //      are not counted against the budget (fix F): two copies that stall for different times count the same at
    //      every boundary, and the first boundary after the stall plays its whole budget (no frozen window)
    {
        auto run = [](int stall_ms, unsigned seed, uint64_t& free_run, int64_t& stall_real_us) {
            AudioGate::Config cfg;
            cfg.max_wait_us = 200000;
            cfg.free_run_us = 20000;
            cfg.ticker_hold_us = 0;
            Gate g(cfg);
            Producer p(g, {0}, {256}, 30, seed); // a fast mixer: unpaced, it would run thousands of buffers
            p.Start();
            Prime(g, 1);
            std::vector<uint64_t> seq;
            int f = 1;
            for (; f <= 20; ++f) {
                g.Step(f, false, 1);
                seq.push_back(g.Done(0));
            }
            const auto t0 = RealNow();
            SpinUs(stall_ms * 1000); // the main thread is stuck outside a boundary
            stall_real_us = RealNow() - t0;
            free_run = g.GetStats().free_run;
            for (; f <= 80; ++f) {
                g.Step(f, false, 1);
                seq.push_back(g.Done(0));
            }
            const bool converged = g.Done(0) == g.Allowed(0);
            p.Stop();
            return std::make_pair(seq, converged);
        };
        uint64_t fa = 0, fb = 0;
        int64_t sa = 0, sb = 0;
        const auto a = run(60, 21, fa, sa);
        const auto b = run(160, 22, fb, sb);
        // Paced: at most one buffer per 5.33 ms of the stall beyond the 20 ms threshold (+1 at the start, +2 slack).
        const uint64_t cap_a = uint64_t(std::max<int64_t>(sa - 20000, 0)) * 48000 / (1000000ull * 256) + 3;
        const uint64_t cap_b = uint64_t(std::max<int64_t>(sb - 20000, 0)) * 48000 / (1000000ull * 256) + 3;
        CHECK(fa > 0 && fa <= cap_a, "free run paced: %llu buffers in a %lld us stall (cap %llu)",
              (unsigned long long)fa, (long long)sa, (unsigned long long)cap_a);
        CHECK(fb > fa && fb <= cap_b, "longer stall, more but paced: %llu buffers in %lld us (cap %llu)",
              (unsigned long long)fb, (long long)sb, (unsigned long long)cap_b);
        CHECK(a.second && b.second, "both copies back at the budget after the stall");
        CHECK(a.first.back() == b.first.back(), "counts converge (%llu vs %llu)", (unsigned long long)a.first.back(),
              (unsigned long long)b.first.back());
        size_t first_equal = a.first.size();
        for (size_t i = a.first.size(); i-- > 0;) {
            if (a.first[i] != b.first[i]) {
                break;
            }
            first_equal = i;
        }
        CHECK(first_equal == 0, "budget counts equal at every boundary (first difference before %zu)", first_equal + 1);
        CHECK(a.first[20] - a.first[19] >= 6 && b.first[20] - b.first[19] >= 6,
              "the boundary after the stall plays its budget (%llu / %llu buffers)",
              (unsigned long long)(a.first[20] - a.first[19]), (unsigned long long)(b.first[20] - b.first[19]));
        std::printf("RESULT audio_gate_free_run_paced %llu/%llu buffers, budget counts equal throughout\n",
                    (unsigned long long)fa, (unsigned long long)fb);
    }

    // ---- CRI server hold: its timed sleeps outlast their timer until a boundary kick, unless the main thread has
    //      been outside a boundary for ticker_hold_us (then the timer runs as before)
    {
        AudioGate::Config cfg;
        cfg.ticker_hold_us = 30000;
        Gate g(cfg);
        CHECK(!g.HoldTicker(false), "not engaged: never held");
        g.Step(1, false, 1);
        CHECK(g.HoldTicker(false), "engaged, mid-frame: held");
        CHECK(g.HoldTicker(true) && g.GetStats().ticker_held == 1, "a held sleep counts once");
        SpinUs(40000);
        CHECK(!g.HoldTicker(true), "main thread out for 40 ms: the valve lets the timer run");
        CHECK(!g.HoldTicker(false) && g.GetStats().ticker_valve == 1, "valve counted once per stall");
        g.EnterBoundary();
        CHECK(g.HoldTicker(false), "main thread waiting inside a boundary: held again");
        g.LeaveBoundary();
        CHECK(g.HoldTicker(false), "frame starts: held");
        g.Step(2, false, 1);
        SpinUs(40000);
        CHECK(!g.HoldTicker(false) && g.GetStats().ticker_valve == 2, "next stall: valve again");
        g.Disengage();
        CHECK(!g.HoldTicker(false), "disengaged: never held");
        AudioGate::Config off = cfg;
        off.ticker_hold_us = 0;
        Gate g2(off);
        g2.Step(1, false, 1);
        CHECK(!g2.HoldTicker(false), "hold 0: off");
    }

    // ---- disengage, close, boundary-thread bypass
    {
        Gate g;
        g.Step(1, false, 0);
        CHECK(g.Acquire(0, 256) == Take::Off, "the boundary thread is never gated");
        CHECK(g.GetStats().bypassed == 1, "bypass counted");
        std::atomic<int> res{-1};
        std::thread a([&] { res = int(g.Acquire(3, 256)); });
        SleepUs(5000);
        g.ClosePort(3);
        a.join();
        CHECK(res.load() == int(Take::Closed), "closing the port releases its waiter");
        std::thread b([&] { res = int(g.Acquire(4, 256)); });
        SleepUs(5000);
        g.Disengage();
        b.join();
        CHECK(res.load() == int(Take::Off), "disengage releases waiters to the stock path");
        std::thread c([&] { res = int(g.Acquire(4, 256)); });
        c.join();
        CHECK(res.load() == int(Take::Off), "not engaged: Off at once");
    }

    // ---- gate + ring: what reaches the host ring is exactly the played buffers (re-runs muted)
    {
        AudioGate::Config cfg;
        cfg.max_wait_us = 200000;
        Gate g(cfg);
        AudioRing::Ring ring(2, 2400, 16000);
        g.Step(0, false, 0);
        std::atomic<bool> stop{false};
        std::atomic<uint64_t> pushed{0};
        std::thread w([&] {
            std::vector<int16_t> buf(512, 1000);
            while (!stop) {
                const Take k = g.Acquire(0, 256);
                if (k == Take::PlayJoin) {
                    ring.Join();
                }
                if (k == Take::Play || k == Take::PlayJoin) {
                    ring.PushS16(buf.data(), 256);
                    ++pushed;
                }
                if (k == Take::Off) {
                    break;
                }
            }
        });
        SpinUs(5000);
        for (int f = 1; f <= 30; ++f) {
            g.Step(f, false, 1);
        }
        for (int f = 25; f <= 30; ++f) {
            g.Step(f, true, 1);
        }
        g.Step(31, false, 1);
        stop = true;
        g.Disengage();
        w.join();
        const auto st = g.GetStats();
        CHECK(ring.GetStats().pushed == pushed.load() * 256 && pushed.load() == st.played,
              "ring holds the played buffers only (%llu buffers, %llu played, %llu muted)",
              (unsigned long long)pushed.load(), (unsigned long long)st.played, (unsigned long long)st.muted);
        CHECK(st.played > 0 && st.muted > 0, "played and muted buffers");
        CHECK(ring.GetStats().joins == 1, "one join in the ring");
    }

    // ---- CRI server pass (fake ticker)
    {
        FakeTicker t;
        t.now = &RealNow;
        AudioGate::TickerPassConfig tc;
        auto r = AudioGate::TickerPass(t, tc, &RealNow, &SpinUs);
        CHECK(r.ran && r.done && !r.timed_out, "pass completes after the kick");
        CHECK(r.waited_us >= 300 && r.waited_us < 15000, "pass took %lld us", (long long)r.waited_us);
        FakeTicker none;
        none.tickers = 0;
        none.now = &RealNow;
        r = AudioGate::TickerPass(none, tc, &RealNow, &SpinUs);
        CHECK(!r.ran, "no ticker: nothing to do");
        FakeTicker stuck;
        stuck.now = &RealNow;
        stuck.stuck_blocked = true;
        r = AudioGate::TickerPass(stuck, tc, &RealNow, &SpinUs);
        CHECK(r.blocked && !r.done, "blocked ticker given up after settle");
        CHECK(r.waited_us < 10000, "given up quickly (%lld us)", (long long)r.waited_us);
        FakeTicker deaf;
        deaf.now = &RealNow;
        deaf.deaf = true;
        tc.max_wait_us = 5000;
        r = AudioGate::TickerPass(deaf, tc, &RealNow, &SpinUs);
        CHECK(r.timed_out && deaf.kicks > 2, "sleeping ticker re-kicked, then timeout (%d kicks)", deaf.kicks);
    }

    // ---- host side effects held during re-runs
    {
        HostEffects::Deferred d;
        int vib = 0, light = 0, calls = 0;
        d.Put(HostEffects::Key(HostEffects::Kind::Vibration, 1), [&] { vib = 10; ++calls; });
        d.Put(HostEffects::Key(HostEffects::Kind::Vibration, 1), [&] { vib = 0; ++calls; });
        d.Put(HostEffects::Key(HostEffects::Kind::LightBar, 1), [&] { light = 5; ++calls; });
        CHECK(calls == 0 && d.Pending() == 2, "nothing reaches the device during the re-run");
        CHECK(d.Flush() == 2, "two keys flushed");
        CHECK(vib == 0 && light == 5 && calls == 2, "newest value per key, once");
        CHECK(d.Held() == 3 && d.Replaced() == 1 && d.Ran() == 2, "counters");
        CHECK(d.Flush() == 0, "second flush: nothing");
    }

    return Check::Finish("audio_gate_test");
}
