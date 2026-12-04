// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>
#include "jstars/snapshot/region_set.h"

// Run-time region kinds of the synctest's fight-state list (JSTARS_FIGHTSTATE), the parts that
// need no emulator: kind strings, pointer chains, range subtraction, overlap removal, the first
// differing word. Header-only so the host tests use it without the fork (resim/tests).
//
// Kinds (the "kind" of a region entry, or of a top-level exclude entry):
//   main_stack              the main thread's guest stack above the boundary rsp
//   eboot_data              eboot.bin's writable, non-executable mapping (.data/.bss)
//   all_cpu_writable        every CPU-writable guest mapping except GPU-mapped memory, executable
//                           mappings and every thread's stack (one region per mapping piece)
//   chain:<expr>            the address a pointer chain resolves to, "size" bytes
//   chain?:<expr>           the same, skipped if the chain does not resolve (optional fighter...)
//   require:<expr>          adds nothing; the list is not ready until the chain resolves
//   require_nonzero:<expr>  adds nothing; not ready until the u32 at the chain's address is != 0
// Chain syntax (as JSTARS_M0_HASH): "<base>[->off]...[+adj|-adj]", base = "<module>+<off>" or an
// absolute address; each "->off" reads a u64 at the current address and adds off (a zero pointer
// means "not resolved"); an optional trailing "+adj" / "-adj" after the last hop moves the result
// without reading. Example: "eboot+0x7e5bb8->0x0-0x3850".
namespace JStars::Resim::SynctestRegions {

using Snapshot::s64;
using Snapshot::u64;
using Snapshot::u8;

inline bool ParseNumber(std::string_view t, u64* out) {
    while (!t.empty() && (t.front() == ' ' || t.front() == '\t')) {
        t.remove_prefix(1);
    }
    while (!t.empty() && (t.back() == ' ' || t.back() == '\t')) {
        t.remove_suffix(1);
    }
    int base = 10;
    if (t.size() > 2 && t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) {
        t.remove_prefix(2);
        base = 16;
    }
    if (t.empty()) {
        return false;
    }
    u64 v = 0;
    auto [p, ec] = std::from_chars(t.data(), t.data() + t.size(), v, base);
    if (ec != std::errc() || p != t.data() + t.size()) {
        return false;
    }
    *out = v;
    return true;
}

struct Chain {
    std::string module;    // empty: `base` is an absolute address
    u64 base = 0;          // offset from the module base, or the absolute address
    std::vector<u64> hops; // read a u64 at the current address, add the hop
    s64 adjust = 0;        // added after the last hop
};

inline bool ParseChain(std::string_view expr, Chain* out, std::string* err) {
    *out = Chain{};
    const auto fail = [&](const std::string& what) {
        if (err) {
            *err = "chain \"" + std::string(expr) + "\": " + what;
        }
        return false;
    };
    std::vector<std::string_view> parts;
    size_t pos = 0;
    for (;;) {
        const size_t next = expr.find("->", pos);
        parts.push_back(expr.substr(pos, next == std::string_view::npos ? std::string_view::npos
                                                                        : next - pos));
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 2;
    }
    // Base: absolute number or module+offset.
    std::string_view b = parts[0];
    if (!ParseNumber(b, &out->base)) {
        const size_t plus = b.find('+');
        std::string_view mod = b.substr(0, plus);
        while (!mod.empty() && mod.front() == ' ') {
            mod.remove_prefix(1);
        }
        while (!mod.empty() && mod.back() == ' ') {
            mod.remove_suffix(1);
        }
        if (mod.empty()) {
            return fail("bad base");
        }
        out->module = std::string(mod);
        out->base = 0;
        if (plus != std::string_view::npos && !ParseNumber(b.substr(plus + 1), &out->base)) {
            return fail("bad module offset");
        }
    }
    for (size_t i = 1; i < parts.size(); ++i) {
        std::string_view h = parts[i];
        if (i + 1 == parts.size()) {
            // Trailing adjustment on the last hop: "0x0-0x3850" / "0x10+0x8".
            const size_t sign = h.find_first_of("+-", 1);
            if (sign != std::string_view::npos) {
                u64 adj = 0;
                if (!ParseNumber(h.substr(sign + 1), &adj)) {
                    return fail("bad adjustment");
                }
                out->adjust = h[sign] == '-' ? -static_cast<s64>(adj) : static_cast<s64>(adj);
                h = h.substr(0, sign);
            }
        }
        u64 off = 0;
        if (!ParseNumber(h, &off)) {
            return fail("bad hop " + std::to_string(i));
        }
        out->hops.push_back(off);
    }
    return true;
}

/// Resolves a chain. `module_base(std::string_view, u64*) -> bool` and
/// `read_u64(u64 addr, u64* value) -> bool` come from the caller. False (with `why`) when the
/// module is unknown, a read fails or a pointer on the way is zero.
template <class ModuleBase, class ReadU64>
bool Resolve(const Chain& c, ModuleBase&& module_base, ReadU64&& read_u64, u64* out,
             std::string* why) {
    u64 cur = c.base;
    if (!c.module.empty()) {
        u64 mb = 0;
        if (!module_base(std::string_view(c.module), &mb)) {
            if (why) {
                *why = "module " + c.module + " not loaded";
            }
            return false;
        }
        cur = mb + c.base;
    }
    for (size_t i = 0; i < c.hops.size(); ++i) {
        u64 ptr = 0;
        if (!read_u64(cur, &ptr) || ptr == 0) {
            if (why) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "zero or unreadable pointer at hop %zu (%#llx)",
                              i + 1, static_cast<unsigned long long>(cur));
                *why = buf;
            }
            return false;
        }
        cur = ptr + c.hops[i];
    }
    *out = cur + static_cast<u64>(c.adjust);
    return true;
}

enum class KindType {
    MainStack,
    EbootData,
    AllCpuWritable,
    Chain,
    OptionalChain,
    Require,
    RequireNonzero,
};

struct Kind {
    KindType type = KindType::MainStack;
    Chain chain;
};

inline bool ParseKind(std::string_view kind, Kind* out, std::string* err) {
    *out = Kind{};
    struct Prefix {
        std::string_view text;
        KindType type;
    };
    static constexpr Prefix kChains[] = {
        {"chain:", KindType::Chain},
        {"chain?:", KindType::OptionalChain},
        {"require:", KindType::Require},
        {"require_nonzero:", KindType::RequireNonzero},
    };
    if (kind == "main_stack") {
        out->type = KindType::MainStack;
        return true;
    }
    if (kind == "eboot_data") {
        out->type = KindType::EbootData;
        return true;
    }
    if (kind == "all_cpu_writable") {
        out->type = KindType::AllCpuWritable;
        return true;
    }
    for (const Prefix& p : kChains) {
        if (kind.substr(0, p.text.size()) == p.text) {
            out->type = p.type;
            return ParseChain(kind.substr(p.text.size()), &out->chain, err);
        }
    }
    if (err) {
        *err = "unknown kind \"" + std::string(kind) + "\"";
    }
    return false;
}

struct Range {
    u64 start;
    u64 end; // exclusive
};

/// [r.start, r.end) minus every hole, in address order.
inline std::vector<Range> Subtract(Range r, std::vector<Range> holes) {
    std::sort(holes.begin(), holes.end(),
              [](const Range& a, const Range& b) { return a.start < b.start; });
    std::vector<Range> out;
    u64 pos = r.start;
    for (const Range& h : holes) {
        if (h.end <= pos || h.start >= r.end || h.start >= h.end) {
            continue;
        }
        if (h.start > pos) {
            out.push_back({pos, h.start});
        }
        pos = std::max(pos, h.end);
        if (pos >= r.end) {
            break;
        }
    }
    if (pos < r.end) {
        out.push_back({pos, r.end});
    }
    return out;
}

/// The pages (power-of-two `page`) touched by `in`, merged and in address order. Empty input
/// ranges are ignored.
inline std::vector<Range> ToPages(std::vector<Range> in, u64 page) {
    std::vector<Range> out;
    for (Range& r : in) {
        if (r.start < r.end) {
            r.start &= ~(page - 1);
            r.end = (r.end + page - 1) & ~(page - 1);
        }
    }
    std::sort(in.begin(), in.end(),
              [](const Range& a, const Range& b) { return a.start < b.start; });
    for (const Range& r : in) {
        if (r.start >= r.end) {
            continue;
        }
        if (!out.empty() && r.start <= out.back().end) {
            out.back().end = std::max(out.back().end, r.end);
        } else {
            out.push_back(r);
        }
    }
    return out;
}

/// Copy of `in` (not finalized) where every region loses the bytes already covered by an earlier
/// region, so overlapping entries (a heap block that contains an object listed on its own, a
/// mapping walk that contains eboot .data) never make Finalize fail. A region cut in several
/// pieces is named "<name>#<n>"; exclusions are carried over to the pieces they fall in.
/// `notes` (optional) receives one line per region that was cut or dropped.
inline Snapshot::RegionSet RemoveOverlaps(const Snapshot::RegionSet& in,
                                          std::vector<std::string>* notes) {
    Snapshot::RegionSet out;
    out.version = in.version;
    std::vector<Range> taken;
    for (const Snapshot::Region& r : in.Regions()) {
        const u64 rb = reinterpret_cast<u64>(r.base);
        const std::vector<Range> pieces = Subtract({rb, rb + r.size}, taken);
        if (notes && (pieces.size() != 1 || pieces[0].start != rb || pieces[0].end != rb + r.size)) {
            u64 kept = 0;
            for (const Range& p : pieces) {
                kept += p.end - p.start;
            }
            notes->push_back(r.name + ": " + std::to_string(r.size - kept) +
                             " bytes already in earlier regions, " + std::to_string(pieces.size()) +
                             " piece(s) kept");
        }
        for (size_t i = 0; i < pieces.size(); ++i) {
            const Range& p = pieces[i];
            std::string name = pieces.size() == 1 ? r.name : r.name + "#" + std::to_string(i);
            const int idx = out.Add(std::move(name), reinterpret_cast<void*>(p.start),
                                    p.end - p.start);
            for (const Snapshot::Exclusion& e : r.exclude) {
                const u64 lo = std::max(rb + e.offset, p.start);
                const u64 hi = std::min(rb + e.offset + e.size, p.end);
                if (idx >= 0 && lo < hi) {
                    out.Exclude(idx, lo - p.start, hi - lo);
                }
            }
        }
        taken.push_back({rb, rb + r.size});
    }
    return out;
}

/// Offset of the first differing aligned 8-byte word of a and b (len bytes), or len if equal.
inline u64 FirstDiff8(const u8* a, const u8* b, u64 len) {
    for (u64 i = 0; i < len; ++i) {
        if (a[i] != b[i]) {
            return i & ~u64{7};
        }
    }
    return len;
}

/// Little-endian u64 at `off` of `p` (len bytes), zero-padded past the end.
inline u64 Word(const u8* p, u64 len, u64 off) {
    u64 v = 0;
    for (u64 i = 0; i < 8 && off + i < len; ++i) {
        v |= static_cast<u64>(p[off + i]) << (8 * i);
    }
    return v;
}

} // namespace JStars::Resim::SynctestRegions
