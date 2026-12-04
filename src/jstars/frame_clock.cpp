// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <mutex>

#include <fmt/format.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif

#include "common/logging/log.h"
#include "jstars/frame_clock.h"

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

double ThisThreadCpuMs() {
#ifdef _WIN32
    FILETIME create, exit, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &create, &exit, &kernel, &user)) {
        return 0.0;
    }
    const auto to_u64 = [](FILETIME f) {
        return (static_cast<u64>(f.dwHighDateTime) << 32) | f.dwLowDateTime;
    };
    return static_cast<double>(to_u64(kernel) + to_u64(user)) / 10000.0; // 100 ns units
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
    std::atomic<u64> frame{0};
};

State* Load() {
    const char* path = std::getenv("JSTARS_FRAME_LOG");
    if (path == nullptr || *path == '\0') {
        return nullptr;
    }
    auto* s = new State();
    s->out.open(path, std::ios::out | std::ios::trunc);
    if (!s->out) {
        LOG_ERROR(Lib_Pad, "jstars frame clock: cannot open {}", path);
        delete s;
        return nullptr;
    }
    s->out << "frame,wall_ms,flips,pad_reads,other_thread_reads,main_cpu_ms,flip_thread\n";
    LOG_INFO(Lib_Pad, "jstars frame clock: writing {}", path);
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
    }
    if (tid != s->main_tid) {
        ++s->other_reads;
        return false;
    }
    ++s->pad_reads;
    if (s->flips == 0) {
        return false; // extra read inside the same frame
    }
    const double cpu = ThisThreadCpuMs();
    const u64 frame = s->frame.fetch_add(1, std::memory_order_relaxed) + 1;
    const double wall =
        std::chrono::duration<double, std::milli>(Clock::now() - s->t0).count();
    s->out << fmt::format("{},{:.3f},{},{},{},{:.3f},{}\n", frame, wall, s->flips, s->pad_reads,
                          s->other_reads, cpu - s->last_cpu_ms, s->last_flip_tid);
    s->last_cpu_ms = cpu;
    s->flips = 0;
    s->pad_reads = 0;
    s->other_reads = 0;
    if (frame % 30 == 0) {
        s->out.flush();
    }
    return true;
}

u64 Frame() {
    auto* s = Get();
    return s != nullptr ? s->frame.load(std::memory_order_relaxed) : 0;
}

void OnMark(const char* name) {
    if (auto* s = Get()) {
        std::scoped_lock lock{s->mutex};
        s->out << "# mark " << name << ' ' << s->frame.load(std::memory_order_relaxed) << "\n";
        s->out.flush();
    }
}

} // namespace JStars::FrameClock
