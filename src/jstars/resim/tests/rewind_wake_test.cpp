// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// A depth-1 rewind with a parked job thread (runs c2 20261204 and pf4 180010: the main thread
// walked a cyclic attachment list a few frames after a rewind).
//
// The job worker waits on an event flag (OR + clear pattern, as eboot+0x40422b does). The main
// thread kicks it at the end of a frame: the flag hands the bit to the waiter on the setter's
// thread, but the worker has not left its wait when the frame boundary closes the parking gate.
// The boundary rewinds to the frame saved just before the kick. Without the fix the worker comes
// out of its wait after the load as if kicked and runs the job on restored memory that the kick
// never prepared (here: "unprepared"), then runs it again when the re-run frame kicks it.
//
// With the fix (park.h / wake_ledger.h): the flag's bits go back with the frame, the wake-up is
// void (handed over after the frame's save), the worker waits again and runs the job exactly
// once, after the re-run frame's kick. A second case lets the restore check reopen the gate for a
// worker that is already held (Quiescence::SetRestoreHeldRetry): it finishes its job in the
// timeline it was kicked in, then the load goes on.
//
// The flag below follows EventFlagInternal (kernel/threads/event_flag.cpp) line for line where
// it matters: Set hands bits to satisfied waiters under the lock and stamps the wake-up, an
// immediate take stamps too, LoadSync puts the bits back and wakes what they satisfy.

#define JSTARS_STALL_WATCH_HOST_TEST 1

#include <atomic>
#include <chrono>
#include <functional>
#include <condition_variable>
#include <cstdio>
#include <list>
#include <mutex>
#include <thread>

#include "jstars/netcore/tests/check.h"
#include "jstars/resim/stall_watch.cpp" // NOLINT: WalkList; Test-Resim links only resim_driver from resim
#include "jstars/resim/wake_ledger.h"
#include "jstars/snapshot/quiescence.h"

using JStars::Park::WakeLedger;
using JStars::Park::WakeStamp;
using JStars::Snapshot::Quiescence;
using JStars::Snapshot::Status;

namespace {

WakeLedger g_ledger;

class ModelFlag {
public:
    struct Waiter {
        std::condition_variable cv;
        uint64_t bits = 0;
        bool ready = false;
        bool stop = false;
        WakeStamp stamp{};
    };

    // OR + clear pattern.
    bool Wait(uint64_t bits, WakeStamp* stamp, const std::atomic<bool>& stop) {
        std::unique_lock lk{m};
        Waiter w;
        w.bits = bits;
        if ((m_bits & bits) != 0) {
            m_bits &= ~bits;
            *stamp = g_ledger.Grant();
            return true;
        }
        waiters.push_back(&w);
        w.cv.wait(lk, [&] { return w.ready || stop.load(); });
        waiters.remove(&w);
        if (!w.ready) {
            return false;
        }
        *stamp = w.stamp;
        return true;
    }
    void Set(uint64_t bits) {
        std::scoped_lock lk{m};
        m_bits |= bits;
        WakeSatisfied();
    }
    int64_t SaveSync() {
        std::scoped_lock lk{m};
        return static_cast<int64_t>(m_bits);
    }
    void LoadSync(int64_t v) {
        std::scoped_lock lk{m};
        m_bits = static_cast<uint64_t>(v);
        WakeSatisfied();
    }
    uint64_t Bits() {
        std::scoped_lock lk{m};
        return m_bits;
    }
    void WakeAll() {
        std::scoped_lock lk{m};
        for (Waiter* w : waiters) {
            w->cv.notify_one();
        }
    }

private:
    void WakeSatisfied() {
        for (Waiter* w : waiters) {
            if (w->ready || (m_bits & w->bits) == 0) {
                continue;
            }
            m_bits &= ~w->bits;
            w->ready = true;
            w->stamp = g_ledger.Grant();
            w->cv.notify_one();
        }
    }
    std::mutex m;
    std::list<Waiter*> waiters;
    uint64_t m_bits = 0;
};

// "Guest memory": what the main thread prepares for the job and what the job leaves behind.
struct Memory {
    std::atomic<int> pending{0}; // job input prepared by the kick
    std::atomic<int> done{0};    // jobs run in this timeline
};
struct Saved {
    int pending = 0, done = 0;
    int64_t bits = 0;
    uint64_t tick = 0;
};

constexpr uint64_t kSite = 0x4040422b;
constexpr uint64_t kRsp = 0x7efbcfc18;

struct Worker {
    Quiescence& q;
    ModelFlag& flag;
    Memory& mem;
    bool use_ledger;
    int id = -1;
    std::atomic<bool> stop{false};
    std::atomic<bool> go{true};      // false: the OS has not scheduled the woken worker yet
    std::atomic<int> unprepared{0};  // jobs run on memory the kick had not prepared
    std::atomic<int> voided{0};
    std::atomic<int> runs{0};
    std::thread th;

    Worker(Quiescence& q_, ModelFlag& f, Memory& m, bool ledger) : q(q_), flag(f), mem(m), use_ledger(ledger) {
        id = q.Register("sp_job_cpu_thread_high");
        th = std::thread([this] { Run(); });
    }
    ~Worker() {
        stop = true;
        go = true;
        flag.WakeAll();
        q.Release();
        th.join();
    }
    void Run() {
        while (!stop.load()) {
            q.Park(id, kSite, kRsp);
            WakeStamp st{};
            const bool woke = flag.Wait(1, &st, stop);
            while (!go.load()) {
                std::this_thread::yield();
            }
            q.Unpark(id); // held here while the boundary keeps the gate closed
            g_ledger.Returned(st); // past the gate: no longer in flight
            if (!woke) {
                break;
            }
            if (use_ledger && g_ledger.Void(st)) {
                ++voided;
                continue; // wait again: the frames that kicked it were taken back
            }
            if (mem.pending.load() == 0) {
                ++unprepared;
            } else {
                mem.pending.store(0);
                mem.done.fetch_add(1);
            }
            ++runs;
        }
    }
};

bool WaitFor(const std::function<bool()>& f) {
    const auto t0 = std::chrono::steady_clock::now();
    while (!f()) {
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5)) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    return true;
}

bool Parked(Quiescence& q, int id) {
    return q.State(id) == Quiescence::SlotState::Parked;
}

uint64_t InFlight() {
    return g_ledger.InFlight();
}

// Save frame f (gate closed, worker parked, as Session::Save: no wake-up in flight): memory, flag
// bits, ledger tick.
Saved Save(Quiescence& q, Memory& mem, ModelFlag& flag, JStars::Snapshot::Frame f, bool* ok) {
    Saved s;
    Quiescence::Token tok;
    *ok = q.Begin(1'000'000, &tok) == Status::Ok;
    *ok &= q.SettleWakes(&InFlight, 1'000'000, 2000, &tok) == Status::Ok;
    s.pending = mem.pending.load();
    s.done = mem.done.load();
    s.bits = flag.SaveSync();
    s.tick = g_ledger.Saved();
    q.RecordFrame(f, tok);
    q.Release();
    return s;
}

// Load (after CheckRestore succeeded): memory, ledger, bits, then the gate opens.
void Load(Quiescence& q, Memory& mem, ModelFlag& flag, const Saved& s, bool ledger) {
    mem.pending.store(s.pending);
    mem.done.store(s.done);
    if (ledger) {
        g_ledger.Loaded(s.tick);
        flag.LoadSync(s.bits);
    }
    q.Release();
}

// One depth-1 rewind across a late kick. held_at_check: the woken worker reaches the gate before
// the restore check (else after it, during the copy). Returns the worker's counters.
struct Outcome {
    int unprepared = 0, voided = 0, done_delta = 0, runs = 0;
    Quiescence::RestoreHeld held{};
    bool ok = true;
};

Outcome Rewind(bool ledger, bool held_at_check, bool held_retry) {
    Outcome o;
    Quiescence q;
    q.EnableGate(true);
    q.SetRestoreHeldRetry(held_retry);
    ModelFlag flag;
    Memory mem;
    {
        Worker w(q, flag, mem, ledger);
        o.ok &= WaitFor([&] { return Parked(q, w.id); });
        // Frame 100: the worker idles in its wait.
        bool saved = false;
        const Saved s100 = Save(q, mem, flag, 100, &saved);
        o.ok &= saved;
        // Frame 100 runs: at its end the main thread prepares and kicks a job. The woken worker is
        // not scheduled before the boundary of frame 101 closes the gate.
        w.go = false;
        mem.pending.store(1);
        flag.Set(1);
        if (held_at_check) {
            // The boundary closed the gate (Begin) before the worker got to leave its wait.
            Quiescence::Token closing;
            o.ok &= q.Begin(1'000'000, &closing) == Status::Ok;
            w.go = true;
            o.ok &= WaitFor([&] { return q.State(w.id) == Quiescence::SlotState::Held; });
        }
        // Boundary 101: the other player's late input for frame 100 -> depth-1 rewind to 100.
        Quiescence::Token tok;
        const Status st = q.CheckRestore(100, 1'000'000, &tok, nullptr, -1, 2000);
        o.ok &= st == Status::Ok;
        o.held = q.LastRestoreHeld();
        if (!held_at_check) {
            w.go = true; // wakes during the copy: held at the gate
            o.ok &= WaitFor([&] { return q.State(w.id) == Quiescence::SlotState::Held; });
        }
        const int done_before = s100.done;
        Load(q, mem, flag, s100, ledger);
        // The re-run of frame 100 kicks the job again (same input as before).
        o.ok &= WaitFor([&] { return Parked(q, w.id); });
        mem.pending.store(1);
        flag.Set(1);
        o.ok &= WaitFor([&] { return mem.pending.load() == 0 && Parked(q, w.id); });
        std::this_thread::sleep_for(std::chrono::milliseconds(20)); // a stale wake-up would show by now
        o.ok &= WaitFor([&] { return Parked(q, w.id); });
        o.unprepared = w.unprepared.load();
        o.voided = w.voided.load();
        o.runs = w.runs.load();
        o.done_delta = mem.done.load() - done_before;
    }
    return o;
}

// Review of b3cc0ae, B1: the kick lands at the end of frame 99 and the worker has not left its
// wait when the boundary saves frame 100 (held at the gate). settle = the save waits for wake-ups
// in flight (Session::Save -> Quiescence::SettleWakes); without it frame 100 holds the flag
// without the bit and memory without the job, and a rewind to 100 loses the job: the replay of
// frame 100 never kicks again.
struct KickOutcome {
    bool ok = true;
    uint32_t tries = 0;
    int saved_done = 0, saved_pending = 0, done = 0, pending = 0, runs = 0, unprepared = 0;
    uint64_t in_flight_at_save = 0;
};
KickOutcome KickBeforeSave(bool settle) {
    KickOutcome o;
    Quiescence q;
    q.EnableGate(true);
    ModelFlag flag;
    Memory mem;
    {
        Worker w(q, flag, mem, true);
        o.ok &= WaitFor([&] { return Parked(q, w.id); });
        w.go = false;
        mem.pending.store(1);
        flag.Set(1); // end of frame 99
        // Boundary 100 closes the gate; the worker is scheduled only now and is held.
        Quiescence::Token tok;
        o.ok &= q.Begin(1'000'000, &tok) == Status::Ok;
        w.go = true;
        o.ok &= WaitFor([&] { return q.State(w.id) == Quiescence::SlotState::Held; });
        if (settle) {
            o.ok &= q.SettleWakes(&InFlight, 1'000'000, 2000, &tok, nullptr, -1, &o.tries) == Status::Ok;
        }
        o.in_flight_at_save = g_ledger.InFlight();
        Saved s100;
        s100.pending = mem.pending.load();
        s100.done = mem.done.load();
        s100.bits = flag.SaveSync();
        s100.tick = g_ledger.Saved();
        q.RecordFrame(100, tok);
        q.Release();
        o.saved_done = s100.done;
        o.saved_pending = s100.pending;
        // Frame 100 runs (the held worker, if any, runs its job now).
        o.ok &= WaitFor([&] { return mem.pending.load() == 0 && Parked(q, w.id); });
        // Boundary 101: depth-1 rewind to 100; the replay of frame 100 has no kick of its own.
        Quiescence::Token rt;
        o.ok &= q.CheckRestore(100, 1'000'000, &rt, nullptr, -1, 2000) == Status::Ok;
        Load(q, mem, flag, s100, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        o.ok &= WaitFor([&] { return Parked(q, w.id); });
        o.done = mem.done.load();
        o.pending = mem.pending.load();
        o.runs = w.runs.load();
        o.unprepared = w.unprepared.load();
    }
    return o;
}

void LedgerUnit() {
    WakeLedger l;
    const WakeStamp before = l.Now();
    const uint64_t t10 = l.Saved(); // frame 10 saved
    const WakeStamp in10 = l.Now(); // a wake-up while frame 10 runs
    const uint64_t t11 = l.Saved(); // frame 11 saved
    const WakeStamp in11 = l.Now();
    CHECK(!l.Void(before) && !l.Void(in10) && !l.Void(in11), "no load yet");
    l.Loaded(t11); // depth-1 rewind to 11
    CHECK(!l.Void(before) && !l.Void(in10), "wake-ups before frame 11's save stay");
    CHECK(l.Void(in11), "a wake-up after frame 11's save is void");
    const WakeStamp after = l.Now();
    CHECK(!l.Void(after), "a wake-up after the load is not void");
    // A deeper rewind later voids older wake-ups too, and later wake-ups before it.
    const uint64_t t11b = l.Saved(); // frame 11 saved again (re-run)
    (void)t11b;
    const WakeStamp in11b = l.Now();
    l.Loaded(t10);
    CHECK(l.Void(in10) && l.Void(in11b) && !l.Void(before), "rewind to 10: everything since its save");
    CHECK(!l.Void(WakeStamp{}), "no stamp is never void");
    // In flight: every grant until its thread returns it, once.
    WakeLedger g;
    WakeStamp a = g.Grant(), b = g.Grant();
    CHECK(g.InFlight() == 2 && a.counted, "two grants in flight");
    g.Returned(a);
    g.Returned(a);
    CHECK(g.InFlight() == 1 && !a.counted, "returned once (idempotent)");
    WakeStamp plain = g.Now();
    g.Returned(plain);
    CHECK(g.InFlight() == 1, "a plain stamp is not counted");
    g.Returned(b);
    CHECK(g.InFlight() == 0, "none in flight");
    // Ring: a stamp older than kRing loads is judged by the newest kRing loads.
    WakeLedger r;
    const uint64_t t = r.Saved();
    const WakeStamp old = r.Now();
    for (uint64_t i = 0; i < WakeLedger::kRing + 5; ++i) {
        r.Saved();
        r.Loaded(r.Current());
    }
    CHECK(!r.Void(old), "only later frames loaded");
    r.Loaded(t);
    CHECK(r.Void(old), "then a load back past it");
}

void FlagRestore() {
    // A kick with no waiter leaves the bit set; the rewind clears it again (else the re-run frame's
    // worker would take the job before the re-run frame prepares it).
    ModelFlag f;
    const int64_t saved = f.SaveSync();
    f.Set(1);
    CHECK(f.Bits() == 1, "bit pending");
    f.LoadSync(saved);
    CHECK(f.Bits() == 0, "bit back to the frame's value");
}

// The stall dump's list walk: ends, cycles, unreadable.
uint64_t g_mem[64];
bool ReadMem(uint64_t addr, uint64_t* out) {
    const uint64_t base = reinterpret_cast<uint64_t>(&g_mem[0]);
    if (addr < base || addr + 8 > base + sizeof(g_mem) || (addr - base) % 8 != 0) {
        return false;
    }
    *out = g_mem[(addr - base) / 8];
    return true;
}
void ListWalk() {
    using JStars::Resim::StallWatch::WalkList;
    const auto node = [](int i) { return reinterpret_cast<uint64_t>(&g_mem[i * 4]); }; // next at +8
    for (auto& v : g_mem) {
        v = 0;
    }
    // 0 -> 1 -> 2 -> NULL
    g_mem[0 * 4 + 1] = node(1);
    g_mem[1 * 4 + 1] = node(2);
    g_mem[2 * 4 + 1] = 0;
    auto w = WalkList(node(0), 8, &ReadMem);
    CHECK(!w.cycle && w.nodes == 3 && !w.unreadable, "3 nodes, no cycle (%llu)", (unsigned long long)w.nodes);
    // 0 -> 1 -> 2 -> 3 -> 1 (a node relinked into the old chain)
    g_mem[2 * 4 + 1] = node(3);
    g_mem[3 * 4 + 1] = node(1);
    w = WalkList(node(0), 8, &ReadMem);
    CHECK(w.cycle && w.nodes == 1 && w.cycle_len == 3 && w.entry == node(1), "cycle of 3 at node 1 (%llu %llu)",
          (unsigned long long)w.nodes, (unsigned long long)w.cycle_len);
    // self loop
    g_mem[0 * 4 + 1] = node(0);
    w = WalkList(node(0), 8, &ReadMem);
    CHECK(w.cycle && w.nodes == 0 && w.cycle_len == 1, "self loop");
    // unreadable node
    g_mem[0 * 4 + 1] = 0x10;
    w = WalkList(node(0), 8, &ReadMem);
    CHECK(w.unreadable && w.bad == 0x10, "unreadable next");
    w = WalkList(0, 8, &ReadMem);
    CHECK(!w.cycle && w.nodes == 0, "empty list");
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    LedgerUnit();
    FlagRestore();
    ListWalk();

    // The fault: held during the copy, no ledger -> the job runs on restored, unprepared memory.
    const Outcome bug = Rewind(false, false, false);
    CHECK(bug.ok, "bug scenario ran");
    CHECK(bug.unprepared == 1, "the hang's mechanism reproduces without the fix (%d)", bug.unprepared);

    // Fix, worker held during the copy: it waits again, the job runs once, after the re-run kick.
    for (int i = 0; i < 20; ++i) {
        const Outcome o = Rewind(true, false, true);
        CHECK(o.ok, "held-during-copy scenario ran (%d)", i);
        CHECK(o.unprepared == 0 && o.voided == 1 && o.done_delta == 1 && o.runs == 1,
              "held during the copy: unprepared %d voided %d done +%d runs %d", o.unprepared, o.voided,
              o.done_delta, o.runs);
    }
    // Fix, worker already held at the restore check: the gate reopens, it runs its job in the
    // timeline it was kicked in (rewound with the memory), then once more in the re-run.
    for (int i = 0; i < 20; ++i) {
        const Outcome o = Rewind(true, true, true);
        CHECK(o.ok, "held-at-check scenario ran (%d)", i);
        CHECK(o.held.retries >= 1 && o.held.left == 0, "the check reopened the gate (%u retries, %u left)",
              o.held.retries, o.held.left);
        CHECK(o.unprepared == 0 && o.voided == 0 && o.done_delta == 1 && o.runs == 2,
              "held at the check: unprepared %d voided %d done +%d runs %d", o.unprepared, o.voided,
              o.done_delta, o.runs);
    }
    // Retry off, held at the check: the ledger alone still keeps the job to one run.
    {
        const Outcome o = Rewind(true, true, false);
        CHECK(o.ok && o.held.left == 1 && o.unprepared == 0 && o.voided == 1 && o.done_delta == 1,
              "ledger alone: left %u unprepared %d voided %d done +%d", o.held.left, o.unprepared, o.voided,
              o.done_delta);
    }
    // B1 (save side): kick before the save, worker held at it.
    {
        const KickOutcome bug2 = KickBeforeSave(false);
        CHECK(bug2.ok, "kick-before-save bug scenario ran");
        CHECK(bug2.in_flight_at_save == 1 && bug2.saved_pending == 1 && bug2.saved_done == 0 && bug2.done == 0 &&
                  bug2.pending == 1,
              "without the save settle the rewind loses the job (in flight %llu, done %d pending %d)",
              (unsigned long long)bug2.in_flight_at_save, bug2.done, bug2.pending);
    }
    for (int i = 0; i < 20; ++i) {
        const KickOutcome o = KickBeforeSave(true);
        CHECK(o.ok, "kick-before-save scenario ran (%d)", i);
        CHECK(o.tries >= 1 && o.in_flight_at_save == 0, "the save waited for the woken worker (%u tries)", o.tries);
        CHECK(o.saved_done == 1 && o.saved_pending == 0 && o.done == 1 && o.pending == 0 && o.runs == 1 &&
                  o.unprepared == 0,
              "kick before save: saved done %d, after the replay done %d pending %d runs %d unprepared %d",
              o.saved_done, o.done, o.pending, o.runs, o.unprepared);
    }
    CHECK(g_ledger.InFlight() == 0, "every grant returned (%llu)", (unsigned long long)g_ledger.InFlight());
    return Check::Finish("rewind_wake_test");
}
