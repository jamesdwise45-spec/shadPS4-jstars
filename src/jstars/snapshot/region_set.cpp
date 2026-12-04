// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <charconv>
#include "jstars/snapshot/hash64.h"
#include "jstars/snapshot/region_set.h"

namespace JStars::Snapshot {

int RegionSet::Add(std::string name, void* base, u64 size) {
    if (size == 0 || base == nullptr) {
        return -1;
    }
    regions.push_back(Region{std::move(name), static_cast<u8*>(base), size, {}});
    return static_cast<int>(regions.size() - 1);
}

Status RegionSet::Exclude(int index, u64 offset, u64 size) {
    if (index < 0 || static_cast<size_t>(index) >= regions.size()) {
        return Status::BadRegion;
    }
    Region& r = regions[index];
    if (size == 0 || offset >= r.size || size > r.size - offset) {
        return Status::BadRegion;
    }
    r.exclude.push_back(Exclusion{offset, size});
    return Status::Ok;
}

void RegionSet::ExcludeRange(const void* addr, u64 size) {
    const u64 a = reinterpret_cast<u64>(addr);
    const u64 e = a + size;
    for (Region& r : regions) {
        const u64 rb = reinterpret_cast<u64>(r.base);
        const u64 re = rb + r.size;
        const u64 lo = std::max(a, rb);
        const u64 hi = std::min(e, re);
        if (lo < hi) {
            r.exclude.push_back(Exclusion{lo - rb, hi - lo});
        }
    }
}

Status RegionSet::Finalize() {
    for (Region& r : regions) {
        auto& ex = r.exclude;
        std::sort(ex.begin(), ex.end(),
                  [](const Exclusion& a, const Exclusion& b) { return a.offset < b.offset; });
        std::vector<Exclusion> merged;
        for (const Exclusion& e : ex) {
            if (!merged.empty() && e.offset <= merged.back().offset + merged.back().size) {
                const u64 end = std::max(merged.back().offset + merged.back().size, e.offset + e.size);
                merged.back().size = end - merged.back().offset;
            } else {
                merged.push_back(e);
            }
        }
        ex = std::move(merged);
    }
    std::vector<const Region*> sorted;
    for (const Region& r : regions) {
        sorted.push_back(&r);
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const Region* a, const Region* b) { return a->base < b->base; });
    for (size_t i = 1; i < sorted.size(); ++i) {
        if (sorted[i - 1]->base + sorted[i - 1]->size > sorted[i]->base) {
            return Status::BadRegion;
        }
    }
    return regions.empty() ? Status::BadRegion : Status::Ok;
}

u64 RegionSet::TotalBytes() const {
    u64 n = 0;
    for (const Region& r : regions) {
        n += r.size;
    }
    return n;
}

u64 RegionSet::IncludedBytes() const {
    u64 n = 0;
    for (const Region& r : regions) {
        n += r.size;
        for (const Exclusion& e : r.exclude) {
            n -= e.size;
        }
    }
    return n;
}

u64 RegionSet::LayoutHash(u32 chunk_size) const {
    std::vector<u64> words;
    words.push_back(version);
    words.push_back(chunk_size);
    for (const Region& r : regions) {
        words.push_back(Hash64(r.name.data(), r.name.size()));
        words.push_back(reinterpret_cast<u64>(r.base));
        words.push_back(r.size);
        for (const Exclusion& e : r.exclude) {
            words.push_back(e.offset);
            words.push_back(e.size);
        }
    }
    return Hash64(words.data(), words.size() * sizeof(u64), 0x4c41594f5554ULL);
}

namespace {

std::string_view NextToken(std::string_view& line) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) {
        ++i;
    }
    size_t j = i;
    while (j < line.size() && line[j] != ' ' && line[j] != '\t') {
        ++j;
    }
    std::string_view tok = line.substr(i, j - i);
    line.remove_prefix(j);
    return tok;
}

bool ParseNumber(std::string_view tok, u64* out) {
    int base = 10;
    if (tok.size() > 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
        tok.remove_prefix(2);
        base = 16;
    }
    if (tok.empty()) {
        return false;
    }
    auto [p, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), *out, base);
    return ec == std::errc() && p == tok.data() + tok.size();
}

} // namespace

bool RegionSet::Parse(std::string_view text, std::string* error) {
    int line_no = 0;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        ++line_no;
        if (const size_t hash = line.find('#'); hash != std::string_view::npos) {
            line = line.substr(0, hash);
        }
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        const std::string_view kw = NextToken(line);
        if (kw.empty()) {
            continue;
        }
        const auto fail = [&](const char* what) {
            if (error) {
                *error = "line " + std::to_string(line_no) + ": " + what;
            }
            return false;
        };
        if (kw == "version") {
            u64 v;
            if (!ParseNumber(NextToken(line), &v)) {
                return fail("bad version");
            }
            version = static_cast<u32>(v);
        } else if (kw == "region") {
            const std::string_view name = NextToken(line);
            u64 addr, size;
            if (name.empty() || !ParseNumber(NextToken(line), &addr) ||
                !ParseNumber(NextToken(line), &size) ||
                Add(std::string(name), reinterpret_cast<void*>(addr), size) < 0) {
                return fail("bad region");
            }
        } else if (kw == "exclude") {
            const std::string_view name = NextToken(line);
            u64 off, size;
            if (!ParseNumber(NextToken(line), &off) || !ParseNumber(NextToken(line), &size)) {
                return fail("bad exclude");
            }
            int idx = -1;
            for (size_t i = 0; i < regions.size(); ++i) {
                if (regions[i].name == name) {
                    idx = static_cast<int>(i);
                }
            }
            if (Exclude(idx, off, size) != Status::Ok) {
                return fail("exclude outside a known region");
            }
        } else {
            return fail("unknown keyword");
        }
    }
    return true;
}

} // namespace JStars::Snapshot
