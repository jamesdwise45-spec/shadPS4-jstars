// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "delay_policy.h"

#include <algorithm>
#include <cmath>

namespace JStars::Netcore {

int DefaultDelayPolicy::Need(const DelayInputs& in, const Params& p) {
    const double one_way = in.rtt_p90_ms * 0.5 + p.margin_ms;
    const int cover = int(std::ceil(one_way / (in.frame_ms > 0 ? in.frame_ms : kTickMs)));
    const int fit = in.sim_ms > 0 ? int(in.budget_ms / in.sim_ms) : in.max_prediction;
    const int accept = std::min({p.comfort_frames, fit, in.max_prediction});
    return std::clamp(cover - accept, in.lo, in.hi);
}

int DefaultDelayPolicy::Decide(const DelayInputs& in) {
    if (!in.have_rtt)
        return std::clamp(in.current, in.lo, in.hi);
    int need = Need(in, p_);
    const int fit = in.sim_ms > 0 ? int(in.budget_ms / in.sim_ms) : in.max_prediction;
    const int accept = std::min({p_.comfort_frames, fit, in.max_prediction});
    if (in.resims > 0 && in.resim_depth_avg > accept + p_.deep_extra) {
        need = std::max(need, in.current + 1);
        hold_until_ = in.now_us + p_.hold_us;
    }
    need = std::clamp(need, in.lo, in.hi);
    if (need > in.current) {
        calm_ = 0;
        return need;
    }
    if (need < in.current) {
        if (in.lower_now) {
            // the trip the lockstep delay covered is now covered by prediction: drop in one agreed change
            calm_ = 0;
            hold_until_ = 0;
            return need;
        }
        if (in.now_us < hold_until_) {
            calm_ = 0;
            return in.current;
        }
        if (++calm_ >= p_.lower_after) {
            calm_ = 0;
            return in.current - 1;
        }
        return in.current;
    }
    calm_ = 0;
    return in.current;
}

} // namespace JStars::Netcore
