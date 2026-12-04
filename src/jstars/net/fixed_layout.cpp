// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "fixed_layout.h"

#include <algorithm>
#include <cstdlib>
#include <string_view>

namespace JStars::Net::FixedLayout {

Options Parse(const char* netplay, const char* fixed_layout, const char* floor) {
    Options o;
    const bool netplay_on = netplay != nullptr && *netplay != '\0' && std::string_view(netplay) != "0";
    const bool forced_off = fixed_layout != nullptr && fixed_layout[0] == '0';
    const bool forced_on = fixed_layout != nullptr && fixed_layout[0] == '1';
    o.on = !forced_off && (netplay_on || forced_on);
    if (!o.on) {
        return o;
    }
    o.floor = kDefaultFloor;
    if (floor != nullptr && *floor != '\0') {
        char* end = nullptr;
        const unsigned long long v = std::strtoull(floor, &end, 0);
        if (end != floor) {
            o.floor = std::clamp<uint64_t>(v, kMinFloor, kMaxFloor);
        }
    }
    return o;
}

Options FromEnv() {
    return Parse(std::getenv("JSTARS_NETPLAY"), std::getenv("JSTARS_NETPLAY_FIXED_LAYOUT"),
                 std::getenv("JSTARS_NETPLAY_LAYOUT_FLOOR"));
}

bool Clip(uint64_t floor, uint64_t align, uint64_t min_size, uint64_t& base, uint64_t& size) {
    if (align == 0 || (align & (align - 1)) != 0) {
        align = 1;
    }
    const uint64_t end = base + size;
    if (end < base || end <= floor) {
        return false;
    }
    if (base < floor) {
        const uint64_t start = (floor + align - 1) & ~(align - 1);
        if (start >= end) {
            return false;
        }
        base = start;
        size = end - start;
    }
    return size > min_size;
}

uint64_t Digest(std::span<const Region> regions) {
    uint64_t h = 0xcbf29ce484222325ull;
    const auto mix = [&h](uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            h = (h ^ ((v >> (i * 8)) & 0xFF)) * 0x100000001b3ull;
        }
    };
    for (const Region& r : regions) {
        mix(r.base);
        mix(r.size);
    }
    return h;
}

} // namespace JStars::Net::FixedLayout
