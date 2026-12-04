// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// guest_space_test.cpp -- host test of the guest address space check (jstars/m0/guest_space.h) and of the pointer
// chain walkers fed a stale pointer (the fight-2 crash: a hop read 0x10000000123, above the backing page table).
//
// Checks: addresses at or above 2^40, wrapping ranges, ranges straddling a region edge or the limit, the host hole
// between the two fixed-layout regions (0x7ffe0000, KUSER_SHARED_DATA on Windows), size 0; the answer depends only
// on its inputs (both netplay copies decide alike). A synctest-region chain and a sync-item chain whose second hop
// returns 0x10000000123 end unresolved (no read above the limit, item hash 0 on both "copies"); a chain whose last
// pointer is garbage resolves to an address the guest-space check refuses (what Rewind::ResolveChain now does).

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "jstars/m0/guest_space.h"
#include "jstars/net/state_sync.h"
#include "jstars/resim/synctest_regions.h"

using namespace JStars;
namespace GS = M0::GuestSpace;
namespace SR = Resim::SynctestRegions;

static int fails = 0, checks = 0;
#define CHECK(c)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s\n", __LINE__, #c);                                                           \
            ++fails;                                                                                                   \
        }                                                                                                              \
    } while (0)

// The fixed netplay layout both copies log (digest 5de529c184c0379e).
static const std::vector<GS::Interval> kLayout = {{0x40000000ull, 0x7ffe0000ull}, {0x7fff0000ull, 0x5fffffff0000ull}};
constexpr uint64_t kStale = 0x10000000123ull; // the kind of value fight 1's freed objects held

static void TestContains() {
    CHECK(GS::Contains(kLayout, 0x40000000ull, 8));
    CHECK(GS::Contains(kLayout, 0x20f865ef0ull, 4)); // the fight timer of run 20261204-162759
    CHECK(GS::Contains(kLayout, GS::kLimit - 8, 8));
    // at or above the backing table's limit
    CHECK(!GS::Contains(kLayout, GS::kLimit, 1));
    CHECK(!GS::Contains(kLayout, kStale, 8));
    CHECK(!GS::Contains(kLayout, 0x600253b9e5a0ull, 8)); // a host thread stack (above the layout)
    CHECK(!GS::Contains(kLayout, GS::kLimit - 4, 8));    // straddles the limit
    // wrapping
    CHECK(!GS::Contains(kLayout, ~0ull - 3, 8));
    CHECK(!GS::Contains(kLayout, ~0ull, 1));
    // below and between the regions
    CHECK(!GS::Contains(kLayout, 0, 8));
    CHECK(!GS::Contains(kLayout, 0x3ffffff8ull, 8));
    CHECK(!GS::Contains(kLayout, 0x7ffe0000ull, 8)); // the host hole: inside the bounding box, not guest memory
    CHECK(!GS::Contains(kLayout, 0x7ffe0008ull, 8));
    CHECK(!GS::Contains(kLayout, 0x7ffefff8ull, 8));
    CHECK(!GS::Contains(kLayout, 0x7ffdfffcull, 8)); // straddles the first region's end
    CHECK(!GS::Contains(kLayout, 0x7ffefffcull, 8)); // straddles the second region's start
    CHECK(GS::Contains(kLayout, 0x7ffdfff8ull, 8));
    CHECK(GS::Contains(kLayout, 0x7fff0000ull, 8));
    // size 0 counts as one byte
    CHECK(GS::Contains(kLayout, 0x40000000ull, 0));
    CHECK(!GS::Contains(kLayout, 0x7ffe0000ull, 0));
    CHECK(!GS::Contains(kLayout, GS::kLimit, 0));
    // no regions (memory manager not set up): nothing is guest memory
    CHECK(!GS::Contains({}, 0x40000000ull, 8));
    // a pure function: two "copies" with the same layout give the same answers
    const std::vector<GS::Interval> other = kLayout;
    uint64_t x = 0x9e3779b97f4a7c15ull;
    int same = 0;
    for (int i = 0; i < 100000; ++i) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        const uint64_t a = (i & 1) ? (x & 0xffffffffffull) : x;
        const uint64_t n = 1 + (x >> 60);
        same += GS::Contains(kLayout, a, n) == GS::Contains(other, a, n) ? 1 : 0;
    }
    CHECK(same == 100000);
}

// ---- fake guest memory: 8-byte words; reads like M0::ReadGuest (outside the guest space -> zero) ------------------

struct Guest {
    std::map<uint64_t, uint64_t> words;
    uint64_t outside = 0; // reads refused by the guest-space check
    uint64_t above = 0;   // reads that would have indexed past the backing table (the crash)

    uint64_t Read(uint64_t addr) {
        if (addr >= GS::kLimit) {
            ++above;
        }
        if (!GS::Contains(kLayout, addr, 8)) {
            ++outside;
            return 0;
        }
        auto it = words.find(addr);
        return it == words.end() ? 0 : it->second;
    }
};

constexpr uint64_t kEboot = 0x40000000ull;

static void SetupChain(Guest& g, uint64_t second_hop_value) {
    // eboot+0x7f1bd0 -> A; A+0xf0 -> B; B+0x10 -> <second_hop_value> ...
    const uint64_t a = 0x200000000ull, b = 0x200100000ull;
    g.words[kEboot + 0x7f1bd0] = a;
    g.words[a + 0xf0] = b;
    g.words[b + 0x10] = second_hop_value;
}

static void TestSynctestChain() {
    SR::Chain c;
    std::string err;
    CHECK(SR::ParseChain("eboot+0x7f1bd0->0xf0->0x10->0x10->0x188->0x80->0x30", &c, &err));
    for (int copy = 0; copy < 2; ++copy) {
        Guest g;
        SetupChain(g, kStale);
        auto mod = [](std::string_view m, uint64_t* base) {
            *base = kEboot;
            return m == "eboot";
        };
        auto rd = [&g](uint64_t addr, uint64_t* v) {
            *v = g.Read(addr);
            return true;
        };
        uint64_t out = 0;
        std::string why;
        CHECK(!SR::Resolve(c, mod, rd, &out, &why)); // stale hop: unresolved, not a crash
        CHECK(g.outside == 1);                       // the read at 0x10000000123 + 0x10 was refused
        CHECK(!why.empty());
    }
    // the last pointer read is garbage: the walk "resolves" without reading through it; the guest-space check (as in
    // Rewind::ResolveChain) refuses the result, so a require entry is not met and no region covers host memory
    {
        SR::Chain last;
        CHECK(SR::ParseChain("eboot+0x7f1bd0->0xf0->0x10->0x10", &last, &err));
        Guest g;
        SetupChain(g, kStale);
        uint64_t out = 0;
        std::string why;
        const bool walked = SR::Resolve(
            last, [](std::string_view, uint64_t* base) { *base = kEboot; return true; },
            [&g](uint64_t addr, uint64_t* v) { *v = g.Read(addr); return true; }, &out, &why);
        CHECK(walked && out == kStale + 0x10);
        CHECK(!GS::Contains(kLayout, out, 1));
    }
    // the same chain on live memory still resolves
    {
        Guest g;
        SetupChain(g, 0x200200000ull);
        g.words[0x200200000ull + 0x10] = 0x200300000ull;
        g.words[0x200300000ull + 0x188] = 0x200400000ull;
        g.words[0x200400000ull + 0x80] = 0x200500000ull;
        uint64_t out = 0;
        std::string why;
        CHECK(SR::Resolve(
            c, [](std::string_view, uint64_t* base) { *base = kEboot; return true; },
            [&g](uint64_t addr, uint64_t* v) { *v = g.Read(addr); return true; }, &out, &why));
        CHECK(out == 0x200500000ull + 0x30 && g.outside == 0);
    }
}

// The sync-check / fight-state item walk (Net::ResolveChain with a reader that refuses non-guest addresses, as
// Rewind FightRead and GameLink GuestRead now do): unresolved, so the item hashes to 0 on both copies.
static void TestSyncItemChain() {
    Net::Chain c;
    CHECK(Net::ParseChain("eboot+0x7f1bd0->0xf0->0x10->0x10->0x188->0x80->0x30", c));
    uint64_t hashes[2] = {1, 1};
    for (int copy = 0; copy < 2; ++copy) {
        Guest g;
        SetupChain(g, kStale);
        Net::GuestAccess ga;
        ga.module_base = [](const std::string&, uint64_t& base) {
            base = kEboot;
            return true;
        };
        ga.read = [&g](uint64_t addr, void* dst, size_t n) {
            if (!GS::Contains(kLayout, addr, n)) {
                ++g.outside;
                return false;
            }
            const uint64_t v = g.Read(addr);
            std::memcpy(dst, &v, n < 8 ? n : 8);
            return true;
        };
        uint64_t addr = 0;
        const bool ok = Net::ResolveChain(c, ga, addr);
        CHECK(!ok);
        CHECK(g.outside == 1 && g.above == 0); // refused before any read above the limit
        hashes[copy] = ok ? 1 : 0;             // FightHashes: an unresolved item hashes to 0
    }
    CHECK(hashes[0] == 0 && hashes[1] == 0);
}

int main() {
    TestContains();
    TestSynctestChain();
    TestSyncItemChain();
    std::printf("guest_space_test: %d checks, %d failed\n", checks, fails);
    return fails == 0 ? 0 : 1;
}
