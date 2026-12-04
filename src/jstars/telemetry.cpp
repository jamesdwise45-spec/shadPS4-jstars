// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include <fmt/format.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>
#endif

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

// JSTARS_PERF_THREADS_S=N (tester launcher, netplay_profile.h TesterSessionEnv): every N s, the CPU time of each
// thread of this process into threads.csv next to the perf file, "t,tid,name,cpu_s" (the format Run-Test writes, so
// Analyze-Perf.ps1 reads both). Capped at kThreadsMaxBytes; one background thread, a few microseconds per sample.
constexpr size_t kThreadsMaxBytes = 2u << 20;

#ifdef _WIN32
void SampleThreads(std::filesystem::path file, int every_s) {
    std::FILE* f = _wfopen(file.c_str(), L"wb");
    if (f == nullptr) {
        return;
    }
    size_t bytes = static_cast<size_t>(std::fprintf(f, "t,tid,name,cpu_s\n"));
    std::unordered_map<DWORD, std::string> names;
    const auto t0 = Clock::now();
    const DWORD pid = GetCurrentProcessId();
    for (;;) {
        const long long t = std::chrono::duration_cast<std::chrono::seconds>(Clock::now() - t0).count();
        const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            THREADENTRY32 te{};
            te.dwSize = sizeof te;
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
                if (te.th32OwnerProcessID != pid) {
                    continue;
                }
                const HANDLE th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                if (th == nullptr) {
                    continue;
                }
                FILETIME c, e, k, u;
                double cpu = 0;
                if (GetThreadTimes(th, &c, &e, &k, &u)) {
                    const auto v = [](const FILETIME& ft) {
                        return (static_cast<unsigned long long>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
                    };
                    cpu = static_cast<double>(v(k) + v(u)) / 1e7;
                }
                std::string& name = names[te.th32ThreadID];
                if (name.empty()) { // threads get their names a little after they start
                    PWSTR d = nullptr;
                    if (SUCCEEDED(GetThreadDescription(th, &d)) && d != nullptr) {
                        char b[128] = {};
                        WideCharToMultiByte(CP_UTF8, 0, d, -1, b, sizeof b - 1, nullptr, nullptr);
                        LocalFree(d);
                        name = b;
                        for (char& ch : name) {
                            if (ch == ',' || ch == '\n' || ch == '\r') {
                                ch = ' ';
                            }
                        }
                    }
                }
                CloseHandle(th);
                const int n = std::fprintf(f, "%lld,%lu,%s,%.3f\n", t, static_cast<unsigned long>(te.th32ThreadID),
                                           name.c_str(), cpu);
                bytes += n > 0 ? static_cast<size_t>(n) : 0;
            }
            CloseHandle(snap);
        }
        std::fflush(f);
        if (bytes >= kThreadsMaxBytes) {
            std::fprintf(f, "# size cap reached\n");
            std::fclose(f);
            return;
        }
        std::this_thread::sleep_for(std::chrono::seconds(every_s));
    }
}
#endif

void StartThreadSampler(const char* perf_path) {
    const char* v = std::getenv("JSTARS_PERF_THREADS_S");
    const int every = v != nullptr ? std::atoi(v) : 0;
    if (every <= 0) {
        return;
    }
#ifdef _WIN32
    const std::string p(perf_path);
    const std::filesystem::path file =
        std::filesystem::path(std::u8string(p.begin(), p.end())).parent_path() / "threads.csv";
    std::thread(SampleThreads, file, every < 1 ? 1 : every > 3600 ? 3600 : every).detach();
    LOG_INFO(Lib_VideoOut, "jstars telemetry: per-thread CPU every {} s (threads.csv)", every);
#else
    (void)perf_path;
#endif
}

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
    StartThreadSampler(path);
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
