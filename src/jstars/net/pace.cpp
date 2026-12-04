// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "pace.h"

#include <algorithm>
#include <cmath>

namespace JStars::Net::Pace {

void Pacer::SetEnabled(bool on) {
    enabled_.store(on, std::memory_order_relaxed);
    if (!on)
        Clear();
}

void Pacer::SetRate(double rate) {
    if (!Enabled())
        return;
    if (!(rate > 0.0) || !std::isfinite(rate))
        rate = 1.0;
    const double adj = std::clamp(rate - 1.0, -kMaxAdjust, kMaxAdjust);
    rate_ppb_.store(int64_t(std::llround(adj * 1e9)), std::memory_order_relaxed);
}

void Pacer::Clear() { rate_ppb_.store(0, std::memory_order_relaxed); }

double Pacer::Rate() const { return 1.0 + double(rate_ppb_.load(std::memory_order_relaxed)) * 1e-9; }

int64_t Pacer::VblankAdjustNs(int64_t period_ns) {
    const int64_t ppb = rate_ppb_.load(std::memory_order_relaxed);
    if (ppb == 0) {
        carry_ = 0;
        return 0;
    }
    const double rate = 1.0 + double(ppb) * 1e-9;
    const double want = double(period_ns) / rate - double(period_ns) + carry_;
    const int64_t ns = int64_t(want); // toward zero; the rest carries
    carry_ = want - double(ns);
    vblanks_.fetch_add(1, std::memory_order_relaxed);
    if (ns > 0)
        slowed_.fetch_add(ns, std::memory_order_relaxed);
    else
        hurried_.fetch_add(-ns, std::memory_order_relaxed);
    return ns;
}

Pacer::Stats Pacer::GetStats() const {
    Stats s;
    s.vblanks_adjusted = vblanks_.load(std::memory_order_relaxed);
    s.slowed_ns = slowed_.load(std::memory_order_relaxed);
    s.hurried_ns = hurried_.load(std::memory_order_relaxed);
    return s;
}

Pacer& Global() {
    static Pacer p;
    return p;
}

} // namespace JStars::Net::Pace
