// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>
#include "jstars/snapshot/snapshot_types.h"

// Thread quiescence rule (replaces freezing all threads).
//
// Other guest threads are never suspended or register-snapshotted. The HLE layer reports when a
// thread enters and leaves a blocking wait (Park: call site = guest return address of the wait
// import, rsp = a stack address of that wait call; Unpark when the wait returns). A save is
// allowed only while every registered thread is parked; a restore to frame F only if every thread
// is parked now at the same call site and rsp as at F. If a thread is not parked, the boundary
// waits a bounded time, then refuses with a reason code: never a half-restored state.
//
// Gate (EnableGate(true)): the boundary does not just observe, it parks. Begin() closes the gate
// before it waits; from then on a thread that leaves its wait (woken, timed out) is held inside
// Unpark(), i.e. inside the HLE wait function, before it returns to guest code. So once every
// thread has been seen parked, none of them runs guest code until Release(). Threads still running
// guest code reach their next wait and park there (or the bounded wait refuses). Begin() opens the
// gate again when it refuses; after a successful Begin()/CheckRestore() the caller must call
// Release() when its copy is done.
//
// Lock-free on the thread side except the hold itself: Park/Unpark are a few stores on the
// thread's own slot. The sequence counter is odd while parked and changes on every transition
// (a held thread bumps it by two, so it stays odd); the boundary compares it before and after
// the copy. Without the gate any change is a race. With the gate a thread that woke during the
// copy is held and ran no guest code; only the guest memory its wait function wrote after waking
// (out ranges given to Park, e.g. an event-flag result pattern) can have raced the copy.
//
// Deadlock rule: the boundary that closed the gate must not wait for any guest thread and must
// not run guest code while the gate is closed (it only copies memory). A held thread may own
// guest mutexes; that is fine because nobody needs them until Release().
namespace JStars::Snapshot {

struct ParkSite {
    u64 call_site = 0;
    u64 rsp = 0;
    bool operator==(const ParkSite& o) const {
        return call_site == o.call_site && rsp == o.rsp;
    }
};

/// Guest memory a wait function writes after its thread wakes (outputs of the wait).
struct OutRange {
    u64 addr = 0;
    u64 size = 0;
};

class Quiescence {
public:
    static constexpr u32 kMaxWorkers = 128;
    static constexpr u32 kMaxOut = 2;

    /// Injectable time source for the bounded wait (microseconds) and the back-off between polls.
    struct Clock {
        u64 (*now_us)(void* ctx) = nullptr;
        void (*pause)(void* ctx) = nullptr;
        void* ctx = nullptr;
    };

    /// "Does [addr, addr+size) touch memory the copy reads or writes?" (End's race check).
    using OverlapFn = bool (*)(void* ctx, u64 addr, u64 size);

    /// What a slot is doing (diagnostics; the boundary decides on the sequence counter).
    enum class SlotState : u32 { Free, Running, Parked, Leaving, Held };

    Quiescence();
    Quiescence(const Quiescence&) = delete;
    Quiescence& operator=(const Quiescence&) = delete;

    /// Registers a thread; returns its id (or -1 when full). Host side, at thread start.
    int Register(std::string name);
    /// Removes a thread (thread exit). Its slot is ignored afterwards.
    void Unregister(int id);
    u32 WorkerCount() const;
    /// Name given at Register ("" for a free slot or a bad id).
    std::string Name(int id) const;
    SlotState State(int id) const;
    /// The site of the thread's current (or last) wait.
    ParkSite Site(int id) const;

    /// Thread side (from the HLE wait wrapper): entering / leaving a blocking wait. With the gate
    /// on and closed, Unpark blocks until Release() (unless the caller is the closing thread).
    /// Waits nest (a cond wait re-locking its mutex): only the outermost Park/Unpark pair counts;
    /// Park returns false for a nested call (site and outs are then ignored).
    bool Park(int id, u64 call_site, u64 rsp, const OutRange* outs = nullptr, u32 out_count = 0);
    void Unpark(int id);
    /// Nesting depth of the calling thread's waits (owner thread only; 0 = running).
    u32 Depth(int id) const {
        return slots[id].depth;
    }

    /// Gate on/off (off by default: Begin only observes, Unpark never blocks).
    void EnableGate(bool on);
    bool GateEnabled() const {
        return gate_on.load(std::memory_order_relaxed);
    }
    bool Closed() const {
        return closed.load(std::memory_order_seq_cst);
    }
    /// Opens the gate and wakes every held thread. Safe to call when it is not closed.
    void Release();

    /// Boundary side. Closes the gate (if enabled), then waits up to timeout_us for every
    /// registered thread except `self` to be parked. On success fills `token` (the parked sites
    /// + sequence numbers) for End() and leaves the gate closed. On refusal the gate is open again
    /// and *offender is the first thread that was not parked.
    struct Token {
        std::array<u64, kMaxWorkers> seq{};
        std::array<ParkSite, kMaxWorkers> site{};
        u32 workers = 0;
        int self = -1;
    };
    Status Begin(u64 timeout_us, Token* token, int* offender = nullptr, int self = -1);

    /// Begin, then (gate on) make sure the threads sit still: release for settle_us, close again
    /// and compare, until two closes in a row see every thread at the same call site and stack
    /// depth without any transition in between (a thread that keeps parking and running at one
    /// site is busy, not idle), or timeout_us is spent (then the last successful Begin stands: parked, maybe
    /// not settled). Used for a frame the boundary may rewind to, so the threads are at their
    /// idle waits rather than wherever a frame's work had them. Same contract as Begin.
    ///
    /// Learned idle sites (SetLearnIdle(true)): every site a thread sat at when a full settle
    /// proved it idle is remembered for that slot (a few per slot). When the first Begin already
    /// finds every thread parked at one of its learned sites and none of them woken and held, the
    /// save is accepted as settled at once, without the release / settle_us pause / second Begin.
    /// The restore check (CheckRestore) is unchanged.
    Status BeginSettled(u64 timeout_us, u64 settle_us, Token* token, int* offender = nullptr,
                        int self = -1, bool* settled = nullptr);
    /// Save side, after Begin / BeginSettled succeeded (gate closed): while busy() is non-zero
    /// (wake-ups handed to threads that have not left their waits yet, park.h WakesInFlight),
    /// open the gate for pause_us so they get through, then Begin again; until busy() is 0 or
    /// timeout_us is spent. A frame saved with a wake-up in flight would lose it on a rewind to it.
    /// Ok: gate closed, nothing in flight, *token from the last Begin. Else WorkerNotParked with
    /// the gate open. *tries counts the reopens.
    Status SettleWakes(u64 (*busy)(), u64 timeout_us, u64 pause_us, Token* token, int* offender = nullptr,
                       int self = -1, u32* tries = nullptr);
    void SetLearnIdle(bool on) {
        learn_idle = on;
    }
    /// Settled saves accepted at once (learned sites) / after the full settle.
    u64 FastSettles() const {
        return fast_settles;
    }
    u64 FullSettles() const {
        return full_settles;
    }

    /// After the copy: Ok if no thread ran guest code or wrote its wait outputs into the copied
    /// memory since Begin, else WorkerRaced. Without the gate any transition is a race. With the
    /// gate, a thread that woke and is now held raced only if one of its out ranges overlaps
    /// (overlap == nullptr: any non-empty out range counts). *woke counts the held wake-ups.
    Status End(const Token& token, int* offender = nullptr, OverlapFn overlap = nullptr,
               void* overlap_ctx = nullptr, u32* woke = nullptr) const;

    /// Records the parked sites of a successful save of `frame` (ring of the last frames).
    void RecordFrame(Frame frame, const Token& token);
    /// The sites recorded for `frame` (nullptr if none).
    const Token* Recorded(Frame frame) const;
    /// Quick look, no wait and no gate: every registered thread except `self` is at the site
    /// recorded for `frame` right now (false if nothing is recorded for it). CheckRestore still
    /// decides; this only picks which saved frame is worth asking it about.
    bool SitesMatchNow(Frame frame, int self = -1) const;
    /// Restore check: everything parked (bounded wait) and at the same sites as at `frame`.
    /// With the gate on, a site mismatch opens the gate for retry_us and tries again until
    /// timeout_us is spent (threads finishing a frame's work reach their idle waits).
    /// On refusal the gate is open again; on success it stays closed until Release().
    Status CheckRestore(Frame frame, u64 timeout_us, Token* token, int* offender = nullptr,
                        int self = -1, u64 retry_us = 500);
    /// Restore check: also treat a thread that woke and is held at the gate as not yet there
    /// (open the gate for retry_us so it runs its wake-up in the timeline it belongs to, then
    /// check again). Bounded by CheckRestore's timeout; when the time is spent the check passes
    /// with the thread still held (the wait then decides through the wake ledger, park.h).
    void SetRestoreHeldRetry(bool on) {
        restore_held_retry = on;
    }
    /// The last CheckRestore: held threads it saw (summed over its tries), tries it reopened the
    /// gate for them, and held threads still there when it passed.
    struct RestoreHeld {
        u32 seen = 0;
        u32 retries = 0;
        u32 left = 0;
    };
    RestoreHeld LastRestoreHeld() const {
        return last_restore_held;
    }
    void DiscardBefore(Frame frame);
    void DropAfter(Frame frame);

    void SetClock(const Clock& c) {
        clock = c;
    }

    u64 Holds() const {
        return holds.load(std::memory_order_relaxed);
    }

private:
    struct Slot {
        std::atomic<u64> seq{0}; // odd = parked
        std::atomic<bool> leaving{false};
        std::atomic<bool> held{false};
        std::atomic<u64> call_site{0};
        std::atomic<u64> rsp{0};
        std::array<std::atomic<u64>, kMaxOut * 2> outs{};
        std::atomic<bool> used{false};
        std::atomic<bool> ready{false}; // name written (readers on other threads)
        u32 depth = 0;                  // nested waits; touched by the owner thread only
        std::string name;
        // Learned idle sites (boundary thread only; reset by Register).
        std::array<ParkSite, 4> idle{};
        std::atomic<u32> idle_n{0};
        u32 idle_next = 0;
    };
    bool AtLearnedIdle(const Token& token, int self) const;
    void LearnIdle(const Token& token, int self);
    bool learn_idle = false;
    bool restore_held_retry = false;
    RestoreHeld last_restore_held{};
    u64 fast_settles = 0, full_settles = 0;
    bool ReadSlot(u32 i, u64* seq, ParkSite* site) const;
    u64 Now() const;
    void Pause() const;
    void Close(int self);
    void PauseFor(u64 us) const;
    static bool SameSites(const Token& a, const Token& b, int self, bool same_seq = false);

    std::array<Slot, kMaxWorkers> slots;
    std::atomic<u32> high_water{0};
    struct FrameSites {
        Frame frame;
        Token token;
    };
    std::vector<FrameSites> history;
    Clock clock;

    std::atomic<bool> gate_on{false};
    std::atomic<bool> closed{false};
    std::atomic<int> closer{-1};
    std::atomic<u64> holds{0};
    std::mutex gate_mutex;
    std::condition_variable gate_cv;
};

} // namespace JStars::Snapshot
