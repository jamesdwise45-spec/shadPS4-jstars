// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// fixed_layout_test.cpp -- the netplay fixed guest layout (fixed_layout.h): when it is on, how free host regions are
// clipped to the floor, and the layout digest. Two scans that differ only below the floor give the same layout.

#include <cstdint>
#include <vector>

#include "jstars/net/fixed_layout.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;

namespace {

// The scan in address_space.cpp, reduced: free regions (base, size) -> guest regions.
std::vector<FixedLayout::Region> Scan(const std::vector<FixedLayout::Region>& free_regions, const FixedLayout::Options& o) {
    std::vector<FixedLayout::Region> out;
    for (auto r : free_regions) {
        if (r.size <= 0x1000000) {
            continue;
        }
        if (o.on && !FixedLayout::Clip(o.floor, 0x10000, 0x1000000, r.base, r.size)) {
            continue;
        }
        out.push_back(r);
    }
    return out;
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);

    { // switch
        CHECK(!FixedLayout::Parse(nullptr, nullptr, nullptr).on, "no netplay: off");
        CHECK(!FixedLayout::Parse("0", nullptr, nullptr).on, "JSTARS_NETPLAY=0: off");
        const auto h = FixedLayout::Parse("host", nullptr, nullptr);
        CHECK(h.on && h.floor == FixedLayout::kDefaultFloor, "host: on at the default floor");
        CHECK(FixedLayout::Parse("join:ABC", nullptr, nullptr).on, "joiner: on");
        CHECK(!FixedLayout::Parse("host", "0", nullptr).on, "JSTARS_NETPLAY_FIXED_LAYOUT=0: off");
        CHECK(FixedLayout::Parse(nullptr, "1", nullptr).on, "JSTARS_NETPLAY_FIXED_LAYOUT=1 without netplay: on");
        CHECK(FixedLayout::Parse("host", nullptr, "0x20000000").floor == 0x20000000, "hex floor");
        CHECK(FixedLayout::Parse("host", nullptr, "268435456").floor == 0x10000000, "decimal floor");
        CHECK(FixedLayout::Parse("host", nullptr, "0x10").floor == FixedLayout::kMinFloor, "floor clamped up");
        CHECK(FixedLayout::Parse("host", nullptr, "0xFFFFFFFFFF").floor == FixedLayout::kMaxFloor,
              "floor clamped down");
        CHECK(FixedLayout::Parse("host", nullptr, "junk").floor == FixedLayout::kDefaultFloor, "junk floor ignored");
    }
    { // clip
        uint64_t b = 0x10000000, s = 0x80000000; // 256 MiB .. 2.25 GiB
        CHECK(FixedLayout::Clip(0x40000000, 0x10000, 0x1000000, b, s) && b == 0x40000000 && s == 0x50000000,
              "straddling region starts at the floor (%llx +%llx)", (unsigned long long)b, (unsigned long long)s);
        b = 0x1000000;
        s = 0x2000000;
        CHECK(!FixedLayout::Clip(0x40000000, 0x10000, 0x1000000, b, s), "region below the floor dropped");
        b = 0x3F800000;
        s = 0x1000000; // ends 0x40800000: 8 MiB left above the floor, under the minimum
        CHECK(!FixedLayout::Clip(0x40000000, 0x10000, 0x1000000, b, s), "too little left above the floor");
        b = 0x50000000;
        s = 0x20000000;
        CHECK(FixedLayout::Clip(0x40000000, 0x10000, 0x1000000, b, s) && b == 0x50000000 && s == 0x20000000,
              "region above the floor unchanged");
        b = 0x3FFF8000;
        s = 0x10000000;
        CHECK(FixedLayout::Clip(0x40000001, 0x10000, 0x1000000, b, s) && b == 0x40010000,
              "start aligned up to the granularity (%llx)", (unsigned long long)b);
        b = ~0ull - 10;
        s = 100;
        CHECK(!FixedLayout::Clip(0x40000000, 0x10000, 0x1000000, b, s), "wrapping region dropped");
    }
    { // two processes: different host allocations below 1 GiB, same free space above -> same layout
        const std::vector<FixedLayout::Region> host = {
            {0xb360000, 0x7ff00000 - 0xb360000}, {0x80000000, 0x700000000}, {0x7FFFFC000, 0x7C0004000}};
        const std::vector<FixedLayout::Region> join = {
            {0x2000000, 0x1000000}, {0xb580000, 0x7ff00000 - 0xb580000}, {0x80000000, 0x700000000},
            {0x7FFFFC000, 0x7C0004000}};
        const auto on = FixedLayout::Parse("host", nullptr, nullptr);
        const auto off = FixedLayout::Parse(nullptr, nullptr, nullptr);
        const auto lh = Scan(host, on), lj = Scan(join, on);
        CHECK(!lh.empty() && lh.front().base == 0x40000000, "first guest region at the floor");
        CHECK(FixedLayout::Digest(lh) == FixedLayout::Digest(lj), "same layout digest with the fixed layout");
        CHECK(FixedLayout::Digest(Scan(host, off)) != FixedLayout::Digest(Scan(join, off)),
              "different digests without it (the 0xb360000 / 0xb580000 case)");
        std::vector<FixedLayout::Region> swapped = lh;
        std::swap(swapped[0], swapped[1]);
        CHECK(FixedLayout::Digest(swapped) != FixedLayout::Digest(lh), "digest is order-sensitive");
    }
    return Check::Finish("fixed_layout_test");
}
