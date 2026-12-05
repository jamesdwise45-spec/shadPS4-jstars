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
    // Two-speed slew: while |offset| >= far_offset frames the slew is far_gain per frame of offset, capped at
    // +-far_max (a 2-frame lead closes in ~1.5 s instead of ~7 s); below it the gentle +-1 % above applies.
    // far_max = 0 (default) = one speed only.
    double far_offset = 1.0;
    double far_gain = 0.025;
    double far_max = 0.0;
    // Speed-up cap of the far slew (0 = far_max, symmetric). A PC that is behind is usually the slow one and cannot run
    // faster than it does, so the catch-up is mostly the leading PC braking (far_max) with a small throttle here.
    double far_max_fast = 0.0;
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
        if (p_.far_max > 0 && std::fabs(off) >= p_.far_offset) {
            const double f = -p_.far_gain * off;
            const double up = p_.far_max_fast > 0 ? p_.far_max_fast : p_.far_max;
            return f < -p_.far_max ? -p_.far_max : (f > up ? up : f);
        }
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

// Fallback for a large lead the slew closes too slowly (right after lockstep -> prediction, after a long stall): the PC
// that stays `ahead_frames` or more ahead for `after_frames` frames holds one boundary (one tick), at most once per
// `interval_frames`, preferably while its own input has been unchanged for `idle_frames` (a held boundary then shows
// as one repeated frame nobody is acting in). Fed once per advanced frame; the host loop does the holding.
struct HoldParams {
    double ahead_frames = 0;   // 0 = off
    int after_frames = 60;
    int interval_frames = 60;
    int idle_frames = 10;
    int force_frames = 120;    // ahead this long: hold even when the input is not idle
};

class HoldAdvisor {
public:
    void Configure(const HoldParams& p) { p_ = p; }
    bool Enabled() const { return p_.ahead_frames > 0; }
    // One advanced frame: this PC's offset (frames ahead) and whether the local input equals the previous frame's.
    // Returns true when the next boundary should be held.
    bool Step(double offset, bool input_same) {
        if (!Enabled())
            return false;
        ++since_hold_;
        idle_ = input_same ? idle_ + 1 : 0;
        ahead_ = offset >= p_.ahead_frames ? ahead_ + 1 : 0;
        if (ahead_ >= p_.after_frames && since_hold_ >= p_.interval_frames &&
            (idle_ >= p_.idle_frames || ahead_ >= p_.force_frames)) {
            since_hold_ = 0;
            ahead_ = 0;
            ++holds_;
            return true;
        }
        return false;
    }
    uint64_t Holds() const { return holds_; }

private:
    HoldParams p_{};
    int ahead_ = 0, idle_ = 0;
    int since_hold_ = 1 << 20;
    uint64_t holds_ = 0;
};

} // namespace JStars::Netcore
