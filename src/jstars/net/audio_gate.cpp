// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio_gate.h"

#include <algorithm>
#include <chrono>
#include <string_view>

#include "jstars/net/load_sync.h"

namespace JStars::Net::AudioGate {

namespace {
int64_t SteadyUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::atomic<bool> g_on{false};
std::atomic<double> g_rate{1.0};
std::atomic<uint32_t> g_latency{0};
} // namespace

bool ParseOn(const char* netplay, const char* det_audio) {
    const bool netplay_on = netplay != nullptr && *netplay != '\0' && std::string_view(netplay) != "0";
    return netplay_on && det_audio != nullptr && det_audio[0] == '1'; // off by default (R-QA-02)
}

Gate::Gate(const Config& cfg, NowFn now) : cfg_(cfg), now_(now != nullptr ? now : &SteadyUs) {}

int64_t Gate::Now() const {
    return now_();
}

void Gate::SetConfig(const Config& cfg) {
    std::lock_guard lk(m_);
    cfg_ = cfg;
}

Config Gate::GetConfig() const {
    std::lock_guard lk(m_);
    return cfg_;
}

void Gate::Disengage() {
    {
        std::lock_guard lk(m_);
        engaged_.store(false, std::memory_order_release);
    }
    writers_cv_.notify_all();
    main_cv_.notify_all();
}

void Gate::Reset() {
    {
        std::lock_guard lk(m_);
        engaged_.store(false, std::memory_order_release);
        units_ = 0;
        gen_ = 0;
        mute_ = false;
        last_frame_ = INT64_MIN;
        last_raise_us_ = 0;
        free_start_us_ = 0;
        valve_open_ = false;
        in_boundary_ = 0;
        main_tid_ = {};
        for (auto& p : ports_) {
            const uint64_t closed = p.closed_gen;
            p = Port{};
            p.closed_gen = closed + 1; // anyone still waiting returns Closed
        }
        for (auto& w : writers_) {
            w = Writer{};
        }
        for (auto& e : history_) {
            e = Entry{};
        }
        st_ = Stats{};
    }
    writers_cv_.notify_all();
    main_cv_.notify_all();
}

uint64_t Gate::AllowedLocked(int port) const {
    const Port& p = ports_[port];
    if (p.buffer_frames == 0) {
        return 0;
    }
    // units x rate x period_us / (1e6 x buffer_frames), exact integer math (no drift over a long match).
    const uint64_t num = units_ * uint64_t(cfg_.sample_rate) * cfg_.period_us;
    return num / (1'000'000ull * p.buffer_frames);
}

uint64_t Gate::Allowed(int port) const {
    if (port < 0 || port >= kPorts) {
        return 0;
    }
    std::lock_guard lk(m_);
    return AllowedLocked(port);
}

uint64_t Gate::Done(int port) const {
    if (port < 0 || port >= kPorts) {
        return 0;
    }
    std::lock_guard lk(m_);
    return ports_[port].done;
}

uint64_t Gate::Units() const {
    std::lock_guard lk(m_);
    return units_;
}

int Gate::LiveWriters() const {
    std::lock_guard lk(m_);
    int n = 0;
    for (const auto& w : writers_) {
        n += (w.used && !w.idle) ? 1 : 0;
    }
    return n;
}

Stats Gate::GetStats() const {
    std::lock_guard lk(m_);
    return st_;
}

int Gate::WriterLocked() {
    const auto me = std::this_thread::get_id();
    int free_slot = -1;
    for (int i = 0; i < kWriters; ++i) {
        if (writers_[i].used) {
            if (writers_[i].tid == me) {
                return i;
            }
        } else if (free_slot < 0) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        // Table full: reuse an idle writer's slot (a thread that stopped writing, e.g. one that exited).
        for (int i = 0; i < kWriters; ++i) {
            if (writers_[i].idle && !writers_[i].waiting) {
                free_slot = i;
                break;
            }
        }
    }
    if (free_slot >= 0) {
        Writer& w = writers_[free_slot];
        w = Writer{};
        w.used = true;
        w.tid = me;
        w.last_us = Now();
        ++st_.writers;
    }
    return free_slot;
}

bool Gate::FreeRunLocked(int64_t now) const {
    return cfg_.free_run_us > 0 && in_boundary_ == 0 && last_raise_us_ != 0 &&
           now - last_raise_us_ >= cfg_.free_run_us;
}

Take Gate::Acquire(int port, uint32_t buffer_frames, bool consume) {
    if (!engaged_.load(std::memory_order_acquire) || port < 0 || port >= kPorts || buffer_frames == 0) {
        return Take::Off;
    }
    std::unique_lock lk(m_);
    if (!engaged_.load(std::memory_order_relaxed)) {
        return Take::Off;
    }
    if (std::this_thread::get_id() == main_tid_) {
        ++st_.bypassed; // the boundary thread would wait for itself
        return Take::Off;
    }
    Port& p = ports_[port];
    if (!p.seen || p.buffer_frames != buffer_frames) {
        // First buffer of this port under the gate (or a new size): it starts at the current budget.
        p.seen = true;
        p.buffer_frames = buffer_frames;
        p.done = AllowedLocked(port);
    }
    const uint64_t closed0 = p.closed_gen;
    const int wi = WriterLocked();
    Writer* w = wi >= 0 ? &writers_[wi] : nullptr;
    for (;;) {
        const int64_t now = Now();
        if (!engaged_.load(std::memory_order_relaxed)) {
            if (w != nullptr) {
                w->waiting = false;
            }
            return Take::Off;
        }
        if (p.closed_gen != closed0) {
            if (w != nullptr) {
                w->waiting = false;
            }
            return Take::Closed;
        }
        const bool budget = p.done < AllowedLocked(port);
        bool free_run = false;
        if (!budget && FreeRunLocked(now)) {
            // Paced at real time: one buffer per buffer period since the episode began.
            if (free_start_us_ == 0) {
                free_start_us_ = now;
                ++st_.free_episodes;
                st_.free_last_gap_us = uint64_t(now - last_raise_us_);
                st_.free_max_gap_us = std::max(st_.free_max_gap_us, st_.free_last_gap_us);
                st_.free_last_port = port;
            }
            const uint64_t credit =
                uint64_t(now - free_start_us_) * cfg_.sample_rate / (1'000'000ull * buffer_frames) + 1;
            free_run = p.free_granted < credit;
        }
        if (budget || free_run) {
            if (w != nullptr) {
                w->waiting = false;
                w->last_us = now;
            }
            if (!consume) {
                return Take::Play;
            }
            if (free_run) {
                // Not counted against the budget (REALTIME_SOURCES_AUDIT / CRI_VOICE_END_ANALYSIS fix F): a stall
                // must not leave the port ahead of the budget, or its audio freezes afterwards for a time that
                // depends on how long the stall lasted on this PC.
                ++p.free_granted;
                ++st_.free_run;
                ++st_.played;
                return Take::Play;
            }
            ++p.done;
            if (mute_) {
                ++st_.muted;
                p.after_mute = true;
                return Take::Mute;
            }
            ++st_.played;
            if (p.after_mute) {
                p.after_mute = false;
                return Take::PlayJoin;
            }
            return Take::Play;
        }
        if (w != nullptr) {
            // Parked at the budget of raise gen_: what the boundary waits for.
            w->waiting = true;
            w->idle = false;
            w->wait_gen = gen_;
            w->last_us = now;
        }
        main_cv_.notify_all();
        writers_cv_.wait_for(lk, std::chrono::microseconds(std::max<int64_t>(cfg_.slice_us, 100)));
    }
}

void Gate::ClosePort(int port) {
    if (port < 0 || port >= kPorts) {
        return;
    }
    {
        std::lock_guard lk(m_);
        Port& p = ports_[port];
        const uint64_t closed = p.closed_gen + 1;
        p = Port{};
        p.closed_gen = closed;
    }
    writers_cv_.notify_all();
    main_cv_.notify_all();
}

bool Gate::HoldTicker(bool extended_before) {
    if (!engaged_.load(std::memory_order_acquire) || cfg_.ticker_hold_us <= 0) {
        return false;
    }
    std::lock_guard lk(m_);
    if (!engaged_.load(std::memory_order_relaxed)) {
        return false;
    }
    const int64_t now = Now();
    if (in_boundary_ == 0 && last_raise_us_ != 0 && now - last_raise_us_ >= cfg_.ticker_hold_us) {
        if (!valve_open_) {
            valve_open_ = true;
            ++st_.ticker_valve;
        }
        return false;
    }
    if (!extended_before) {
        ++st_.ticker_held;
    }
    return true;
}

void Gate::EnterBoundary() {
    std::lock_guard lk(m_);
    ++in_boundary_;
}

void Gate::LeaveBoundary() {
    std::lock_guard lk(m_);
    if (in_boundary_ > 0) {
        --in_boundary_;
    }
    // The frame starts now: the free-run and ticker-valve clocks count from here.
    last_raise_us_ = std::max(last_raise_us_, Now());
    free_start_us_ = 0;
    valve_open_ = false;
    for (auto& p : ports_) {
        p.free_granted = 0;
    }
}

StepResult Gate::Step(int64_t frame, bool rerun, uint32_t units) {
    StepResult r;
    std::unique_lock lk(m_);
    main_tid_ = std::this_thread::get_id();
    engaged_.store(true, std::memory_order_release);
    ++st_.steps;
    Entry& e = history_[size_t(uint64_t(frame) % kHistory)];
    if (last_frame_ != INT64_MIN && frame <= last_frame_) {
        // A rewind to `frame`: the guest state is back at that frame's boundary, so are the budget and the counts.
        if (e.frame == frame) {
            units_ = e.units;
            for (int i = 0; i < kPorts; ++i) {
                Port& p = ports_[i];
                if (!p.seen) {
                    continue;
                }
                p.done = (e.seen_mask >> i) & 1u ? e.done[i] : std::min(p.done, AllowedLocked(i));
            }
            ++st_.rewinds;
            r.rewound = true;
        } else {
            ++st_.rewind_misses;
        }
    }
    e.frame = frame;
    e.units = units_;
    e.seen_mask = 0;
    for (int i = 0; i < kPorts; ++i) {
        e.done[i] = ports_[i].done;
        if (ports_[i].seen) {
            e.seen_mask |= uint64_t(1) << i;
        }
    }
    last_frame_ = frame;
    free_start_us_ = 0; // a boundary ends any free-run episode
    valve_open_ = false;
    for (auto& p : ports_) {
        p.free_granted = 0;
    }
    units_ += units;
    st_.units += units;
    mute_ = rerun;
    ++gen_;
    const int64_t t0 = Now();
    last_raise_us_ = t0;
    for (auto& w : writers_) {
        if (w.used && w.waiting) {
            w.last_us = t0; // being woken now: idle time counts from here
        }
    }
    writers_cv_.notify_all();

    bool waited = false;
    int64_t now = t0;
    for (;;) {
        now = Now();
        int live = 0;
        bool pending = false;
        for (auto& w : writers_) {
            if (!w.used || w.idle) {
                continue;
            }
            if (w.waiting && w.wait_gen == gen_) {
                ++live;
                continue;
            }
            if (now - w.last_us >= cfg_.idle_us) {
                w.idle = true; // not at the gate and not calling: skipped until it blocks at a budget again
                ++st_.idle_marks;
                continue;
            }
            pending = true;
            ++live;
        }
        r.live = live;
        if (!pending) {
            break;
        }
        waited = true;
        if (now - t0 >= cfg_.max_wait_us) {
            r.timed_out = true;
            ++st_.timeouts;
            break;
        }
        const int64_t left = cfg_.max_wait_us - (now - t0);
        main_cv_.wait_for(lk, std::chrono::microseconds(std::clamp<int64_t>(left, 50, 1000)));
    }
    r.waited_us = now - t0;
    if (waited) {
        ++st_.waits;
        st_.wait_us += uint64_t(r.waited_us);
        st_.max_wait_us = std::max(st_.max_wait_us, uint64_t(r.waited_us));
    }
    return r;
}

// ------------------------------------------------------------------------------------------------ process-wide

Gate& Global() {
    static Gate g;
    return g;
}

void Configure(bool on, const Config& cfg) {
    Global().SetConfig(cfg);
    g_on.store(on, std::memory_order_release);
    if (!on) {
        Global().Disengage();
    }
}

bool On() {
    return g_on.load(std::memory_order_acquire);
}

void SetPlaybackRate(double rate) {
    g_rate.store(std::clamp(rate > 0.0 ? rate : 1.0, 0.5, 2.0), std::memory_order_relaxed);
}

double PlaybackRate() {
    return g_rate.load(std::memory_order_relaxed);
}

void SetRingLatency(uint32_t frames) {
    g_latency.store(frames, std::memory_order_relaxed);
}

uint32_t RingLatency() {
    const uint32_t v = g_latency.load(std::memory_order_relaxed);
    return v != 0 ? v : 2400; // 50 ms at 48 kHz: one frame's burst (1600) plus margin
}

// ------------------------------------------------------------------------------------------------ ticker pass

TickerStats& GlobalTickerStats() {
    static TickerStats s;
    return s;
}

TickerPassResult TickerPass(LoadSync::Probe& probe, const TickerPassConfig& cfg, int64_t (*now)(), SleepFn sleep) {
    TickerPassResult r;
    if (now == nullptr) {
        now = &SteadyUs;
    }
    LoadSync::Sample s = probe.Read();
    if (s.tickers == 0) {
        return r;
    }
    r.ran = true;
    const int64_t t0 = now();
    const uint64_t target = probe.Kick();
    int64_t last_kick = t0;
    int64_t blocked_since = -1;
    for (;;) {
        s = probe.Read();
        const int64_t t = now();
        bool asleep = false, blocked = false, running = false;
        const uint32_t n = std::min<uint32_t>(s.tickers, uint32_t(LoadSync::kMaxTickers));
        for (uint32_t i = 0; i < n; ++i) {
            const LoadSync::TickerState& ts = s.ticker[i];
            if (ts.passed_gen >= target) {
                continue;
            }
            if (ts.asleep) {
                asleep = true;
            } else if (ts.blocked) {
                blocked = true;
            } else {
                running = true;
            }
        }
        if (!asleep && !blocked && !running) {
            r.done = true;
            break;
        }
        if (t - t0 >= cfg.max_wait_us) {
            r.timed_out = true;
            break;
        }
        if (asleep && t - last_kick >= cfg.kick_every_us) {
            probe.Kick(); // went back to sleep before the kick reached it
            last_kick = t;
        }
        if (blocked && !asleep && !running) {
            if (blocked_since < 0) {
                blocked_since = t;
            } else if (t - blocked_since >= cfg.settle_us) {
                r.blocked = true; // stuck mid-pass in a wait (likely on the held main thread): give the pass up
                break;
            }
        } else {
            blocked_since = -1;
        }
        if (sleep != nullptr) {
            sleep(cfg.poll_us);
        }
    }
    r.waited_us = now() - t0;
    auto& st = GlobalTickerStats();
    st.passes.fetch_add(1, std::memory_order_relaxed);
    st.wait_us.fetch_add(uint64_t(r.waited_us), std::memory_order_relaxed);
    if (r.blocked) {
        st.blocked.fetch_add(1, std::memory_order_relaxed);
    }
    if (r.timed_out) {
        st.timeouts.fetch_add(1, std::memory_order_relaxed);
    }
    return r;
}

} // namespace JStars::Net::AudioGate
