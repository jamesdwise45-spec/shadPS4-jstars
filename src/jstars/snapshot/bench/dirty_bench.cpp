// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Save / load cost of the snapshot engine on a game-sized set, full detection vs the dirty-page
// hint (dirty_hint.h): 507 MiB in 47 regions, a fight-like frame writing ~950 4 KiB pages in
// clustered spans (FIGHT_STATE_MAP: p50 ~1100 dirty pages over all writable memory, ~150 of them
// GPU-mapped). Per frame: write phase (faults with the hint), save; every 4th frame a 2-frame
// rewind (load). Engine as in the game: Detect::Hash, chunk 1 KiB, 8 threads.

#include <algorithm>
#include <chrono>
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
};

double Pct(std::vector<double> v, double p) {
    if (v.empty()) {
        return 0;
    }
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * double(v.size())))];
}

Result Run(u8* mem, bool hinted) {
    RegionSet set;
    const size_t per = kSet / kRegions & ~size_t{4095};
    for (int r = 0; r < kRegions; ++r) {
        set.Add("r" + std::to_string(r), mem + r * (per + 64 * 1024), per);
    }
    set.Finalize();
    Engine e;
    EngineConfig cfg;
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
        if (i >= 4) {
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
            res.load.push_back(Us(l0, l1));
            f = f - 2;
        }
    }
    res.faults /= double(res.save.size());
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
    std::printf("\n[dirty] 507 MiB in 47 regions, ~950 dirty 4 KiB pages per frame, 8 threads, hash detect\n");
    std::printf("  %-8s %12s %12s %12s %12s %12s %12s %8s\n", "mode", "save p50 us", "save p95 us",
                "load p50 us", "load p95 us", "write p50 us", "write p95 us", "faults");
    const Result full = Run(mem, false);
    const Result hint = Run(mem, true);
    for (const auto& [name, r] : {std::pair{"full", &full}, std::pair{"hinted", &hint}}) {
        std::printf("  %-8s %12.0f %12.0f %12.0f %12.0f %12.0f %12.0f %8.0f\n", name, Pct(r->save, 0.5),
                    Pct(r->save, 0.95), Pct(r->load, 0.5), Pct(r->load, 0.95), Pct(r->write, 0.5),
                    Pct(r->write, 0.95), r->faults);
    }
    std::printf("RESULT dirty_save_p50_us_full %.0f\nRESULT dirty_save_p50_us_hinted %.0f\n", Pct(full.save, 0.5),
                Pct(hint.save, 0.5));
    std::printf("RESULT dirty_load_p50_us_full %.0f\nRESULT dirty_load_p50_us_hinted %.0f\n", Pct(full.load, 0.5),
                Pct(hint.load, 0.5));
    VirtualFree(mem, 0, MEM_RELEASE);
    CHECK(Pct(hint.save, 0.5) < Pct(full.save, 0.5));
    return JStars::Snapshot::Test::Finish("dirty_bench");
}
