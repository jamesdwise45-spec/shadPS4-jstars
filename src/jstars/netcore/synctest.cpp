// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "synctest.h"

#include <algorithm>

namespace JStars::Netcore {

namespace {
constexpr int kRing = 64;
}

SyncTestSession::SyncTestSession(const SyncTestConfig& cfg) : cfg_(cfg), rng_(cfg.seed) {
    cfg_.num_players = std::clamp(cfg_.num_players, 1, kMaxPlayers);
    cfg_.check_distance = std::clamp(cfg_.check_distance, 1, kRing - 4);
    cfg_.check_every = std::max(1, cfg_.check_every);
    recs_.resize(kRing);
}

void SyncTestSession::AddInput(int player, const Input8& in) {
    if (player >= 0 && player < cfg_.num_players)
        staged_[size_t(player)] = in;
}

void SyncTestSession::Emit(std::vector<Request>& out, Frame f, bool resim, bool save) {
    Rec& rec = recs_[size_t(f % kRing)];
    if (save) {
        Request s;
        s.kind = RequestKind::Save;
        s.frame = f;
        s.slot = f % SlotCount();
        s.num_players = uint8_t(cfg_.num_players);
        out.push_back(s);
        ++stats_.saves;
    }
    Request a;
    a.kind = RequestKind::Advance;
    a.frame = f;
    a.resim = resim;
    a.num_players = uint8_t(cfg_.num_players);
    a.inputs = rec.in;
    out.push_back(a);
    Request c;
    c.kind = RequestKind::Checksum;
    c.frame = f;
    c.num_players = a.num_players;
    out.push_back(c);
    pending_.push_back({f, resim});
    if (resim)
        ++stats_.resim_frames;
}

void SyncTestSession::AdvanceFrame(std::vector<Request>& out) {
    const Frame f = cur_;
    Rec& rec = recs_[size_t(f % kRing)];
    rec.frame = f;
    rec.in = staged_;
    rec.have = false;
    Emit(out, f, false, true);
    ++stats_.frames;
    cur_ = f + 1;
    if (cur_ % cfg_.check_every != 0)
        return;
    int depth = cfg_.random_depth ? 1 + int(rng_.Below(uint32_t(cfg_.check_distance))) : cfg_.check_distance;
    depth = std::min(depth, int(cur_));
    if (depth <= 0)
        return;
    const Frame from = cur_ - depth;
    Request l;
    l.kind = RequestKind::Load;
    l.frame = from;
    l.slot = from % SlotCount();
    l.num_players = uint8_t(cfg_.num_players);
    out.push_back(l);
    ++stats_.loads;
    for (Frame g = from; g < cur_; ++g)
        Emit(out, g, true, g != from); // re-save on the way: catches save/load asymmetry too
}

void SyncTestSession::Report(Frame f, uint64_t want, uint64_t got, int region, const Rec* first,
                             std::span<const uint64_t> regions, bool reference) {
    ++stats_.mismatches;
    if (first_mismatch_ == kNoFrame || f < first_mismatch_)
        first_mismatch_ = f;
    Event e;
    e.kind = EventKind::SyncTestMismatch;
    e.frame = f;
    e.value = reference ? 1 : 0;
    e.local_value = got;
    e.remote_value = want;
    e.region = region;
    if (first) {
        e.region_count = std::min<int>(first->nreg, int(regions.size()));
        for (int k = 0; k < e.region_count; ++k) {
            e.local_regions[size_t(k)] = regions[size_t(k)];
            e.remote_regions[size_t(k)] = first->reg[size_t(k)];
        }
    }
    events_.push_back(e);
}

void SyncTestSession::SetChecksum(Frame f, uint64_t value, std::span<const uint64_t> regions) {
    if (pending_.empty() || pending_.front().frame != f)
        return; // out of order: ignored (the host must answer in request order)
    const bool resim = pending_.front().resim;
    pending_.pop_front();
    Rec& rec = recs_[size_t(f % kRing)];
    if (rec.frame != f)
        return;
    if (!resim) {
        rec.cs = value;
        rec.have = true;
        rec.nreg = uint8_t(std::min<size_t>(regions.size(), kMaxRegions));
        for (int k = 0; k < rec.nreg; ++k)
            rec.reg[size_t(k)] = regions[size_t(k)];
    } else if (rec.have) {
        ++stats_.compares;
        if (rec.cs != value) {
            int region = -1;
            const int n = std::min<int>(rec.nreg, int(regions.size()));
            for (int k = 0; k < n && region < 0; ++k)
                if (rec.reg[size_t(k)] != regions[size_t(k)])
                    region = k;
            Report(f, rec.cs, value, region, &rec, regions, false);
        }
    }
    if (!cfg_.reference.empty() && size_t(f) < cfg_.reference.size()) {
        ++stats_.reference_compares;
        if (cfg_.reference[size_t(f)] != value)
            Report(f, cfg_.reference[size_t(f)], value, -1, nullptr, {}, true);
    }
}

bool SyncTestSession::PopEvent(Event& e) {
    if (events_.empty())
        return false;
    e = events_.front();
    events_.pop_front();
    return true;
}

} // namespace JStars::Netcore
