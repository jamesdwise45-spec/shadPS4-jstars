// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string_view>

#include <fmt/format.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#else
#include <pthread.h>
#include <time.h>
#endif

#include "common/logging/log.h"
#include "jstars/frame_clock.h"
#include "jstars/main_sampler.h"

namespace JStars::FrameClock {

namespace {

using Clock = std::chrono::steady_clock;

u64 ThisThreadId() {
#ifdef _WIN32
    return GetCurrentThreadId();
#else
    return static_cast<u64>(pthread_self());
#endif
}

#ifdef _WIN32
// QueryThreadCycleTime counts in timestamp-counter ticks; GetThreadTimes only moves in 15.6 ms
// steps, far too coarse for one 33 ms frame. Calibrate ticks per millisecond once against the
// performance counter.
double TicksPerMs() {
    static const double ticks_per_ms = [] {
        LARGE_INTEGER f, q0, q1;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&q0);
        const u64 t0 = __rdtsc();
        do {
            QueryPerformanceCounter(&q1);
        } while (static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0 / f.QuadPart < 20.0);
        const u64 t1 = __rdtsc();
        const double ms = static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0 / f.QuadPart;
        return static_cast<double>(t1 - t0) / ms;
    }();
    return ticks_per_ms;
}
#endif

double ThisThreadCpuMs() {
#ifdef _WIN32
    ULONG64 cycles = 0;
    if (!QueryThreadCycleTime(GetCurrentThread(), &cycles)) {
        return 0.0;
    }
    return static_cast<double>(cycles) / TicksPerMs();
#else
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
#endif
}

struct State {
    std::ofstream out;
    std::mutex mutex;
    Clock::time_point t0{};
    u64 main_tid = 0;
    u64 last_flip_tid = 0;
    double last_cpu_ms = 0.0;
    u32 flips = 0;
    u32 pad_reads = 0;
    u32 other_reads = 0;
    // Netplay: every main-thread pad read is a boundary. The game flips on a render thread, so
    // "first read after a flip" merges two game iterations into one frame whenever that thread is
    // late, and the copies then count frames differently (pair run 20261204-015812: frames 7,
    // 1212, 4412). The game reads the pad once per iteration.
    bool per_read = false;
    std::atomic<u64> frame{0};
    std::atomic<u64> flips_total{0};
};

bool EnvSet(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' && !(v[0] == '0' && v[1] == '\0');
}

State* Load() {
    // The clock runs when the CSV log is wanted or a feature needs frame boundaries (netplay,
    // synctest); the CSV is written only with JSTARS_FRAME_LOG.
    const char* path = std::getenv("JSTARS_FRAME_LOG");
    const bool log = path != nullptr && *path != '\0';
    // Session replay of offline play (JSTARS_REPLAY_RECORD=1 without netplay): the netplay boundary rule, so a
    // replay (which runs under JSTARS_NETPLAY=replay) counts the same frames.
    const bool offline_record = EnvSet("JSTARS_REPLAY_RECORD") && !EnvSet("JSTARS_NETPLAY");
    if (!log && !EnvSet("JSTARS_NETPLAY") && !EnvSet("JSTARS_SYNCTEST") &&
        !EnvSet("JSTARS_FRAME_CLOCK") && !EnvSet("JSTARS_LATENCY_PROBE") && !offline_record) {
        return nullptr;
    }
    auto* s = new State();
    if (EnvSet("JSTARS_NETPLAY") || offline_record) {
        const char* b = std::getenv("JSTARS_NETPLAY_BOUNDARY");
        s->per_read = b == nullptr || std::string_view(b) != "flip";
        LOG_INFO(Lib_Pad, "jstars frame clock: netplay boundary = {}",
                 s->per_read ? "every main-thread pad read" : "first read after a flip");
    }
    if (!log) {
        LOG_INFO(Lib_Pad, "jstars frame clock: on (no CSV)");
        return s;
    }
    s->out.open(path, std::ios::out | std::ios::trunc);
    if (!s->out) {
        LOG_ERROR(Lib_Pad, "jstars frame clock: cannot open {}", path);
        delete s;
        return nullptr;
    }
    s->out << "frame,wall_ms,flips,pad_reads,other_thread_reads,main_cpu_ms,flip_thread\n";
    LOG_INFO(Lib_Pad, "jstars frame clock: writing {}", path);
#ifdef _WIN32
    LOG_INFO(Lib_Pad, "jstars frame clock: {:.0f} cycle-counter ticks per ms", TicksPerMs());
#endif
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

void OnFlipSubmit() {
    if (auto* s = Get()) {
        std::scoped_lock lock{s->mutex};
        ++s->flips;
        s->flips_total.fetch_add(1, std::memory_order_relaxed);
        s->last_flip_tid = ThisThreadId();
    }
}

bool OnPadRead(s32 handle) {
    auto* s = Get();
    if (s == nullptr) {
        return false;
    }
    const u64 tid = ThisThreadId();
    std::scoped_lock lock{s->mutex};
    if (s->main_tid == 0) {
        s->main_tid = tid;
        s->t0 = Clock::now();
        s->last_cpu_ms = ThisThreadCpuMs();
        LOG_INFO(Lib_Pad, "jstars frame clock: main thread {} (first pad read, handle {})", tid,
                 handle);
        MainSampler::OnMainThread(tid);
    }
    if (tid != s->main_tid) {
        ++s->other_reads;
        return false;
    }
    ++s->pad_reads;
    if (s->flips == 0 && !s->per_read) {
        return false; // extra read inside the same frame
    }
    const double cpu = ThisThreadCpuMs();
    const u64 frame = s->frame.fetch_add(1, std::memory_order_relaxed) + 1;
    const double wall =
        std::chrono::duration<double, std::milli>(Clock::now() - s->t0).count();
    if (s->out.is_open()) {
        s->out << fmt::format("{},{:.3f},{},{},{},{:.3f},{}\n", frame, wall, s->flips,
                              s->pad_reads, s->other_reads, cpu - s->last_cpu_ms,
                              s->last_flip_tid);
    }
    s->last_cpu_ms = cpu;
    s->flips = 0;
    s->pad_reads = 0;
    s->other_reads = 0;
    MainSampler::OnFrame(frame);
    if (frame % 30 == 0 && s->out.is_open()) {
        s->out.flush();
    }
    return true;
}

u64 Frame() {
    auto* s = Get();
    return s != nullptr ? s->frame.load(std::memory_order_relaxed) : 0;
}

u64 Flips() {
    auto* s = Get();
    return s != nullptr ? s->flips_total.load(std::memory_order_relaxed) : 0;
}

void OnMark(const char* name) {
    if (auto* s = Get(); s != nullptr && s->out.is_open()) {
        std::scoped_lock lock{s->mutex};
        s->out << "# mark " << name << ' ' << s->frame.load(std::memory_order_relaxed) << "\n";
        s->out.flush();
    }
}

} // namespace JStars::FrameClock
