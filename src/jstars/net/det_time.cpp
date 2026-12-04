// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "det_time.h"

#include <algorithm>
#include <atomic>

namespace JStars::Net::DetTime {

namespace {
constexpr uint64_t kBaseStepUs = 60'000'000;

std::atomic<bool> g_on{false};
std::atomic<int64_t> g_period{kDefaultPeriodUs};
std::atomic<uint64_t> g_base{kDefaultBaseUs};
std::atomic<uint64_t> g_frame{0};
std::atomic<uint64_t> g_effective_base{kDefaultBaseUs};
std::atomic<uint64_t> g_reads{0};
std::atomic<uint32_t> g_base_moves{0};

thread_local bool tl_main = false;
thread_local uint64_t tl_last_real = 0;

Clock& MainClock() {
    // Only the main thread touches it (after its first boundary), so no lock.
    static Clock c(g_period.load(), g_base.load());
    return c;
}
} // namespace

uint64_t Clock::Now(uint64_t frame, uint64_t floor_us) {
    if (!started_) {
        started_ = true;
        if (floor_us >= base_ + frame * period_) {
            base_ = (floor_us / kBaseStepUs + 1) * kBaseStepUs;
            ++base_moves_;
        }
    }
    if (frame != frame_) {
        frame_ = frame;
        calls_ = 0;
    }
    // 1 us per call within a frame, never capped: a loop that polls the clock until a deadline still gets there
    // (deterministically, since the values depend only on the call sequence). Strictly increasing.
    uint64_t t = base_ + frame * period_ + calls_;
    ++calls_;
    if (started_twice_)
        t = std::max(t, last_ + 1);
    started_twice_ = true;
    last_ = t;
    return t;
}

uint64_t UsToTicks(uint64_t us, uint64_t freq) {
    return (us / 1'000'000) * freq + ((us % 1'000'000) * freq) / 1'000'000;
}

void Configure(bool on, int64_t period_us, uint64_t base_us) {
    g_period.store(period_us > 0 ? period_us : kDefaultPeriodUs);
    g_base.store(base_us);
    g_effective_base.store(base_us);
    g_on.store(on);
}

bool On() {
    return g_on.load(std::memory_order_relaxed);
}

void OnBoundary(uint64_t frame) {
    if (!On())
        return;
    tl_main = true;
    g_frame.store(frame, std::memory_order_relaxed);
}

uint64_t FrameTimeUs() {
    if (!On())
        return 0;
    return g_effective_base.load(std::memory_order_relaxed) +
           g_frame.load(std::memory_order_relaxed) * uint64_t(g_period.load(std::memory_order_relaxed));
}

bool ProcessTimeUs(uint64_t real_us, uint64_t& out) {
    if (!On())
        return false;
    if (!tl_main) {
        tl_last_real = std::max(tl_last_real, real_us);
        return false;
    }
    Clock& c = MainClock();
    out = c.Now(g_frame.load(std::memory_order_relaxed), tl_last_real);
    g_effective_base.store(c.Base(), std::memory_order_relaxed);
    g_base_moves.store(c.BaseMoves(), std::memory_order_relaxed);
    g_reads.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool Tsc(uint64_t initial_tsc, uint64_t tsc_freq, uint64_t& out) {
    if (!On() || !tl_main)
        return false;
    Clock& c = MainClock();
    const uint64_t us = c.Now(g_frame.load(std::memory_order_relaxed), tl_last_real);
    g_effective_base.store(c.Base(), std::memory_order_relaxed);
    g_base_moves.store(c.BaseMoves(), std::memory_order_relaxed);
    g_reads.fetch_add(1, std::memory_order_relaxed);
    out = initial_tsc + UsToTicks(us, tsc_freq);
    return true;
}

uint64_t DeterministicReads() {
    return g_reads.load(std::memory_order_relaxed);
}

uint32_t BaseMoves() {
    return g_base_moves.load(std::memory_order_relaxed);
}

} // namespace JStars::Net::DetTime
