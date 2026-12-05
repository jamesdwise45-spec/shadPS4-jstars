// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/perf_steps.h"
#include "jstars/resim/resim_driver.h"

#include <algorithm>

#include "jstars/net/host_loop.h"
#include "jstars/netcore/hash.h"

namespace JStars::Resim {

using Netcore::Frame;
using Netcore::kNoFrame;
using Netcore::Request;
using Netcore::RequestKind;
using Snapshot::Status;

namespace {
std::atomic<bool> g_in_resim{false};
std::atomic<bool> g_gate_on{true};
std::atomic<bool> g_present_held{false};

void SetInResim(bool on) {
    const bool v = on && g_gate_on.load(std::memory_order_relaxed);
    g_present_held.store(v, std::memory_order_release);
    g_in_resim.store(v, std::memory_order_release);
}
} // namespace

void SetPresentGateEnabled(bool on) {
    g_gate_on.store(on, std::memory_order_relaxed);
}

bool InResim() {
    return g_in_resim.load(std::memory_order_acquire);
}

bool PresentHeld() {
    return g_present_held.load(std::memory_order_acquire);
}

void SetPresentHeld(bool on) {
    g_present_held.store(on && g_gate_on.load(std::memory_order_relaxed), std::memory_order_release);
}

// ---------------------------------------------------------------------------------------------------- HostLoopSource

RequestSource::Kind HostLoopSource::Next(const Netcore::Input8& local, std::vector<Request>& out) {
    std::unique_lock<std::mutex> lk;
    if (lock_ != nullptr) {
        lk = std::unique_lock<std::mutex>(*lock_);
    }
    switch (loop_.TickRequests(local, out)) {
    case Net::TickKind::Run:
        return Kind::Requests;
    case Net::TickKind::Wait:
        return Kind::Wait;
    case Net::TickKind::Handshaking:
        return Kind::Handshaking;
    case Net::TickKind::Ended:
        return Kind::Ended;
    }
    return Kind::Ended;
}

void HostLoopSource::SetChecksum(Frame frame, uint64_t value, std::span<const uint64_t> regions) {
    std::unique_lock<std::mutex> lk;
    if (lock_ != nullptr) {
        lk = std::unique_lock<std::mutex>(*lock_);
    }
    Net::ChecksumResult c;
    c.value = value;
    c.region_count = int(std::min<size_t>(regions.size(), Netcore::kMaxRegions));
    for (int i = 0; i < c.region_count; ++i) {
        c.regions[size_t(i)] = regions[size_t(i)];
    }
    loop_.SetChecksum(frame, c);
}

void HostLoopSource::Abort(const std::string& reason) {
    std::unique_lock<std::mutex> lk;
    if (lock_ != nullptr) {
        lk = std::unique_lock<std::mutex>(*lock_);
    }
    loop_.Fail(reason);
}

std::string HostLoopSource::EndText() const {
    std::unique_lock<std::mutex> lk;
    if (lock_ != nullptr) {
        lk = std::unique_lock<std::mutex>(*lock_);
    }
    return loop_.End().message;
}

// ------------------------------------------------------------------------------------------------------------ Driver

Driver::Driver(Snapshot::Session& snapshot, RequestSource& source) : snap_(snapshot), src_(source) {
    slots_.fill(kNoFrame);
    ckpt_.fill(kNoFrame);
}

void Driver::BeginSession() {
    slots_.fill(kNoFrame);
    ckpt_.fill(kNoFrame);
    last_good_ = kNoFrame;
    fail_since_ = UINT64_MAX;
    saved_rsp_.clear();
    anchor_wanted_ = true;
    anchor_tried_ = kNoFrame;
    anchor_frame_ = kNoFrame;
    unsettled_run_ = 0;
}

bool Driver::StrictSave() const {
    return unsettled_run_ < unsettled_skip_ && last_good_ != kNoFrame && guest_ != kNoFrame &&
           guest_ - last_good_ <= drain_after_ / 2;
}

bool Driver::Between(Frame from, Frame target, std::vector<std::pair<Frame, Netcore::InputFrame>>* out) const {
    out->clear();
    if (from == kNoFrame || from > target) {
        return false;
    }
    for (Frame k = from; k < target; ++k) {
        bool found = false;
        for (const auto& r : ran_) {
            if (r.first == k) {
                out->emplace_back(r);
                found = true;
                break;
            }
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

Status Driver::SiteFallback(Snapshot::BoundaryFrame* f, Frame target, Frame* from,
                            std::vector<std::pair<Frame, Netcore::InputFrame>>* between,
                            const Snapshot::BoundaryContext** ctx) {
    // Load refused before memory was touched: a thread waits elsewhere than when *from was saved (a job thread caught
    // at a passing wait then, or now). An older checkpoint saved while it sat where it sits now restores just as well;
    // the frames from there up to the target re-run with the inputs they last ran with (all before the correction).
    // Only checkpoints whose recorded sites match right now are asked (each refused check costs the park timeout).
    constexpr int kMaxTries = 2;
    Snapshot::Engine& eng = snap_.GetEngine();
    const Frame oldest = eng.Oldest();
    int tries = 0;
    Status st = Status::WorkerSiteMismatch;
    std::vector<std::pair<Frame, Netcore::InputFrame>> run;
    for (Frame k = *from - 1; oldest != kNoFrame && k >= oldest && tries < kMaxTries; --k) {
        if (!eng.HasFrame(k) || SavedRsp(k) != f->ctx.rsp || !snap_.SitesMatchNow(k) || !Between(k, target, &run)) {
            continue;
        }
        ++tries;
        ++stats_.site_fallback_tries;
        *ctx = nullptr;
        st = snap_.Load(k, ctx);
        if (st == Status::Ok || *ctx != nullptr) {
            // Loaded, or memory was written (the caller resumes there and stops).
            *from = k;
            *between = std::move(run);
            if (st == Status::Ok) {
                ++stats_.site_fallbacks;
            }
            return st;
        }
        if (st != Status::WorkerSiteMismatch) {
            break; // e.g. a thread not parked at all: no older frame helps, stop on the first reason
        }
    }
    return Status::WorkerSiteMismatch;
}

std::string Driver::RefusalText(Status s) {
    const char* why = "the saved game state was not set up correctly";
    switch (s) {
    case Status::WorkerNotParked:
    case Status::WorkerNotSettled:
        why = "a game thread was still busy at the frame boundary";
        break;
    case Status::WorkerSiteMismatch:
        why = "a game thread was waiting somewhere else than in the saved frame";
        break;
    case Status::WorkerRaced:
        why = "a game thread ran while the game state was being copied";
        break;
    case Status::StackMismatch:
        why = "the game read the pad from a different place than in the saved frame";
        break;
    case Status::FrameNotSaved:
    case Status::NoContext:
        why = "the saved frame to go back to was missing";
        break;
    case Status::FpControlMismatch:
        why = "the CPU floating-point mode changed during the match";
        break;
    case Status::SyncStateMismatch:
        why = "a game thread lock or signal was not in its saved state";
        break;
    default:
        break;
    }
    return std::string("Netplay stopped: ") + why + ". The match was stopped on both PCs.";
}

int Driver::FoldRegions(const uint64_t* in, uint32_t n, std::array<uint64_t, Netcore::kMaxRegions>& out) {
    out.fill(0);
    const uint32_t k = std::min<uint32_t>(n, Netcore::kMaxRegions);
    for (uint32_t i = 0; i < k; ++i) {
        out[i] = in[i];
    }
    for (uint32_t i = Netcore::kMaxRegions; i < n; ++i) {
        out[Netcore::kMaxRegions - 1] = Netcore::HashCombine(out[Netcore::kMaxRegions - 1], in[i]);
    }
    return int(k);
}

void Driver::Fail(const std::string& reason) {
    Stop(reason);
}

Driver::Result Driver::Stop(const std::string& reason) {
    if (!ended_) {
        ended_ = true;
        end_text_ = reason;
        src_.Abort(reason);
    }
    SetInResim(false);
    current_resim_ = false;
    queue_.clear();
    Result r;
    r.kind = Kind::Ended;
    return r;
}

Driver::Result Driver::Advanced() {
    Result r;
    r.kind = Kind::Run;
    r.frame = guest_;
    r.inputs = current_;
    r.resim = current_resim_;
    r.rewound = rewound_;
    return r;
}

uint64_t Driver::SavedRsp(Frame frame) const {
    for (const auto& [f, rsp] : saved_rsp_) {
        if (f == frame) {
            return rsp;
        }
    }
    return 0;
}

void Driver::Discard() {
    // Keep every frame the session may still load (its slots); the ring keeps the newest save anyway.
    Frame keep = guest_;
    for (const Frame s : ckpt_) {
        if (s != kNoFrame) {
            keep = std::min(keep, s);
        }
    }
    if (last_good_ != kNoFrame) {
        keep = std::min(keep, last_good_);
    }
    if (keep == kNoFrame) {
        return;
    }
    snap_.DiscardBefore(keep);
    while (saved_rsp_.size() > 1 && saved_rsp_.front().first < keep) {
        saved_rsp_.pop_front();
    }
    while (!ran_.empty() && ran_.front().first < keep) {
        ran_.pop_front();
    }
}

Status Driver::DoSave(Snapshot::BoundaryFrame* f, Frame frame, uint64_t* checksum,
                      std::array<uint64_t, Netcore::kMaxRegions>* regions, int* nreg, bool strict) {
    Snapshot::Engine& eng = snap_.GetEngine();
    if (eng.HasFrame(frame)) {
        // Already saved at this boundary (a checksum save, then the session's Save of the same frame).
        if (checksum != nullptr) {
            const uint64_t* h = eng.RegionHashes(frame, nullptr);
            *checksum = h != nullptr ? Netcore::HashBytes(h, region_count_ * sizeof(uint64_t)) : 0;
            *nreg = h != nullptr ? FoldRegions(h, region_count_, *regions) : 0;
        }
        return Status::Ok;
    }
    Snapshot::SaveResult res;
    const Net::PerfSteps::Scope ps(Net::PerfSteps::kSave);
    snap_.RefuseUnsettledNextSave(strict);
    const Status st = snap_.Save(frame, &res, &f->ctx);
    if (st == Status::WorkerNotSettled) {
        ++unsettled_run_;
        ++stats_.unsettled_refused;
    }
    if (st != Status::Ok) {
        return st;
    }
    unsettled_run_ = 0;
    ++stats_.saves;
    region_count_ = res.region_count;
    saved_rsp_.emplace_back(frame, f->ctx.rsp);
    if (checksum != nullptr) {
        // From the region hashes, not res.checksum: that one is seeded with the layout hash, which contains host
        // addresses (the layout itself is compared at the handshake through the manifest's region_list_hash).
        *checksum = Netcore::HashBytes(res.region_hashes, res.region_count * sizeof(uint64_t));
        *nreg = FoldRegions(res.region_hashes, res.region_count, *regions);
    }
    return Status::Ok;
}

bool Driver::RunOne(Snapshot::BoundaryFrame* f, const Request& q, bool* advanced) {
    if (guest_ == kNoFrame) {
        // The first request names the frame the guest is at.
        guest_ = q.kind == RequestKind::Checksum ? q.frame + 1 : q.frame;
    }
    const auto order = [&](const char* what) {
        Stop("Netplay stopped because of an internal error (" + std::string(what) + " for frame " +
             std::to_string(q.frame) + " while the game is at frame " + std::to_string(guest_) +
             "). The match was stopped on both PCs.");
        return false;
    };
    switch (q.kind) {
    case RequestKind::Save: {
        if (q.frame != guest_) {
            return order("save");
        }
        if (q.slot < 0 || q.slot >= int(slots_.size())) {
            return order("save slot");
        }
        const Status st = DoSave(f, q.frame, nullptr, nullptr, nullptr, StrictSave());
        if (st == Status::Ok) {
            fail_since_ = UINT64_MAX;
            last_good_ = q.frame;
            ckpt_[size_t(q.slot)] = q.frame;
        } else if (SoftSaveRefusal(st) && (last_good_ != kNoFrame || anchor_wanted_)) {
            // No checkpoint for this frame: the slot falls back to the newest one (header). The game is unchanged.
            // Before the anchor (BeginSession) prediction is off, so nothing can load this slot.
            ++stats_.skipped_saves;
            if (fail_since_ == UINT64_MAX) {
                fail_since_ = first_runs_;
            }
            if (first_runs_ - fail_since_ >= save_fail_limit_) {
                Stop(RefusalText(st));
                return false;
            }
            ckpt_[size_t(q.slot)] = last_good_;
        } else {
            Stop(RefusalText(st));
            return false;
        }
        slots_[size_t(q.slot)] = q.frame;
        ++stats_.netcore_saves;
        Discard();
        return true;
    }
    case RequestKind::Checksum: {
        if (q.frame + 1 != guest_) {
            return order("checksum");
        }
        const Net::PerfSteps::Scope ps(Net::PerfSteps::kChecksum);
        uint64_t value = 0;
        std::array<uint64_t, Netcore::kMaxRegions> regions{};
        int nreg = 0;
        if (state_hash_) {
            hash_scratch_.clear();
            if (state_hash_(hash_scratch_) && !hash_scratch_.empty()) {
                value = Netcore::HashBytes(hash_scratch_.data(), hash_scratch_.size() * sizeof(uint64_t));
                nreg = FoldRegions(hash_scratch_.data(), uint32_t(hash_scratch_.size()), regions);
            }
        } else if (const Status st = DoSave(f, guest_, &value, &regions, &nreg); st != Status::Ok) {
            Stop(RefusalText(st));
            return false;
        }
        ++stats_.checksums;
        src_.SetChecksum(q.frame, value, std::span<const uint64_t>(regions.data(), size_t(nreg)));
        Discard();
        return true;
    }
    case RequestKind::Load: {
        const Net::PerfSteps::Scope ps(Net::PerfSteps::kLoad);
        if (q.slot < 0 || q.slot >= int(slots_.size()) || slots_[size_t(q.slot)] != q.frame) {
            return order("load");
        }
        if (q.frame > guest_) {
            return order("load of a later frame");
        }
        // The frame to load: the requested one, or (its save was refused) the newest checkpoint before it, or (the
        // threads wait elsewhere than at that one: SiteFallback) an older one, followed by re-runs of the frames in
        // between with the inputs they last ran with.
        Frame from = ckpt_[size_t(q.slot)];
        std::vector<std::pair<Frame, Netcore::InputFrame>> between;
        if (from != q.frame) {
            if (!Between(from, q.frame, &between) || !snap_.GetEngine().HasFrame(from)) {
                Stop(RefusalText(Status::FrameNotSaved));
                return false;
            }
        }
        // Resume is only possible at the same stack position: check before memory is touched, so a refusal leaves the
        // game exactly as it is.
        if (SavedRsp(from) != f->ctx.rsp) {
            Stop(RefusalText(Status::StackMismatch));
            return false;
        }
        const Snapshot::BoundaryContext* ctx = nullptr;
        Status st = snap_.Load(from, &ctx);
        if (st == Status::WorkerSiteMismatch && ctx == nullptr) {
            st = SiteFallback(f, q.frame, &from, &between, &ctx);
        }
        if (st != Status::Ok) {
            if (ctx != nullptr) {
                // Memory already holds q.frame (a thread raced the copy, or a host sync object
                // differs): resume there so the game stops on a consistent state, not on q.frame's
                // memory with this frame's registers.
                Snapshot::RequestResume(f, ctx);
            }
            Stop(RefusalText(st));
            return false;
        }
        const Status rs = Snapshot::RequestResume(f, ctx);
        if (rs != Status::Ok) {
            Stop(RefusalText(rs));
            return false;
        }
        stats_.max_rewind_depth = std::max(stats_.max_rewind_depth, int(guest_ - from));
        ++stats_.rewinds;
        for (size_t i = 0; i < slots_.size(); ++i) {
            if (slots_[i] != kNoFrame && slots_[i] > q.frame) {
                slots_[i] = kNoFrame;
                ckpt_[i] = kNoFrame;
            } else if (ckpt_[i] != kNoFrame && ckpt_[i] > from) {
                // Loaded an older checkpoint than asked (SiteFallback): the ring no longer holds this one.
                ckpt_[i] = from;
            }
        }
        while (!saved_rsp_.empty() && saved_rsp_.back().first > from) {
            saved_rsp_.pop_back();
        }
        last_good_ = from;
        guest_ = from;
        rewound_ = true;
        if (!between.empty()) {
            ++stats_.replays;
            stats_.replayed_frames += between.size();
            for (auto it = between.rbegin(); it != between.rend(); ++it) {
                Request a;
                a.kind = RequestKind::Advance;
                a.resim = true;
                a.frame = it->first;
                a.inputs = it->second;
                a.slot = -2; // ours: not counted as a netcore re-run
                queue_.push_front(a);
            }
        }
        return true;
    }
    case RequestKind::Advance: {
        if (q.frame != guest_) {
            return order("advance");
        }
        current_ = q.inputs;
        current_resim_ = q.resim;
        SetInResim(q.resim);
        while (!ran_.empty() && ran_.back().first >= q.frame) {
            ran_.pop_back();
        }
        ran_.emplace_back(q.frame, q.inputs);
        if (q.slot == -2) {
            *advanced = true; // a re-run toward a skipped save's frame (Load above)
            return true;
        }
        ++stats_.frames;
        if (q.resim) {
            ++stats_.resim_frames;
        } else {
            ++first_runs_;
        }
        *advanced = true;
        return true;
    }
    }
    return order("unknown request");
}

Driver::Result Driver::Boundary(Snapshot::BoundaryFrame* f, const Netcore::Input8& local) {
    if (ended_) {
        SetInResim(false);
        Result r;
        r.kind = Kind::Ended;
        return r;
    }
    if (!arrived_) {
        // The guest ran the frame handed out last time: it is now at the start of the next one.
        arrived_ = true;
        rewound_ = false;
        ++guest_;
        ++stats_.boundaries;
    }
    SetInResim(false); // no frame runs while the guest is held here
    for (int round = 0; round < 8; ++round) {
        while (!queue_.empty()) {
            const Request q = queue_.front();
            queue_.pop_front();
            bool advanced = false;
            if (!RunOne(f, q, &advanced)) {
                return Stop(end_text_.empty() ? RefusalText(Status::NotConfigured) : end_text_);
            }
            if (advanced) {
                arrived_ = false;
                return Advanced();
            }
        }
        if (anchor_wanted_ && guest_ != kNoFrame && anchor_tried_ != guest_) {
            // BeginSession: the new session's first checkpoint, at a frame every input of which is confirmed. Tried
            // once per boundary, after the queue is empty: the session queues Advance(f) then Checksum(f), so the
            // previous frame's checksum is usually still queued when the boundary starts; it runs first (above), the
            // same on both PCs, then the anchor. (Tried only at an empty queue on entry, it waited for a boundary
            // that had to wait for input: a rematch re-armed 15 times without one, GATEB_ARM_FLAGS.md flag 2.)
            anchor_tried_ = guest_;
            const Status st = DoSave(f, guest_, nullptr, nullptr, nullptr, StrictAnchor());
            if (st == Status::Ok) {
                anchor_wanted_ = false;
                last_good_ = guest_;
                anchor_frame_ = guest_;
                ++stats_.anchors;
            } else if (SoftSaveRefusal(st)) {
                ++stats_.anchor_refused; // the game runs on unchanged; tried again at the next boundary
            } else {
                return Stop(RefusalText(st));
            }
        }
        scratch_.clear();
        const RequestSource::Kind k = src_.Next(local, scratch_);
        Result r;
        switch (k) {
        case RequestSource::Kind::Handshaking:
            ++stats_.waits;
            r.kind = Kind::Handshaking;
            return r;
        case RequestSource::Kind::Wait:
            ++stats_.waits;
            r.kind = Kind::Wait;
            return r;
        case RequestSource::Kind::Ended:
            ended_ = true;
            end_text_ = src_.EndText();
            SetInResim(false);
            queue_.clear();
            r.kind = Kind::Ended;
            return r;
        case RequestSource::Kind::Requests:
            if (scratch_.empty()) {
                ++stats_.waits;
                r.kind = Kind::Wait;
                return r;
            }
            queue_.insert(queue_.end(), scratch_.begin(), scratch_.end());
            break;
        }
    }
    ++stats_.waits;
    Result r;
    r.kind = Kind::Wait;
    return r;
}

} // namespace JStars::Resim
