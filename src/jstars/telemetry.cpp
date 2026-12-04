// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <mutex>

#include <fmt/format.h>

#include "common/logging/log.h"
#include "jstars/gfx/lowlat.h"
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
    LowLat::StageLog stages; // per flip: submit, GPU done, host present, guest flip slot
    double last_present = 0; // ms since t0 of the previous written row's present
    Clock::time_point last_pad_read{};
    u64 frame = 0;
    u32 missed = 0;
    u32 pad_reads = 0;
    std::atomic<u32> compiles{0};

    // Times are kept as steady-clock milliseconds (since the clock's epoch) until written.
    static double Abs(Clock::time_point t) {
        return std::chrono::duration<double, std::milli>(t.time_since_epoch()).count();
    }
    double T0() const {
        return Abs(t0);
    }
    void Write(const LowLat::FrameStage& f) {
        const double t0ms = T0();
        const double present = f.present - t0ms;
        const double submit = f.submit >= 0 ? f.submit - t0ms : present;
        const double interval = frame == 0 ? 0.0 : present - last_present;
        out << fmt::format("{},{},{:.3f},{:.3f},{:.3f},{:.3f},{},{},{},{:.3f},{:.3f},{:.3f},{:.3f},{},{:.3f}\n", frame,
                           f.vblank, submit, present, interval, present - submit, f.missed, f.compiles,
                           f.pad_reads, f.pad_to_present, f.gpu_done >= 0 ? f.gpu_done - t0ms : -1.0,
                           f.slotted ? f.slot - t0ms : -1.0, f.present_cpu, f.early ? 1 : 0,
                           f.hold);
        last_present = present;
        if (++frame % 30 == 0) {
            out.flush();
        }
    }
    void WriteReady() {
        for (const LowLat::FrameStage& f : stages.TakeReady()) {
            Write(f);
        }
    }

    ~State() {
        if (out.is_open()) {
            for (const LowLat::FrameStage& f : stages.TakeAll()) {
                Write(f);
            }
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
              "shader_compiles,pad_reads,pad_to_present_ms,gpu_done_ms,slot_ms,present_cpu_ms,early,hold_ms\n";
    LOG_INFO(Lib_VideoOut, "jstars telemetry: writing {}", path);
    return s;
}

State* Get() {
    static State* state = Load();
    return state;
}

} // namespace

bool Enabled() {
    return Get() != nullptr;
}

void OnFlipSubmitted(u64 seq) {
    LatencyProbe::OnFlipSubmitted(); // own switch (JSTARS_LATENCY_PROBE); counts flips either way
    if (auto* s = Get()) {
        const double now = State::Abs(Clock::now());
        std::scoped_lock lock{s->mutex};
        s->stages.Submit(seq, now);
    }
}

void OnGpuDone(u64 seq) {
    if (auto* s = Get()) {
        const double now = State::Abs(Clock::now());
        std::scoped_lock lock{s->mutex};
        s->stages.GpuDone(seq, now);
    }
}

void OnFlipSlot(u64 seq) {
    if (auto* s = Get()) {
        const double now = State::Abs(Clock::now());
        std::scoped_lock lock{s->mutex};
        s->stages.Slot(seq, now);
        if (s->started) {
            s->WriteReady();
        }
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

void OnFramePresented(u64 seq, u64 vblank, bool early, double present_cpu_ms, double hold_ms) {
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
    }
    LowLat::FrameStage& f = s->stages.Present(seq, State::Abs(now), present_cpu_ms, vblank, early, hold_ms);
    f.missed = s->missed;
    f.compiles = s->compiles.exchange(0, std::memory_order_relaxed);
    f.pad_reads = s->pad_reads;
    f.pad_to_present = s->last_pad_read.time_since_epoch().count() != 0
                           ? std::chrono::duration<double, std::milli>(now - s->last_pad_read).count()
                           : -1.0;
    s->missed = 0;
    s->pad_reads = 0;
    s->WriteReady();
}

} // namespace JStars::Telemetry
