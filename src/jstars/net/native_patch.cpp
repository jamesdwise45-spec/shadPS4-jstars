// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_patch.cpp -- see native_patch.h. Ported in part from the owner's earlier project (jsp_net_native_fight's
// guarded patch table and its "every original must read back" support check).

#include "jstars/net/native_patch.h"

#include <cstdio>
#include <cstring>
#include <utility>

namespace JStars::Net::NativePatch {

std::string Hex(const uint8_t* p, size_t n) {
    std::string t;
    char b[4];
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(b, sizeof b, i ? " %02x" : "%02x", p[i]);
        t += b;
    }
    return t;
}

namespace {
std::string At(const NativeAddr::PatchDef& d) {
    char b[32];
    std::snprintf(b, sizeof b, "eboot+%#llx", static_cast<unsigned long long>(d.offset));
    return std::string(d.name) + " (" + b + ")";
}
} // namespace

Table::Table(std::span<const NativeAddr::PatchDef> defs, bool allow_unconfirmed)
    : defs_(defs.begin(), defs.end()), allow_unconfirmed_(allow_unconfirmed) {}

Result Table::Apply(uint64_t base, const CodeAccess& code) {
    Result r;
    if (applied_) {
        r.ok = true;
        r.applied = int(live_.size());
        r.text = "already applied";
        return r;
    }
    if (base == 0 || !code.read || !code.write) {
        r.text = "refused: no eboot base or no code access";
        return r;
    }
    std::vector<size_t> todo, already;
    std::string skipped;
    // 1. check every patch before anything is written
    for (size_t i = 0; i < defs_.size(); ++i) {
        const auto& d = defs_[i];
        if (d.size == 0 || d.size > sizeof d.expected) {
            r.text = "refused: " + At(d) + " has a bad size";
            return r;
        }
        if (!d.confirmed && !allow_unconfirmed_) {
            ++r.skipped;
            skipped += (skipped.empty() ? "" : ", ") + std::string(d.name);
            continue;
        }
        uint8_t cur[16];
        if (!code.read(base + d.offset, cur, d.size)) {
            r.text = "refused: " + At(d) + " not readable";
            return r;
        }
        if (std::memcmp(cur, d.expected, d.size) == 0) {
            todo.push_back(i);
        } else if (std::memcmp(cur, d.repl, d.size) == 0) {
            already.push_back(i);
        } else {
            r.text = "refused: " + At(d) + " reads " + Hex(cur, d.size) + ", expected " + Hex(d.expected, d.size) +
                     " (another game version or code changed); no patch written";
            return r;
        }
    }
    // 2. write; a failed write takes back the ones done
    std::vector<size_t> done;
    for (size_t i : todo) {
        const auto& d = defs_[i];
        if (!code.write(base + d.offset, d.repl, d.size)) {
            for (size_t j : done)
                code.write(base + defs_[j].offset, defs_[j].expected, defs_[j].size);
            r.text = "refused: writing " + At(d) + " failed; " + std::to_string(done.size()) + " taken back";
            return r;
        }
        done.push_back(i);
    }
    live_ = done;
    live_.insert(live_.end(), already.begin(), already.end());
    applied_ = true;
    r.ok = true;
    r.applied = int(live_.size());
    r.text = std::to_string(done.size()) + " written, " + std::to_string(already.size()) + " already there, " +
             std::to_string(r.skipped) + " skipped" + (skipped.empty() ? "" : " (unconfirmed: " + skipped + ")");
    return r;
}

Result Table::Revert(uint64_t base, const CodeAccess& code) {
    Result r;
    if (!applied_) {
        r.ok = true;
        r.text = "nothing applied";
        return r;
    }
    std::string left;
    for (size_t i : live_) {
        const auto& d = defs_[i];
        uint8_t cur[16];
        if (code.read && code.read(base + d.offset, cur, d.size) && std::memcmp(cur, d.repl, d.size) == 0 &&
            code.write && code.write(base + d.offset, d.expected, d.size)) {
            ++r.applied;
        } else {
            left += (left.empty() ? "" : ", ") + At(d);
        }
    }
    live_.clear();
    applied_ = false;
    r.ok = left.empty();
    r.text = std::to_string(r.applied) + " reverted" + (left.empty() ? "" : "; NOT reverted (changed since): " + left);
    return r;
}

ArmWrites::ArmWrites(std::span<const NativeAddr::WordWrite> words) : words_(words.begin(), words.end()) {}

Result ArmWrites::Arm(uint64_t sp, const CodeAccess& mem) {
    Result r;
    if (armed_) {
        r.ok = true;
        r.applied = int(words_.size());
        r.text = "already armed";
        return r;
    }
    if (sp == 0 || !mem.read || !mem.write) {
        r.text = "refused: no share pad";
        return r;
    }
    std::vector<uint32_t> old(words_.size());
    for (size_t i = 0; i < words_.size(); ++i) {
        if (!mem.read(sp + words_[i].offset, &old[i], 4)) {
            r.text = std::string("refused: share pad word ") + words_[i].name + " not readable";
            return r;
        }
    }
    for (size_t i = 0; i < words_.size(); ++i) {
        if (!mem.write(sp + words_[i].offset, &words_[i].value, 4)) {
            for (size_t j = 0; j < i; ++j)
                mem.write(sp + words_[j].offset, &old[j], 4);
            r.text = std::string("refused: writing share pad word ") + words_[i].name + " failed";
            return r;
        }
    }
    old_ = std::move(old);
    sp_ = sp;
    armed_ = true;
    r.ok = true;
    r.applied = int(words_.size());
    std::string vals;
    for (size_t i = 0; i < words_.size(); ++i)
        vals += (i ? ", " : "") + std::string(words_[i].name) + " " + std::to_string(old_[i]) + " -> " +
                std::to_string(words_[i].value);
    r.text = "armed: " + vals;
    return r;
}

Result ArmWrites::Disarm(const CodeAccess& mem) {
    Result r;
    if (!armed_) {
        r.ok = true;
        r.text = "not armed";
        return r;
    }
    std::string left;
    for (size_t i = 0; i < words_.size(); ++i) {
        uint32_t cur = 0;
        if (mem.read && mem.read(sp_ + words_[i].offset, &cur, 4) && cur == words_[i].value && mem.write &&
            mem.write(sp_ + words_[i].offset, &old_[i], 4)) {
            ++r.applied;
        } else {
            left += (left.empty() ? "" : ", ") + std::string(words_[i].name);
        }
    }
    armed_ = false;
    sp_ = 0;
    old_.clear();
    r.ok = left.empty();
    r.text = std::to_string(r.applied) + " words restored" + (left.empty() ? "" : "; left as the game set them: " + left);
    return r;
}

Gate::Action Gate::Step(bool want, bool applied) {
    if (!want) {
        refused_ = false;
        return applied ? Action::Revert : Action::None;
    }
    if (applied || refused_)
        return Action::None;
    return Action::Apply;
}

} // namespace JStars::Net::NativePatch
