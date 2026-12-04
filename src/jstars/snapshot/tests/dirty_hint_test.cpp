// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of the dirty-page hint (dirty_hint.h) against the full-detection path.
//
// Guest-like memory: a pagefile-backed section mapped twice (the "guest" view the tracker protects
// and a "backing" alias that writes without faulting, like the emulator's backing writes). A region
// set with gaps, odd sizes and exclusions over it. Engine A gets the tracker's hint, engine B (byte
// compare, no hint) is the reference; both save the same frames of the same live memory.
//  1. random write patterns (scattered, clustered, cross-region, exclusion-only, whole regions):
//     every save gives A and B the same checksum and region hashes, A's newest image equals live
//     (Drift empty), every verified operation reports 0 missed chunks;
//  2. random loads in A: live memory equals a byte copy taken at that frame (included bytes);
//  3. a writer thread writing during A's save: after it stops, the next save is exact again;
//  4. backing-alias writes: missed without MarkWritten (verify counts them), exact with it;
//  5. a protection replaced behind the arbiter (guest mprotect) with the generation bumped: the
//     next operation is full, re-arming re-protects the page (the next write faults again);
//  6. GuestArbiter: the SnapshotCpu client counts its pages and makes Gpu calls split;
//  7. quiescence learned idle sites: the second settled save is accepted without the pause.

#include <atomic>
#include <cstring>
#include <thread>
#include <vector>
#include "jstars/snapshot/dirty_hint.h"
#include "jstars/snapshot/gpu_cow.h"
#include "jstars/snapshot/quiescence.h"
#include "jstars/snapshot/snapshot_engine.h"
#include "jstars/snapshot/tests/check.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

using namespace JStars::Snapshot;
using JStars::Snapshot::Test::Rng;

namespace {

constexpr size_t P = 4096;
constexpr size_t kMem = 48u << 20;

RangeArbiter* g_gpu_arb = nullptr; // fake GPU page manager: lifts its own protection on a fault

bool FaultHook(void* ctx, void* addr) {
    auto* t = static_cast<RegionDirtyTracker*>(ctx);
    const auto f = t->OnWriteFault(reinterpret_cast<uintptr_t>(addr));
    if (f == RegionDirtyTracker::Fault::Retry) {
        return true;
    }
    if (g_gpu_arb != nullptr && g_gpu_arb->Contains(reinterpret_cast<uintptr_t>(addr))) {
        g_gpu_arb->SetAllowed(ProtectionArbiter::Gpu, reinterpret_cast<uintptr_t>(addr) & ~uintptr_t{4095},
                              4096, kAccessReadWrite);
        return true;
    }
    return false;
}

u64 g_gen = 0;
u64 Gen(void*) {
    return g_gen;
}

struct Mem {
    HANDLE section = nullptr;
    u8* guest = nullptr;   // tracked view
    u8* backing = nullptr; // alias: writes here do not fault
    Mem() {
        section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(kMem), nullptr);
        guest = static_cast<u8*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, kMem));
        backing = static_cast<u8*>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, kMem));
    }
    ~Mem() {
        UnmapViewOfFile(guest);
        UnmapViewOfFile(backing);
        CloseHandle(section);
    }
};

RegionSet MakeRegions(u8* m) {
    RegionSet set;
    // Gaps between regions, sizes not multiples of a page or a chunk, a region sharing a page with
    // the next one, exclusions inside and at the edges.
    set.Add("a", m + 0x1000, 3u << 20);
    int b = set.Add("b", m + (4u << 20) + 100, (5u << 20) + 333);
    set.Exclude(b, 0x2000, 0x3000);
    set.Exclude(b, 0x10000 + 7, 900);
    set.Add("c", m + (10u << 20) + 1433, 0x5000 - 17);
    int d = set.Add("d", m + (12u << 20), 8u << 20);
    set.Exclude(d, 0, 0x800);
    set.Exclude(d, (8u << 20) - 0x900, 0x900);
    set.Add("e", m + (20u << 20) + 64, 4u << 20);
    set.Add("f", m + (24u << 20) + 0x1003, 0x777);
    set.Add("g", m + (24u << 20) + 0x1800, 16u << 20); // shares a 4 KiB page with f
    CHECK(set.Finalize() == Status::Ok);
    return set;
}

// Copy of every region (whole region, excluded bytes too; compared only where included).
std::vector<std::vector<u8>> Snap(const RegionSet& set) {
    std::vector<std::vector<u8>> v;
    for (const Region& r : set.Regions()) {
        v.emplace_back(r.base, r.base + r.size);
    }
    return v;
}

bool SameIncluded(const RegionSet& set, const std::vector<std::vector<u8>>& ref) {
    for (size_t i = 0; i < set.Regions().size(); ++i) {
        const Region& r = set.Regions()[i];
        u64 pos = 0;
        size_t ex = 0;
        while (pos < r.size) {
            u64 end = r.size;
            if (ex < r.exclude.size()) {
                if (pos >= r.exclude[ex].offset) {
                    pos = std::max(pos, r.exclude[ex].offset + r.exclude[ex].size);
                    ++ex;
                    continue;
                }
                end = r.exclude[ex].offset;
            }
            if (std::memcmp(r.base + pos, ref[i].data() + pos, end - pos) != 0) {
                return false;
            }
            pos = end;
        }
    }
    return true;
}

void Scribble(u8* base, Rng& rng, int pattern) {
    switch (pattern) {
    case 0: // scattered single bytes / words anywhere in the mapping
        for (int i = 0; i < 400; ++i) {
            base[rng.Below(kMem)] = static_cast<u8>(rng.Next());
        }
        break;
    case 1: // clustered spans (object updates)
        for (int i = 0; i < 40; ++i) {
            const size_t at = rng.Below(kMem - 64 * 1024);
            const size_t len = 1 + rng.Below(48 * 1024);
            std::memset(base + at, static_cast<int>(rng.Next() & 0xff), len);
        }
        break;
    case 2: { // one big write across region boundaries
        const size_t at = rng.Below(kMem - (6u << 20));
        for (size_t k = 0; k < (5u << 20); k += 64) {
            base[at + k] ^= 0x5a;
        }
        break;
    }
    case 3: // nothing
        break;
    default: // page-edge writes (first / last byte of pages)
        for (int i = 0; i < 300; ++i) {
            const size_t pg = rng.Below(kMem / P);
            base[pg * P + ((rng.Next() & 1) ? 0 : P - 1)] = static_cast<u8>(rng.Next());
        }
        break;
    }
}

struct Pair {
    Engine a, b;
    RegionDirtyTracker* t;
    explicit Pair(RegionDirtyTracker* tr, const RegionSet& set) : t(tr) {
        EngineConfig ca;
        ca.max_frames = 10;
        ca.threads = 4;
        EngineConfig cb = ca;
        cb.detect = EngineConfig::Detect::Compare;
        CHECK(a.Configure(set, ca) == Status::Ok);
        CHECK(b.Configure(set, cb) == Status::Ok);
        t->Configure(a);
    }
    // Returns the plan used (for the caller's counters).
    RegionDirtyTracker::Plan Save(Frame f) {
        const auto plan = t->BeforeSave(a);
        SaveResult ra, rb;
        const Status sa = a.Save(f, &ra, plan.hint, plan.verify);
        t->After(sa == Status::Ok, ra.missed_chunks);
        CHECK(sa == Status::Ok);
        CHECK(b.Save(f, &rb) == Status::Ok);
        CHECK(ra.checksum == rb.checksum);
        CHECK(ra.missed_chunks == 0);
        std::vector<u32> drift;
        CHECK(a.Drift(&drift) == Status::Ok && drift.empty());
        return plan;
    }
    void Load(Frame f) {
        const auto plan = t->BeforeLoad(a, f);
        LoadResult la;
        const Status s = a.Load(f, &la, plan.hint, plan.verify);
        t->After(s == Status::Ok, la.missed_chunks);
        CHECK(s == Status::Ok);
        CHECK(la.missed_chunks == 0);
        CHECK(b.Load(f) == Status::Ok); // reference ring in step (its writes find nothing to change)
    }
};

void RandomPatterns(Mem& mem, const RegionSet& set) {
    RangeArbiter arb(mem.guest, kMem);
    RegionDirtyTracker tr(arb);
    tr.SetVerifyEvery(5);
    InstallHostWriteFaultHook(&FaultHook, &tr);
    Pair p(&tr, set);
    Rng rng(42);
    std::vector<std::pair<Frame, std::vector<std::vector<u8>>>> refs;
    u64 hinted = 0, loads = 0;
    Frame f = 1;
    for (int step = 0; step < 160; ++step) {
        Scribble(mem.guest, rng, static_cast<int>(rng.Below(5)));
        const auto plan = p.Save(f);
        hinted += plan.hint != nullptr;
        refs.emplace_back(f, Snap(set));
        while (refs.size() > 8) {
            refs.erase(refs.begin());
        }
        ++f;
        if (rng.Below(4) == 0 && refs.size() > 1) {
            // Mutate, then go back 1..k frames.
            Scribble(mem.guest, rng, static_cast<int>(rng.Below(5)));
            const size_t back = 1 + rng.Below(refs.size() - 1);
            const auto& [tf, tref] = refs[refs.size() - 1 - back];
            p.Load(tf);
            ++loads;
            CHECK(SameIncluded(set, tref));
            refs.resize(refs.size() - back);
            f = tf + 1;
        }
    }
    CHECK(hinted > 100);
    CHECK(loads > 20);
    CHECK(tr.Stats().missed_chunks == 0);
    CHECK(tr.Stats().verified_ops > 10);
    CHECK(tr.Faults() > 0);
    std::printf("  random patterns: %llu hinted saves, %llu loads, %llu verified ops, %llu faults, "
                "%llu pages tracked, %llu re-arms\n",
                (unsigned long long)hinted, (unsigned long long)loads,
                (unsigned long long)tr.Stats().verified_ops, (unsigned long long)tr.Faults(),
                (unsigned long long)tr.Stats().tracked_pages, (unsigned long long)tr.Stats().arms);
    tr.Disarm();
    RemoveHostFaultHandler();
}

void ConcurrentWriter(Mem& mem, const RegionSet& set) {
    RangeArbiter arb(mem.guest, kMem);
    RegionDirtyTracker tr(arb);
    tr.SetVerifyEvery(0);
    InstallHostWriteFaultHook(&FaultHook, &tr);
    Pair p(&tr, set);
    Rng rng(9);
    Frame f = 1;
    p.Save(f++);
    for (int round = 0; round < 40; ++round) {
        std::atomic<bool> stop{false};
        std::atomic<u64> writes{0};
        std::thread w([&, seed = rng.Next()] {
            Rng r(seed);
            while (!stop.load(std::memory_order_relaxed)) {
                mem.guest[r.Below(kMem)] = static_cast<u8>(r.Next());
                writes.fetch_add(1, std::memory_order_relaxed);
            }
        });
        while (writes.load() < 200) {
            std::this_thread::yield();
        }
        // A's save races the writer (B is not compared here: the image is a moving target).
        const auto plan = tr.BeforeSave(p.a);
        SaveResult ra;
        const Status s = p.a.Save(f, &ra, plan.hint, plan.verify);
        tr.After(s == Status::Ok, ra.missed_chunks);
        CHECK(s == Status::Ok);
        stop = true;
        w.join();
        CHECK(p.b.Save(f, nullptr) == Status::Ok);
        ++f;
        // Quiescent now: the next save must catch every write the racing one did not see.
        p.Save(f);
        const auto ref = Snap(set);
        ++f;
        Scribble(mem.guest, rng, 1);
        p.Load(f - 1);
        CHECK(SameIncluded(set, ref));
    }
    tr.Disarm();
    RemoveHostFaultHandler();
}

void BackingWrites(Mem& mem, const RegionSet& set) {
    RangeArbiter arb(mem.guest, kMem);
    RegionDirtyTracker tr(arb);
    tr.SetVerifyEvery(1); // every hinted op is verified (full detection + missed count)
    InstallHostWriteFaultHook(&FaultHook, &tr);
    Pair p(&tr, set);
    p.Save(1);
    const Region& r = set.Regions()[3];
    const size_t off = static_cast<size_t>(r.base - mem.guest) + 0x4000;
    // Unreported alias write: the verified save counts it as missed (and still saves it).
    mem.backing[off] ^= 0xff;
    auto plan = tr.BeforeSave(p.a);
    SaveResult ra;
    CHECK(plan.verify != nullptr && plan.hint == nullptr);
    CHECK(p.a.Save(2, &ra, plan.hint, plan.verify) == Status::Ok);
    tr.After(true, ra.missed_chunks);
    CHECK(ra.missed_chunks == 1);
    CHECK(p.b.Save(2, nullptr) == Status::Ok);
    // Reported alias write: nothing missed.
    tr.SetVerifyEvery(1);
    mem.backing[off + 0x2000] ^= 0xff;
    tr.MarkWritten(reinterpret_cast<uintptr_t>(mem.guest + off + 0x2000), 1);
    plan = tr.BeforeSave(p.a);
    CHECK(p.a.Save(3, &ra, plan.hint, plan.verify) == Status::Ok);
    tr.After(true, ra.missed_chunks);
    CHECK(ra.missed_chunks == 0 && ra.changed_chunks == 1);
    CHECK(p.b.Save(3, nullptr) == Status::Ok);
    // Hinted (unverified) path with a reported alias write: exact.
    tr.SetVerifyEvery(0);
    mem.backing[off + 0x9000] ^= 0x0f;
    tr.MarkWritten(reinterpret_cast<uintptr_t>(mem.guest + off + 0x9000), 1);
    p.Save(4);
    tr.Disarm();
    RemoveHostFaultHandler();
}

void ProtectionReplaced(Mem& mem, const RegionSet& set) {
    RangeArbiter arb(mem.guest, kMem);
    RegionDirtyTracker tr(arb);
    tr.SetGeneration(&Gen, nullptr);
    InstallHostWriteFaultHook(&FaultHook, &tr);
    Pair p(&tr, set);
    p.Save(1);
    p.Save(2);
    const Region& r = set.Regions()[4];
    u8* pg = reinterpret_cast<u8*>(reinterpret_cast<uintptr_t>(r.base + 0x10000) & ~uintptr_t{P - 1});
    // The GPU caches also watch the page: lifting / re-denying the tracker's own protection then
    // changes nothing in the arbiter's view, so only the resync re-protects it.
    g_gpu_arb = &arb;
    arb.SetAllowed(ProtectionArbiter::Gpu, reinterpret_cast<uintptr_t>(pg), P, kAccessRead);
    // "Guest mprotect": the OS protection is replaced behind the arbiter; the generation moves.
    DWORD old;
    CHECK(VirtualProtect(pg, P, PAGE_READWRITE, &old) != 0);
    ++g_gen;
    const u64 f0 = tr.Faults();
    pg[5] ^= 0x33; // no fault: untracked write
    CHECK(tr.Faults() == f0);
    const auto plan = p.Save(3); // full (generation), checksums equal
    CHECK(plan.hint == nullptr);
    CHECK(tr.Stats().gen_changes == 1);
    // Re-armed: the page is protected again even though the arbiter thought it already was.
    arb.SetAllowed(ProtectionArbiter::Gpu, reinterpret_cast<uintptr_t>(pg), P, kAccessRead);
    pg[6] ^= 0x44; // tracker marks it (PassOn), the fake GPU handler lifts its part
    CHECK(tr.Faults() == f0 + 1);
    g_gpu_arb = nullptr;
    const auto plan2 = p.Save(4);
    CHECK(plan2.hint != nullptr);
    tr.Disarm();
    RemoveHostFaultHandler();
}

std::vector<std::pair<uintptr_t, size_t>> g_os;
void RecordOs(uintptr_t a, size_t s, u8) {
    g_os.push_back({a, s});
}

void GuestArbiterClient() {
    GuestArbiter arb(&RecordOs, 40);
    const uintptr_t base = 0x300000000ull;
    arb.SetAllowed(ProtectionArbiter::SnapshotCpu, base, 4 * P, kAccessRead);
    CHECK(arb.CpuPages() == 4 && arb.SnapshotPages() == 0);
    g_os.clear();
    arb.SetAllowed(ProtectionArbiter::Gpu, base, 8 * P, kAccessReadWrite);
    CHECK(arb.gpu_split == 1); // not the stock pass-through: the cpu pages stay read-only
    arb.Lock();
    CHECK(arb.EffectiveLocked(base + P) == kAccessRead);
    CHECK(arb.EffectiveLocked(base + 5 * P) == kAccessReadWrite);
    g_os.clear();
    arb.ResyncLocked(base, 8 * P);
    arb.Unlock();
    CHECK(g_os.size() == 2); // read-only run + read-write run
    arb.SetAllowed(ProtectionArbiter::SnapshotCpu, base, 4 * P, kAccessReadWrite);
    CHECK(arb.CpuPages() == 0);
    // Snapshot and SnapshotCpu are independent: lifting one keeps the other.
    arb.SetAllowed(ProtectionArbiter::Snapshot, base, P, kAccessRead);
    arb.SetAllowed(ProtectionArbiter::SnapshotCpu, base, P, kAccessRead);
    arb.SetAllowed(ProtectionArbiter::Snapshot, base, P, kAccessReadWrite);
    arb.Lock();
    CHECK(arb.EffectiveLocked(base) == kAccessRead);
    arb.Unlock();
}

struct FakeClock {
    u64 now = 0;
    u64 pauses = 0;
};
u64 Now(void* c) {
    return static_cast<FakeClock*>(c)->now;
}
void Pause(void* c) {
    auto* fc = static_cast<FakeClock*>(c);
    fc->now += 50;
    ++fc->pauses;
}

void LearnedIdle() {
    Quiescence q;
    FakeClock fc;
    q.SetClock({&Now, &Pause, &fc});
    q.EnableGate(true);
    q.SetLearnIdle(true);
    const int a = q.Register("a");
    const int b = q.Register("b");
    q.Park(a, 0x100, 0x7000);
    q.Park(b, 0x200, 0x8000);
    Quiescence::Token tok;
    bool settled = false;
    CHECK(q.BeginSettled(100000, 1000, &tok, nullptr, -1, &settled) == Status::Ok);
    CHECK(settled && q.FullSettles() == 1 && q.FastSettles() == 0);
    CHECK(fc.pauses >= 20); // the 1000 us settle pause ran
    q.Release();
    fc.pauses = 0;
    CHECK(q.BeginSettled(100000, 1000, &tok, nullptr, -1, &settled) == Status::Ok);
    CHECK(settled && q.FastSettles() == 1 && fc.pauses == 0);
    q.Release();
    // b parks somewhere new: the full settle again, then that site is learned too.
    q.Unpark(b);
    q.Park(b, 0x204, 0x8000);
    fc.pauses = 0;
    CHECK(q.BeginSettled(100000, 1000, &tok, nullptr, -1, &settled) == Status::Ok);
    CHECK(settled && q.FullSettles() == 2 && fc.pauses > 0);
    q.Release();
    CHECK(q.BeginSettled(100000, 1000, &tok, nullptr, -1, &settled) == Status::Ok);
    CHECK(q.FastSettles() == 2);
    q.Release();
    // Off: always the full settle.
    q.SetLearnIdle(false);
    CHECK(q.BeginSettled(100000, 1000, &tok, nullptr, -1, &settled) == Status::Ok);
    CHECK(q.FastSettles() == 2 && q.FullSettles() == 3);
    q.Release();
    // A slot reused by a new thread starts with nothing learned.
    q.SetLearnIdle(true);
    q.Unpark(b);
    q.Unregister(b);
    const int c = q.Register("c");
    CHECK(c == b);
    q.Park(c, 0x204, 0x8000);
    CHECK(q.BeginSettled(100000, 1000, &tok, nullptr, -1, &settled) == Status::Ok);
    CHECK(q.FullSettles() == 4);
    q.Release();
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Mem mem;
    CHECK(mem.guest != nullptr && mem.backing != nullptr);
    if (mem.guest == nullptr || mem.backing == nullptr) {
        return JStars::Snapshot::Test::Finish("dirty_hint_test");
    }
    Rng init(1);
    for (size_t i = 0; i < kMem; i += 8) {
        const u64 v = init.Next();
        std::memcpy(mem.guest + i, &v, 8);
    }
    const RegionSet set = MakeRegions(mem.guest);
    RandomPatterns(mem, set);
    ConcurrentWriter(mem, set);
    BackingWrites(mem, set);
    ProtectionReplaced(mem, set);
    GuestArbiterClient();
    LearnedIdle();
    return JStars::Snapshot::Test::Finish("dirty_hint_test");
}
