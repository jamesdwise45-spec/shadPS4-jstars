// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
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

Status Session::Save(Frame frame, SaveResult* out, const BoundaryContext* ctx) {
    if (!configured) {
        return Refuse(Status::NotConfigured);
    }
    if (ctx && cfg.check_fp) {
        if (const Status st = fp.Check(*ctx); st != Status::Ok) {
            return Refuse(st);
        }
    }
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
    if (const Status st = Parked(false, frame, token); st != Status::Ok) {
        workers.Release();
        return Refuse(st);
    }
    if (const Status st = engine.Save(frame, out); st != Status::Ok) {
        workers.Release();
        return Refuse(st);
    }
    const Status end = workers.End(token, &last_offender, &Overlaps, this, &last_woke);
    if (end != Status::Ok || !hold_after_save) {
        workers.Release();
    }
    if (end != Status::Ok) {
        engine.DropNewest();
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
    last_offender = -1;
    last_woke = 0;
    Quiescence::Token token;
    if (const Status st =
            workers.CheckRestore(frame, cfg.park_timeout_us, &token, &last_offender, self,
                                 cfg.settle_us);
        st != Status::Ok) {
        return Refuse(st); // gate released, memory untouched
    }
    if (const Status st = Parked(true, frame, token); st != Status::Ok) {
        workers.Release();
        return Refuse(st);
    }
    if (const Status st = engine.Load(frame); st != Status::Ok) {
        workers.Release();
        return Refuse(st);
    }
    // Memory holds frame `frame` from here on: the resume context is handed out whatever follows.
    const Status end = workers.End(token, &last_offender, &Overlaps, this, &last_woke);
    workers.Release();
    journal.Restore(frame);
    const Status sync = journal.RestoreSync(frame);
    workers.DropAfter(frame);
    while (!contexts.empty() && contexts.back().first > frame) {
        contexts.pop_back();
    }
    if (resume) {
        *resume = ctx;
    }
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
