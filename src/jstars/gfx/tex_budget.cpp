// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/gfx/tex_budget.h"

#include <algorithm>

namespace JStars::Gfx {

void Budget::Add(std::uint64_t key, std::uint64_t bytes, std::uint64_t tick) {
    Remove(key);
    lru_.push_front(Node{key, bytes, tick});
    map_[key] = lru_.begin();
    used_ += bytes;
    peak_ = std::max(peak_, used_);
}

bool Budget::Touch(std::uint64_t key, std::uint64_t tick) {
    const auto it = map_.find(key);
    if (it == map_.end()) {
        return false;
    }
    auto node = it->second;
    if (node->tick != tick) {
        node->tick = tick;
        if (node != lru_.begin()) {
            lru_.splice(lru_.begin(), lru_, node);
        }
    }
    return true;
}

bool Budget::Remove(std::uint64_t key) {
    const auto it = map_.find(key);
    if (it == map_.end()) {
        return false;
    }
    used_ -= it->second->bytes;
    lru_.erase(it->second);
    map_.erase(it);
    return true;
}

std::vector<std::uint64_t> Budget::PickVictims(std::uint64_t need_bytes, std::uint64_t now_tick,
                                               std::uint64_t min_idle,
                                               const std::function<bool(std::uint64_t)>& is_done) const {
    std::vector<std::uint64_t> out;
    if (need_bytes > limit_) {
        return out;
    }
    const std::uint64_t free_bytes = limit_ - std::min(used_, limit_);
    if (need_bytes <= free_bytes) {
        return out;
    }
    std::uint64_t to_free = need_bytes - free_bytes;
    std::uint64_t freed = 0;
    for (auto it = lru_.rbegin(); it != lru_.rend() && freed < to_free; ++it) {
        const bool idle = now_tick >= it->tick && now_tick - it->tick >= min_idle;
        if (!idle || (is_done && !is_done(it->tick))) {
            continue;
        }
        out.push_back(it->key);
        freed += it->bytes;
    }
    if (freed < to_free) {
        out.clear();
    }
    return out;
}

} // namespace JStars::Gfx
