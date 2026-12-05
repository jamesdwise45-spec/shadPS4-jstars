// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// pace.h -- applies netplay time sync to the emulated vblank (netplay only).
//
// The netcore session estimates how many frames this PC runs ahead of the other PC and turns it into a small clock-rate
// multiplier (time_sync.h: +-1 % near sync; while 1+ frame apart the leading PC brakes harder, see game_link.cpp
// ApplyPace: a proportional slew plus a slow brake trim, so it also follows a peer that cannot hold full speed). The game paces itself on vblanks, so the multiplier is applied there: while a
// match runs the present thread's vblank period becomes period / rate. The PC that runs ahead gets slightly longer
// vblanks (it slows down), the one behind slightly shorter ones, until both PCs reach each frame at the same moment.
//
// Offline the pacer is never set: the rate stays exactly 1.0 and VblankAdjustNs returns 0, so the present thread's timing
// is unchanged. The game's own clock under netplay is frame-derived (DetTime), so game logic never sees the slew.
//
// Thread use: SetRate / Clear from the netplay layer (pad-read thread), VblankAdjustNs from the present thread. Lock-free.
#pragma once

#include <atomic>
#include <cstdint>

namespace JStars::Net::Pace {

class Pacer {
public:
    static constexpr double kMaxAdjust = 0.05; // hard bound when faster (time sync: 1 %)
    static constexpr double kMaxSlow = 0.20;   // hard bound when slower: the leading PC brakes to a slow peer's pace

    // Off: SetRate is ignored and the rate stays 1.0 (A/B switch JSTARS_NETPLAY_PACE=0).
    void SetEnabled(bool on);
    bool Enabled() const { return enabled_.load(std::memory_order_relaxed); }
    // Rate multiplier from the session (HostLoop::RateMultiplier): > 1 = run faster, < 1 = slower. Clamped to
    // [1 - kMaxSlow, 1 + kMaxAdjust]; NaN / non-positive values count as 1.0.
    void SetRate(double rate);
    // Back to exactly 1.0 (match over, netplay off).
    void Clear();
    double Rate() const;

    // Present thread, once per vblank: signed nanoseconds to add to this vblank's wait so the period becomes
    // period_ns / Rate(). 0 when the rate is 1.0. Sub-nanosecond parts carry over to the next vblank.
    int64_t VblankAdjustNs(int64_t period_ns);

    struct Stats {
        uint64_t vblanks_adjusted = 0;
        int64_t slowed_ns = 0;   // total time added (this PC was ahead)
        int64_t hurried_ns = 0;  // total time removed (this PC was behind)
    };
    Stats GetStats() const;

private:
    std::atomic<bool> enabled_{true};
    std::atomic<int64_t> rate_ppb_{0}; // (rate - 1) in parts per billion
    double carry_ = 0;                 // present thread only
    std::atomic<uint64_t> vblanks_{0};
    std::atomic<int64_t> slowed_{0}, hurried_{0};
};

// The emulator's one pacer (the present thread reads it; game_link sets it).
Pacer& Global();

} // namespace JStars::Net::Pace
