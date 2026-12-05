// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// delay_policy.h -- adaptive input delay, pluggable.
//
// The session's coordinator PC (lowest live peer index) asks its policy every `delay_eval_frames` frames for the delay it
// wants, fed with the worst link's RTT percentiles, the resim depth seen by every PC (each reports its own) and the resim
// budget. A change is then scheduled at an agreed frame (now + lead) and carried in every coordinator packet until applied,
// so all PCs switch at the same frame. Determinism never depends on the switch: every input is stamped with the frame it
// applies to; a raise repeats the input into the gap, a lower drops the overlapping frames.
//
// Another lane's tuned rule (netplay/delay_rule.h) plugs in by implementing DelayPolicy::Decide.
#pragma once

#include <cstdint>

#include "types.h"

namespace JStars::Netcore {

struct DelayInputs {
    bool have_rtt = false;
    double rtt_p50_ms = 0;      // worst link
    double rtt_p90_ms = 0;      // worst link
    double resim_depth_avg = 0; // frames per resim since the last decision (worst PC)
    int resims = 0;          // since the last decision (this PC)
    double sim_ms = 1.8;        // cost of one resimulated frame (host estimate, incl. save share)
    double budget_ms = 16.0;    // resim time the host can afford inside one 33.3 ms tick
    int current = 1;            // delay now (or the one already scheduled)
    int lo = 0, hi = 8;
    int max_prediction = 8;     // frames prediction may cover now (the session's current cap: 0 in lockstep)
    double frame_ms = kTickMs;  // wall time of one session frame (the game's pad reads: ~16.7 ms)
    bool lower_now = false;     // prediction just turned on (resim arm): lower to the need at once, no calm wait
    int64_t now_us = 0;
    Frame frame = 0;
};

class DelayPolicy {
public:
    virtual ~DelayPolicy() = default;
    virtual void Reset(int /*start_delay*/) {}
    // Returns the wanted delay in [lo, hi].
    virtual int Decide(const DelayInputs& in) = 0;
};

class FixedDelayPolicy final : public DelayPolicy {
public:
    int Decide(const DelayInputs& in) override { return in.current; }
};

// Default: delay = frames needed to cover the p90 one-way trip (+ margin) minus the resim frames we accept, where the
// accepted resim depth is the smaller of `comfort_frames` and what fits the resim budget. Raise at once; lower one frame
// at a time after `lower_after` calm readings; resims deeper than accepted raise by one and hold for `hold_us`.
class DefaultDelayPolicy final : public DelayPolicy {
public:
    struct Params {
        double margin_ms = 8.0;
        int comfort_frames = 2;
        int lower_after = 5;
        double deep_extra = 1.0;  // avg depth above accepted + this raises
        int64_t hold_us = 20'000'000;
    };
    DefaultDelayPolicy() = default;
    explicit DefaultDelayPolicy(const Params& p) : p_(p) {}
    void Reset(int) override {
        calm_ = 0;
        hold_until_ = 0;
    }
    int Decide(const DelayInputs& in) override;
    // The delay the trip formula alone asks for (exposed for tests).
    static int Need(const DelayInputs& in, const Params& p);

private:
    Params p_{};
    int calm_ = 0;
    int64_t hold_until_ = 0;
};

} // namespace JStars::Netcore
