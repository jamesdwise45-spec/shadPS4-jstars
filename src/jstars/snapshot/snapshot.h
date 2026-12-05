// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include <utility>
#include <vector>
#include "jstars/snapshot/boundary.h"
#include "jstars/snapshot/dirty_hint.h"
#include "jstars/snapshot/kobject_journal.h"
#include "jstars/snapshot/quiescence.h"
#include "jstars/snapshot/snapshot_engine.h"

// The netcore-facing facade: one object per netplay session.
//
//   Session s;  s.Configure(regions, cfg);
//   s.Save(frame, &result, &boundary_ctx);   // -> result.checksum, result.region_hashes
//   s.Load(frame, &resume_ctx);              // memory, host objects, worker check; resume_ctx
//                                            //    is handed to RequestResume() in the pad hook
//   s.DiscardBefore(confirmed_frame);
//
// Every call returns Status::Ok or a refusal reason. A refused Save leaves no frame behind; a
// refused Load before any write (workers not parked / wrong site / no context / not saved)
// leaves memory untouched. WorkerRaced from Load means memory was written while a worker ran:
// the session must end (desync report), never continue. A Load that wrote memory always hands out
// the resume context (also with WorkerRaced / SyncStateMismatch): memory then holds frame F, so the
// caller resumes there before it ends the session (never continue with the current registers).
//
// Parking (Workers().EnableGate(true), see quiescence.h): Save and Load close the gate, wait for
// every other registered guest thread to park, copy, and open the gate again before they return;
// the threads never run guest code during the copy. The optional parked hook runs while they are
// held (before the copy) and can refuse (e.g. a thread whose stack differs from frame F).
namespace JStars::Snapshot {

struct SessionConfig {
    EngineConfig engine;
    u64 park_timeout_us = 2000; // bounded wait for workers to reach their idle wait (or park)
    u64 settle_us = 1000;       // gate on: SettleNextSave / Load retry interval (see quiescence.h)
    /// Wake-ups in flight at a save (SetWakesInFlight): reopen the gate for wake_pause_us at a time, for at most
    /// wake_budget_us, then refuse the save (WorkerNotParked; the resim driver skips that frame's checkpoint) rather
    /// than stall the frame until a woken job reaches its next wait. The first save of a session (no checkpoint to
    /// fall back to) waits up to park_timeout_us instead.
    u64 wake_budget_us = 2000;
    u64 wake_pause_us = 200;
    bool check_fp = true;       // assert MXCSR / x87 CW at every boundary capture
    /// Settled saves accept at once when every thread is parked at a call site where an earlier
    /// settled save proved it idle (quiescence.h, learned idle sites).
    bool settle_fast = true;
    /// Every n-th Save / Load (0: never) compares live memory with the image just copied, while the
    /// other threads are still parked (Engine::Drift). Any changed chunk was written by a thread that
    /// is not parked during the copy (a torn save, or a rewind that thread does not follow).
    u32 drift_every = 0;
};

class Session {
public:
    Status Configure(const RegionSet& regions, const SessionConfig& config);

    Status Save(Frame frame, SaveResult* out = nullptr, const BoundaryContext* ctx = nullptr);
    Status Load(Frame frame, const BoundaryContext** resume = nullptr);
    void DiscardBefore(Frame frame);

    /// Called while every other thread is parked, before the copy (load = false: Save(frame),
    /// true: Load(frame)). A non-Ok result refuses the call (nothing copied, gate released).
    using ParkedHook = Status (*)(void* user, bool load, Frame frame,
                                  const Quiescence::Token& token);
    void SetParkedHook(ParkedHook hook, void* user) {
        parked_hook = hook;
        parked_user = user;
    }
    /// Wake-ups in flight (park.h WakesInFlight): Save does not copy while any is, it opens the
    /// gate for wake_pause_us at a time until none is (Quiescence::SettleWakes; budget above).
    using WakesFn = u64 (*)();
    void SetWakesInFlight(WakesFn fn) {
        wakes_in_flight = fn;
    }
    /// Reopens of the gate for wake-ups in flight, over all saves.
    u64 WakeSettles() const {
        return wake_settles;
    }
    /// Called by Load after memory holds the frame (the copy succeeded), threads still parked, before the gate
    /// opens: side state that must change only with memory (wait objects, park.h SyncLoaded).
    using LoadedHook = void (*)(void* user, Frame frame);
    void SetLoadedHook(LoadedHook hook, void* user) {
        loaded_hook = hook;
        loaded_user = user;
    }
    /// The next Save waits (within park_timeout_us) until the parked threads sit still at the same
    /// sites twice in a row: use it for a frame that may be rewound to. True if the last settled
    /// save did settle.
    void SettleNextSave(bool on) {
        settle_next = on;
    }
    bool LastSettled() const {
        return last_settled;
    }
    /// The next Save refuses (WorkerNotSettled, nothing copied, gate released) when it settled
    /// (SettleNextSave, gate on, settle_us > 0) and the threads were not proven settled, or moved
    /// again to let wake-ups through: such a frame would record a thread at a passing wait, and a
    /// rewind to it could find that thread waiting somewhere else (WorkerSiteMismatch). Saves that
    /// do not settle are never refused for this. Cleared by every Save.
    void RefuseUnsettledNextSave(bool on) {
        refuse_unsettled_next = on;
    }
    /// Every thread is at the site recorded for `frame` right now (Quiescence::SitesMatchNow).
    bool SitesMatchNow(Frame frame) const {
        return workers.SitesMatchNow(frame, self);
    }
    /// Keep the other threads parked after a successful Save (the caller reads memory in the
    /// same state, e.g. a verification digest, then calls Workers().Release()).
    void HoldAfterSave(bool on) {
        hold_after_save = on;
    }
    /// Quiescence id of the thread that calls Save/Load (-1: not a registered thread).
    void SetBoundaryWorker(int id) {
        self = id;
    }
    /// Dirty-page hint source (dirty_hint.h): Save/Load then compare only the pages written since
    /// the newest save (full detection whenever the tracker cannot vouch for every page).
    /// Configure() configures it. nullptr = every Save/Load compares the whole set.
    void SetDirtyTracker(RegionDirtyTracker* t) {
        dirty = t;
    }
    RegionDirtyTracker* DirtyTracker() const {
        return dirty;
    }

    /// Where the time of the last Save / Load went (milliseconds, steady clock).
    struct OpTiming {
        double total_ms = 0;
        double park_ms = 0;   // Begin / BeginSettled / CheckRestore (the settle pause included)
        double hook_ms = 0;   // parked hook (side state: stacks, GPU-mapped journal, clock)
        double prep_ms = 0;   // dirty tracker: collect + re-protect + hint
        double engine_ms = 0; // compare / copy
        double end_ms = 0;    // race check, release, journals
        u64 hint_pages = 0;   // pages the dirty hint named (0 = full)
        bool full = true;     // no dirty hint (keyframe, re-arm, verify, tracker off)
        u64 missed = 0;       // verify: chunks the hint would have missed
    };
    const OpTiming& LastSaveTiming() const {
        return save_timing;
    }
    const OpTiming& LastLoadTiming() const {
        return load_timing;
    }
    /// The thread named by the last WorkerNotParked / WorkerSiteMismatch / WorkerRaced (-1: none).
    int LastOffender() const {
        return last_offender;
    }
    /// Threads that woke during the last copy and were held (harmless unless WorkerRaced).
    u32 LastHeldWakes() const {
        return last_woke;
    }

    /// Call at the start of the frame boundary, before the quiescence wait and the input
    /// exchange: wakes the compare helpers so the save does not pay the OS wake-up latency.
    void Prewake() {
        engine.Prewake();
    }

    u64 LayoutHash() const {
        return engine.LayoutHash();
    }
    Engine& GetEngine() {
        return engine;
    }
    Quiescence& Workers() {
        return workers;
    }
    KObjectJournal& Journal() {
        return journal;
    }
    FpControlGuard& Fp() {
        return fp;
    }

    struct Counters {
        u64 saves = 0, loads = 0;
        u64 refused[32] = {}; // indexed by Status
        // SessionConfig::drift_every: checks run, checks that found changed chunks, chunks found, and
        // the first changed chunk's address / length and whether it came after a load.
        u64 drift_checks = 0, drift_hits = 0, drift_chunks = 0;
        u64 drift_first_addr = 0;
        u32 drift_first_len = 0;
        bool drift_first_load = false;
    };
    const Counters& Stats() const {
        return counters;
    }

private:
    Status Refuse(Status s) {
        ++counters.refused[static_cast<u32>(s) & 31];
        return s;
    }

    Status Parked(bool load, Frame frame, const Quiescence::Token& token);
    void CheckDrift(bool load);
    static bool Overlaps(void* ctx, u64 addr, u64 size);

    SessionConfig cfg;
    Engine engine;
    Quiescence workers;
    KObjectJournal journal;
    FpControlGuard fp;
    std::deque<std::pair<Frame, BoundaryContext>> contexts; // stable addresses for the thunk
    Counters counters;
    bool configured = false;
    std::vector<std::pair<u64, u64>> spans; // region [start, end), sorted (race check)
    ParkedHook parked_hook = nullptr;
    void* parked_user = nullptr;
    WakesFn wakes_in_flight = nullptr;
    u64 wake_settles = 0;
    u64 drift_ops = 0;
    std::vector<u32> drift_scratch;
    LoadedHook loaded_hook = nullptr;
    void* loaded_user = nullptr;
    int self = -1;
    bool hold_after_save = false;
    bool settle_next = false;
    bool last_settled = false;
    bool refuse_unsettled_next = false;
    int last_offender = -1;
    u32 last_woke = 0;
    RegionDirtyTracker* dirty = nullptr;
    OpTiming save_timing, load_timing;
};

} // namespace JStars::Snapshot
