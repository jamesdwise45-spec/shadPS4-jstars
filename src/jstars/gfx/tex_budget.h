// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// tex_budget.h -- VRAM ledger for resident replacements: bytes in use against a limit, least-recently-used order, and
// the choice of what to evict. An entry may only be evicted once the GPU has finished every submission that used it
// (the caller supplies that test) and it has been idle for a minimum number of ticks. All operations are O(1) except
// PickVictims, which walks from the cold end and stops as soon as enough bytes are found.
#pragma once

#include <cstdint>
#include <functional>
#include <list>
#include <unordered_map>
#include <vector>

namespace JStars::Gfx {

class Budget {
public:
    explicit Budget(std::uint64_t limit_bytes) : limit_{limit_bytes} {}

    bool Fits(std::uint64_t bytes) const {
        return bytes <= limit_ && used_ <= limit_ - bytes;
    }
    // Adds (or re-adds) an entry as most recently used.
    void Add(std::uint64_t key, std::uint64_t bytes, std::uint64_t tick);
    // Marks an entry used at `tick`. Returns false for an unknown key.
    bool Touch(std::uint64_t key, std::uint64_t tick);
    bool Remove(std::uint64_t key);
    bool Contains(std::uint64_t key) const {
        return map_.count(key) != 0;
    }

    // Keys to evict, coldest first, freeing at least `need_bytes` beyond the free space; empty if that is impossible
    // (nothing is evicted partially). An entry qualifies when is_done(last_tick) and now_tick - last_tick >= min_idle.
    std::vector<std::uint64_t> PickVictims(std::uint64_t need_bytes, std::uint64_t now_tick, std::uint64_t min_idle,
                                           const std::function<bool(std::uint64_t)>& is_done) const;

    std::uint64_t Used() const {
        return used_;
    }
    std::uint64_t Limit() const {
        return limit_;
    }
    std::size_t Count() const {
        return map_.size();
    }
    std::uint64_t Peak() const {
        return peak_;
    }

private:
    struct Node {
        std::uint64_t key;
        std::uint64_t bytes;
        std::uint64_t tick;
    };
    std::list<Node> lru_; // front = most recent
    std::unordered_map<std::uint64_t, std::list<Node>::iterator> map_;
    std::uint64_t limit_;
    std::uint64_t used_ = 0;
    std::uint64_t peak_ = 0;
};

} // namespace JStars::Gfx
