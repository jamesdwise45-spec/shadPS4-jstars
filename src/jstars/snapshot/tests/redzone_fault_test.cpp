// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of the fault class behind the in-game crash with the dirty-page hint on (pairs 20261204-111645 /
// 112204, run-ahead 111212): CRI's HCA decoder (eboot .text+0x526170, on "CRI Server Manager") is an AVX leaf
// function that keeps its buffer pointers in the System V red zone (-0x8..-0x38(%rsp)) and stores into its output
// arrays. With the hint on, such a store write-faults on a protected page. The tracker handles the fault, but
// Windows builds the exception frame right below the faulting thread's rsp: with live AVX (ymm) state the frame
// starts as close as rsp-0x10, the red-zone locals are overwritten, a pointer reloaded from them is garbage and the
// next load faults for real (vmulss (%rdx,%r15,4) at .text+0x526336, an unhandled 0xc0000005). Without live AVX
// state the frame starts about 0x110 below rsp, which is why a plain-register probe does not show it.
//
//  1. an AVX leaf that fills its red zone, stores (vmovss) to a tracked page and counts the red-zone qwords that
//     changed: every handled tracker fault overwrites some (the fault class);
//  2. the same leaf the way the emulator's guest red-zone static patching rewrites a memory instruction (rsp moved
//     128 bytes down around the access): the fault is handled and the red zone survives;
//  3. cost of the patched form per store (no fault), for reference.
//
// The fix: JSTARS_NETPLAY_RESIM_DIRTY=1 turns the red-zone patching on before the eboot loads (emulator.cpp), and
// resim_link keeps the hint off when the patching is not active (Windows).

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

namespace {

constexpr size_t P = 4096;
constexpr u64 kMarker = 0x5a17c0de5a17c0deULL;
constexpr int kSlots = 16; // the whole 128-byte red zone

bool FaultHook(void* ctx, void* addr) {
    return static_cast<RegionDirtyTracker*>(ctx)->OnWriteFault(reinterpret_cast<uintptr_t>(addr)) ==
           RegionDirtyTracker::Fault::Retry;
}

// u32 fn(void* target, u64 marker)   (Windows x64: rcx = target, rdx = marker); returns how many of the 16 red-zone
// qwords no longer hold the marker after the store.
using LeafFn = u32 (*)(void* target, u64 marker);

struct Code {
    std::vector<u8> b;
    void Put(std::initializer_list<int> l) {
        for (int x : l) {
            b.push_back(static_cast<u8>(x));
        }
    }
};

std::vector<u8> Leaf(bool avx, bool patched) {
    Code c;
    for (int k = 1; k <= kSlots; ++k) {
        c.Put({0x48, 0x89, 0x54, 0x24, -8 * k}); // mov [rsp-8k], rdx
    }
    if (avx) {
        c.Put({0xC5, 0xFC, 0x57, 0xC0});       // vxorps ymm0, ymm0, ymm0
        c.Put({0xC5, 0xFC, 0xC2, 0xC0, 0x00}); // vcmpeqps ymm0, ymm0, ymm0 (all ones, upper half live)
    } else {
        c.Put({0xC5, 0xF8, 0x77});             // vzeroupper
        c.Put({0x66, 0x0F, 0x76, 0xC0});       // pcmpeqd xmm0, xmm0
    }
    if (patched) {
        c.Put({0x48, 0x8D, 0x64, 0x24, 0x80}); // lea rsp, [rsp-0x80]
    }
    c.Put({0xC5, 0xFA, 0x11, 0x01}); // vmovss [rcx], xmm0   (the faulting store)
    if (patched) {
        c.Put({0x48, 0x8D, 0xA4, 0x24, 0x80, 0x00, 0x00, 0x00}); // lea rsp, [rsp+0x80]
    }
    c.Put({0x31, 0xC0}); // xor eax, eax
    for (int k = 1; k <= kSlots; ++k) {
        c.Put({0x48, 0x39, 0x54, 0x24, -8 * k}); // cmp [rsp-8k], rdx
        c.Put({0x41, 0x0F, 0x95, 0xC0});         // setne r8b
        c.Put({0x45, 0x0F, 0xB6, 0xC0});         // movzx r8d, r8b
        c.Put({0x44, 0x01, 0xC0});               // add eax, r8d
    }
    c.Put({0xC5, 0xF8, 0x77}); // vzeroupper
    c.Put({0xC3});             // ret
    return c.b;
}

// void fn(float* dst, u64 n): n stores of xmm0, direct or in the patched form (jmp to a trampoline that moves rsp
// below the red zone around the store, as cpu_patches.cpp emits it).
using LoopFn = void (*)(float* dst, u64 n);

std::vector<u8> StoreLoop(bool patched) {
    Code c;
    c.Put({0x31, 0xC0}); // xor eax, eax
    if (!patched) {
        // loop: vmovss [rcx+rax*4], xmm0 ; inc rax ; cmp rax, rdx ; jb loop ; ret
        c.Put({0xC5, 0xFA, 0x11, 0x04, 0x81, 0x48, 0xFF, 0xC0, 0x48, 0x39, 0xD0, 0x72, 0xF3, 0xC3});
        return c.b;
    }
    // loop: jmp tramp ; back: inc rax ; cmp rax, rdx ; jb loop ; ret
    // tramp: lea rsp,[rsp-0x80] ; vmovss [rcx+rax*4], xmm0 ; lea rsp,[rsp+0x80] ; jmp back
    c.Put({0xE9, 0x0B, 0x00, 0x00, 0x00});                   // +2: jmp +11 -> tramp at +18
    c.Put({0x48, 0xFF, 0xC0, 0x48, 0x39, 0xD0, 0x72, 0xF3}); // +7: back (jb -> +2)
    c.Put({0xC3, 0xCC, 0xCC});                               // +15
    c.Put({0x48, 0x8D, 0x64, 0x24, 0x80});                   // +18
    c.Put({0xC5, 0xFA, 0x11, 0x04, 0x81});
    c.Put({0x48, 0x8D, 0xA4, 0x24, 0x80, 0x00, 0x00, 0x00});
    c.Put({0xE9, 0xDE, 0xFF, 0xFF, 0xFF}); // jmp back (+7)
    return c.b;
}

double NsPerStore(LoopFn fn, float* dst, u64 n) {
    double best = 1e30;
    for (int r = 0; r < 5; ++r) {
        const auto t0 = std::chrono::steady_clock::now();
        fn(dst, n);
        const auto t1 = std::chrono::steady_clock::now();
        best = std::min(best, std::chrono::duration<double, std::nano>(t1 - t0).count() / static_cast<double>(n));
    }
    return best;
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (!IsProcessorFeaturePresent(PF_AVX_INSTRUCTIONS_AVAILABLE)) {
        std::printf("  no AVX on this CPU: skipped\n");
        return JStars::Snapshot::Test::Finish("redzone_fault_test");
    }
    u8* code = static_cast<u8*>(VirtualAlloc(nullptr, 4 * P, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    u8* mem = static_cast<u8*>(VirtualAlloc(nullptr, 64 * P, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(code != nullptr && mem != nullptr);
    if (code == nullptr || mem == nullptr) {
        return JStars::Snapshot::Test::Finish("redzone_fault_test");
    }
    const std::vector<u8> fns[] = {Leaf(true, false), Leaf(true, true), Leaf(false, false), StoreLoop(false),
                                   StoreLoop(true)};
    for (int i = 0; i < 5; ++i) {
        CHECK(fns[i].size() <= 512);
        std::memcpy(code + 512 * i, fns[i].data(), fns[i].size());
    }
    FlushInstructionCache(GetCurrentProcess(), code, 4 * P);
    const auto leaf_avx = reinterpret_cast<LeafFn>(code);
    const auto leaf_patched = reinterpret_cast<LeafFn>(code + 512);
    const auto leaf_gpr = reinterpret_cast<LeafFn>(code + 1024);
    const auto loop_direct = reinterpret_cast<LoopFn>(code + 1536);
    const auto loop_patched = reinterpret_cast<LoopFn>(code + 2048);

    RegionSet set;
    set.Add("tracked", mem, 32 * P);
    CHECK(set.Finalize() == Status::Ok);
    Engine e;
    EngineConfig cfg;
    cfg.threads = 1;
    cfg.max_frames = 4;
    CHECK(e.Configure(set, cfg) == Status::Ok);
    RangeArbiter arb(mem, 64 * P);
    RegionDirtyTracker tr(arb);
    tr.SetVerifyEvery(0);
    tr.Configure(e);
    CHECK(InstallHostWriteFaultHook(&FaultHook, &tr));
    Frame f = 1;
    const auto save = [&] { // arms (first) / re-protects the written pages (later)
        const auto plan = tr.BeforeSave(e);
        SaveResult r;
        CHECK(e.Save(f++, &r, plan.hint, plan.verify) == Status::Ok);
        tr.After(true, r.missed_chunks);
    };
    save();

    // Control: an untracked page, no fault: the red zone is intact.
    u32* untracked = reinterpret_cast<u32*>(mem + 40 * P);
    u64 faults0 = tr.Faults();
    CHECK(leaf_avx(untracked, kMarker) == 0);
    CHECK(tr.Faults() == faults0 && *untracked == 0xffffffffu);

    // Each case stores to a fresh tracked page (one handled fault) and records how many faults overwrote the red zone.
    const auto run = [&](LeafFn fn, int first_page, u32* worst) {
        u32 hit = 0;
        for (int i = 0; i < 8; ++i) {
            u32* target = reinterpret_cast<u32*>(mem + (first_page + i) * P);
            faults0 = tr.Faults();
            const u32 changed = fn(target, kMarker);
            CHECK(tr.Faults() == faults0 + 1); // handled: the store went through
            CHECK(*target == 0xffffffffu);
            hit += changed != 0;
            *worst = std::max(*worst, changed);
            save();
        }
        return hit;
    };
    u32 worst_avx = 0, worst_patched = 0, worst_gpr = 0;
    // 1. The fault class: live AVX state, every handled fault overwrites red-zone locals.
    const u32 hit_avx = run(leaf_avx, 2, &worst_avx);
    // All or none: where the OS / CPU builds the frame far enough down (some CI runners: AMD EPYC 7763, Xeon 8370C
    // showed 0/8), the control cannot show the fault class; case 2 is still checked, the control is reported.
    CHECK(hit_avx == 8 || hit_avx == 0);
    if (hit_avx == 0) {
        std::printf("  SKIP control: this CPU / OS does not overwrite the red zone on a handled fault (0/8)\n");
    }
    // 2. Patched form: rsp is below the red zone during the access, the frame lands under it.
    const u32 hit_patched = run(leaf_patched, 12, &worst_patched);
    CHECK(hit_patched == 0);
    // Without live AVX state the frame is smaller and further down (reported, not asserted).
    const u32 hit_gpr = run(leaf_gpr, 22, &worst_gpr);
    std::printf("  handled write faults that overwrote the red zone: AVX leaf %u/8 (up to %u of 16 qwords), "
                "red-zone patched %u/8, no live AVX state %u/8\n",
                hit_avx, worst_avx, hit_patched, hit_gpr);

    tr.Disarm();
    RemoveHostFaultHandler();

    // 3. Cost of the patched form (no faults): an L1-resident store loop.
    float* dst = reinterpret_cast<float*>(mem + 48 * P);
    constexpr u64 n = 1024; // 4 KiB
    u64 reps = 0;
    double direct = 0, patched = 0;
    for (; reps < 2000; ++reps) {
        direct += NsPerStore(loop_direct, dst, n);
        patched += NsPerStore(loop_patched, dst, n);
    }
    std::printf("  store cost: direct %.2f ns, red-zone patched form %.2f ns (+%.2f ns per patched access)\n",
                direct / reps, patched / reps, (patched - direct) / reps);

    VirtualFree(mem, 0, MEM_RELEASE);
    VirtualFree(code, 0, MEM_RELEASE);
    return JStars::Snapshot::Test::Finish("redzone_fault_test");
}
