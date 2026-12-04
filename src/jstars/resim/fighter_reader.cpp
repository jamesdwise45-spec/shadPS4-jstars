// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/resim/fighter_reader.h"

#include <cstring>

namespace JStars::Resim::FighterReader {

Reader::Reader(const std::vector<Net::SyncItem>& items, const Hooks& hooks) : hooks_(hooks) {
    for (int i = 0; i < kFighters; ++i) {
        const std::string tf = "tf" + std::to_string(i), st = "st" + std::to_string(i);
        // Same item the by-name lookup used: the last one with that name.
        for (const auto& it : items) {
            if (it.name == tf) {
                tf_[i].ok = Net::ParseChain(it.chain, tf_[i].chain);
            } else if (it.name == st) {
                st_[i].ok = Net::ParseChain(it.chain, st_[i].chain);
            }
        }
    }
    readable_.reserve(64);
}

bool Reader::Has(int i) const {
    return i >= 0 && i < kFighters && tf_[i].ok && st_[i].ok;
}

bool Reader::ReadMem(uint64_t addr, void* dst, size_t n) {
    if (addr == 0 || addr + n < addr) {
        return false;
    }
    if (hooks_.query != nullptr) {
        bool known = false;
        for (size_t i = 0; i < readable_.size(); ++i) {
            const Range& r = readable_[i];
            if (addr >= r.lo && addr + n <= r.hi) {
                if (hooks_.last_change != nullptr && hooks_.last_change(addr, n) > r.tick) {
                    readable_.erase(readable_.begin() + std::ptrdiff_t(i)); // unmapped / protected since: ask again
                    break;
                }
                known = true;
                break;
            }
        }
        if (!known) {
            uint64_t lo = 0, hi = 0;
            // Tick before the query: a change that starts after it is newer, so the entry goes stale for those bytes.
            // (A change already under way during the query is the same window the uncached path had between its
            // VirtualQuery and the read.)
            const uint64_t tick = hooks_.now != nullptr ? hooks_.now() : 0;
            ++queries_;
            if (!hooks_.query(addr, &lo, &hi) || addr + n > hi) {
                return false;
            }
            if (readable_.size() >= 64) {
                readable_.erase(readable_.begin());
            }
            readable_.push_back({lo, hi, tick});
        }
    }
    std::memcpy(dst, reinterpret_cast<const void*>(addr), n);
    return true;
}

bool Reader::ModuleBase(const std::string& module, uint64_t* base) {
    for (const auto& [name, b] : modules_) {
        if (name == module) {
            *base = b;
            return true;
        }
    }
    if (hooks_.module_base == nullptr || !hooks_.module_base(module, base)) {
        return false; // not loaded yet: ask again next time
    }
    modules_.push_back({module, *base});
    return true;
}

// Net::ResolveChain without std::function: a hop reading a null pointer fails.
bool Reader::Resolve(const Item& it, uint64_t* addr) {
    if (!it.ok) {
        return false;
    }
    uint64_t a = it.chain.base;
    if (!it.chain.module.empty()) {
        uint64_t b = 0;
        if (!ModuleBase(it.chain.module, &b)) {
            return false;
        }
        a = b + it.chain.base;
    }
    for (const uint64_t off : it.chain.offsets) {
        uint64_t ptr = 0;
        if (!ReadMem(a, &ptr, sizeof ptr) || ptr == 0) {
            return false;
        }
        a = ptr + off;
    }
    *addr = a;
    return true;
}

bool Reader::Read(int i, Fields* out) {
    if (i < 0 || i >= kFighters) {
        return false;
    }
    uint64_t ta = 0, sa = 0;
    if (!Resolve(tf_[i], &ta) || !Resolve(st_[i], &sa)) {
        return false;
    }
    // Item tf<i> starts at transform +0x58 (position +0x90 -> +0x38, velocity +0xb0 -> +0x58); item st<i> at status
    // +0x58 (animation time +0xfc -> +0xa4, state id +0x110 -> +0xb8).
    return ReadMem(ta + 0x38, out->pos, sizeof out->pos) && ReadMem(ta + 0x58, out->vel, sizeof out->vel) &&
           ReadMem(sa + 0xa4, &out->anim_t, sizeof out->anim_t) && ReadMem(sa + 0xb8, &out->state, sizeof out->state);
}

} // namespace JStars::Resim::FighterReader
