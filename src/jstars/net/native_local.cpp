// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_local.cpp -- see native_local.h.

#include "jstars/net/native_local.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <utility>

namespace JStars::Net::NativeLocal {

const char* ToString(Mode m) {
    return m == Mode::Keep ? "keep" : "save-local";
}

bool RangeSet::Add(Range r, std::string* err) {
    if (r.size == 0 || r.addr + r.size < r.addr) {
        if (err)
            *err = "local range " + r.name + ": empty or wraps";
        return false;
    }
    ranges_.push_back(std::move(r));
    return true;
}

bool RangeSet::Finalize(std::string* err) {
    std::sort(ranges_.begin(), ranges_.end(), [](const Range& a, const Range& b) { return a.addr < b.addr; });
    std::vector<Range> out;
    for (auto& r : ranges_) {
        if (!out.empty() && r.addr <= out.back().addr + out.back().size) {
            Range& b = out.back();
            const bool overlap = r.addr < b.addr + b.size;
            if (b.mode != r.mode) {
                if (overlap) {
                    if (err)
                        *err = "local ranges " + b.name + " and " + r.name + " overlap with different modes";
                    return false;
                }
            } else {
                b.size = std::max(b.addr + b.size, r.addr + r.size) - b.addr;
                if (b.name != r.name)
                    b.name += "+" + r.name;
                continue;
            }
        }
        out.push_back(std::move(r));
    }
    ranges_ = std::move(out);
    return true;
}

uint64_t RangeSet::Mask(uint64_t addr, uint8_t* buf, uint64_t n) const {
    uint64_t masked = 0;
    if (n == 0 || buf == nullptr)
        return 0;
    const uint64_t end = addr + n;
    for (const Range& r : ranges_) {
        const uint64_t lo = std::max(addr, r.addr);
        const uint64_t hi = std::min(end, r.addr + r.size);
        if (lo < hi) {
            std::memset(buf + (lo - addr), 0, size_t(hi - lo));
            masked += hi - lo;
        }
    }
    return masked;
}

bool RangeSet::Overlaps(uint64_t addr, uint64_t n) const {
    for (const Range& r : ranges_)
        if (addr < r.addr + r.size && r.addr < addr + n)
            return true;
    return false;
}

uint64_t RangeSet::Bytes(Mode m) const {
    uint64_t b = 0;
    for (const Range& r : ranges_)
        if (r.mode == m)
            b += r.size;
    return b;
}

std::string RangeSet::Describe() const {
    std::string t;
    for (const Range& r : ranges_) {
        char buf[64];
        std::snprintf(buf, sizeof buf, "@%#llx+%llu", static_cast<unsigned long long>(r.addr),
                      static_cast<unsigned long long>(r.size));
        if (!t.empty())
            t += ", ";
        t += r.name + buf + " (" + ToString(r.mode) + ")";
    }
    return t.empty() ? std::string("none") : t;
}

bool MaskedRead(const RangeSet& set, const ReadFn& read, uint64_t addr, void* dst, size_t n) {
    if (!read || !read(addr, dst, n))
        return false;
    set.Mask(addr, static_cast<uint8_t*>(dst), n);
    return true;
}

bool PreservingWrite(const RangeSet& set, const ReadFn& read, const WriteFn& write, uint64_t addr, const void* src,
                     size_t n) {
    if (!write)
        return false;
    if (!set.Overlaps(addr, n))
        return write(addr, src, n);
    std::vector<uint8_t> buf(static_cast<const uint8_t*>(src), static_cast<const uint8_t*>(src) + n);
    const uint64_t end = addr + n;
    for (const Range& r : set.Ranges()) {
        const uint64_t lo = std::max(addr, r.addr);
        const uint64_t hi = std::min(end, r.addr + r.size);
        if (lo < hi && (!read || !read(lo, buf.data() + (lo - addr), size_t(hi - lo))))
            return false; // cannot keep the live value: write nothing
    }
    return write(addr, buf.data(), n);
}

bool Store::Save(int32_t frame, const RangeSet& set, const ReadFn& read) {
    Saved s;
    s.frame = frame;
    s.bytes.resize(size_t(set.Bytes(Mode::SaveLocal)));
    size_t at = 0;
    for (const Range& r : set.Ranges()) {
        if (r.mode != Mode::SaveLocal)
            continue;
        if (!read || !read(r.addr, s.bytes.data() + at, size_t(r.size)))
            return false;
        at += size_t(r.size);
    }
    DropAfter(frame - 1); // only once the copy succeeded
    frames_.push_back(std::move(s));
    return true;
}

bool Store::Restore(int32_t frame, const RangeSet& set, const WriteFn& write) const {
    const Saved* s = nullptr;
    for (const auto& x : frames_)
        if (x.frame == frame)
            s = &x;
    if (s == nullptr || s->bytes.size() != set.Bytes(Mode::SaveLocal))
        return false;
    size_t at = 0;
    bool ok = true;
    for (const Range& r : set.Ranges()) {
        if (r.mode != Mode::SaveLocal)
            continue;
        ok = write && write(r.addr, s->bytes.data() + at, size_t(r.size)) && ok;
        at += size_t(r.size);
    }
    return ok;
}

bool Store::Has(int32_t frame) const {
    for (const auto& x : frames_)
        if (x.frame == frame)
            return true;
    return false;
}

void Store::DiscardBefore(int32_t frame) {
    while (!frames_.empty() && frames_.front().frame < frame)
        frames_.pop_front();
}

void Store::DropAfter(int32_t frame) {
    while (!frames_.empty() && frames_.back().frame > frame)
        frames_.pop_back();
}

namespace {
std::mutex g_mu;
std::shared_ptr<const RangeSet>& Slot() {
    static std::shared_ptr<const RangeSet> s = std::make_shared<const RangeSet>();
    return s;
}
} // namespace

std::shared_ptr<const RangeSet> Current() {
    std::lock_guard lk(g_mu);
    return Slot();
}

void SetCurrent(std::shared_ptr<const RangeSet> set) {
    std::lock_guard lk(g_mu);
    Slot() = set ? std::move(set) : std::make_shared<const RangeSet>();
}

uint64_t MaskCurrent(uint64_t addr, uint8_t* buf, uint64_t n) {
    const auto set = Current();
    return set->Mask(addr, buf, n);
}

} // namespace JStars::Net::NativeLocal
