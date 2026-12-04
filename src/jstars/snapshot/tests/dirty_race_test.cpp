// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of the dirty-page tracker (dirty_hint.h) at its edges:
//  1. arm / disarm / reconfigure while a writer thread hammers the tracked pages: no write fault
//     may come back unhandled (in the emulator that is a fatal access violation). A fault that
//     lands while the protection is being changed must be retried by the tracker;
//  2. SetUntracked: the page is never protected (writes do not fault), its chunks are compared in
//     every hinted save (hinted engine equals the full one);
//  3. a verified save that finds a missed change turns the hint off: later plans are full, the
//     pages are unprotected, saves stay exact;
//  4. the per-job worker width (0, 1, 2, 7 helpers, auto) never changes a result.

#include <atomic>
#include <cstring>
#include <thread>
#include <vector>
#include "jstars/snapshot/dirty_hint.h"
#include "jstars/snapshot/snapshot_engine.h"
#include "jstars/snapshot/tests/check.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

using namespace JStars::Snapshot;
using JStars::Snapshot::Test::Rng;

namespace {

constexpr size_t P = 4096;
constexpr size_t kMem = 32u << 20;

std::atomic<u64> g_unhandled{0};

// What the emulator does with NotOurs on CPU-only memory: the GPU page manager does not know the
// page and the access violation is fatal. Here it is counted, then the page is made writable so
// the test can go on and report.
bool RaceHook(void* ctx, void* addr) {
    auto* t = static_cast<RegionDirtyTracker*>(ctx);
    if (t->OnWriteFault(reinterpret_cast<uintptr_t>(addr)) == RegionDirtyTracker::Fault::Retry) {
        return true;
    }
    g_unhandled.fetch_add(1, std::memory_order_relaxed);
    DWORD old = 0;
    VirtualProtect(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(addr) & ~uintptr_t{P - 1}), P,
                   PAGE_READWRITE, &old);
    return true;
}

bool Writable(const void* p) {
    MEMORY_BASIC_INFORMATION mbi{};
    VirtualQuery(p, &mbi, sizeof(mbi));
    return mbi.Protect == PAGE_READWRITE;
}

struct Mem {
    HANDLE section = nullptr;
    u8* guest = nullptr;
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

EngineConfig Cfg() {
    EngineConfig c;
    c.max_frames = 6;
    c.threads = 4;
    return c;
}

// 1. Arm / disarm / reconfigure under a writer.
void ArmDisarmRace(Mem& mem) {
    RegionSet big, small;
    big.Add("a", mem.guest + 0x1000, 12u << 20);
    big.Add("b", mem.guest + (14u << 20), 16u << 20);
    small.Add("a", mem.guest + 0x1000, 6u << 20);
    small.Add("c", mem.guest + (20u << 20) + 123, 5u << 20);
    CHECK(big.Finalize() == Status::Ok && small.Finalize() == Status::Ok);
    Engine eb, es;
    CHECK(eb.Configure(big, Cfg()) == Status::Ok);
    CHECK(es.Configure(small, Cfg()) == Status::Ok);

    RangeArbiter arb(mem.guest, kMem);
    RegionDirtyTracker tr(arb);
    tr.SetVerifyEvery(0);
    CHECK(InstallHostWriteFaultHook(&RaceHook, &tr));
    g_unhandled = 0;
    std::atomic<bool> stop{false};
    std::atomic<u64> writes{0};
    std::vector<std::thread> writers;
    for (int w = 0; w < 3; ++w) {
        writers.emplace_back([&, w] {
            Rng r(77 + w);
            while (!stop.load(std::memory_order_relaxed)) {
                // Spread over every page of both sets (first write since the last arm faults).
                mem.guest[0x1000 + r.Below(kMem - 0x2000)] = static_cast<u8>(r.Next());
                writes.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    while (writes.load() < 1000) {
        std::this_thread::yield();
    }
    Frame fb = 1, fs = 1;
    for (int i = 0; i < 120; ++i) {
        Engine& e = (i & 1) ? es : eb;
        Frame& f = (i & 1) ? fs : fb;
        tr.Configure(e); // disarms (lifts everything) and swaps the run list
        for (int k = 0; k < 3; ++k) {
            const auto plan = tr.BeforeSave(e); // k == 0: the first arm, under the writers
            SaveResult r;
            const Status st = e.Save(f++, &r, plan.hint, plan.verify);
            tr.After(st == Status::Ok, r.missed_chunks);
            CHECK(st == Status::Ok);
        }
        if (i % 3 == 0) {
            tr.Disarm(); // round end: lift with the writers running
            std::this_thread::yield();
        }
    }
    stop = true;
    for (auto& t : writers) {
        t.join();
    }
    tr.Disarm();
    RemoveHostFaultHandler();
    std::printf("  arm/disarm race: %llu writes, %llu faults, %llu retried while not armed, %llu re-arms, "
                "%llu unhandled\n",
                (unsigned long long)writes.load(), (unsigned long long)tr.Faults(),
                (unsigned long long)tr.Stats().late_faults, (unsigned long long)tr.Stats().arms,
                (unsigned long long)g_unhandled.load());
    CHECK(tr.Faults() > 0);
    CHECK(g_unhandled.load() == 0);
}

// 2. An untracked page is never protected and always compared.
void Untracked(Mem& mem) {
    RegionSet set;
    set.Add("a", mem.guest + 0x1000, 4u << 20);
    set.Add("stack", mem.guest + (6u << 20) + 0x234, 0x6000); // starts mid-page, like rsp
    CHECK(set.Finalize() == Status::Ok);
    Engine a, b;
    EngineConfig cb = Cfg();
    cb.detect = EngineConfig::Detect::Compare;
    CHECK(a.Configure(set, Cfg()) == Status::Ok && b.Configure(set, cb) == Status::Ok);
    RangeArbiter arb(mem.guest, kMem);
    RegionDirtyTracker tr(arb);
    tr.SetVerifyEvery(0);
    u8* rsp_page = mem.guest + (6u << 20);
    tr.SetUntracked(reinterpret_cast<uintptr_t>(rsp_page + 0x234), 1);
    CHECK(InstallHostWriteFaultHook(&RaceHook, &tr));
    g_unhandled = 0;
    tr.Configure(a);
    CHECK(tr.Stats().untracked_pages == 1);
    u64 hinted = 0;
    for (Frame f = 1; f <= 12; ++f) {
        const u64 faults0 = tr.Faults();
        rsp_page[0x300 + f] = static_cast<u8>(f * 7); // the untracked page
        CHECK(tr.Faults() == faults0);                // no fault there
        rsp_page[P + 8 * f] ^= 0x11;                  // a tracked page of the same region
        mem.guest[0x1000 + f * 4096 * 3] ^= 0x22;
        const auto plan = tr.BeforeSave(a);
        hinted += plan.hint != nullptr;
        CHECK(Writable(rsp_page));
        SaveResult ra, rb;
        const Status st = a.Save(f, &ra, plan.hint, plan.verify);
        tr.After(st == Status::Ok, ra.missed_chunks);
        CHECK(st == Status::Ok && b.Save(f, &rb) == Status::Ok);
        CHECK(ra.checksum == rb.checksum);
        std::vector<u32> drift;
        CHECK(a.Drift(&drift) == Status::Ok && drift.empty());
    }
    CHECK(hinted >= 10);
    CHECK(g_unhandled.load() == 0);
    tr.Disarm();
    RemoveHostFaultHandler();
    std::printf("  untracked page: %llu hinted saves exact, page never protected\n", (unsigned long long)hinted);
}

// 3. A verified miss turns the hint off.
void MissTurnsHintOff(Mem& mem) {
    RegionSet set;
    set.Add("a", mem.guest + 0x1000, 4u << 20);
    CHECK(set.Finalize() == Status::Ok);
    Engine a, b;
    EngineConfig cb = Cfg();
    cb.detect = EngineConfig::Detect::Compare;
    CHECK(a.Configure(set, Cfg()) == Status::Ok && b.Configure(set, cb) == Status::Ok);
    RangeArbiter arb(mem.guest, kMem);
    RegionDirtyTracker tr(arb);
    tr.SetVerifyEvery(1);
    CHECK(InstallHostWriteFaultHook(&RaceHook, &tr));
    g_unhandled = 0;
    tr.Configure(a);
    const auto save = [&](Frame f) {
        const auto plan = tr.BeforeSave(a);
        SaveResult ra, rb;
        const Status st = a.Save(f, &ra, plan.hint, plan.verify);
        tr.After(st == Status::Ok, ra.missed_chunks);
        CHECK(st == Status::Ok && b.Save(f, &rb) == Status::Ok);
        CHECK(ra.checksum == rb.checksum);
        return std::pair{plan, ra.missed_chunks};
    };
    save(1);                          // full (arms)
    mem.backing[0x1000 + 0x5000] ^= 1; // unreported alias write
    auto [p2, missed2] = save(2);      // verified: counts it
    CHECK(p2.verify != nullptr && missed2 == 1);
    CHECK(tr.HintOff());
    mem.guest[0x1000 + 0x9000] ^= 1;
    auto [p3, missed3] = save(3);
    CHECK(p3.hint == nullptr && p3.verify == nullptr && missed3 == 0);
    CHECK(!tr.Armed());
    const u64 faults0 = tr.Faults();
    for (int i = 0; i < 64; ++i) {
        mem.guest[0x1000 + i * P] ^= 3;
    }
    CHECK(tr.Faults() == faults0); // nothing protected any more
    auto [p4, missed4] = save(4);
    CHECK(p4.hint == nullptr && missed4 == 0);
    CHECK(g_unhandled.load() == 0);
    tr.Disarm();
    RemoveHostFaultHandler();
    std::printf("  verified miss: hint off, later saves full and exact\n");
}

// 4. The job width does not change results: engines with 0, 1, 2 and 7 hinted helpers (and auto)
//    save and load the same frames with the same hints and agree on every checksum, delta size
//    and restored byte; a full-width engine without hints agrees too.
void WidthInvariant(Mem& mem) {
    RegionSet set;
    set.Add("a", mem.guest + 0x1000, 6u << 20);
    int b = set.Add("b", mem.guest + (8u << 20) + 77, (3u << 20) + 5);
    set.Exclude(b, 0x3000, 0x2000);
    CHECK(set.Finalize() == Status::Ok);
    const u32 helpers[] = {0, 1, 2, 7, EngineConfig::kAutoHelpers};
    constexpr int kEngines = 5;
    Engine e[kEngines], ref;
    for (int i = 0; i < kEngines; ++i) {
        EngineConfig c = Cfg();
        c.threads = 8;
        c.hinted_helpers = helpers[i];
        CHECK(e[i].Configure(set, c) == Status::Ok);
    }
    EngineConfig cr = Cfg();
    cr.threads = 8;
    CHECK(ref.Configure(set, cr) == Status::Ok);
    ChunkHint hint;
    hint.Resize(ref.ChunkCount());
    Rng rng(31);
    std::vector<u8> image;
    const auto copy_out = [&] {
        image.clear();
        for (const Region& r : set.Regions()) {
            image.insert(image.end(), r.base, r.base + r.size);
        }
    };
    u32 widths_seen = 0;
    Frame f = 1;
    for (int step = 0; step < 60; ++step) {
        hint.Clear();
        // Writes, each one hinted (spans of 1 to 64 pages: small and large hinted jobs).
        const int spans = 1 + static_cast<int>(rng.Below(12));
        for (int s = 0; s < spans; ++s) {
            const Region& r = set.Regions()[rng.Below(2)];
            const size_t len = P * (1 + rng.Below(64 * (step % 3 == 0 ? 40 : 1)));
            const size_t at = rng.Below(r.size > len ? r.size - len : 1);
            for (size_t k = 0; k < len && at + k < r.size; k += 97) {
                r.base[at + k] = static_cast<u8>(rng.Next());
            }
            ref.HintRange(&hint, r.base + at, std::min(len, r.size - at));
        }
        // The same live memory for every engine: save all, compare.
        SaveResult rr;
        CHECK(ref.Save(f, &rr) == Status::Ok);
        for (int i = 0; i < kEngines; ++i) {
            SaveResult ri;
            CHECK(e[i].Save(f, &ri, step == 0 ? nullptr : &hint) == Status::Ok);
            CHECK(ri.checksum == rr.checksum && ri.changed_chunks == rr.changed_chunks &&
                  ri.delta_bytes == rr.delta_bytes);
            widths_seen |= 1u << e[i].LastWidth();
        }
        ++f;
        if (step % 5 == 4) {
            // Scribble (hinted), then every engine loads the same earlier frame from the same memory.
            const Frame back = f - 1 - static_cast<Frame>(1 + rng.Below(3));
            hint.Clear();
            const Region& r = set.Regions()[0];
            const size_t at = rng.Below(r.size - 8 * P);
            for (size_t k = 0; k < 8 * P; k += 61) {
                r.base[at + k] ^= 0x5a;
            }
            ref.HintRange(&hint, r.base + at, 8 * P);
            std::vector<u8> scribbled;
            copy_out();
            scribbled = image;
            CHECK(ref.Load(back) == Status::Ok);
            copy_out();
            const std::vector<u8> want = image;
            for (int i = 0; i < kEngines; ++i) {
                // Put the scribbled state back, then load with this engine.
                size_t off = 0;
                for (const Region& rg : set.Regions()) {
                    std::memcpy(rg.base, scribbled.data() + off, rg.size);
                    off += rg.size;
                }
                LoadResult li;
                CHECK(e[i].Load(back, &li, &hint) == Status::Ok);
                copy_out();
                CHECK(image == want);
                widths_seen |= 1u << e[i].LastWidth();
            }
            f = back + 1;
        }
    }
    // Widths 1, 2, 3 and 8 all ran.
    CHECK((widths_seen & 0x10e) == 0x10e);
    std::printf("  width invariance: 0/1/2/7/auto helpers agree with the full engine (widths seen mask %#x)\n",
                widths_seen);
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Mem mem;
    CHECK(mem.guest != nullptr && mem.backing != nullptr);
    if (mem.guest == nullptr || mem.backing == nullptr) {
        return JStars::Snapshot::Test::Finish("dirty_race_test");
    }
    Rng init(5);
    for (size_t i = 0; i < kMem; i += 8) {
        const u64 v = init.Next();
        std::memcpy(mem.guest + i, &v, 8);
    }
    ArmDisarmRace(mem);
    Untracked(mem);
    MissTurnsHintOff(mem);
    WidthInvariant(mem);
    return JStars::Snapshot::Test::Finish("dirty_race_test");
}
