// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "det_time.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <mutex>
#include <string_view>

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
std::atomic<bool> g_main_seen{false}; // a boundary has marked the main thread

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
    // 1 us per call for the first kExactCalls reads of a frame, then kFastStepUs per call, never capped: a loop that
    // polls the clock until a deadline still gets there, in about 130 calls for a 33 ms deadline instead of 33,000
    // (at 1 us per call the fight's frame limiter spun ~37 ms of CPU per frame and missed display slots, pair run
    // 20261204-021125). Deterministic: the values depend only on the call sequence. Strictly increasing.
    const uint64_t offset =
        calls_ < kExactCalls ? calls_ : kExactCalls + (calls_ - kExactCalls) * kFastStepUs;
    uint64_t t = base_ + frame * period_ + offset;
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
    if (!On() && !WallOn())
        return;
    tl_main = true;
    g_frame.store(frame, std::memory_order_relaxed);
    g_main_seen.store(true, std::memory_order_relaxed);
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


std::atomic<uint64_t> g_real_mono{0};
std::atomic<uint64_t> g_real_mono_frame{0};

void NoteRealMonotonicRead() {
    if (On() && tl_main) {
        g_real_mono.fetch_add(1, std::memory_order_relaxed);
        g_real_mono_frame.store(g_frame.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
}

uint64_t RealMonotonicReads() {
    return g_real_mono.load(std::memory_order_relaxed);
}

uint64_t LastRealMonotonicFrame() {
    return g_real_mono_frame.load(std::memory_order_relaxed);
}

uint64_t DeterministicReads() {
    return g_reads.load(std::memory_order_relaxed);
}

uint32_t BaseMoves() {
    return g_base_moves.load(std::memory_order_relaxed);
}

// ---- wall clock ----

uint64_t WallClock::Bump(uint64_t t) {
    if (any_)
        t = std::max(t, last_ + 1);
    any_ = true;
    last_ = t;
    return t;
}

uint64_t WallClock::Main(uint64_t frame) {
    if (frame != frame_) {
        frame_ = frame;
        calls_ = 0;
    }
    const uint64_t t = epoch_ + frame * period_ + calls_;
    ++calls_;
    return Bump(t);
}

uint64_t WallClock::Early() {
    ++early_;
    return Bump(epoch_ + early_ * 1000);
}

WallOptions ParseWall(const char* netplay, const char* det_wall, const char* epoch_s) {
    WallOptions o;
    const bool netplay_on = netplay != nullptr && *netplay != '\0' && std::string_view(netplay) != "0";
    o.on = netplay_on && !(det_wall != nullptr && det_wall[0] == '0');
    if (epoch_s != nullptr && *epoch_s != '\0') {
        char* end = nullptr;
        const unsigned long long s = std::strtoull(epoch_s, &end, 10);
        // 2001-09-09 .. 2286: anything else is a typo, keep the default
        if (end != epoch_s && s >= 1'000'000'000ull && s < 10'000'000'000ull)
            o.epoch_us = uint64_t(s) * 1'000'000ull;
    }
    return o;
}

namespace {
std::atomic<int> g_wall_state{0}; // 0 = not decided yet, 1 = off, 2 = on
std::atomic<uint64_t> g_wall_epoch{kDefaultEpochS * 1'000'000ull};
std::atomic<uint64_t> g_wall_reads{0};
std::mutex g_wall_mutex;
WallClock* g_wall = nullptr; // under g_wall_mutex

void SetWall(bool on, uint64_t epoch_us) {
    std::lock_guard lk(g_wall_mutex);
    delete g_wall;
    g_wall = on ? new WallClock(epoch_us, g_period.load()) : nullptr;
    g_wall_epoch.store(epoch_us);
    g_wall_state.store(on ? 2 : 1);
}
} // namespace

void ConfigureWall(bool on, uint64_t epoch_us) {
    SetWall(on, epoch_us);
}

bool WallOn() {
    int st = g_wall_state.load(std::memory_order_acquire);
    if (st == 0) [[unlikely]] {
        const WallOptions o = ParseWall(std::getenv("JSTARS_NETPLAY"), std::getenv("JSTARS_NETPLAY_DET_WALL"),
                                        std::getenv("JSTARS_NETPLAY_EPOCH"));
        int expected = 0;
        if (g_wall_state.compare_exchange_strong(expected, 3)) { // 3 = being set up by this thread
            SetWall(o.on, o.epoch_us);
        }
        while ((st = g_wall_state.load(std::memory_order_acquire)) == 3) {
        }
    }
    return st == 2;
}

uint64_t WallEpochUs() {
    return g_wall_epoch.load(std::memory_order_relaxed);
}

uint64_t WallUs(uint64_t real_uptime_us) {
    std::lock_guard lk(g_wall_mutex);
    if (g_wall == nullptr)
        return g_wall_epoch.load() + real_uptime_us;
    g_wall_reads.fetch_add(1, std::memory_order_relaxed);
    if (tl_main)
        return g_wall->Main(g_frame.load(std::memory_order_relaxed));
    if (!g_main_seen.load(std::memory_order_relaxed))
        return g_wall->Early();
    return g_wall->Other(real_uptime_us);
}

MainState SaveMain() {
    MainState st{MainClock().Save(), g_frame.load(std::memory_order_relaxed)};
    std::lock_guard lk(g_wall_mutex);
    if (g_wall != nullptr) {
        st.has_wall = true;
        st.wall = g_wall->Save();
    }
    return st;
}

void RestoreMain(const MainState& st) {
    MainClock().Restore(st.clock);
    g_frame.store(st.frame, std::memory_order_relaxed);
    std::lock_guard lk(g_wall_mutex);
    if (g_wall != nullptr && st.has_wall) {
        g_wall->Restore(st.wall);
    }
}

uint64_t WallReads() {
    return g_wall_reads.load(std::memory_order_relaxed);
}

} // namespace JStars::Net::DetTime
