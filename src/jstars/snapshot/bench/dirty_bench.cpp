// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Save / load cost of the snapshot engine on a game-sized set, full detection vs the dirty-page
// hint (dirty_hint.h): 507 MiB in 47 regions, a fight-like frame writing ~950 4 KiB pages in
// clustered spans (FIGHT_STATE_MAP: p50 ~1100 dirty pages over all writable memory, ~150 of them
// GPU-mapped). Per frame: write phase (faults with the hint), save; every 4th frame a 2-frame
// rewind (load). Engine as in the game: Detect::Hash, chunk 1 KiB, 8 threads.
//
// Worker width: the hinted runs are made with the old pool use (all 8 threads on every job, helpers
// spinning 300 us after each job and after Prewake) and with the per-job width (auto: 0-2 helpers
// for hinted jobs, no spin). CPU per save = process CPU time (all threads, cycle counters) from the
// end of the frame's writes to the start of the next frame, with the main thread asleep 2 ms after
// the save so trailing helper spins are counted; the same for loads.

#include <algorithm>
#include <chrono>
#include <thread>
#include <cstring>
#include <vector>
#include "jstars/snapshot/dirty_hint.h"
#include "jstars/snapshot/snapshot_engine.h"
#include "jstars/snapshot/tests/check.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

using namespace JStars::Snapshot;
using JStars::Snapshot::Test::Rng;
using Clock = std::chrono::steady_clock;

namespace {

constexpr size_t kSet = 507u << 20;
constexpr int kRegions = 47;
constexpr size_t kPage = 4096;

double Us(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::micro>(b - a).count();
}

bool FaultHook(void* ctx, void* addr) {
    return static_cast<RegionDirtyTracker*>(ctx)->OnWriteFault(reinterpret_cast<uintptr_t>(addr)) ==
           RegionDirtyTracker::Fault::Retry;
}

struct Result {
    std::vector<double> save, load, write;
    double faults = 0;
    double save_cpu_us = 0, load_cpu_us = 0; // process CPU per save / per load
    double width = 0, load_width = 0;        // average workers of the saves / loads
};

double g_cycles_per_us = 0;

u64 ProcCycles() {
    ULONG64 c = 0;
    QueryProcessCycleTime(GetCurrentProcess(), &c);
    return c;
}

// Cycle counter rate: a busy loop on this thread against the wall clock.
void Calibrate() {
    ULONG64 c0 = 0, c1 = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c0);
    const auto t0 = Clock::now();
    volatile u64 sink = 0;
    while (Us(t0, Clock::now()) < 100000) {
        sink = sink + 1;
    }
    QueryThreadCycleTime(GetCurrentThread(), &c1);
    g_cycles_per_us = double(c1 - c0) / Us(t0, Clock::now());
}

double CpuUs(u64 cycles) {
    return double(cycles) / g_cycles_per_us;
}

void Idle() {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
}

double Pct(std::vector<double> v, double p) {
    if (v.empty()) {
        return 0;
    }
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * double(v.size())))];
}

Result Run(u8* mem, bool hinted, const EngineConfig& base) {
    RegionSet set;
    const size_t per = kSet / kRegions & ~size_t{4095};
    for (int r = 0; r < kRegions; ++r) {
        set.Add("r" + std::to_string(r), mem + r * (per + 64 * 1024), per);
    }
    set.Finalize();
    Engine e;
    EngineConfig cfg = base;
    cfg.max_frames = 14;
    CHECK(e.Configure(set, cfg) == Status::Ok);
    RangeArbiter arb(mem, kRegions * (per + 64 * 1024));
    RegionDirtyTracker tr(arb);
    if (hinted) {
        tr.SetVerifyEvery(0);
        tr.Configure(e);
        InstallHostWriteFaultHook(&FaultHook, &tr);
    }
    // Hot layout: clustered spans, ~950 pages per frame, the same pages most frames.
    Rng rng(11);
    struct Span {
        size_t page, pages;
    };
    std::vector<Span> spans;
    size_t total = 0;
    const size_t pages = kRegions * (per + 64 * 1024) / kPage;
    while (total < 950) {
        const size_t n = 1 + rng.Below(7);
        spans.push_back({rng.Below(pages - 8), n});
        total += n;
    }
    Result res;
    u64 save_cycles = 0, load_cycles = 0, widths = 0, lwidths = 0;
    const int frames = 240;
    Frame f = 1;
    for (int i = 0; i < frames; ++i) {
        const u64 f0 = tr.Faults();
        auto t0 = Clock::now();
        for (const Span& s : spans) {
            for (size_t p = 0; p < s.pages; ++p) {
                u8* pg = mem + (s.page + p) * kPage;
                pg[(i * 64) & 4095] = static_cast<u8>(i);
                pg[2048] = static_cast<u8>(i + 1);
            }
        }
        auto t1 = Clock::now();
        const u64 c0 = ProcCycles();
        e.Prewake();
        RegionDirtyTracker::Plan plan;
        if (hinted) {
            plan = tr.BeforeSave(e);
        }
        SaveResult sr;
        CHECK(e.Save(f, &sr, plan.hint, plan.verify) == Status::Ok);
        auto t2 = Clock::now();
        if (hinted) {
            tr.After(true, sr.missed_chunks);
        }
        Idle();
        const u64 c1 = ProcCycles();
        if (i >= 4) {
            save_cycles += c1 - c0;
            widths += e.LastWidth();
            res.write.push_back(Us(t0, t1));
            res.save.push_back(Us(t1, t2));
            res.faults += double(tr.Faults() - f0);
        }
        ++f;
        if (i >= 4 && i % 4 == 0) {
            // A 2-frame rewind after some more writes.
            for (const Span& s : spans) {
                mem[s.page * kPage + 100] ^= 1;
            }
            const u64 lc0 = ProcCycles();
            e.Prewake();
            auto l0 = Clock::now();
            RegionDirtyTracker::Plan lp;
            if (hinted) {
                lp = tr.BeforeLoad(e, f - 3);
            }
            LoadResult lr;
            CHECK(e.Load(f - 3, &lr, lp.hint, lp.verify) == Status::Ok);
            auto l1 = Clock::now();
            if (hinted) {
                tr.After(true, lr.missed_chunks);
            }
            Idle();
            load_cycles += ProcCycles() - lc0;
            lwidths += e.LastWidth();
            res.load.push_back(Us(l0, l1));
            f = f - 2;
        }
    }
    res.faults /= double(res.save.size());
    res.save_cpu_us = CpuUs(save_cycles) / double(res.save.size());
    res.load_cpu_us = CpuUs(load_cycles) / double(res.load.size());
    res.width = double(widths) / double(res.save.size());
    res.load_width = double(lwidths) / double(res.load.size());
    if (hinted) {
        tr.Disarm();
        RemoveHostFaultHandler();
    }
    return res;
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const size_t bytes = kSet + kRegions * 64 * 1024 + (1u << 20);
    u8* mem = static_cast<u8*>(VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(mem != nullptr);
    Rng init(3);
    for (size_t i = 0; i < bytes; i += 8) {
        const u64 v = init.Next();
        std::memcpy(mem + i, &v, 8);
    }
    Calibrate();
    // The pool as it was: every job on all 8 threads, helpers spin 300 us after each job and
    // after Prewake.
    EngineConfig old_pool;
    old_pool.hinted_helpers = old_pool.threads - 1;
    old_pool.hinted_spin_us = 300;
    old_pool.full_spin_us = 300;
    old_pool.prewake_spin_us = 300;
    const EngineConfig auto_pool; // per-job width (the defaults)
    std::printf("\n[dirty] 507 MiB in 47 regions, ~950 dirty 4 KiB pages per frame, 8 threads, hash detect; "
                "cycle counter %.0f per us\n",
                g_cycles_per_us);
    std::printf("  %-13s %5s %9s %9s %9s %5s %9s %9s %9s %9s %9s %7s\n", "mode", "width", "save p50", "save p95",
                "save cpu", "width", "load p50", "load p95", "load cpu", "write p50", "write p95", "faults");
    struct Row {
        const char* name;
        bool hinted;
        EngineConfig cfg;
    };
    std::vector<Row> rows = {{"full", false, old_pool}, {"hinted-old", true, old_pool}, {"hinted-auto", true, auto_pool}};
    for (u32 h = 0; h <= 2; ++h) {
        EngineConfig c;
        c.hinted_helpers = h;
        rows.push_back({h == 0 ? "hinted-0help" : h == 1 ? "hinted-1help" : "hinted-2help", true, c});
    }
    std::vector<Result> res;
    for (const Row& row : rows) {
        res.push_back(Run(mem, row.hinted, row.cfg));
        const Result& r = res.back();
        std::printf("  %-13s %5.2f %9.0f %9.0f %9.0f %5.2f %9.0f %9.0f %9.0f %9.0f %9.0f %7.0f\n", row.name,
                    r.width, Pct(r.save, 0.5), Pct(r.save, 0.95), r.save_cpu_us, r.load_width, Pct(r.load, 0.5),
                    Pct(r.load, 0.95), r.load_cpu_us, Pct(r.write, 0.5), Pct(r.write, 0.95), r.faults);
    }
    std::printf("  (us; cpu = process CPU time per save / load, all threads, helper spin included)\n");
    const Result& full = res[0];
    const Result& old_h = res[1];
    const Result& hint = res[2];
    std::printf("RESULT dirty_save_p50_us_full %.0f\nRESULT dirty_save_p50_us_hinted %.0f\n", Pct(full.save, 0.5),
                Pct(hint.save, 0.5));
    std::printf("RESULT dirty_load_p50_us_full %.0f\nRESULT dirty_load_p50_us_hinted %.0f\n", Pct(full.load, 0.5),
                Pct(hint.load, 0.5));
    std::printf("RESULT dirty_hinted_save_wall_p50_us_before %.0f\nRESULT dirty_hinted_save_wall_p50_us_after %.0f\n",
                Pct(old_h.save, 0.5), Pct(hint.save, 0.5));
    std::printf("RESULT dirty_hinted_save_cpu_us_before %.0f\nRESULT dirty_hinted_save_cpu_us_after %.0f\n",
                old_h.save_cpu_us, hint.save_cpu_us);
    std::printf("RESULT dirty_hinted_load_cpu_us_before %.0f\nRESULT dirty_hinted_load_cpu_us_after %.0f\n",
                old_h.load_cpu_us, hint.load_cpu_us);
    VirtualFree(mem, 0, MEM_RELEASE);
    CHECK(Pct(hint.save, 0.5) < Pct(full.save, 0.5));
    CHECK(hint.save_cpu_us < old_h.save_cpu_us);
    return JStars::Snapshot::Test::Finish("dirty_bench");
}
