// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "host_effects.h"

#include <utility>
#include <vector>

namespace JStars::Net::HostEffects {

void Deferred::Put(uint64_t key, std::function<void()> fn) {
    std::lock_guard lk(m_);
    ++held_;
    auto [it, inserted] = pending_.try_emplace(key, std::move(fn));
    if (!inserted) {
        ++replaced_;
        it->second = std::move(fn);
    }
}

size_t Deferred::Flush() {
    std::vector<std::function<void()>> run;
    {
        std::lock_guard lk(m_);
        if (pending_.empty()) {
            return 0;
        }
        run.reserve(pending_.size());
        for (auto& [k, fn] : pending_) {
            run.push_back(std::move(fn));
        }
        pending_.clear();
        ran_ += run.size();
    }
    for (auto& fn : run) {
        if (fn) {
            fn();
        }
    }
    return run.size();
}

size_t Deferred::Discard() {
    std::lock_guard lk(m_);
    const size_t n = pending_.size();
    pending_.clear();
    discarded_ += n;
    return n;
}

size_t Deferred::Pending() const {
    std::lock_guard lk(m_);
    return pending_.size();
}

uint64_t Deferred::Held() const {
    std::lock_guard lk(m_);
    return held_;
}

uint64_t Deferred::Replaced() const {
    std::lock_guard lk(m_);
    return replaced_;
}

uint64_t Deferred::Ran() const {
    std::lock_guard lk(m_);
    return ran_;
}

Deferred& Global() {
    static Deferred d;
    return d;
}

uint64_t Deferred::Discarded() const {
    std::lock_guard lk(m_);
    return discarded_;
}

} // namespace JStars::Net::HostEffects
