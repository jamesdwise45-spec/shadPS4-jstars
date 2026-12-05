// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include "jstars/snapshot/snapshot.h"

namespace JStars::Snapshot {

Status Session::Configure(const RegionSet& regions, const SessionConfig& config) {
    cfg = config;
    contexts.clear();
    configured = false;
    spans.clear();
    for (const Region& r : regions.Regions()) {
        const u64 a = reinterpret_cast<u64>(r.base);
        spans.emplace_back(a, a + r.size);
    }
    std::sort(spans.begin(), spans.end());
    const Status st = engine.Configure(regions, config.engine);
    configured = st == Status::Ok;
    workers.SetLearnIdle(config.settle_fast);
    if (dirty != nullptr) {
        if (configured) {
            dirty->Configure(engine);
        } else {
            dirty->Disarm();
        }
    }
    return st;
}

bool Session::Overlaps(void* ctx, u64 addr, u64 size) {
    const auto& v = static_cast<const Session*>(ctx)->spans;
    const u64 end = addr + size;
    // First span that ends after addr.
    auto it = std::upper_bound(v.begin(), v.end(), addr,
                               [](u64 a, const std::pair<u64, u64>& s) { return a < s.second; });
    return it != v.end() && it->first < end;
}

Status Session::Parked(bool load, Frame frame, const Quiescence::Token& token) {
    if (parked_hook == nullptr) {
        return Status::Ok;
    }
    return parked_hook(parked_user, load, frame, token);
}

void Session::CheckDrift(bool load) {
    if (cfg.drift_every == 0 || ++drift_ops % cfg.drift_every != 0) {
        return;
    }
    if (engine.Drift(&drift_scratch) != Status::Ok) {
        return;
    }
    ++counters.drift_checks;
    if (drift_scratch.empty()) {
        return;
    }
    ++counters.drift_hits;
    counters.drift_chunks += drift_scratch.size();
    if (counters.drift_first_addr == 0) {
        const u8* addr = nullptr;
        u32 len = 0, region = 0;
        engine.ChunkSpan(drift_scratch.front(), &addr, &len, &region);
        counters.drift_first_addr = reinterpret_cast<u64>(addr);
        counters.drift_first_len = len;
        counters.drift_first_load = load;
    }
}

namespace {
using TimeClock = std::chrono::steady_clock;
double Ms(TimeClock::time_point a, TimeClock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}
} // namespace

Status Session::Save(Frame frame, SaveResult* out, const BoundaryContext* ctx) {
    const bool strict = refuse_unsettled_next;
    refuse_unsettled_next = false;
    if (!configured) {
        return Refuse(Status::NotConfigured);
    }
    if (ctx && cfg.check_fp) {
        if (const Status st = fp.Check(*ctx); st != Status::Ok) {
            return Refuse(st);
        }
    }
    OpTiming& tm = save_timing;
    tm = {};
    const auto t0 = TimeClock::now();
    last_offender = -1;
    last_woke = 0;
    Quiescence::Token token;
    const bool settle = settle_next;
    settle_next = false;
    last_settled = false;
    if (const Status st =
            settle ? workers.BeginSettled(cfg.park_timeout_us, cfg.settle_us, &token,
                                          &last_offender, self, &last_settled)
                   : workers.Begin(cfg.park_timeout_us, &token, &last_offender, self);
        st != Status::Ok) {
        return Refuse(st); // Begin released the gate
    }
    if (wakes_in_flight != nullptr) {
        // A thread woken before this frame but not yet out of its wait: its grant would be lost
        // on a rewind here (wake_ledger.h). Let it through first.
        u32 tries = 0;
        const u64 budget =
            engine.Oldest() == kNoFrame ? cfg.park_timeout_us : std::min(cfg.wake_budget_us, cfg.park_timeout_us);
        const Status st =
            workers.SettleWakes(wakes_in_flight, budget, cfg.wake_pause_us, &token, &last_offender, self, &tries);
        wake_settles += tries;
        if (tries != 0) {
            last_settled = false; // the threads moved since the settle
        }
        if (st != Status::Ok) {
            return Refuse(st); // gate released
        }
    }
    if (strict && settle && workers.GateEnabled() && cfg.settle_us != 0 && !last_settled) {
        // A thread may sit at a passing wait (mid-job): a checkpoint here could not be rewound to
        // once it moves on. The caller skips this frame's checkpoint instead.
        workers.Release();
        return Refuse(Status::WorkerNotSettled);
    }
    const auto t1 = TimeClock::now();
    if (const Status st = Parked(false, frame, token); st != Status::Ok) {
        workers.Release();
        return Refuse(st);
    }
    const auto t2 = TimeClock::now();
    RegionDirtyTracker::Plan plan;
    if (dirty != nullptr) {
        plan = dirty->BeforeSave(engine);
    }
    const auto t3 = TimeClock::now();
    SaveResult local;
    SaveResult* res = out != nullptr ? out : &local;
    if (const Status st = engine.Save(frame, res, plan.hint, plan.verify); st != Status::Ok) {
        if (dirty != nullptr) {
            dirty->After(false, 0);
        }
        workers.Release();
        return Refuse(st);
    }
    const auto t4 = TimeClock::now();
    CheckDrift(false); // other threads still parked
    if (dirty != nullptr) {
        dirty->After(true, res->missed_chunks);
    }
    const Status end = workers.End(token, &last_offender, &Overlaps, this, &last_woke);
    if (end != Status::Ok || !hold_after_save) {
        workers.Release();
    }
    tm.park_ms = Ms(t0, t1);
    tm.hook_ms = Ms(t1, t2);
    tm.prep_ms = Ms(t2, t3);
    tm.engine_ms = Ms(t3, t4);
    tm.hint_pages = plan.dirty_pages;
    tm.full = plan.hint == nullptr;
    tm.missed = res->missed_chunks;
    if (end != Status::Ok) {
        engine.DropNewest();
        if (dirty != nullptr) {
            dirty->Invalidate(); // base went back one frame: live differs outside the dirty set
        }
        return Refuse(end);
    }
    workers.RecordFrame(frame, token);
    journal.BeginFrame(frame);
    journal.CaptureSync(frame);
    if (ctx) {
        contexts.emplace_back(frame, *ctx);
    }
    // The ring may have dropped its oldest frame: keep the side tables in step.
    DiscardBefore(engine.Oldest());
    ++counters.saves;
    const auto t5 = TimeClock::now();
    tm.end_ms = Ms(t4, t5);
    tm.total_ms = Ms(t0, t5);
    return Status::Ok;
}

Status Session::Load(Frame frame, const BoundaryContext** resume) {
    if (!configured) {
        return Refuse(Status::NotConfigured);
    }
    if (!engine.HasFrame(frame)) {
        return Refuse(Status::FrameNotSaved);
    }
    const BoundaryContext* ctx = nullptr;
    for (const auto& [f, c] : contexts) {
        if (f == frame) {
            ctx = &c;
        }
    }
    if (resume && !ctx) {
        return Refuse(Status::NoContext);
    }
    OpTiming& tm = load_timing;
    tm = {};
    const auto t0 = TimeClock::now();
    last_offender = -1;
    last_woke = 0;
    Quiescence::Token token;
    if (const Status st =
            workers.CheckRestore(frame, cfg.park_timeout_us, &token, &last_offender, self,
                                 cfg.settle_us);
        st != Status::Ok) {
        return Refuse(st); // gate released, memory untouched
    }
    const auto t1 = TimeClock::now();
    if (const Status st = Parked(true, frame, token); st != Status::Ok) {
        workers.Release();
        return Refuse(st);
    }
    const auto t2 = TimeClock::now();
    RegionDirtyTracker::Plan plan;
    if (dirty != nullptr) {
        plan = dirty->BeforeLoad(engine, frame);
    }
    const auto t3 = TimeClock::now();
    LoadResult lr;
    if (const Status st = engine.Load(frame, &lr, plan.hint, plan.verify); st != Status::Ok) {
        if (dirty != nullptr) {
            dirty->After(false, 0);
        }
        workers.Release();
        return Refuse(st);
    }
    const auto t4 = TimeClock::now();
    CheckDrift(true); // other threads still parked
    if (dirty != nullptr) {
        dirty->After(true, lr.missed_chunks);
    }
    if (loaded_hook != nullptr) {
        loaded_hook(loaded_user, frame);
    }
    // Memory holds frame `frame` from here on: the resume context is handed out whatever follows.
    const Status end = workers.End(token, &last_offender, &Overlaps, this, &last_woke);
    workers.Release();
    tm.park_ms = Ms(t0, t1);
    tm.hook_ms = Ms(t1, t2);
    tm.prep_ms = Ms(t2, t3);
    tm.engine_ms = Ms(t3, t4);
    tm.hint_pages = plan.dirty_pages;
    tm.full = plan.hint == nullptr;
    tm.missed = lr.missed_chunks;
    journal.Restore(frame);
    const Status sync = journal.RestoreSync(frame);
    workers.DropAfter(frame);
    while (!contexts.empty() && contexts.back().first > frame) {
        contexts.pop_back();
    }
    if (resume) {
        *resume = ctx;
    }
    const auto t5 = TimeClock::now();
    tm.end_ms = Ms(t4, t5);
    tm.total_ms = Ms(t0, t5);
    if (end != Status::Ok) {
        return Refuse(end); // a thread's wait outputs were written during the copy
    }
    ++counters.loads;
    return sync == Status::Ok ? Status::Ok : Refuse(sync);
}

void Session::DiscardBefore(Frame frame) {
    engine.DiscardBefore(frame);
    workers.DiscardBefore(frame);
    journal.DiscardBefore(frame);
    while (contexts.size() > 1 && contexts.front().first < frame) {
        contexts.pop_front();
    }
}

} // namespace JStars::Snapshot
