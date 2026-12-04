// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <deque>
#include "jstars/snapshot/boundary.h"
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
// the session must end (desync report), never continue.
namespace JStars::Snapshot {

struct SessionConfig {
    EngineConfig engine;
    u64 park_timeout_us = 2000; // bounded wait for workers to reach their idle wait
    bool check_fp = true;       // assert MXCSR / x87 CW at every boundary capture
};

class Session {
public:
    Status Configure(const RegionSet& regions, const SessionConfig& config);

    Status Save(Frame frame, SaveResult* out = nullptr, const BoundaryContext* ctx = nullptr);
    Status Load(Frame frame, const BoundaryContext** resume = nullptr);
    void DiscardBefore(Frame frame);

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
    };
    const Counters& Stats() const {
        return counters;
    }

private:
    Status Refuse(Status s) {
        ++counters.refused[static_cast<u32>(s) & 31];
        return s;
    }

    SessionConfig cfg;
    Engine engine;
    Quiescence workers;
    KObjectJournal journal;
    FpControlGuard fp;
    std::deque<std::pair<Frame, BoundaryContext>> contexts; // stable addresses for the thunk
    Counters counters;
    bool configured = false;
};

} // namespace JStars::Snapshot
