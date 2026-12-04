// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <string>
#include <vector>
#include "jstars/snapshot/snapshot_types.h"

// Thread quiescence rule (replaces freezing all threads).
//
// Gameplay worker threads are never suspended or register-snapshotted. Instead the HLE layer
// reports when a worker enters and leaves its idle wait (the wait call it blocks in between jobs:
// call site = guest return address of the wait import, rsp = guest rsp at that call). A save is
// allowed only while every registered worker is parked; a restore to frame F only if every worker
// is parked now at the same call site and rsp as at F (their stacks above rsp are then identical
// idle frames, and the region list covers them). If a worker is not parked, the boundary waits a
// bounded time, then refuses with a reason code: never a half-restored state.
//
// Lock-free: Park/Unpark are two stores and a counter bump on the worker's own slot. A worker's
// sequence counter is odd while parked; the boundary reads it before and after the copy to detect
// a worker that woke during the copy ("raced").
namespace JStars::Snapshot {

struct ParkSite {
    u64 call_site = 0;
    u64 rsp = 0;
    bool operator==(const ParkSite& o) const {
        return call_site == o.call_site && rsp == o.rsp;
    }
};

class Quiescence {
public:
    static constexpr u32 kMaxWorkers = 32;

    /// Injectable time source for the bounded wait (microseconds) and the back-off between polls.
    struct Clock {
        u64 (*now_us)(void* ctx) = nullptr;
        void (*pause)(void* ctx) = nullptr;
        void* ctx = nullptr;
    };

    Quiescence();

    /// Registers a gameplay worker; returns its id (or -1 when full). Host side, at thread start.
    int Register(std::string name);
    /// Removes a worker (thread exit). Its slot is ignored afterwards.
    void Unregister(int id);
    u32 WorkerCount() const;

    /// Worker side (from the HLE wait wrapper): entering / leaving the idle wait.
    void Park(int id, u64 call_site, u64 rsp);
    void Unpark(int id);

    /// Boundary side. Waits up to timeout_us for every worker to be parked.
    /// On success fills `token` (the parked sites + sequence numbers) for End().
    struct Token {
        std::array<u64, kMaxWorkers> seq{};
        std::array<ParkSite, kMaxWorkers> site{};
        u32 workers = 0;
    };
    Status Begin(u64 timeout_us, Token* token, int* offender = nullptr) const;

    /// After the copy: Ok if no worker left its wait since Begin, else WorkerRaced.
    Status End(const Token& token, int* offender = nullptr) const;

    /// Records the parked sites of a successful save of `frame` (ring of the last frames).
    void RecordFrame(Frame frame, const Token& token);
    /// Restore check: everything parked (bounded wait) and at the same sites as at `frame`.
    Status CheckRestore(Frame frame, u64 timeout_us, Token* token, int* offender = nullptr) const;
    void DiscardBefore(Frame frame);
    void DropAfter(Frame frame);

    void SetClock(const Clock& c) {
        clock = c;
    }

private:
    struct Slot {
        std::atomic<u64> seq{0}; // odd = parked
        std::atomic<u64> call_site{0};
        std::atomic<u64> rsp{0};
        std::atomic<bool> used{false};
        std::string name;
    };
    bool ReadSlot(u32 i, u64* seq, ParkSite* site) const;
    u64 Now() const;
    void Pause() const;

    std::array<Slot, kMaxWorkers> slots;
    std::atomic<u32> high_water{0};
    struct FrameSites {
        Frame frame;
        Token token;
    };
    std::vector<FrameSites> history;
    Clock clock;
};

} // namespace JStars::Snapshot
