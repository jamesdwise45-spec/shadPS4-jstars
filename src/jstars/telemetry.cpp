// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <mutex>

#include <fmt/format.h>

#include "common/logging/log.h"
#include "jstars/latency_probe.h"
#include "jstars/telemetry.h"

namespace JStars::Telemetry {

namespace {

using Clock = std::chrono::steady_clock;

struct State {
    std::ofstream out;
    std::mutex mutex;
    Clock::time_point t0{};
    bool started = false;
    std::deque<Clock::time_point> submits; // FIFO, matches the flip request queue
    Clock::time_point last_present{};
    Clock::time_point last_pad_read{};
    u64 frame = 0;
    u32 missed = 0;
    u32 pad_reads = 0;
    std::atomic<u32> compiles{0};

    ~State() {
        if (out.is_open()) {
            out.flush();
        }
    }
};

State* Load() {
    const char* path = std::getenv("JSTARS_PERF_FILE");
    if (path == nullptr || *path == '\0') {
        return nullptr;
    }
    auto* s = new State();
    s->out.open(path, std::ios::out | std::ios::trunc);
    if (!s->out) {
        LOG_ERROR(Lib_VideoOut, "jstars telemetry: cannot open {}", path);
        delete s;
        return nullptr;
    }
    s->out << "frame,vblank,submit_ms,present_ms,interval_ms,submit_to_present_ms,missed_slots,"
              "shader_compiles,pad_reads,pad_to_present_ms\n";
    LOG_INFO(Lib_VideoOut, "jstars telemetry: writing {}", path);
    return s;
}

State* Get() {
    static State* state = Load();
    return state;
}

double Ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

} // namespace

bool Enabled() {
    return Get() != nullptr;
}

void OnFlipSubmitted() {
    LatencyProbe::OnFlipSubmitted(); // own switch (JSTARS_LATENCY_PROBE); counts flips either way
    if (auto* s = Get()) {
        std::scoped_lock lock{s->mutex};
        s->submits.push_back(Clock::now());
    }
}

void OnMissedSlot() {
    if (auto* s = Get()) {
        std::scoped_lock lock{s->mutex};
        if (s->started) {
            ++s->missed;
        }
    }
}

void OnShaderCompile() {
    if (auto* s = Get()) {
        s->compiles.fetch_add(1, std::memory_order_relaxed);
    }
}

void OnPadRead() {
    if (auto* s = Get()) {
        std::scoped_lock lock{s->mutex};
        s->last_pad_read = Clock::now();
        ++s->pad_reads;
    }
}

void OnMark(const char* name) {
    if (auto* s = Get()) {
        std::scoped_lock lock{s->mutex};
        s->out << "# mark " << name << ' ' << s->frame << "\n";
        s->out.flush();
    }
}

void OnFramePresented(u64 vblank) {
    LatencyProbe::OnFramePresented();
    auto* s = Get();
    if (s == nullptr) {
        return;
    }
    const auto now = Clock::now();
    std::scoped_lock lock{s->mutex};
    if (!s->started) {
        s->started = true;
        s->t0 = now;
        s->last_present = now;
    }
    Clock::time_point submit = now;
    if (!s->submits.empty()) {
        submit = s->submits.front();
        s->submits.pop_front();
    }
    const double pad_to_present =
        s->last_pad_read.time_since_epoch().count() != 0 ? Ms(s->last_pad_read, now) : -1.0;
    s->out << fmt::format("{},{},{:.3f},{:.3f},{:.3f},{:.3f},{},{},{},{:.3f}\n", s->frame, vblank,
                          Ms(s->t0, submit), Ms(s->t0, now), Ms(s->last_present, now),
                          Ms(submit, now), s->missed,
                          s->compiles.exchange(0, std::memory_order_relaxed), s->pad_reads,
                          pad_to_present);
    s->last_present = now;
    s->missed = 0;
    s->pad_reads = 0;
    if (++s->frame % 30 == 0) {
        s->out.flush();
    }
}

} // namespace JStars::Telemetry
