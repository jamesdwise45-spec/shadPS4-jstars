// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "media_gate.h"

#include <chrono>
#include <cstdlib>
#include <string_view>
#include <thread>

namespace JStars::Net::MediaGate {

namespace {
std::atomic<int> g_state{0}; // 0 = not decided, 1 = off, 2 = on
std::atomic<uint64_t> g_frame{0};
std::atomic<uint64_t> g_period{33333};

uint64_t NowUs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}
} // namespace

bool ParseOn(const char* netplay, const char* det_movie) {
    const bool netplay_on = netplay != nullptr && *netplay != '\0' && std::string_view(netplay) != "0";
    return netplay_on && !(det_movie != nullptr && det_movie[0] == '0');
}

void Configure(bool on) {
    g_state.store(on ? 2 : 1);
}

bool On() {
    int st = g_state.load(std::memory_order_relaxed);
    if (st == 0) [[unlikely]] {
        const bool on = ParseOn(std::getenv("JSTARS_NETPLAY"), std::getenv("JSTARS_NETPLAY_DET_MOVIE"));
        int expected = 0;
        g_state.compare_exchange_strong(expected, on ? 2 : 1);
        st = g_state.load();
    }
    return st == 2;
}

uint64_t FramesToMs(uint64_t frames, uint64_t period_us) {
    return (frames / 1000) * period_us + ((frames % 1000) * period_us) / 1000;
}

int Gate::Register() {
    std::lock_guard lk(m_);
    for (int i = 0; i < kMaxSlots; ++i) {
        if (!slots_[i].used.load()) {
            // Served up to the current window: the first window it must serve is the next one.
            slots_[i].served.store(gen_.load());
            slots_[i].used.store(true);
            return i;
        }
    }
    return -1;
}

void Gate::Unregister(int slot) {
    if (slot < 0 || slot >= kMaxSlots) {
        return;
    }
    std::lock_guard lk(m_);
    slots_[slot].used.store(false);
}

bool Gate::WaitWindow(int slot, uint64_t& gen, uint64_t slice_us) {
    if (slot < 0 || slot >= kMaxSlots) {
        return false;
    }
    const uint64_t until = NowUs() + slice_us;
    for (;;) {
        const uint64_t g = gen_.load();
        if (g > slots_[slot].served.load()) {
            gen = g;
            return true;
        }
        if (NowUs() >= until) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

void Gate::Done(int slot, uint64_t gen) {
    if (slot < 0 || slot >= kMaxSlots) {
        return;
    }
    slots_[slot].served.store(gen);
}

int Gate::Live() const {
    int n = 0;
    for (const Slot& s : slots_) {
        n += s.used.load() ? 1 : 0;
    }
    return n;
}

bool Gate::Open(uint64_t max_wait_us) {
    if (Live() == 0) {
        return true;
    }
    const uint64_t g = gen_.fetch_add(1) + 1;
    const uint64_t until = NowUs() + max_wait_us;
    for (;;) {
        bool all = true;
        for (const Slot& s : slots_) {
            if (s.used.load() && s.served.load() < g) {
                all = false;
                break;
            }
        }
        if (all) {
            return true;
        }
        if (NowUs() >= until) {
            timeouts_.fetch_add(1);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}

Gate& Global() {
    static Gate g;
    return g;
}

void SetFrame(uint64_t frame, uint64_t period_us) {
    if (period_us != 0) {
        g_period.store(period_us, std::memory_order_relaxed);
    }
    g_frame.store(frame, std::memory_order_release);
}

uint64_t Frame() {
    return g_frame.load(std::memory_order_acquire);
}

uint64_t PeriodUs() {
    return g_period.load(std::memory_order_relaxed);
}

Stats& GlobalStats() {
    static Stats s;
    return s;
}

} // namespace JStars::Net::MediaGate
