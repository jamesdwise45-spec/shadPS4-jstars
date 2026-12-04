// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Measures the write-protect dirty tracker on this machine (VirtualAlloc'd 256 MB host buffer):
//  - fault cost: first write to a protected granule (VEH dispatch + arbiter + VirtualProtect +
//    resume), per fault, for 4 KiB and 16 KiB granules, alone and with 8 busy threads in the
//    process (TLB shootdowns reach every core running a thread of the process);
//  - re-protect cost per granule (scattered and contiguous);
//  - a game-like frame: about 3,500 dirty 4 KiB pages in clustered spans over 144 MB, then
//    collect + re-protect + copy of the dirty granules; 4 KiB vs 16 KiB total per frame.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>
#include "jstars/snapshot/page_tracker.h"
#include "jstars/snapshot/tests/check.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

using namespace JStars::Snapshot;
using JStars::Snapshot::Test::Rng;
using Clock = std::chrono::steady_clock;

namespace {

double Us(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::micro>(b - a).count();
}

constexpr size_t kSize = 256u << 20;

struct Busy {
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    explicit Busy(int n) {
        for (int i = 0; i < n; ++i) {
            threads.emplace_back([this] {
                volatile u64 x = 0;
                while (!stop.load(std::memory_order_relaxed)) {
                    x = x + 1;
                }
            });
        }
    }
    ~Busy() {
        stop = true;
        for (auto& t : threads) {
            t.join();
        }
    }
};

struct Costs {
    double fault_us = 0, reprotect_scattered_us = 0, reprotect_contig_us = 0;
};

Costs Measure(u8* mem, size_t granule, int busy_threads) {
    Costs c;
    Busy busy(busy_threads);
    RangeArbiter arb(mem, kSize);
    DirtyPageTracker tr(arb, mem, kSize, granule);
    InstallHostFaultHandler(&tr);
    tr.Start();
    const size_t n = std::min<size_t>(12000, tr.Granules());
    std::vector<size_t> gs(tr.Granules());
    for (size_t i = 0; i < gs.size(); ++i) {
        gs[i] = i;
    }
    Rng rng(granule + busy_threads);
    for (size_t i = 0; i < n; ++i) {
        std::swap(gs[i], gs[i + rng.Below(gs.size() - i)]);
    }
    auto t0 = Clock::now();
    for (size_t i = 0; i < n; ++i) {
        mem[gs[i] * granule + 8] = 1;
    }
    c.fault_us = Us(t0, Clock::now()) / n;
    std::vector<u32> got;
    t0 = Clock::now();
    tr.CollectAndRearm(&got);
    c.reprotect_scattered_us = Us(t0, Clock::now()) / std::max<size_t>(1, got.size());
    // Contiguous: n consecutive granules (one VirtualProtect per 64-granule word run).
    for (size_t i = 0; i < n && i < tr.Granules(); ++i) {
        mem[i * granule] = 2;
    }
    got.clear();
    t0 = Clock::now();
    tr.CollectAndRearm(&got);
    c.reprotect_contig_us = Us(t0, Clock::now()) / std::max<size_t>(1, got.size());
    tr.Stop();
    RemoveHostFaultHandler();
    return c;
}

struct FrameCost {
    double write_ms = 0, rearm_ms = 0, copy_ms = 0, total_ms = 0;
    double faults = 0, copied_mb = 0;
};

FrameCost GameFrames(u8* mem, std::vector<u8>& shadow, size_t granule) {
    const size_t span = 144u << 20;
    RangeArbiter arb(mem, span);
    DirtyPageTracker tr(arb, mem, span, granule);
    InstallHostFaultHandler(&tr);
    tr.Start();
    Rng rng(7);
    // Fixed "hot" layout: clustered spans of 4 KiB pages (mean 4 pages), ~3,500 pages per frame.
    struct Span {
        size_t page, pages;
    };
    std::vector<Span> spans;
    size_t total = 0;
    while (total < 3500) {
        const size_t pages = 1 + rng.Below(7);
        spans.push_back({rng.Below(span / 4096 - 8), pages});
        total += pages;
    }
    FrameCost fc;
    const int frames = 30;
    std::vector<u32> got;
    for (int f = 0; f < frames; ++f) {
        const u64 f0 = tr.Faults();
        auto t0 = Clock::now();
        for (const Span& s : spans) {
            for (size_t p = 0; p < s.pages; ++p) {
                // A few writes per page, like an object update.
                u8* pg = mem + (s.page + p) * 4096;
                pg[(f * 64) & 4095] = static_cast<u8>(f);
                pg[2048] = static_cast<u8>(f + 1);
            }
        }
        auto t1 = Clock::now();
        got.clear();
        tr.CollectAndRearm(&got);
        auto t2 = Clock::now();
        for (const u32 g : got) {
            std::memcpy(shadow.data() + size_t(g) * granule, mem + size_t(g) * granule, granule);
        }
        auto t3 = Clock::now();
        if (f >= 2) {
            fc.write_ms += Us(t0, t1) / 1000;
            fc.rearm_ms += Us(t1, t2) / 1000;
            fc.copy_ms += Us(t2, t3) / 1000;
            fc.faults += tr.Faults() - f0;
            fc.copied_mb += got.size() * granule / 1048576.0;
        }
    }
    const double n = frames - 2;
    fc.write_ms /= n;
    fc.rearm_ms /= n;
    fc.copy_ms /= n;
    fc.faults /= n;
    fc.copied_mb /= n;
    fc.total_ms = fc.write_ms + fc.rearm_ms + fc.copy_ms;
    tr.Stop();
    RemoveHostFaultHandler();
    return fc;
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    u8* mem = static_cast<u8*>(VirtualAlloc(nullptr, kSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    std::memset(mem, 0, kSize);
    std::printf("\n[tracker] 256 MB VirtualAlloc buffer, VEH + VirtualProtect, %u hardware threads\n",
                std::thread::hardware_concurrency());
    std::printf("  %-10s %-6s %14s %22s %22s\n", "granule", "busy", "fault us", "reprotect us (scat)",
                "reprotect us (contig)");
    Costs c4[2], c16[2];
    for (int b = 0; b < 2; ++b) {
        const int busy = b ? 8 : 0;
        c4[b] = Measure(mem, 4096, busy);
        c16[b] = Measure(mem, 16384, busy);
        std::printf("  %-10s %-6d %14.2f %22.2f %22.3f\n", "4 KiB", busy, c4[b].fault_us,
                    c4[b].reprotect_scattered_us, c4[b].reprotect_contig_us);
        std::printf("  %-10s %-6d %14.2f %22.2f %22.3f\n", "16 KiB", busy, c16[b].fault_us,
                    c16[b].reprotect_scattered_us, c16[b].reprotect_contig_us);
    }
    std::vector<u8> shadow(144u << 20);
    std::printf("\n[tracker] game-like frame: ~3,500 dirty 4 KiB pages in clustered spans over 144 MB\n");
    std::printf("  %-8s %8s %10s %10s %9s %9s %10s\n", "granule", "faults", "write ms", "rearm ms",
                "copy ms", "copy MB", "total ms");
    FrameCost f4 = GameFrames(mem, shadow, 4096);
    FrameCost f16 = GameFrames(mem, shadow, 16384);
    for (const auto& [name, f] : {std::pair{"4 KiB", f4}, std::pair{"16 KiB", f16}}) {
        std::printf("  %-8s %8.0f %10.2f %10.2f %9.2f %9.1f %10.2f\n", name, f.faults, f.write_ms,
                    f.rearm_ms, f.copy_ms, f.copied_mb, f.total_ms);
    }
    std::printf("\n  recommended granularity: %s (lower total per frame)\n",
                f16.total_ms < f4.total_ms ? "16 KiB" : "4 KiB");
    VirtualFree(mem, 0, MEM_RELEASE);
    CHECK(c4[0].fault_us > 0 && f4.faults > 0);
    return JStars::Snapshot::Test::Finish("tracker_bench");
}
