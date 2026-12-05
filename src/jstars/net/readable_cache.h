// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// readable_cache.h -- which host ranges are readable, remembered across frames (netplay's guest reads).
//
// The netplay boundary reads guest memory through host addresses (guest address == host address) and must not touch
// a range that is not committed or is guard / no-access. VirtualQuery answers that, but it is slow over the emulator's
// huge reservation (hundreds of microseconds a call here). Each reader used to keep its own list of readable ranges
// and drop it every frame or every batch, so every boundary paid the queries again: pause gate, native glue, fight
// hashes and the ownership probe together cost 6-8 ms of each 16.7 ms frame (ONLINE_PERF_PROFILE.md).
//
// This cache keeps the ranges across frames and drops an entry when MapEpoch (resim/map_epoch.h) says the bytes may
// have become unreadable since the query: every guest unmap and every protect that removes read access stamps the
// 2 MB blocks it touches before the change (core/memory/address_space.cpp). It is the rule fighter_reader.h already
// uses. An entry's answer is therefore the answer a fresh VirtualQuery would give; the readers' results (and the
// cross-PC fight hashes) are unchanged. Main thread only (thread_local).
//
// JSTARS_NETPLAY_READ_CACHE=0: off; every lookup queries (the readers' own per-frame caches still apply).
#pragma once

#include <cstdlib>
#include <vector>

#include "common/types.h"
#include "jstars/net/perf_steps.h"
#include "jstars/resim/map_epoch.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace JStars::Net::ReadableCache {

inline bool On() {
    static const bool on = [] {
        const char* v = std::getenv("JSTARS_NETPLAY_READ_CACHE");
        return v == nullptr || *v == '\0' || *v != '0';
    }();
    return on;
}

#ifdef _WIN32
/// VirtualQuery, timed under JSTARS_NETPLAY_PERF_STEPS ("vquery").
inline SIZE_T Query(u64 addr, MEMORY_BASIC_INFORMATION* mbi) {
    const PerfSteps::Scope ps(PerfSteps::kVQuery);
    return VirtualQuery(reinterpret_cast<LPCVOID>(addr), mbi, sizeof *mbi);
}

/// Committed and not guard / no-access (p == 0 counts as no access).
inline bool Usable(const MEMORY_BASIC_INFORMATION& mbi) {
    return mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0 && (mbi.Protect & 0xFF) != 0;
}

struct Range {
    u64 lo, hi, tick; // tick: MapEpoch::Now() before the query
};

inline std::vector<Range>& Ranges() {
    thread_local std::vector<Range> ranges;
    return ranges;
}

/// [addr, addr + n) lies in one readable range (one VirtualQuery region). False: not readable, or it spans regions
/// (the caller's slower path decides). Cached while On().
inline bool Readable(u64 addr, u64 n) {
    auto& ranges = Ranges();
    if (On()) {
        for (size_t i = 0; i < ranges.size(); ++i) {
            const Range& r = ranges[i];
            if (addr >= r.lo && addr + n <= r.hi) {
                if (MapEpoch::LastChange(addr, n) > r.tick) {
                    ranges.erase(ranges.begin() + std::ptrdiff_t(i)); // unmapped / protected since: ask again
                    break;
                }
                return true;
            }
        }
    }
    const u64 tick = MapEpoch::Now();
    MEMORY_BASIC_INFORMATION mbi{};
    if (Query(addr, &mbi) == 0 || !Usable(mbi)) {
        return false;
    }
    const u64 lo = reinterpret_cast<u64>(mbi.BaseAddress);
    const u64 hi = lo + mbi.RegionSize;
    if (addr + n > hi) {
        return false;
    }
    if (On()) {
        if (ranges.size() >= 256) {
            ranges.erase(ranges.begin());
        }
        ranges.push_back({lo, hi, tick});
    }
    return true;
}

/// A read through a cached range failed (unmapped in between): forget everything.
inline void Forget() {
    Ranges().clear();
}
#endif

} // namespace JStars::Net::ReadableCache
