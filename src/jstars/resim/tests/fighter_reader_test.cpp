// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// fighter_reader_test.cpp -- host test and bench of the latency probe's fighter reader (jstars/resim/fighter_reader.*)
// on fake guest memory laid out like the v1.02 fight state (the real DefaultItemsV102 chains).
//
// Test: for 9 fighters over many frames (values change, a fighter is freed, a region stops being readable, the module
// is not loaded yet) the cached reader returns exactly what the uncached path returns (by-name item lookup, chain
// parsed per call, ranges queried per batch); once warm it makes no range queries; a map epoch change drops the
// cache (an unreadable range is not read from a stale entry).
// Bench ("bench" argument, Windows: real VirtualQuery over VirtualAlloc'd regions): per game frame cost of the old
// probe read (9 fighters, twice per frame, cache cleared per boundary) against the new one (2 pinned fighters or all 9,
// once per frame, cache kept), detector included.
//   build: cl /std:c++20 /EHsc /O2 /I src src\jstars\resim\fighter_reader.cpp src\jstars\net\state_sync.cpp
//          src\jstars\latency_probe_core.cpp src\jstars\resim\tests\fighter_reader_test.cpp
//          (state_sync.cpp needs the netcore headers only)

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "jstars/latency_probe_core.h"
#include "jstars/net/state_sync.h"
#include "jstars/resim/fighter_reader.h"
#include "jstars/resim/map_epoch.h"

using namespace JStars;
using Resim::FighterReader::Fields;
using Resim::FighterReader::Hooks;
using Resim::FighterReader::Reader;

static int fails = 0, checks = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
            ++fails;                                                                                                   \
        }                                                                                                              \
    } while (0)

// ---- fake guest memory -----------------------------------------------------------------------------------------

struct Region {
    uint8_t* p = nullptr;
    size_t n = 0;
    bool readable = true;
};

struct FakeGame {
    std::vector<Region> regions;
    bool module_loaded = true;
    uint64_t queries = 0;
    uint8_t* eboot = nullptr;
    uint8_t* battle = nullptr;
    uint8_t* fighter[9]{};
    uint8_t* transform[9]{};
    uint8_t* status[9]{};

    uint8_t* Alloc(size_t n) {
#ifdef _WIN32
        auto* p = static_cast<uint8_t*>(VirtualAlloc(nullptr, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
#else
        auto* p = new uint8_t[n];
#endif
        std::memset(p, 0, n);
        regions.push_back({p, n, true});
        return p;
    }
    static void Put(uint8_t* at, uint64_t v) { std::memcpy(at, &v, 8); }
    static void PutF(uint8_t* at, float v) { std::memcpy(at, &v, 4); }

    FakeGame() {
        eboot = Alloc(0x800000);
        battle = Alloc(0x1000);
        Put(eboot + 0x7e5bb8, reinterpret_cast<uint64_t>(battle));
        for (int i = 0; i < 9; ++i) {
            fighter[i] = Alloc(0x1000);
            transform[i] = Alloc(0x1000);
            status[i] = Alloc(0x1000);
            Put(battle + 0xd0 + 8 * i, reinterpret_cast<uint64_t>(fighter[i]));
            Put(fighter[i] + 0x60, reinterpret_cast<uint64_t>(transform[i]));
            Put(fighter[i] + 0x90, reinterpret_cast<uint64_t>(status[i]));
        }
    }
    // Frame k's fighter values (transform +0x90 pos, +0xb0 vel; status +0xfc anim time, +0x110 state).
    void Step(int k) {
        for (int i = 0; i < 9; ++i) {
            for (int c = 0; c < 3; ++c) {
                PutF(transform[i] + 0x90 + 4 * c, float(i * 10 + c) + 0.01f * float(k));
                PutF(transform[i] + 0xb0 + 4 * c, float((k + i + c) % 5) * 0.1f);
            }
            PutF(status[i] + 0xfc, float(k % 60) / 30.0f);
            const int32_t st = 100 + ((k / (7 + i)) % 4);
            std::memcpy(status[i] + 0x110, &st, 4);
        }
    }
    // A region stops / starts being readable (the emulator bumps the map epoch before unmapping or removing read).
    void SetReadable(uint8_t* p, bool readable, bool bump = true) {
        Region* r = Find(reinterpret_cast<uint64_t>(p));
        if (bump) {
            MapEpoch::Bump(reinterpret_cast<uint64_t>(r->p), r->n);
        }
        r->readable = readable;
    }
    Region* Find(uint64_t a) {
        for (auto& r : regions) {
            const uint64_t lo = reinterpret_cast<uint64_t>(r.p);
            if (a >= lo && a < lo + r.n) {
                return &r;
            }
        }
        return nullptr;
    }
};

static FakeGame* g_game = nullptr;

static bool HookModule(const std::string& m, uint64_t* base) {
    if (m != "eboot" || !g_game->module_loaded) {
        return false;
    }
    *base = reinterpret_cast<uint64_t>(g_game->eboot);
    return true;
}
static bool HookQuery(uint64_t a, uint64_t* lo, uint64_t* hi) {
    ++g_game->queries;
    Region* r = g_game->Find(a);
    if (r == nullptr || !r->readable) {
        return false;
    }
    *lo = reinterpret_cast<uint64_t>(r->p);
    *hi = *lo + r->n;
    return true;
}
static uint64_t HookNow() {
    return MapEpoch::Now();
}
static uint64_t HookLastChange(uint64_t addr, uint64_t n) {
    return MapEpoch::LastChange(addr, n);
}

#ifdef _WIN32
static uint64_t g_vq = 0;
static bool RealQuery(uint64_t addr, uint64_t* lo, uint64_t* hi) {
    ++g_vq;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof mbi) == 0 || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return false;
    }
    *lo = reinterpret_cast<uint64_t>(mbi.BaseAddress);
    *hi = *lo + mbi.RegionSize;
    return true;
}
#endif

// ---- the uncached path, as rewind_common.cpp did it before (per call: items by name, chains parsed, ranges queried
// per batch) --------------------------------------------------------------------------------------------------

struct OldPath {
    const std::vector<Net::SyncItem>& items;
    bool (*query)(uint64_t, uint64_t*, uint64_t*);
    std::vector<std::pair<uint64_t, uint64_t>> readable;

    void BeginReads() { readable.clear(); }
    bool Read(uint64_t addr, void* dst, size_t n) {
        if (addr == 0 || addr + n < addr) {
            return false;
        }
        bool known = false;
        for (const auto& r : readable) {
            if (addr >= r.first && addr + n <= r.second) {
                known = true;
                break;
            }
        }
        if (!known) {
            uint64_t lo = 0, hi = 0;
            if (!query(addr, &lo, &hi) || addr + n > hi) {
                return false;
            }
            if (readable.size() >= 64) {
                readable.erase(readable.begin());
            }
            readable.push_back({lo, hi});
        }
        std::memcpy(dst, reinterpret_cast<const void*>(addr), n);
        return true;
    }
    bool ItemAddress(const Net::SyncItem& it, uint64_t* a) {
        Net::GuestAccess g;
        g.module_base = [](const std::string& m, uint64_t& b) { return HookModule(m, &b); };
        g.read = [this](uint64_t addr, void* dst, size_t n) { return Read(addr, dst, n); };
        Net::Chain c;
        return Net::ParseChain(it.chain, c) && Net::ResolveChain(c, g, *a);
    }
    bool ReadFighter(int i, Fields* out) {
        const std::string tf = "tf" + std::to_string(i), st = "st" + std::to_string(i);
        uint64_t ta = 0, sa = 0;
        bool have_tf = false, have_st = false;
        for (const auto& it : items) {
            if (it.name == tf) {
                have_tf = ItemAddress(it, &ta);
            } else if (it.name == st) {
                have_st = ItemAddress(it, &sa);
            }
        }
        if (!have_tf || !have_st) {
            return false;
        }
        return Read(ta + 0x38, out->pos, sizeof out->pos) && Read(ta + 0x58, out->vel, sizeof out->vel) &&
               Read(sa + 0xa4, &out->anim_t, sizeof out->anim_t) && Read(sa + 0xb8, &out->state, sizeof out->state);
    }
};

static bool Same(const Fields& a, const Fields& b) {
    return std::memcmp(&a, &b, sizeof a) == 0;
}

// ---- test ------------------------------------------------------------------------------------------------------

static void TestSameAsUncached() {
    FakeGame game;
    g_game = &game;
    const auto items = Net::DefaultItemsV102();
    Hooks h;
    h.module_base = &HookModule;
    h.query = &HookQuery;
    h.now = &HookNow;
    h.last_change = &HookLastChange;
    Reader reader(items, h);
    OldPath old{items, &HookQuery, {}};
    for (int i = 0; i < 9; ++i) {
        CHECK(reader.Has(i));
    }
    CHECK(!reader.Has(9));

    int compared = 0, ok_reads = 0, failed_reads = 0;
    game.module_loaded = false; // before the eboot is loaded: both fail
    for (int k = 0; k < 400; ++k) {
        if (k == 5) {
            game.module_loaded = true;
        }
        if (k == 100) {
            FakeGame::Put(game.battle + 0xd0 + 8 * 3, 0); // fighter 3 freed: null hop
        }
        if (k == 150) {
            FakeGame::Put(game.battle + 0xd0 + 8 * 3, reinterpret_cast<uint64_t>(game.fighter[3]));
        }
        if (k == 200) {
            game.SetReadable(game.status[5], false); // unmapped / no access
        }
        if (k == 260) {
            game.SetReadable(game.status[5], true);
        }
        if (k % 10 == 0) {
            MapEpoch::Bump(0x7000'0000'0000ull, 0x1000); // protects elsewhere: no effect on the result
        }
        game.Step(k);
        old.BeginReads();
        for (int i = 0; i < 9; ++i) {
            Fields a, b;
            const bool ra = reader.Read(i, &a);
            const bool rb = old.ReadFighter(i, &b);
            CHECK(ra == rb);
            if (ra && rb) {
                CHECK(Same(a, b));
                ++ok_reads;
            } else {
                ++failed_reads;
            }
            ++compared;
        }
    }
    CHECK(compared == 3600);
    CHECK(failed_reads == 5 * 9 + 50 + 60); // not loaded; fighter 3 freed; fighter 5's status unreadable
    CHECK(ok_reads == compared - failed_reads);

    // Warm: no range queries per frame while the epoch stays.
    const uint64_t q0 = reader.Queries();
    for (int k = 0; k < 100; ++k) {
        game.Step(k);
        for (int i = 0; i < 9; ++i) {
            Fields a;
            reader.Read(i, &a);
        }
    }
    CHECK(reader.Queries() == q0);
    // A protect far away keeps the cache.
    MapEpoch::Bump(0x7100'0000'0000ull, 0x10000);
    Fields a;
    CHECK(reader.Read(2, &a) && reader.Queries() == q0);
    // An epoch change of the range drops that entry: a range that became unreadable is not read from a stale entry.
    game.SetReadable(game.transform[2], false, /*bump*/ false);
    CHECK(reader.Read(2, &a)); // not bumped: the cache still says readable (why the emulator must bump)
    MapEpoch::Bump(reinterpret_cast<uint64_t>(game.transform[2]), 0x1000);
    CHECK(!reader.Read(2, &a));
    CHECK(reader.Queries() > q0);
    game.SetReadable(game.transform[2], true);
    CHECK(reader.Read(2, &a));
}

// The detector sees identical samples from both paths: same rows. (Pinned fighters only: the pinned fighter's rows
// are the same; this checks the all-fighters case end to end.)
static void TestDetectorRowsSame() {
    FakeGame game;
    g_game = &game;
    const auto items = Net::DefaultItemsV102();
    Hooks h;
    h.module_base = &HookModule;
    h.query = &HookQuery;
    h.now = &HookNow;
    h.last_change = &HookLastChange;
    Reader reader(items, h);
    OldPath old{items, &HookQuery, {}};
    LatencyProbe::Config cfg;
    cfg.probe_buttons = 0x4000;
    LatencyProbe::Detector d1(cfg), d2(cfg);
    for (int k = 0; k < 600; ++k) {
        game.Step(k);
        LatencyProbe::Sample s1, s2;
        s1.t_ms = s2.t_ms = k * 33.3;
        old.BeginReads();
        for (int i = 0; i < 9; ++i) {
            Fields a, b;
            auto put = [](LatencyProbe::FighterSample& f, const Fields& x) {
                f.valid = true;
                f.state = x.state;
                f.anim_t = x.anim_t;
                f.x = x.pos[0];
                f.y = x.pos[1];
                f.z = x.pos[2];
                f.vx = x.vel[0];
                f.vy = x.vel[1];
                f.vz = x.vel[2];
            };
            if (reader.Read(i, &a)) {
                put(s1.fighters[size_t(i)], a);
            }
            if (old.ReadFighter(i, &b)) {
                put(s2.fighters[size_t(i)], b);
            }
        }
        d1.OnSample(s1);
        d2.OnSample(s2);
        if (k % 50 == 25) {
            d1.OnPress(0, 0x4000, k * 33.3, 0);
            d2.OnPress(0, 0x4000, k * 33.3, 0);
        }
    }
    d1.Flush();
    d2.Flush();
    const auto r1 = d1.TakeRows(), r2 = d2.TakeRows();
    CHECK(r1.size() == r2.size() && r1.size() >= 10);
    bool same = r1.size() == r2.size();
    for (size_t i = 0; same && i < r1.size(); ++i) {
        same = LatencyProbe::Detector::CsvLine(r1[i]) == LatencyProbe::Detector::CsvLine(r2[i]);
    }
    CHECK(same);
}

// ---- bench -----------------------------------------------------------------------------------------------------

static void Bench() {
#ifdef _WIN32
    FakeGame game;
    g_game = &game;
    // Make VirtualQuery walk a busier address space (the emulator's reservation is far bigger; real cost is higher).
    std::vector<void*> noise;
    for (int i = 0; i < 4000; ++i) {
        noise.push_back(VirtualAlloc(nullptr, 64 * 1024, MEM_RESERVE | MEM_COMMIT, (i % 2) ? PAGE_READONLY : PAGE_READWRITE));
    }
    const auto items = Net::DefaultItemsV102();
    LatencyProbe::Config cfg;
    const int frames = 20000;
    using C = std::chrono::steady_clock;
    const auto run = [&](const char* name, auto&& frame_fn) {
        LatencyProbe::Detector det(cfg);
        g_vq = 0;
        const auto t0 = C::now();
        for (int k = 0; k < frames; ++k) {
            game.Step(k);
            frame_fn(det, k);
        }
        const double us = std::chrono::duration<double, std::micro>(C::now() - t0).count() / frames;
        std::printf("  %-58s %8.2f us/frame  %6.2f VirtualQuery/frame\n", name, us, double(g_vq) / frames);
        return us;
    };
    const auto fill = [](LatencyProbe::Sample& s, int i, const Fields& x) {
        auto& f = s.fighters[size_t(i)];
        f.valid = true;
        f.state = x.state;
        f.anim_t = x.anim_t;
        f.x = x.pos[0];
        f.y = x.pos[1];
        f.z = x.pos[2];
        f.vx = x.vel[0];
        f.vy = x.vel[1];
        f.vz = x.vel[2];
    };
    std::printf("[fighter reader bench] %d game frames, 2 pad reads per frame (2P netplay)\n", frames);
    // Game step cost alone (subtracted by eye: it writes the fake fighters).
    run("game step only", [&](LatencyProbe::Detector&, int) {});
    OldPath old{items, &RealQuery, {}};
    const double before = run("before: 9 fighters x 2 boundaries, cache cleared each", [&](LatencyProbe::Detector& det, int k) {
        for (int b = 0; b < 2; ++b) {
            LatencyProbe::Sample s;
            s.t_ms = k * 33.3;
            old.BeginReads();
            for (int i = 0; i < 9; ++i) {
                Fields x;
                if (old.ReadFighter(i, &x)) {
                    fill(s, i, x);
                }
            }
            det.OnSample(s);
        }
    });
    Hooks h;
    h.module_base = &HookModule;
    h.query = &RealQuery;
    h.now = &HookNow;
    h.last_change = &HookLastChange;
    Reader reader(items, h);
    LatencyProbe::Config gcfg = cfg;
    gcfg.group_pad_reads = true;
    const auto after = [&](uint32_t mask) {
        return [&, mask](LatencyProbe::Detector& det, int k) {
            for (int pad = 0; pad < 2; ++pad) {
                LatencyProbe::Sample s;
                s.t_ms = k * 33.3;
                s.read_pad = pad;
                if (!det.ContinuesFrame(pad)) {
                    for (int i = 0; i < 9; ++i) {
                        Fields x;
                        if ((mask & (1u << i)) != 0 && reader.Read(i, &x)) {
                            fill(s, i, x);
                        }
                    }
                }
                det.OnSample(s);
            }
        };
    };
    cfg = gcfg;
    const double pinned = run("after: pinned 0,4, once per frame, cache kept", after((1u << 0) | (1u << 4)));
    const double all = run("after: all 9 (auto owner), once per frame, cache kept", after(0x1ff));
    const double elsewhere = run("after: pinned, a protect elsewhere every frame", [&](LatencyProbe::Detector& det, int k) {
        MapEpoch::Bump(0x7200'0000'0000ull, 0x10000);
        after((1u << 0) | (1u << 4))(det, k);
    });
    const double churn = run("after: pinned, fighter 0's transform protected every frame",
                             [&](LatencyProbe::Detector& det, int k) {
                                 MapEpoch::Bump(reinterpret_cast<uint64_t>(game.transform[0]), 0x1000);
                                 after((1u << 0) | (1u << 4))(det, k);
                             });
    std::printf("  before %.2f us -> pinned %.2f us, all %.2f us; pinned with protects elsewhere %.2f us, on the "
                "fighter %.2f us (target < 200 us)\n",
                before, pinned, all, elsewhere, churn);
    CHECK(pinned < 200.0 && all < 200.0);
    for (void* p : noise) {
        VirtualFree(p, 0, MEM_RELEASE);
    }
#else
    std::printf("bench: Windows only\n");
#endif
}

int main(int argc, char** argv) {
    TestSameAsUncached();
    TestDetectorRowsSame();
    if (argc > 1 && std::string(argv[1]) == "bench") {
        Bench();
    }
    std::printf("fighter_reader_test: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
