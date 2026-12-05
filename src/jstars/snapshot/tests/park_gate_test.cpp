// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of thread parking (the quiescence gate) with guest-like threads: real threads that
// run "guest code" on a shared memory region between "HLE waits" (Park, block on a host primitive,
// write the wait's outputs, Unpark). Checked:
//   - while the gate is closed (from a successful Begin to Release) no thread runs guest code,
//     also when host-side wake-ups (a timer thread) wake them: they are held in their wait;
//   - a save / rewind / replay cycle over memory the threads write reproduces the first pass;
//   - a thread that never reaches a wait refuses the save within the bound, is named, and the
//     gate opens again (it keeps running: no deadlock);
//   - parked threads may own "guest mutexes" (one sleeps while holding it, one waits for it):
//     the boundary only copies, so saves succeed and both keep making progress;
//   - a wait's outputs written during the copy: WorkerRaced only if they overlap the regions;
//   - a thread starting while the gate is closed waits before its first guest instruction;
//   - nested waits park once; the inner exit does not block;
//   - settling: a save for a rewind target waits until the threads sit still at their idle wait;
//     a rewind retries while a thread is parked elsewhere (finishing work) within the bound;
//   - stress: thousands of close/release cycles with random timing.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include "jstars/snapshot/hash64.h"
#include "jstars/snapshot/snapshot.h"
#include "jstars/snapshot/tests/check.h"

using namespace JStars::Snapshot;
using JStars::Snapshot::Test::Rng;
using Clock = std::chrono::steady_clock;

namespace {

double Ms(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

// The "guest": workers that wait for a job (an event-flag-like host object), then run guest code
// that rewrites their part of the memory region from its previous contents and the job number.
struct World {
    static constexpr u32 kSlice = 4096; // bytes of the region per worker

    Quiescence* q = nullptr;
    std::mutex m;
    std::condition_variable cv;
    u64 job = 0;          // host-side state (like an event flag pattern), set by the main thread
    bool stop = false;
    std::vector<u8> mem;  // the region (guest memory)
    std::vector<std::atomic<u64>> ack; // host: last job each worker finished
    std::atomic<u64> guest_steps{0};   // incremented only in guest code
    std::atomic<u64> wakes{0};
    std::vector<u64> outs;             // per worker: where its wait writes its output (not region)

    explicit World(u32 workers) : mem(size_t(workers) * kSlice, 0), ack(workers), outs(workers) {}
};

// The HLE wait: park, block on the host object, write the output, unpark (held while closed).
u64 HleWaitJob(World& w, int id, u64 last, u64* out, bool timed = true) {
    w.q->Park(id, 0x4000 + u64(id), 0x7f000 + 0x100 * u64(id),
              out ? std::array<OutRange, 1>{OutRange{reinterpret_cast<u64>(out), 8}}.data()
                  : nullptr,
              out ? 1 : 0);
    u64 j;
    {
        std::unique_lock lk{w.m};
        const auto ready = [&] { return w.job != last || w.stop; };
        if (timed) {
            w.cv.wait_for(lk, std::chrono::milliseconds(2), ready);
        } else {
            w.cv.wait(lk, ready);
        }
        j = w.job;
    }
    if (out) {
        *out = j; // output written after waking, before the gate
    }
    w.q->Unpark(id);
    return j;
}

void GuestWork(World& w, u32 widx, u64 job) {
    u8* p = w.mem.data() + size_t(widx) * World::kSlice;
    u64 acc = job * 0x9e3779b97f4a7c15ULL + widx;
    for (u32 i = 0; i < World::kSlice; i += 8) {
        u64 v;
        std::memcpy(&v, p + i, 8);
        acc = acc * 6364136223846793005ULL + v + i;
        std::memcpy(p + i, &acc, 8);
    }
    w.guest_steps.fetch_add(1, std::memory_order_relaxed);
}

void WorkerMain(World& w, u32 widx, int id) {
    u64 last = 0;
    for (;;) {
        const u64 j = HleWaitJob(w, id, last, &w.outs[widx]);
        {
            std::scoped_lock lk{w.m};
            if (w.stop) {
                return;
            }
        }
        w.guest_steps.fetch_add(1, std::memory_order_relaxed); // guest code ran (any wake)
        if (j != last && j != 0) {
            GuestWork(w, widx, j);
            last = j;
            w.ack[widx].store(j, std::memory_order_release);
        }
    }
}

void Post(World& w, u64 job) {
    {
        std::scoped_lock lk{w.m};
        w.job = job;
    }
    w.cv.notify_all();
}

bool WaitAcks(World& w, u64 job) {
    const auto t0 = Clock::now();
    for (;;) {
        bool all = true;
        for (auto& a : w.ack) {
            all = all && a.load(std::memory_order_acquire) == job;
        }
        if (all) {
            return true;
        }
        if (Ms(t0) > 5000) {
            return false;
        }
        std::this_thread::yield();
    }
}

void StopWorld(World& w, std::vector<std::thread>& threads) {
    {
        std::scoped_lock lk{w.m};
        w.stop = true;
    }
    w.cv.notify_all();
    w.q->Release();
    for (auto& t : threads) {
        t.join();
    }
}

struct HookCtx {
    World* w = nullptr;
    u64 steps_at_park = 0;
    u64 hook_calls = 0;
    // Test E: wake worker `wake_id` inside the hook and wait until it is held.
    int wake_id = -1;
    bool woke_held = false;
};

Status RecordSteps(void* user, bool, Frame, const Quiescence::Token&) {
    auto& h = *static_cast<HookCtx*>(user);
    ++h.hook_calls;
    h.steps_at_park = h.w->guest_steps.load(std::memory_order_acquire);
    return Status::Ok;
}

// A: save / rewind / replay with real parked threads, a timer thread waking them at random.
void TestSaveRewindReplay() {
    constexpr u32 kWorkers = 6;
    Session s;
    World w(kWorkers);
    w.q = &s.Workers();
    s.Workers().EnableGate(true);
    s.HoldAfterSave(true);
    RegionSet set;
    set.Add("guest", w.mem.data(), w.mem.size());
    CHECK(set.Finalize() == Status::Ok);
    SessionConfig cfg;
    cfg.park_timeout_us = 500000;
    cfg.engine.chunk_size = 256;
    cfg.engine.threads = 2;
    cfg.engine.max_frames = 12;
    CHECK(s.Configure(set, cfg) == Status::Ok);
    HookCtx hc;
    hc.w = &w;
    s.SetParkedHook(&RecordSteps, &hc);

    std::vector<int> ids;
    std::vector<std::thread> threads;
    for (u32 i = 0; i < kWorkers; ++i) {
        ids.push_back(s.Workers().Register("job" + std::to_string(i)));
    }
    for (u32 i = 0; i < kWorkers; ++i) {
        threads.emplace_back(WorkerMain, std::ref(w), i, ids[i]);
    }
    // A host thread that wakes the workers at random (like GPU / timer events): they wake while
    // the gate is closed and must be held there.
    std::atomic<bool> timer_stop{false};
    std::thread timer([&] {
        Rng r(7);
        while (!timer_stop.load()) {
            w.cv.notify_all();
            std::this_thread::sleep_for(std::chrono::microseconds(50 + r.Below(300)));
        }
    });

    std::vector<u64> first(200, 0);
    u64 saves = 0, refused = 0, steps_changed = 0, replay_ok = 0, replay_bad = 0, loads = 0;
    u64 held_wakes = 0;
    u64 frame = 0;
    bool acks_ok = true;
    auto boundary = [&](u64 f, bool replay) {
        SaveResult res;
        const Status st = s.Save(static_cast<Frame>(f), &res);
        if (st != Status::Ok) {
            ++refused;
            s.Workers().Release();
            return;
        }
        ++saves;
        held_wakes += s.LastHeldWakes();
        // Still held (HoldAfterSave): no guest code since the hook ran.
        std::this_thread::sleep_for(std::chrono::microseconds(300));
        if (w.guest_steps.load() != hc.steps_at_park) {
            ++steps_changed;
        }
        CHECK(s.Workers().Closed());
        s.Workers().Release();
        if (replay) {
            (res.checksum == first[f] ? replay_ok : replay_bad)++;
        } else {
            first[f] = res.checksum;
        }
    };
    for (u32 round = 0; round < 8; ++round) {
        const u64 start = frame + 1;
        for (u64 k = 0; k < 9; ++k) {
            ++frame;
            Post(w, frame);
            acks_ok = acks_ok && WaitAcks(w, frame);
            boundary(frame, false);
        }
        // Rewind to `start` (all parked at their wait, same sites), replay the 8 later frames.
        const Status ls = s.Load(static_cast<Frame>(start));
        CHECK(ls == Status::Ok);
        CHECK(!s.Workers().Closed());
        if (ls == Status::Ok) {
            ++loads;
        }
        frame = start;
        for (u64 k = 0; k < 8; ++k) {
            ++frame;
            Post(w, frame);
            acks_ok = acks_ok && WaitAcks(w, frame);
            boundary(frame, true);
        }
        s.DiscardBefore(static_cast<Frame>(frame));
    }
    timer_stop = true;
    timer.join();
    StopWorld(w, threads);
    std::printf("  save/rewind/replay: %llu saves, %llu refused, %llu loads, replay %llu ok / %llu "
                "bad, %llu held wake-ups, %llu gate holds\n",
                (unsigned long long)saves, (unsigned long long)refused,
                (unsigned long long)loads, (unsigned long long)replay_ok,
                (unsigned long long)replay_bad, (unsigned long long)held_wakes,
                (unsigned long long)s.Workers().Holds());
    CHECK(acks_ok);
    CHECK(refused == 0);
    CHECK(steps_changed == 0);
    CHECK(loads == 8);
    CHECK(replay_ok == 64 && replay_bad == 0);
    CHECK(s.Workers().Holds() > 0); // the timer woke parked threads during copies
    CHECK(hc.hook_calls == saves + loads);
}

// B: a registered thread that never reaches a wait refuses the save; the gate opens again.
void TestRefusalNoDeadlock() {
    Session s;
    std::vector<u8> mem(64 * 1024, 1);
    RegionSet set;
    set.Add("m", mem.data(), mem.size());
    CHECK(set.Finalize() == Status::Ok);
    SessionConfig cfg;
    cfg.park_timeout_us = 5000;
    cfg.engine.threads = 1;
    CHECK(s.Configure(set, cfg) == Status::Ok);
    s.Workers().EnableGate(true);
    const int spinner = s.Workers().Register("spinner"); // slot 0: named first
    const int parked = s.Workers().Register("parked");
    std::atomic<bool> stop{false};
    std::atomic<u64> spins{0};
    std::thread p([&] {
        while (!stop) {
            s.Workers().Park(parked, 1, 2);
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            s.Workers().Unpark(parked);
        }
    });
    std::thread t([&] {
        while (!stop) {
            spins.fetch_add(1); // guest code that waits for something only the main thread does
        }
    });
    const auto t0 = Clock::now();
    CHECK(s.Save(1) == Status::WorkerNotParked);
    const double ms = Ms(t0);
    CHECK(ms >= 4.5 && ms < 500);
    CHECK(s.LastOffender() == spinner);
    CHECK(!s.Workers().Closed());
    CHECK(s.Workers().State(spinner) == Quiescence::SlotState::Running);
    CHECK(s.Workers().Name(spinner) == "spinner");
    const u64 before = spins.load();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(spins.load() > before); // still running: nothing waits on it
    stop = true;
    t.join();
    p.join();
}

// C: parked threads owning a guest mutex: one sleeps while holding it, the other waits for it.
void TestMutexHolders() {
    Session s;
    std::vector<u8> mem(16 * 1024, 0);
    RegionSet set;
    set.Add("m", mem.data(), mem.size());
    CHECK(set.Finalize() == Status::Ok);
    SessionConfig cfg;
    cfg.park_timeout_us = 300000;
    cfg.engine.threads = 1;
    CHECK(s.Configure(set, cfg) == Status::Ok);
    s.Workers().EnableGate(true);
    s.HoldAfterSave(true);
    HookCtx hc;
    World dummy(1);
    hc.w = &dummy;
    std::atomic<u64> steps{0};
    std::mutex guest_mutex;
    std::atomic<bool> stop{false};
    std::atomic<u64> progress[2]{};
    auto thread_main = [&](int id, int idx) {
        Rng r(100 + idx);
        while (!stop) {
            // HLE mutex lock: blocking path parks.
            if (!guest_mutex.try_lock()) {
                s.Workers().Park(id, 0x100, 0x200);
                guest_mutex.lock();
                s.Workers().Unpark(id); // held here while closed - owning the mutex
            }
            steps.fetch_add(1);
            // HLE sleep while holding the mutex.
            s.Workers().Park(id, 0x300, 0x400);
            std::this_thread::sleep_for(std::chrono::microseconds(50 + r.Below(200)));
            s.Workers().Unpark(id);
            steps.fetch_add(1);
            mem[size_t(idx) * 64] ^= 1;
            guest_mutex.unlock();
            progress[idx].fetch_add(1);
            s.Workers().Park(id, 0x500, 0x600); // yield
            std::this_thread::yield();
            s.Workers().Unpark(id);
        }
    };
    const int a = s.Workers().Register("a");
    const int b = s.Workers().Register("b");
    std::thread ta(thread_main, a, 0), tb(thread_main, b, 1);
    u64 ok = 0, bad = 0, changed = 0;
    for (Frame f = 1; f <= 300; ++f) {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        const Status st = s.Save(f);
        if (st != Status::Ok) {
            ++bad;
            continue;
        }
        ++ok;
        const u64 at = steps.load();
        std::this_thread::sleep_for(std::chrono::microseconds(400)); // longer than a sleep
        changed += steps.load() != at;
        s.Workers().Release();
        s.DiscardBefore(f);
    }
    const u64 pa = progress[0].load(), pb = progress[1].load();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(progress[0].load() > pa || progress[1].load() > pb);
    stop = true;
    ta.join();
    tb.join();
    std::printf("  mutex holders: %llu saves ok, %llu refused, progress %llu / %llu\n",
                (unsigned long long)ok, (unsigned long long)bad, (unsigned long long)pa,
                (unsigned long long)pb);
    CHECK(ok == 300 && bad == 0);
    CHECK(changed == 0);
    CHECK(pa + pb > 20);
}

// D: outputs written during the copy.
Status WakeInHook(void* user, bool, Frame, const Quiescence::Token&) {
    auto& h = *static_cast<HookCtx*>(user);
    if (h.wake_id < 0) {
        return Status::Ok;
    }
    Post(*h.w, h.w->job + 1);
    const auto t0 = Clock::now();
    while (h.w->q->State(h.wake_id) != Quiescence::SlotState::Held && Ms(t0) < 2000) {
        std::this_thread::yield();
    }
    h.woke_held = h.w->q->State(h.wake_id) == Quiescence::SlotState::Held;
    return Status::Ok;
}

void TestOutputRace() {
    for (int inside = 0; inside < 2; ++inside) {
        Session s;
        World w(1);
        w.q = &s.Workers();
        s.Workers().EnableGate(true);
        RegionSet set;
        set.Add("guest", w.mem.data(), w.mem.size());
        CHECK(set.Finalize() == Status::Ok);
        SessionConfig cfg;
        cfg.park_timeout_us = 500000;
        cfg.engine.threads = 1;
        CHECK(s.Configure(set, cfg) == Status::Ok);
        HookCtx hc;
        hc.w = &w;
        s.SetParkedHook(&WakeInHook, &hc);
        const int id = s.Workers().Register("waiter");
        // The wait's output goes into the region (inside) or into host memory.
        u64 host_out = 0;
        u64* out = inside ? reinterpret_cast<u64*>(w.mem.data() + 64) : &host_out;
        std::atomic<bool> stop{false};
        std::thread t([&] {
            u64 last = 0;
            while (!stop) {
                last = HleWaitJob(w, id, last, out, false); // no timeout: wakes on Post only
            }
        });
        // Let it reach its wait.
        const auto t0 = Clock::now();
        while (s.Workers().State(id) != Quiescence::SlotState::Parked && Ms(t0) < 2000) {
            std::this_thread::yield();
        }
        hc.wake_id = id;
        const Status st = s.Save(1);
        CHECK(hc.woke_held);
        CHECK(!s.Workers().Closed());
        if (inside) {
            CHECK(st == Status::WorkerRaced);
            CHECK(s.LastOffender() == id);
            CHECK(!s.GetEngine().HasFrame(1)); // the save was dropped
        } else {
            CHECK(st == Status::Ok);
            CHECK(s.LastHeldWakes() == 1);
        }
        hc.wake_id = -1;
        stop = true;
        {
            std::scoped_lock lk{w.m};
            w.stop = true;
        }
        w.cv.notify_all();
        t.join();
    }
}

// E: a thread that starts while the gate is closed waits before its first guest instruction;
// nested waits park once.
void TestStartAndNesting() {
    Quiescence q;
    q.EnableGate(true);
    Quiescence::Token tok;
    CHECK(q.Begin(1000, &tok) == Status::Ok); // nobody registered: closed at once
    CHECK(q.Closed());
    std::atomic<bool> guest_started{false};
    std::atomic<int> id_seen{-1};
    std::thread t([&] {
        const int id = q.Register("late");
        id_seen = id;
        q.Park(id, 0, 0); // what the fork's thread start does
        q.Unpark(id);
        guest_started = true;
        q.Unregister(id);
    });
    const auto t0 = Clock::now();
    while ((id_seen.load() < 0 || q.State(id_seen.load()) != Quiescence::SlotState::Held) &&
           Ms(t0) < 2000) {
        std::this_thread::yield();
    }
    CHECK(q.State(id_seen.load()) == Quiescence::SlotState::Held);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(!guest_started);
    q.Release();
    t.join();
    CHECK(guest_started);

    // Nesting: an inner wait's exit never blocks; the outer one is held.
    const int n = q.Register("nested");
    std::atomic<int> stage{0};
    std::thread u([&] {
        CHECK(q.Park(n, 0x10, 0x20));
        CHECK(!q.Park(n, 0x99, 0x98)); // nested: site ignored
        CHECK(q.Depth(n) == 2);
        stage = 1;
        while (stage.load() != 2) {
            std::this_thread::yield();
        }
        q.Unpark(n); // inner: returns at once although the gate is closed
        stage = 3;
        q.Unpark(n); // outer: held
        stage = 4;
    });
    while (stage.load() != 1) {
        std::this_thread::yield();
    }
    CHECK(q.Begin(100000, &tok) == Status::Ok);
    CHECK(tok.site[n].call_site == 0x10 && tok.site[n].rsp == 0x20);
    stage = 2;
    const auto t1 = Clock::now();
    while (q.State(n) != Quiescence::SlotState::Held && Ms(t1) < 2000) {
        std::this_thread::yield();
    }
    CHECK(stage.load() == 3);
    CHECK(q.State(n) == Quiescence::SlotState::Held);
    u32 woke = 0;
    CHECK(q.End(tok, nullptr, nullptr, nullptr, &woke) == Status::Ok); // no outs: not a race
    CHECK(woke == 1);
    q.Release();
    u.join();
    CHECK(stage.load() == 4);
    CHECK(q.State(n) == Quiescence::SlotState::Running);
}

// F: stress - many close/release cycles with random timing; guest code never runs while closed.
void TestStress() {
    constexpr u32 kWorkers = 6;
    Quiescence q;
    q.EnableGate(true);
    World w(kWorkers);
    w.q = &q;
    std::vector<std::thread> threads;
    std::vector<int> ids;
    for (u32 i = 0; i < kWorkers; ++i) {
        ids.push_back(q.Register("s" + std::to_string(i)));
    }
    for (u32 i = 0; i < kWorkers; ++i) {
        threads.emplace_back(WorkerMain, std::ref(w), i, ids[i]);
    }
    std::atomic<bool> timer_stop{false};
    std::thread timer([&] {
        Rng r(11);
        u64 j = 0;
        while (!timer_stop.load()) {
            if (r.Below(4) == 0) {
                Post(w, ++j + 1000000); // new jobs from a host thread too
            } else {
                w.cv.notify_all();
            }
            std::this_thread::sleep_for(std::chrono::microseconds(r.Below(100)));
        }
    });
    Rng r(3);
    u64 ok = 0, refused = 0, violations = 0;
    const auto t0 = Clock::now();
    for (u32 i = 0; i < 1500; ++i) {
        Quiescence::Token tok;
        if (q.Begin(500000, &tok) != Status::Ok) {
            ++refused;
            continue;
        }
        ++ok;
        const u64 at = w.guest_steps.load();
        const u64 hold = r.Below(150);
        if (hold) {
            const auto h0 = Clock::now();
            while (std::chrono::duration<double, std::micro>(Clock::now() - h0).count() < hold) {
            }
        }
        violations += w.guest_steps.load() != at;
        q.Release();
        if (r.Below(3) == 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(r.Below(200)));
        }
    }
    const double ms = Ms(t0);
    timer_stop = true;
    timer.join();
    StopWorld(w, threads);
    std::printf("  stress: %llu closes ok, %llu refused, %llu violations, %llu holds, %.0f ms\n",
                (unsigned long long)ok, (unsigned long long)refused,
                (unsigned long long)violations, (unsigned long long)q.Holds(), ms);
    CHECK(refused == 0);
    CHECK(violations == 0);
    CHECK(q.Holds() > 0);
    CHECK(w.guest_steps.load() > 1000);
}

// G: settle / retry. A worker does a burst of work (parking at a "work" site several times)
// after each kick, then returns to its idle wait.
void TestSettleAndRetry() {
    Quiescence q;
    q.EnableGate(true);
    const int id = q.Register("burst");
    std::atomic<bool> stop{false};
    std::atomic<u64> kicks{0};
    std::thread t([&] {
        u64 seen = 0;
        while (!stop) {
            // idle wait (site 0x1)
            q.Park(id, 0x1, 0x100);
            while (!stop && kicks.load() == seen) {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            q.Unpark(id);
            seen = kicks.load();
            // a burst of work, about 10 ms: short waits at another site (0x2) with guest code
            // in between (spins, no sleeps: Windows sleeps last a timer tick)
            const auto b0 = Clock::now();
            while (!stop && Ms(b0) < 10) {
                q.Park(id, 0x2, 0x80);
                const auto s0 = Clock::now();
                while (Ms(s0) < 0.1) {
                }
                q.Unpark(id);
                const auto s1 = Clock::now();
                while (Ms(s1) < 0.05) {
                }
            }
        }
    });
    auto wait_idle = [&] {
        const auto t0 = Clock::now();
        while (!(q.State(id) == Quiescence::SlotState::Parked && q.Site(id).call_site == 0x1) &&
               Ms(t0) < 2000) {
            std::this_thread::yield();
        }
    };
    wait_idle();
    // Kick, then save with settling: the save must land on the idle site.
    kicks.fetch_add(1);
    std::this_thread::sleep_for(std::chrono::microseconds(300));
    Quiescence::Token tok;
    bool settled = false;
    CHECK(q.BeginSettled(500000, 1000, &tok, nullptr, -1, &settled) == Status::Ok);
    CHECK(settled);
    CHECK(tok.site[id].call_site == 0x1);
    q.RecordFrame(1, tok);
    q.Release();
    // Rewind check while the worker is in its burst: refused without retry time, then Ok with it.
    kicks.fetch_add(1);
    const auto t0 = Clock::now();
    while (q.Site(id).call_site != 0x2 && Ms(t0) < 2000) {
        std::this_thread::yield();
    }
    int off = -1;
    CHECK(q.CheckRestore(1, 3000, &tok, &off, -1, 0) == Status::WorkerSiteMismatch);
    CHECK(off == id);
    CHECK(!q.Closed());
    const auto t1 = Clock::now();
    CHECK(q.CheckRestore(1, 500000, &tok, &off, -1, 500) == Status::Ok);
    CHECK(Ms(t1) < 400);
    CHECK(q.Closed());
    CHECK(tok.site[id].call_site == 0x1);
    q.Release();
    stop = true;
    t.join();
}

} // namespace

// G: a thread that is never registered for parking writes during the copies (the review's H1: a
// game thread the park list missed). The drift check right after each copy names it; with the
// same writer registered and parking at its wait, every check is clean and the saves replay.
void TestDriftOutsideWriter() {
    for (int registered = 0; registered < 2; ++registered) {
        Session s;
        World w(2); // slice 0: a registered job worker; slice 1: the extra writer
        w.q = &s.Workers();
        s.Workers().EnableGate(true);
        RegionSet set;
        set.Add("guest", w.mem.data(), w.mem.size());
        CHECK(set.Finalize() == Status::Ok);
        SessionConfig cfg;
        cfg.park_timeout_us = 500000;
        cfg.engine.chunk_size = 256;
        cfg.engine.threads = 2;
        cfg.engine.max_frames = 12;
        cfg.drift_every = 1;
        CHECK(s.Configure(set, cfg) == Status::Ok);
        const int job = s.Workers().Register("job");
        std::vector<std::thread> threads;
        threads.emplace_back(WorkerMain, std::ref(w), 0u, job);
        std::atomic<bool> stop{false};
        std::atomic<u64> writes{0};
        const int extra = registered ? s.Workers().Register("video") : -1;
        std::thread writer([&] {
            u8* p = w.mem.data() + World::kSlice;
            u64 v = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                if (extra >= 0) {
                    // parks at its wait (held while the gate is closed), then writes
                    w.q->Park(extra, 0x5000, 0x7f800);
                    std::this_thread::sleep_for(std::chrono::microseconds(20));
                    w.q->Unpark(extra);
                }
                for (u32 i = 0; i < World::kSlice; i += 8) {
                    ++v;
                    std::memcpy(p + i, &v, 8);
                }
                writes.fetch_add(1, std::memory_order_relaxed);
            }
        });
        while (writes.load() < 10) {
            std::this_thread::yield();
        }
        u64 saves = 0, loads = 0;
        for (u64 f = 1; f <= 40; ++f) {
            Post(w, f);
            const auto t0 = Clock::now();
            while (w.ack[0].load(std::memory_order_acquire) != f && Ms(t0) < 5000) {
                std::this_thread::yield();
            }
            CHECK(w.ack[0].load() == f);
            if (s.Save(static_cast<Frame>(f)) == Status::Ok) {
                ++saves;
            }
            if (f % 10 == 0 && s.Load(static_cast<Frame>(f - 3)) == Status::Ok) {
                ++loads;
            }
        }
        stop = true;
        writer.join();
        StopWorld(w, threads);
        const auto& c = s.Stats();
        std::printf("  drift, extra writer %s: %llu saves, %llu loads, %llu checks, %llu with changed chunks "
                    "(%llu chunks)\n",
                    registered ? "parked" : "NOT parked", (unsigned long long)saves,
                    (unsigned long long)loads, (unsigned long long)c.drift_checks,
                    (unsigned long long)c.drift_hits, (unsigned long long)c.drift_chunks);
        CHECK(saves >= 30);
        CHECK(c.drift_checks == saves + loads);
        if (registered) {
            CHECK(c.drift_hits == 0);
        } else {
            CHECK(c.drift_hits > 0);
            // only the extra writer's slice
            CHECK(c.drift_first_addr >= reinterpret_cast<u64>(w.mem.data()) + World::kSlice);
        }
    }
}

int main() {
    TestDriftOutsideWriter();
    TestSettleAndRetry();
    TestStartAndNesting();
    TestRefusalNoDeadlock();
    TestOutputRace();
    TestMutexHolders();
    TestSaveRewindReplay();
    TestStress();
    return JStars::Snapshot::Test::Finish("park_gate_test");
}
