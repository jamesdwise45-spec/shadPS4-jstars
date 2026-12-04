// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// time_sync.h -- frame-advantage estimation and gentle clock slew.
//
// Every packet carries the sender's position on the timeline (frame + fraction of its current tick) and the sender's own
// smoothed advantage over the receiver. On receipt:
//     local_adv  = my_position_now - (their_position + one_way_latency_in_frames)
//     offset     = (local_adv - their_adv_about_me) / 2
// The one-way latency error is the same on both sides with opposite sign, so it cancels in `offset` even on asymmetric links:
// offset is the true number of frames this PC runs ahead of that PC.
//
// Correction is a clock slew, never a stall: the host's frame clock runs at (1 + ClockRateAdjust()) times normal speed,
// with the adjust bounded to about +-1 % (0.33 ms per tick, invisible; the emulator's virtual vblank makes it free).
// Positive = run faster (this PC is behind), negative = run slower (ahead). With several peers the mean offset is used,
// so the group converges on its average.
#pragma once

#include <array>
#include <cmath>

#include "types.h"

namespace JStars::Netcore {

struct TimeSyncParams {
    double gain = 0.02;        // slew per frame of offset
    double max_slow = 0.01;    // at most 1 % slower
    double max_fast = 0.01;    // at most 1 % faster
    double deadband = 0.05;    // frames: below this, no slew
    double ema = 0.08;         // smoothing of the per-peer offset
};

class TimeSync {
public:
    void Configure(const TimeSyncParams& p, bool enabled) {
        p_ = p;
        enabled_ = enabled;
    }
    void Reset() { peers_ = {}; }
    // remote_adv is NaN when the peer has not measured us yet.
    void Sample(int peer, double local_adv, double remote_adv) {
        auto& s = peers_[size_t(peer)];
        s.local = s.have_local ? s.local + p_.ema * (local_adv - s.local) : local_adv;
        s.have_local = true;
        if (!std::isnan(remote_adv)) {
            s.remote = remote_adv;
            s.have_remote = true;
        }
    }
    void Remove(int peer) { peers_[size_t(peer)] = PeerSync{}; }
    bool HasLocal(int peer) const { return peers_[size_t(peer)].have_local; }
    double LocalAdvantage(int peer) const { return peers_[size_t(peer)].local; }
    // Frames this PC runs ahead of `peer` (both sides' estimates combined); 0 if unknown.
    double Offset(int peer) const {
        const auto& s = peers_[size_t(peer)];
        return (s.have_local && s.have_remote) ? (s.local - s.remote) * 0.5 : 0.0;
    }
    double MeanOffset() const {
        double sum = 0;
        int n = 0;
        for (const auto& s : peers_)
            if (s.have_local && s.have_remote) {
                sum += (s.local - s.remote) * 0.5;
                ++n;
            }
        return n ? sum / n : 0.0;
    }
    // Clock-rate adjust for the next tick: the host's frame period becomes kTickUs / (1 + adjust).
    double ClockRateAdjust() const {
        if (!enabled_)
            return 0.0;
        const double off = MeanOffset();
        if (std::fabs(off) < p_.deadband)
            return 0.0;
        double s = -p_.gain * off;
        if (s < -p_.max_slow)
            s = -p_.max_slow;
        if (s > p_.max_fast)
            s = p_.max_fast;
        return s;
    }

private:
    struct PeerSync {
        bool have_local = false, have_remote = false;
        double local = 0, remote = 0;
    };
    TimeSyncParams p_{};
    bool enabled_ = true;
    std::array<PeerSync, kMaxPeers> peers_{};
};

} // namespace JStars::Netcore
