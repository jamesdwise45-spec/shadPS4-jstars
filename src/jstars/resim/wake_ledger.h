// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdint>

// Wake-ups that a rewind took back (pure; host-tested in wake_ledger_test.cpp).
//
// A kernel wait object (event flag, semaphore) hands its bits / tokens to a waiter on the
// SETTER's thread (Set / Signal): the waiter is woken, but it leaves the wait only when the OS
// schedules it, and while the frame boundary holds the parking gate closed it is held inside the
// wait. A rewind to frame F restores guest memory to F; a wake-up that happened after F's save
// belongs to the frames the rewind took back. If the woken thread had not left its wait before
// the load, it would return into the restored timeline as if signalled (a job worker then runs a
// job whose inputs the restored memory has not prepared yet, and runs it again when the re-run
// frame kicks it: runs 20261204 c2 / pf4, a cyclic list and an endless walk on the main thread).
//
// The ledger lets the wait decide after it leaves: every wake-up carries a stamp (the save tick
// it happened in and the number of loads so far); every save advances the tick; every load
// records the tick of the frame it went back to. A stamp is void when a load happened after it
// whose frame was saved before it: the wait then waits again (the restored object state and
// the re-run frame decide what it gets).
//
// The save side (review of b3cc0ae, B1): a wake-up handed out BEFORE frame F's save whose thread
// has not left its wait yet when F is saved. F then holds the object without the bits / tokens
// (taken by the grant) and memory from before the woken thread ran: a rewind to F loses the
// wake-up for good (the kick happened before F; the re-run never repeats it). So every grant
// counts as in flight until its thread has left the wait past the parking gate (Grant /
// Returned), and the boundary does not save while any is (Quiescence::SettleWakes: it opens the
// gate until the woken threads are through).
namespace JStars::Park {

struct WakeStamp {
    uint64_t tick = 0;    // 0: no stamp (never void)
    uint64_t loads = 0;   // loads recorded when the wake-up happened
    bool counted = false; // in flight (Grant) until Returned
};

class WakeLedger {
public:
    static constexpr uint64_t kRing = 64;

    /// Stamp for a wake-up happening now (any thread).
    WakeStamp Now() const {
        WakeStamp s;
        s.loads = loads.load(std::memory_order_acquire);
        s.tick = tick.load(std::memory_order_acquire);
        return s;
    }
    /// Stamp for a wake-up handed to a thread now (set / signal / an immediate take): in flight
    /// until the thread has left its wait and calls Returned.
    WakeStamp Grant() {
        in_flight.fetch_add(1, std::memory_order_acq_rel);
        WakeStamp s = Now();
        s.counted = true;
        return s;
    }
    /// The woken thread left its wait (past the parking gate). Idempotent per stamp.
    void Returned(WakeStamp& s) {
        if (s.counted) {
            s.counted = false;
            in_flight.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
    /// Grants whose thread has not left its wait yet (a save must wait for 0).
    uint64_t InFlight() const {
        const int64_t n = in_flight.load(std::memory_order_acquire);
        return n > 0 ? static_cast<uint64_t>(n) : 0;
    }
    /// A frame was saved (boundary thread, all guest threads parked): wake-ups from now on carry
    /// the returned tick. Store it with the frame for Loaded().
    uint64_t Saved() {
        return tick.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    /// The tick a save right now would return, without saving (for frames saved before the
    /// ledger was used: nothing after them is void).
    uint64_t Current() const {
        return tick.load(std::memory_order_acquire);
    }
    /// A load went back to the frame saved with `frame_tick` (boundary thread, threads parked):
    /// wake-ups stamped since that save are void.
    void Loaded(uint64_t frame_tick) {
        const uint64_t n = loads.load(std::memory_order_relaxed);
        targets[n % kRing].store(frame_tick, std::memory_order_relaxed);
        loads.store(n + 1, std::memory_order_release);
    }
    /// Whether a load since the stamp went back to before it.
    bool Void(const WakeStamp& s) const {
        if (s.tick == 0) {
            return false;
        }
        const uint64_t n = loads.load(std::memory_order_acquire);
        if (n <= s.loads) {
            return false;
        }
        // A stamp older than the ring: that thread sat woken through kRing loads; the newest
        // kRing loads still decide (an older load cannot be checked any more).
        const uint64_t from = n - s.loads > kRing ? n - kRing : s.loads;
        for (uint64_t i = from; i < n; ++i) {
            if (targets[i % kRing].load(std::memory_order_relaxed) <= s.tick) {
                return true;
            }
        }
        return false;
    }
    uint64_t Loads() const {
        return loads.load(std::memory_order_acquire);
    }

private:
    std::atomic<uint64_t> tick{1};
    std::atomic<uint64_t> loads{0};
    std::atomic<int64_t> in_flight{0};
    std::array<std::atomic<uint64_t>, kRing> targets{};
};

} // namespace JStars::Park
