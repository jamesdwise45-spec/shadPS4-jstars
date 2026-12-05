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
        r.applied = int(defs_.size());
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
        if (d.size == 0 || d.size > 8 || d.check_size < d.size || d.check_size > sizeof d.expected) {
            r.text = "refused: " + At(d) + " has a bad size";
            return r;
        }
        if (!d.confirmed && !allow_unconfirmed_) {
            ++r.skipped;
            skipped += (skipped.empty() ? "" : ", ") + std::string(d.name);
            continue;
        }
        uint8_t cur[16];
        if (!code.read(base + d.offset, cur, d.check_size)) {
            r.text = "refused: " + At(d) + " not readable";
            return r;
        }
        const bool tail_ok = std::memcmp(cur + d.size, d.expected + d.size, size_t(d.check_size - d.size)) == 0;
        if (tail_ok && std::memcmp(cur, d.expected, d.size) == 0) {
            todo.push_back(i);
        } else if (tail_ok && std::memcmp(cur, d.repl, d.size) == 0) {
            already.push_back(i);
        } else {
            r.text = "refused: " + At(d) + " reads " + Hex(cur, d.check_size) + ", expected " +
                     Hex(d.expected, d.check_size) + " (another game version or code changed); no patch written";
            return r;
        }
    }
    if (r.skipped != 0) {
        r.text = "refused: unconfirmed patch(es) " + skipped +
                 " (not yet proven at run time; JSTARS_NETPLAY_NATIVE_UNCONFIRMED=1 for a test run); no patch written";
        return r;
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
    written_ = done;
    applied_ = true;
    r.ok = true;
    r.applied = int(done.size() + already.size());
    r.text = std::to_string(done.size()) + " written, " + std::to_string(already.size()) + " already there";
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
    for (size_t i : written_) {
        const auto& d = defs_[i];
        uint8_t cur[16];
        if (code.read && code.read(base + d.offset, cur, d.size) && std::memcmp(cur, d.repl, d.size) == 0 &&
            code.write && code.write(base + d.offset, d.expected, d.size)) {
            ++r.applied;
        } else {
            left += (left.empty() ? "" : ", ") + At(d);
        }
    }
    written_.clear();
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

Result ArmWrites::Disarm(uint64_t sp_now, const CodeAccess& mem) {
    Result r;
    if (!armed_) {
        r.ok = true;
        r.text = "not armed";
        return r;
    }
    if (sp_now != sp_) {
        // the share pad was freed or replaced since the arm: its memory is not ours to write
        armed_ = false;
        sp_ = 0;
        old_.clear();
        r.ok = true;
        r.text = "share pad gone (nothing written back)";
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

Result Takeover::Arm(bool mode_ok, uint64_t eboot, uint64_t sp, const CodeAccess& code, const CodeAccess& data) {
    Result r;
    if (Armed()) {
        r.ok = true;
        r.text = "already armed";
        return r;
    }
    if (!mode_ok) {
        r.text = "refused: the online mode object is not there (vptr)";
        return r;
    }
    const Result p = patches_.Apply(eboot, code);
    if (!p.ok) {
        r.text = "patches " + p.text;
        return r;
    }
    const Result w = words_.Arm(sp, data);
    if (!w.ok) {
        const Result back = patches_.Revert(eboot, code);
        r.text = "share pad " + w.text + "; patches taken back (" + back.text + ")";
        return r;
    }
    r.ok = true;
    r.applied = p.applied + w.applied;
    r.text = "patches " + p.text + "; share pad " + w.text;
    return r;
}

Result Takeover::Disarm(uint64_t eboot, uint64_t sp_now, const CodeAccess& code, const CodeAccess& data) {
    const Result w = words_.Disarm(sp_now, data);
    const Result p = patches_.Revert(eboot, code);
    Result r;
    r.ok = w.ok && p.ok;
    r.applied = w.applied + p.applied;
    r.text = "patches " + p.text + "; share pad " + w.text;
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
