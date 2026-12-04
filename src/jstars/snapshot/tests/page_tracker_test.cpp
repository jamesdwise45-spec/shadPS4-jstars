// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of the dirty-page tracker and the protection arbiter on a real VirtualAlloc'd buffer:
//  - single thread: exactly the written granules are collected (4 KiB and 16 KiB granules);
//  - several writer threads running WHILE the tracker collects and re-arms: a shadow copy kept
//    only from collected granules must equal live memory at the end (no missed write);
//  - arbiter: effective protection = intersection; a page still protected by another client
//    ("GPU") passes the fault to the next handler, which lifts its own protection;
//  - chaining: a write fault outside the tracked range reaches the handler installed BEFORE the
//    tracker, while a second thread's writes into the tracked range are still recorded.

#include <atomic>
#include <cstring>
#include <thread>
#include <vector>
#include "jstars/snapshot/page_tracker.h"
#include "jstars/snapshot/tests/check.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

using namespace JStars::Snapshot;
using JStars::Snapshot::Test::Rng;

namespace {

u8* AllocPages(size_t size) {
#ifdef _WIN32
    return static_cast<u8*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
    return static_cast<u8*>(aligned_alloc(4096, size));
#endif
}
void FreePages(u8* p) {
#ifdef _WIN32
    VirtualFree(p, 0, MEM_RELEASE);
#else
    free(p);
#endif
}

void SingleThread(size_t granule) {
    const size_t size = 16 << 20;
    u8* mem = AllocPages(size);
    std::memset(mem, 0, size);
    RangeArbiter arb(mem, size);
    DirtyPageTracker tr(arb, mem, size, granule);
    CHECK(InstallHostFaultHandler(&tr));
    tr.Start();
    Rng rng(granule);
    std::vector<u8> expect(tr.Granules(), 0);
    for (int i = 0; i < 3000; ++i) {
        const size_t off = rng.Below(size - 8);
        mem[off] = static_cast<u8>(i | 1);
        expect[off / granule] = 1;
    }
    std::vector<u32> got;
    tr.CollectAndRearm(&got);
    std::vector<u8> seen(tr.Granules(), 0);
    for (const u32 g : got) {
        seen[g] = 1;
    }
    CHECK(seen == expect);
    CHECK(tr.Faults() == got.size()); // one fault per granule, then writable
    // After re-arm: nothing dirty, the next write faults again.
    for (size_t g = 0; g < tr.Granules(); ++g) {
        if (tr.IsDirty(g)) {
            CHECK(false);
            break;
        }
    }
    const u64 f0 = tr.Faults();
    mem[got.empty() ? 0 : got[0] * granule] = 0x42;
    CHECK(tr.Faults() == f0 + 1);
    got.clear();
    CHECK(tr.CollectAndRearm(&got) == 1);
    tr.Stop();
    mem[5] = 1; // no fault after Stop
    CHECK(tr.Faults() == f0 + 1);
    RemoveHostFaultHandler();
    FreePages(mem);
}

void MultiThread() {
    const size_t size = 64 << 20;
    const size_t granule = 4096;
    u8* mem = AllocPages(size);
    std::memset(mem, 0, size);
    std::vector<u8> shadow(size, 0);
    RangeArbiter arb(mem, size);
    DirtyPageTracker tr(arb, mem, size, granule);
    CHECK(InstallHostFaultHandler(&tr));
    tr.Start();
    std::atomic<bool> stop{false};
    std::atomic<u64> writes{0};
    std::vector<std::thread> writers;
    for (int w = 0; w < 6; ++w) {
        writers.emplace_back([&, w] {
            Rng rng(100 + w);
            u64 n = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                // Clustered writes: a hot area per thread plus random far writes.
                const size_t base = (rng.Below(8) == 0) ? rng.Below(size - 4096)
                                                        : (w * (size / 6)) + rng.Below(1 << 20);
                const size_t len = 1 + rng.Below(64);
                for (size_t k = 0; k < len && base + k < size; ++k) {
                    reinterpret_cast<volatile u8*>(mem)[base + k] = static_cast<u8>(rng.Next() | 1);
                }
                ++n;
            }
            writes += n;
        });
    }
    std::vector<u32> got;
    u64 collected = 0;
    for (int round = 0; round < 200; ++round) {
        got.clear();
        tr.CollectAndRearm(&got);
        collected += got.size();
        // Copy after re-arm (the protocol): a write racing the copy faults and is recollected.
        for (const u32 g : got) {
            std::memcpy(shadow.data() + size_t(g) * granule, mem + size_t(g) * granule, granule);
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    stop = true;
    for (auto& t : writers) {
        t.join();
    }
    got.clear();
    tr.CollectAndRearm(&got);
    for (const u32 g : got) {
        std::memcpy(shadow.data() + size_t(g) * granule, mem + size_t(g) * granule, granule);
    }
    tr.Stop();
    size_t missed = 0;
    for (size_t g = 0; g < tr.Granules(); ++g) {
        missed += std::memcmp(shadow.data() + g * granule, mem + g * granule, granule) != 0;
    }
    std::printf("  multithread: %llu writes, %llu faults, %llu collected, %zu missed granules\n",
                (unsigned long long)writes.load(), (unsigned long long)tr.Faults(),
                (unsigned long long)collected, missed);
    CHECK(missed == 0);
    CHECK(writes.load() > 10000);
    CHECK(tr.Faults() > 1000);
    RemoveHostFaultHandler();
    FreePages(mem);
}

// A second handler standing in for the GPU page manager, called after the tracker's.
RangeArbiter* g_arb = nullptr;
std::atomic<int> g_gpu_faults{0};
#ifdef _WIN32
LONG CALLBACK GpuVeh(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && g_arb &&
        g_arb->Contains(rec->ExceptionInformation[1])) {
        ++g_gpu_faults;
        g_arb->SetAllowed(ProtectionArbiter::Gpu, rec->ExceptionInformation[1] & ~uintptr_t(4095),
                          4096, kAccessReadWrite);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

void Arbiter() {
    const size_t size = 1 << 20;
    u8* mem = AllocPages(size);
    std::memset(mem, 0, size);
    // Pure intersection logic with a recording OS function.
    static std::vector<std::pair<size_t, u8>> calls;
    calls.clear();
    RangeArbiter rec(mem, size, 4096, [](void* a, size_t s, u8 acc) {
        calls.push_back({s, acc});
        return true;
    });
    const uintptr_t b = reinterpret_cast<uintptr_t>(mem);
    rec.SetAllowed(ProtectionArbiter::Gpu, b, 4 * 4096, kAccessRead);
    CHECK(calls.size() == 1 && calls[0].first == 4 * 4096 && calls[0].second == kAccessRead);
    rec.SetAllowed(ProtectionArbiter::Snapshot, b + 2 * 4096, 4 * 4096, kAccessRead);
    // Pages 2,3 already read-only (no call); pages 4,5 change.
    CHECK(calls.size() == 2 && calls[1].first == 2 * 4096);
    rec.SetAllowed(ProtectionArbiter::Gpu, b, 4 * 4096, kAccessReadWrite);
    // Pages 0,1 -> RW; pages 2,3 stay read-only (Snapshot still watches them).
    CHECK(calls.size() == 3 && calls[2].first == 2 * 4096 && calls[2].second == kAccessReadWrite);
    rec.Lock();
    CHECK(rec.EffectiveLocked(b + 2 * 4096) == kAccessRead);
    CHECK(rec.EffectiveLocked(b) == kAccessReadWrite);
    rec.Unlock();
    rec.SetAllowed(ProtectionArbiter::Gpu, b + 8 * 4096, 4096, kAccessNone);
    CHECK(calls.back().second == kAccessNone);

#ifdef _WIN32
    // Real chain: tracker first, then the GPU stand-in.
    RangeArbiter arb(mem, size);
    g_arb = &arb;
    DirtyPageTracker tr(arb, mem, size, 4096);
    CHECK(InstallHostFaultHandler(&tr));
    void* gpu = AddVectoredExceptionHandler(0, GpuVeh);
    tr.Start();
    arb.SetAllowed(ProtectionArbiter::Gpu, b + 4096, 4096, kAccessRead); // GPU watches page 1
    mem[100] = 1;          // page 0: only the tracker -> handled by the tracker
    CHECK(g_gpu_faults == 0);
    mem[4096 + 7] = 2;     // page 1: tracker marks dirty, GPU handler lifts its protection
    CHECK(g_gpu_faults == 1);
    CHECK(tr.IsDirty(0) && tr.IsDirty(1) && !tr.IsDirty(2));
    mem[4096 + 8] = 3; // writable now
    CHECK(g_gpu_faults == 1);
    // GPU re-protects page 1; tracker stays unprotected for it (dirty): write goes to GPU only.
    arb.SetAllowed(ProtectionArbiter::Gpu, b + 4096, 4096, kAccessRead);
    const u64 f = tr.Faults();
    mem[4096 + 9] = 4;
    CHECK(g_gpu_faults == 2);
    CHECK(tr.Faults() == f + 1); // tracker saw it, returned false (still protected by GPU)
    tr.Stop();
    RemoveVectoredExceptionHandler(gpu);
    RemoveHostFaultHandler();
    g_arb = nullptr;
#endif
    FreePages(mem);
}

// Installed before the tracker; owns one protected page of its own.
u8* g_other = nullptr;
std::atomic<int> g_prev_faults{0};
#ifdef _WIN32
LONG CALLBACK PrevVeh(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    const uintptr_t a = rec->NumberParameters >= 2 ? rec->ExceptionInformation[1] : 0;
    const uintptr_t o = reinterpret_cast<uintptr_t>(g_other);
    if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && g_other && a >= o && a < o + 4096) {
        ++g_prev_faults;
        DWORD old;
        VirtualProtect(g_other, 4096, PAGE_READWRITE, &old);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

void Chaining() {
#ifdef _WIN32
    const size_t size = 1 << 20;
    u8* mem = AllocPages(size);
    g_other = AllocPages(4096);
    std::memset(mem, 0, size);
    std::memset(g_other, 0, 4096);
    void* prev = AddVectoredExceptionHandler(1, PrevVeh); // the emulator's handler stand-in
    RangeArbiter arb(mem, size);
    DirtyPageTracker tr(arb, mem, size, 4096);
    CHECK(InstallHostFaultHandler(&tr)); // runs first now
    tr.Start();
    DWORD old;
    VirtualProtect(g_other, 4096, PAGE_READONLY, &old);
    // A second thread writes into the tracked range during and after the main thread's fault in
    // the unrelated page.
    std::atomic<bool> go{false};
    std::thread t([&] {
        while (!go.load()) {
            std::this_thread::yield();
        }
        for (int i = 0; i < 64; ++i) {
            mem[(10 + (i % 4)) * 4096 + i] = static_cast<u8>(i + 1);
        }
    });
    go = true;
    const u64 f0 = tr.Faults();
    g_other[123] = 7; // not tracked: must reach PrevVeh
    t.join();
    CHECK(g_prev_faults == 1);
    CHECK(g_other[123] == 7);
    CHECK(tr.IsDirty(10) && tr.IsDirty(11) && tr.IsDirty(12) && tr.IsDirty(13));
    CHECK(!tr.IsDirty(9) && !tr.IsDirty(14));
    CHECK(tr.Faults() - f0 == 4); // one fault per granule, none for the unrelated page
    std::vector<u32> got;
    CHECK(tr.CollectAndRearm(&got) == 4);
    // After the collect the second thread writes again: recorded for the next collect.
    std::thread t2([&] { mem[12 * 4096 + 5] = 99; });
    t2.join();
    CHECK(tr.IsDirty(12) && !tr.IsDirty(10));
    // The previous handler keeps working after the tracker stops and is removed.
    tr.Stop();
    RemoveHostFaultHandler();
    VirtualProtect(g_other, 4096, PAGE_READONLY, &old);
    g_other[5] = 1;
    CHECK(g_prev_faults == 2 && g_other[5] == 1);
    RemoveVectoredExceptionHandler(prev);
    FreePages(g_other);
    g_other = nullptr;
    FreePages(mem);
#endif
}

} // namespace

int main() {
    SingleThread(4096);
    SingleThread(16384);
    MultiThread();
    Arbiter();
    Chaining();
    return JStars::Snapshot::Test::Finish("page_tracker_test");
}
