// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// fighter_reader.h -- cheap per-frame reads of the fighters' tf<i> / st<i> fight-state items for the latency probe.
// Pure logic (standard library + the chain code in jstars/net/state_sync), so a host test and bench can drive it
// with fake memory; the emulator hooks are in jstars/resim/rewind_common.cpp (ReadFighterProbe).
//
// What makes it cheap against resolving the items by name every call:
//   - the item list is scanned and every tf<i> / st<i> chain parsed once (constructor);
//   - a module base is looked up once and kept (modules do not move once loaded);
//   - readable host ranges (VirtualQuery results) are kept across calls and frames; an entry is not trusted for a
//     read once the bytes read were unmapped or lost read access since its query (jstars/resim/map_epoch.h).
// The values read and the success / failure of every read are the same as the uncached path.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "jstars/net/state_sync.h"

namespace JStars::Resim::FighterReader {

constexpr int kFighters = 9;

struct Fields {
    int32_t state = 0;
    float anim_t = 0;
    float pos[3]{};
    float vel[3]{};
};

struct Hooks {
    // Base of a loaded module; false while it is not loaded.
    bool (*module_base)(const std::string& module, uint64_t* base) = nullptr;
    // The readable host range around addr ([lo, hi): committed, no guard / no-access); false if addr is not readable.
    // nullptr: everything is readable (no check, as on non-Windows hosts).
    bool (*query)(uint64_t addr, uint64_t* lo, uint64_t* hi) = nullptr;
    // MapEpoch::Now / LastChange: the tick before a query, and the newest tick at which [addr, addr + n) may have
    // become unreadable. nullptr: ranges never go away.
    uint64_t (*now)() = nullptr;
    uint64_t (*last_change)(uint64_t addr, uint64_t n) = nullptr;
};

class Reader {
public:
    Reader(const std::vector<Net::SyncItem>& items, const Hooks& hooks);

    /// Fighter i's fields; false when an item does not resolve or a read fails (same as the uncached path).
    bool Read(int i, Fields* out);

    /// VirtualQuery-like calls made so far (bench / test).
    uint64_t Queries() const { return queries_; }
    /// True if fighter i has both items in the list.
    bool Has(int i) const;

private:
    struct Range {
        uint64_t lo, hi, tick; // tick: MapEpoch::Now() before the query
    };
    struct Item {
        bool ok = false;
        Net::Chain chain;
    };
    bool ReadMem(uint64_t addr, void* dst, size_t n);
    bool ModuleBase(const std::string& module, uint64_t* base);
    bool Resolve(const Item& it, uint64_t* addr);

    Hooks hooks_;
    Item tf_[kFighters], st_[kFighters];
    std::vector<Range> readable_;
    std::vector<std::pair<std::string, uint64_t>> modules_;
    uint64_t queries_ = 0;
};

} // namespace JStars::Resim::FighterReader
