// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// guest_space.h -- the pure "is this a guest address" test behind M0::InGuestSpace, header-only so the
// resim host tests use it without the emulator (resim/tests/guest_space_test.cpp).
//
// The guest address space is the list of regions the emulator reserved at start (vm_map's usable
// regions: two on Windows with the fixed netplay layout). It is NOT their bounding box: the host
// keeps what lies between them (on Windows the 64 KiB hole at 0x7ffe0000 is KUSER_SHARED_DATA, the
// host clock), and host memory differs between the two netplay copies. The backing page table
// covers 40 bits only; no PS4 pointer is valid above that, so anything above it is outside too.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace JStars::M0::GuestSpace {

/// Bits the backing page table covers (Core::AddressSpace::Traits::ADDRESS_SPACE_BITS).
constexpr uint64_t kLimit = uint64_t{1} << 40;

struct Interval {
    uint64_t lo = 0; // first byte
    uint64_t hi = 0; // one past the last byte
};

/// True when all of [addr, addr + size) lies inside one interval and below `limit`. A size of 0
/// counts as 1 byte: callers ask about a pointer before reading through it, and a zero-length
/// question must not pass for an address nothing could be read at.
inline bool Contains(const std::vector<Interval>& regions, uint64_t addr, uint64_t size,
                     uint64_t limit = kLimit) {
    if (size == 0) {
        size = 1;
    }
    const uint64_t end = addr + size;
    if (end < addr || end > limit) {
        return false;
    }
    for (const Interval& r : regions) {
        if (addr >= r.lo && end <= r.hi) {
            return true;
        }
    }
    return false;
}

} // namespace JStars::M0::GuestSpace
