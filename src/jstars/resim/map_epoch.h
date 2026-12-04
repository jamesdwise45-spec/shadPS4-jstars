// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// map_epoch.h -- when host memory that was readable may have stopped being readable: every guest unmap and every
// protect that removes read access (core/memory/address_space.cpp calls Bump() before the change) stamps the 2 MB
// blocks it covers with a new tick. A cache of readable ranges (jstars/resim/fighter_reader) remembers Now() from
// before its VirtualQuery and trusts the entry for a read while LastChange() of the bytes read is older. A protect
// somewhere else (GPU read watches, other heaps) does not drop the cache.
#pragma once

#include <atomic>
#include <cstdint>

namespace JStars::MapEpoch {

constexpr int kShift = 21;           // 2 MB blocks
constexpr uint64_t kBlocks = 4096;   // wraps every 8 GB (aliasing only makes an entry stale early)

inline std::atomic<uint64_t> g_clock{1};
inline std::atomic<uint64_t> g_stamp[kBlocks];

inline uint64_t Now() {
    return g_clock.load(std::memory_order_acquire);
}

/// [addr, addr + size) may stop being readable.
inline void Bump(uint64_t addr, uint64_t size) {
    if (size == 0) {
        return;
    }
    const uint64_t t = g_clock.fetch_add(1, std::memory_order_acq_rel) + 1;
    const uint64_t first = addr >> kShift, last = (addr + size - 1) >> kShift;
    const auto stamp = [t](std::atomic<uint64_t>& s) {
        uint64_t cur = s.load(std::memory_order_relaxed);
        while (cur < t && !s.compare_exchange_weak(cur, t, std::memory_order_acq_rel)) {
        }
    };
    if (last < first || last - first >= kBlocks) {
        for (auto& s : g_stamp) {
            stamp(s);
        }
        return;
    }
    for (uint64_t b = first; b <= last; ++b) {
        stamp(g_stamp[b % kBlocks]);
    }
}

/// Tick of the newest Bump() that touched [addr, addr + n) (0: never).
inline uint64_t LastChange(uint64_t addr, uint64_t n) {
    if (n == 0) {
        return 0;
    }
    const uint64_t first = addr >> kShift, last = (addr + n - 1) >> kShift;
    uint64_t t = 0;
    for (uint64_t b = first; b <= last && b - first < kBlocks; ++b) {
        const uint64_t s = g_stamp[b % kBlocks].load(std::memory_order_acquire);
        t = s > t ? s : t;
    }
    return t;
}

} // namespace JStars::MapEpoch
