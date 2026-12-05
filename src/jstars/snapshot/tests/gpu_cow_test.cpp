// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of the guest-wide protection arbiter and the copy-on-write journal (synctest gpu=1).
//  - arbiter with a recording OS hook: Gpu calls are one exact pass-through call while no
//    Snapshot protection exists (stock behaviour); with Snapshot protections they are split and
//    keep them; Snapshot calls only touch pages whose effective protection changes;
//  - journal on real memory with a fake "GPU page manager" that protects some pages read-only and
//    some no-access and lifts its protection on a fault (as InvalidateMemory/ReadMemory do):
//    several writer threads, one of them flagged as the GPU thread; Restore() must bring every
//    page back to its armed-time bytes (GPU-thread pages kept unless asked), and the GPU's own
//    protections must survive arming/disarming;
//  - a small store: overflow is reported.

#include <atomic>
#include <cstring>
#include <thread>
#include <vector>
#include "jstars/snapshot/gpu_cow.h"
#include "jstars/snapshot/tests/check.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

using namespace JStars::Snapshot;
using JStars::Snapshot::Test::Rng;

namespace {

struct Call {
    uintptr_t addr;
    size_t size;
    u8 access;
};
std::vector<Call> g_calls;
void RecordOs(uintptr_t a, size_t s, u8 acc) {
    g_calls.push_back({a, s, acc});
}

void ArbiterLogic() {
    GuestArbiter arb(&RecordOs, 40);
    const uintptr_t base = 0x200000000ull;
    constexpr size_t P = 4096;
    // No Snapshot protection: exact pass-through, even when nothing changes.
    g_calls.clear();
    arb.SetAllowed(ProtectionArbiter::Gpu, base, 8 * P, kAccessRead);
    arb.SetAllowed(ProtectionArbiter::Gpu, base, 8 * P, kAccessRead);
    CHECK(g_calls.size() == 2);
    CHECK(g_calls[1].addr == base && g_calls[1].size == 8 * P && g_calls[1].access == kAccessRead);
    arb.SetAllowed(ProtectionArbiter::Gpu, base, 8 * P, kAccessReadWrite);
    // Snapshot protects pages 0..15 read-only: 16 pages change, one call.
    g_calls.clear();
    arb.SetAllowed(ProtectionArbiter::Snapshot, base, 16 * P, kAccessRead);
    CHECK(g_calls.size() == 1 && g_calls[0].size == 16 * P && g_calls[0].access == kAccessRead);
    CHECK(arb.SnapshotPages() == 16);
    // Gpu un-protects pages 2..5: they must stay read-only (Snapshot still protects).
    g_calls.clear();
    arb.SetAllowed(ProtectionArbiter::Gpu, base + 2 * P, 4 * P, kAccessReadWrite);
    CHECK(g_calls.size() == 1 && g_calls[0].access == kAccessRead && g_calls[0].size == 4 * P);
    CHECK(arb.gpu_split == 1);
    // Gpu no-access on pages 4..9 (crossing into a non-snapshot page 16..): split runs.
    g_calls.clear();
    arb.SetAllowed(ProtectionArbiter::Gpu, base + 14 * P, 4 * P, kAccessNone);
    CHECK(g_calls.size() == 1 && g_calls[0].access == kAccessNone);
    // Snapshot lifts everything: pages 14..17 stay no-access (Gpu), 0..13 become RW.
    g_calls.clear();
    arb.SetAllowed(ProtectionArbiter::Snapshot, base, 16 * P, kAccessReadWrite);
    CHECK(arb.SnapshotPages() == 0);
    CHECK(g_calls.size() == 1 && g_calls[0].addr == base && g_calls[0].size == 14 * P &&
          g_calls[0].access == kAccessReadWrite);
    arb.Lock();
    CHECK(arb.EffectiveLocked(base + 15 * P) == kAccessNone);
    CHECK(arb.EffectiveLocked(base + 3 * P) == kAccessReadWrite);
    CHECK(arb.AllowedLocked(ProtectionArbiter::Gpu, base + 16 * P) == kAccessNone);
    CHECK(arb.AllowedLocked(ProtectionArbiter::Snapshot, base + 16 * P) == kAccessReadWrite);
    arb.Unlock();
    // Snapshot over a Gpu-no-access page: no OS call (effective unchanged).
    g_calls.clear();
    arb.SetAllowed(ProtectionArbiter::Snapshot, base + 15 * P, P, kAccessRead);
    CHECK(g_calls.empty());
    // Gpu lifts it: effective becomes read-only, not read-write.
    arb.SetAllowed(ProtectionArbiter::Gpu, base + 15 * P, P, kAccessReadWrite);
    CHECK(!g_calls.empty() && g_calls.back().access == kAccessRead);
    arb.SetAllowed(ProtectionArbiter::Snapshot, base + 15 * P, P, kAccessReadWrite);
    // Pass-through again once no Snapshot protection is left.
    g_calls.clear();
    const u64 split = arb.gpu_split;
    arb.SetAllowed(ProtectionArbiter::Gpu, base + 3 * P + 100, 50, kAccessRead);
    CHECK(arb.gpu_split == split && g_calls.size() == 1 && g_calls[0].addr == base + 3 * P + 100 &&
          g_calls[0].size == 50);
}

#ifdef _WIN32
void RealOs(uintptr_t a, size_t s, u8 acc) {
    const DWORD prot = acc == kAccessReadWrite ? PAGE_READWRITE
                       : (acc & kAccessRead)   ? PAGE_READONLY
                                               : PAGE_NOACCESS;
    DWORD old;
    if (!VirtualProtect(reinterpret_cast<void*>(a), s, prot, &old)) {
        std::printf("VirtualProtect failed %p %zu\n", reinterpret_cast<void*>(a), s);
    }
}

GuestArbiter* g_arb = nullptr;
CowJournal* g_journal = nullptr;
uintptr_t g_lo = 0, g_hi = 0;
std::atomic<u64> g_gpu_faults{0};
thread_local bool tl_gpu_thread = false;

LONG CALLBACK Veh(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec->NumberParameters < 2) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const uintptr_t addr = rec->ExceptionInformation[1];
    const bool write = rec->ExceptionInformation[0] == 1;
    if (write && g_journal &&
        g_journal->OnWriteFault(addr, tl_gpu_thread) == CowJournal::Fault::Retry) {
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    // Fake GPU page manager: owns [g_lo, g_hi); lifts its protection of the page.
    if (addr >= g_lo && addr < g_hi) {
        g_arb->SetAllowed(ProtectionArbiter::Gpu, addr & ~uintptr_t{4095}, 4096,
                          kAccessReadWrite);
        g_gpu_faults.fetch_add(1);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void JournalOnMemory(bool include_gpu) {
    constexpr size_t P = 4096;
    const size_t size = 32 << 20;
    u8* mem = static_cast<u8*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(mem != nullptr);
    Rng init(7);
    for (size_t i = 0; i < size; i += 8) {
        const u64 v = init.Next();
        std::memcpy(mem + i, &v, 8);
    }
    std::vector<u8> before(mem, mem + size);
    GuestArbiter arb(&RealOs, 48);
    g_arb = &arb;
    g_lo = reinterpret_cast<uintptr_t>(mem);
    g_hi = g_lo + size;
    // The GPU watches every 3rd page for writes and every 7th page for reads too.
    for (size_t p = 0; p < size / P; ++p) {
        if (p % 7 == 0) {
            arb.SetAllowed(ProtectionArbiter::Gpu, g_lo + p * P, P, kAccessNone);
        } else if (p % 3 == 0) {
            arb.SetAllowed(ProtectionArbiter::Gpu, g_lo + p * P, P, kAccessRead);
        }
    }
    // Journal two ranges: the first 12 MiB and 16..28 MiB (12..16 and 28..32 are not armed).
    CowJournal journal(arb, 64 << 20);
    void* veh = AddVectoredExceptionHandler(1, Veh);
    journal.Arm({{g_lo + (16 << 20), g_lo + (28 << 20)}, {g_lo, g_lo + (12 << 20)}});
    g_journal = &journal;
    CHECK(journal.armed_pages == (24u << 20) / P);
    // Pages the GPU still protects keep their GPU protection while armed.
    arb.Lock();
    CHECK(arb.EffectiveLocked(g_lo + 7 * P) == kAccessNone);
    CHECK(arb.EffectiveLocked(g_lo + 1 * P) == kAccessRead);
    CHECK(arb.EffectiveLocked(g_lo + (13 << 20) + P) == kAccessReadWrite);
    arb.Unlock();

    std::atomic<u64> writes{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            tl_gpu_thread = t == 3; // the "GPU command processor"
            Rng rng(100 + t);
            // The GPU thread writes in its own 1 MiB area only, so its pages are not shared.
            for (int i = 0; i < 40000; ++i) {
                size_t off = t == 3 ? (8 << 20) + rng.Below(1 << 20) : rng.Below(size - 8);
                if (t != 3 && off >= (8 << 20) && off < (9 << 20)) {
                    off += 1 << 20;
                }
                off &= ~size_t{7};
                const u64 v = rng.Next();
                std::memcpy(mem + off, &v, 8);
                writes.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (auto& th : threads) {
        th.join();
    }
    const u64 jpages = journal.Pages();
    const u64 other = journal.other_pages;
    std::vector<u8> after(mem, mem + size);
    const auto res = journal.Restore(include_gpu);
    CHECK(!journal.Armed());
    CHECK(res.restored + res.skipped_other == jpages);
    CHECK(res.skipped_other == (include_gpu ? 0 : other));
    CHECK(other > 0);
    CHECK(!journal.Overflow());
    size_t bad = 0, gpu_kept = 0;
    for (size_t p = 0; p < size / P; ++p) {
        const size_t off = p * P;
        const bool armed = off < (12u << 20) || (off >= (16u << 20) && off < (28u << 20));
        const bool gpu_area = off >= (8u << 20) && off < (9u << 20);
        const u8* want = armed && !(gpu_area && !include_gpu) ? before.data() + off
                                                              : after.data() + off;
        if (std::memcmp(mem + off, want, P) != 0) {
            ++bad;
        }
        if (gpu_area && !include_gpu && std::memcmp(mem + off, before.data() + off, P) != 0) {
            ++gpu_kept;
        }
    }
    CHECK(bad == 0);
    CHECK(include_gpu || gpu_kept > 0);
    // No Snapshot protection left; the GPU's protections that were not faulted are intact.
    CHECK(arb.SnapshotPages() == 0);
    std::printf("  journal (gpu pages %s): %llu writes, %llu journaled pages (%llu by the GPU "
                "thread), %llu faults, %llu passed on, %llu fake-GPU faults, %zu bad pages\n",
                include_gpu ? "restored" : "kept", (unsigned long long)writes.load(),
                (unsigned long long)jpages, (unsigned long long)other,
                (unsigned long long)journal.faults, (unsigned long long)journal.passed_on,
                (unsigned long long)g_gpu_faults.load(), bad);
    // Overflow: a 64 KiB store on a fresh arm.
    {
        CowJournal small(arb, 64 << 10);
        g_journal = &small;
        small.Arm({{g_lo, g_lo + (4 << 20)}});
        for (size_t p = 0; p < 64; ++p) {
            mem[p * P + 1] ^= 1;
        }
        CHECK(small.Pages() == 16);
        CHECK(small.Overflow() && small.dropped == 48);
        small.Disarm();
        g_journal = nullptr;
    }
    g_journal = nullptr;
    RemoveVectoredExceptionHandler(veh);
    // Lift the fake GPU's protections before freeing.
    arb.SetAllowed(ProtectionArbiter::Gpu, g_lo, size, kAccessReadWrite);
    VirtualFree(mem, 0, MEM_RELEASE);
}

// Per-frame epochs: snapshots of the memory at every "saved frame", random writes in between,
// rewinds to random earlier frames must give that frame's bytes back exactly; discards and
// compaction keep working. A tiny store also proves the overflow refusal.
void EpochsOnMemory() {
    constexpr size_t P = 4096;
    const size_t size = 8 << 20;
    u8* mem = static_cast<u8*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(mem != nullptr);
    GuestArbiter arb(&RealOs, 48);
    g_arb = &arb;
    g_lo = reinterpret_cast<uintptr_t>(mem);
    g_hi = g_lo + size;
    for (size_t p = 0; p < size / P; p += 5) {
        arb.SetAllowed(ProtectionArbiter::Gpu, g_lo + p * P, P, kAccessRead);
    }
    CowJournal journal(arb, 4 << 20); // 1024 pages: forces compaction
    void* veh = AddVectoredExceptionHandler(1, Veh);
    g_journal = &journal;
    Rng rng(99);
    std::vector<std::pair<u64, std::vector<u8>>> saved; // (frame, bytes)
    u64 frame = 100;
    journal.ArmEpochs({{g_lo, g_hi}}, frame);
    saved.emplace_back(frame, std::vector<u8>(mem, mem + size));
    u64 rewinds = 0, bad = 0;
    for (int step = 0; step < 400; ++step) {
        // run a frame: write ~60 random pages
        for (int w = 0; w < 60; ++w) {
            const size_t off = rng.Below(size - 8) & ~size_t{7};
            const u64 v = rng.Next();
            std::memcpy(mem + off, &v, 8);
        }
        ++frame;
        if (step % 9 == 8 && saved.size() > 2) {
            // rewind to a random kept frame
            const size_t k = rng.Below(saved.size());
            CowJournal::RestoreResult rr;
            CHECK(journal.RestoreToEpoch(saved[k].first, true, &rr));
            if (std::memcmp(mem, saved[k].second.data(), size) != 0) {
                ++bad;
            }
            frame = saved[k].first;
            saved.resize(k + 1);
            ++rewinds;
            continue;
        }
        journal.NewEpoch(frame);
        saved.emplace_back(frame, std::vector<u8>(mem, mem + size));
        while (saved.size() > 10) {
            saved.erase(saved.begin());
        }
        journal.DiscardEpochsBefore(saved.front().first);
    }
    CHECK(bad == 0);
    CHECK(rewinds > 20);
    CHECK(!journal.Overflow());
    std::printf("  epochs: %llu rewinds, %zu epochs kept, %llu bad rewinds\n", (unsigned long long)rewinds,
                journal.EpochCount(), (unsigned long long)bad);
    journal.Disarm();
    // Overflow refusal
    {
        CowJournal small(arb, 16 << 10);
        g_journal = &small;
        small.ArmEpochs({{g_lo, g_lo + (1 << 20)}}, 1);
        for (size_t p = 0; p < 8; ++p) {
            mem[p * P + 3] ^= 1;
        }
        small.NewEpoch(2);
        CHECK(!small.RestoreToEpoch(1, true, nullptr));
        CHECK(!small.CanRestore(1));
        small.Disarm();
    }
    // A page dropped when the store was full is write-protected again at the next epoch: its
    // writes in later epochs are journaled, so a restore to such an epoch is exact (review #2).
    {
        CowJournal small(arb, 16 << 10); // 4 pages
        g_journal = &small;
        const size_t n = 12;
        small.ArmEpochs({{g_lo, g_lo + n * P}}, 1);
        for (size_t p = 0; p < 8; ++p) {
            mem[p * P + 5] ^= 1; // 4 journaled, 4 dropped
        }
        CHECK(small.dropped == 4);
        small.NewEpoch(2);
        CHECK(!small.CanRestore(1));
        CHECK(small.CanRestore(2));
        small.DiscardEpochsBefore(2); // frees the store (compaction)
        const std::vector<u8> at2(mem, mem + n * P);
        for (size_t p = 4; p < 8; ++p) {
            mem[p * P + 9] ^= 0x5a; // the pages dropped in epoch 1
        }
        CHECK(small.dropped == 4);
        CowJournal::RestoreResult rr;
        CHECK(small.RestoreToEpoch(2, true, &rr));
        CHECK(rr.restored == 4);
        CHECK(std::memcmp(mem, at2.data(), n * P) == 0);
        small.Disarm();
    }
    g_journal = nullptr;
    RemoveVectoredExceptionHandler(veh);
    arb.SetAllowed(ProtectionArbiter::Gpu, g_lo, size, kAccessReadWrite);
    VirtualFree(mem, 0, MEM_RELEASE);
}

// A page the GPU thread writes first in a frame (a label), then the game (a list link): the rewind
// keeps the GPU's bytes and puts the game's back. Before, the whole page was kept, so the game's
// writes of the undone frame stayed next to restored pages (a torn intrusive list, a main thread
// walking a cycle: the 01:41 pair hang at eboot+0x527cdd).
void GpuFirstThenGame() {
    constexpr size_t P = 4096;
    const size_t size = 4 * P;
    u8* mem = static_cast<u8*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    CHECK(mem != nullptr);
    for (size_t i = 0; i < size; ++i) {
        mem[i] = u8(i * 7 + 1);
    }
    GuestArbiter arb(&RealOs, 48);
    g_arb = &arb;
    g_lo = g_hi = 0; // no fake GPU page manager here
    CowJournal journal(arb, 1 << 20);
    void* veh = AddVectoredExceptionHandler(1, Veh);
    g_journal = &journal;
    const std::vector<u8> at1(mem, mem + size);
    journal.ArmEpochs({{reinterpret_cast<uintptr_t>(mem), reinterpret_cast<uintptr_t>(mem) + size}}, 1);
    auto gpu_write = [&](size_t off, u64 v) {
        tl_gpu_thread = true;
        std::atomic_signal_fence(std::memory_order_seq_cst); // the fault handler reads the flag
        std::memcpy(mem + off, &v, 8);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        tl_gpu_thread = false;
        journal.OnOtherWritesDone(); // the packet ends
    };
    auto game_write = [&](size_t off, u64 v) { std::memcpy(mem + off, &v, 8); };
    // frame 1: GPU label on page 0, then the game relinks a node on page 0 and writes page 1
    gpu_write(0x10, 0x1111111111111111ull);
    game_write(0x200, 0xaaaaaaaaaaaaaaaaull);
    game_write(P + 0x40, 0xbbbbbbbbbbbbbbbbull);
    journal.NewEpoch(2);
    // frame 2: a second GPU label on page 0, then two game writes there; on page 2 the game first,
    // then the GPU (the page is writable after the game's fault: counted as the game's, put back)
    gpu_write(0x18, 0x2222222222222222ull);
    game_write(0x208, 0xddddddddddddddddull);
    game_write(0x300, 0xccccccccccccccccull);
    game_write(2 * P + 0x300, 0xeeeeeeeeeeeeeeeeull);
    gpu_write(2 * P + 0x20, 0x3333333333333333ull);
    CowJournal::RestoreResult rr;
    CHECK(journal.RestoreToEpoch(1, false, &rr));
    u64 v = 0;
    std::memcpy(&v, mem + 0x10, 8);
    CHECK(v == 0x1111111111111111ull); // GPU label of frame 1 kept
    std::memcpy(&v, mem + 0x18, 8);
    CHECK(v == 0x2222222222222222ull); // GPU label of frame 2 kept
    CHECK(std::memcmp(mem + 0x200, at1.data() + 0x200, 16) == 0); // the game's links put back
    CHECK(std::memcmp(mem + 0x300, at1.data() + 0x300, 8) == 0);
    CHECK(std::memcmp(mem + P, at1.data() + P, P) == 0);
    CHECK(std::memcmp(mem + 2 * P, at1.data() + 2 * P, P) == 0); // page 2: game first, whole page back
    // every other byte of page 0 is frame 1's
    size_t other_bytes = 0;
    for (size_t x = 0; x < P; ++x) {
        if ((x < 0x10 || x >= 0x20) && mem[x] != at1[x]) {
            ++other_bytes;
        }
    }
    CHECK(other_bytes == 0);
    CHECK(rr.skipped_other == 1);
    std::printf("  gpu-first page: %llu pages restored, %llu with GPU bytes kept\n",
                (unsigned long long)rr.restored, (unsigned long long)rr.skipped_other);
    journal.Disarm();
    g_journal = nullptr;
    RemoveVectoredExceptionHandler(veh);
    VirtualFree(mem, 0, MEM_RELEASE);
}
#endif

} // namespace

int main() {
    ArbiterLogic();
#ifdef _WIN32
    JournalOnMemory(false);
    JournalOnMemory(true);
    EpochsOnMemory();
    GpuFirstThenGame();
#endif
    return JStars::Snapshot::Test::Finish("gpu_cow_test");
}
