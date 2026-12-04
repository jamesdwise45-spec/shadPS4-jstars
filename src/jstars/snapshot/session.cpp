// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/snapshot/snapshot.h"

namespace JStars::Snapshot {

Status Session::Configure(const RegionSet& regions, const SessionConfig& config) {
    cfg = config;
    contexts.clear();
    configured = false;
    const Status st = engine.Configure(regions, config.engine);
    configured = st == Status::Ok;
    return st;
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
    Quiescence::Token token;
    if (const Status st = workers.Begin(cfg.park_timeout_us, &token); st != Status::Ok) {
        return Refuse(st);
    }
    if (const Status st = engine.Save(frame, out); st != Status::Ok) {
        return Refuse(st);
    }
    if (const Status st = workers.End(token); st != Status::Ok) {
        engine.DropNewest();
        return Refuse(st);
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
    Quiescence::Token token;
    if (const Status st = workers.CheckRestore(frame, cfg.park_timeout_us, &token);
        st != Status::Ok) {
        return Refuse(st);
    }
    if (const Status st = engine.Load(frame); st != Status::Ok) {
        return Refuse(st);
    }
    if (const Status st = workers.End(token); st != Status::Ok) {
        return Refuse(st); // memory written while a worker ran: fatal for the session
    }
    journal.Restore(frame);
    const Status sync = journal.RestoreSync(frame);
    workers.DropAfter(frame);
    while (!contexts.empty() && contexts.back().first > frame) {
        contexts.pop_back();
    }
    if (resume) {
        *resume = ctx;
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
