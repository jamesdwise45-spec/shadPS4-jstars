// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <unordered_map>

#include "jstars/assets/containers.h"

namespace JStars::Assets {

namespace {

// Python-style str.replace (every occurrence).
std::string ReplaceAll(std::string s, const std::string& from, const std::string& to) {
    std::size_t p = 0;
    while ((p = s.find(from, p)) != std::string::npos) {
        s.replace(p, from.size(), to);
        p += to.size();
    }
    return s;
}

std::vector<std::string> Split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::size_t a = 0;
    while (true) {
        const std::size_t b = s.find(sep, a);
        out.push_back(s.substr(a, b == std::string::npos ? std::string::npos : b - a));
        if (b == std::string::npos) {
            return out;
        }
        a = b + 1;
    }
}

Bytes CmpChunk(std::string_view tag, std::size_t usize, ByteView payload);

Bytes HuffCh0(ByteView block) {
    if (!StartsWith(block, "$CH0")) {
        throw FormatError("not $CH0");
    }
    const std::uint32_t osize = BE32(block, 4), psize = BE32(block, 8), nsym = BE32(block, 12);
    return HuffDecode(osize, nsym, Slice(block, 16, 16 + std::size_t{psize}));
}

std::string Tag(ByteView d, std::size_t pos) {
    const ByteView t = Slice(d, pos, pos + 4);
    return std::string(reinterpret_cast<const char*>(t.data()), t.size());
}

Bytes CmpChunk(std::string_view tag, std::size_t usize, ByteView payload) {
    if (tag == "$CR0") {
        const ByteView p = Slice(payload, 0, usize);
        return Bytes(p.begin(), p.end());
    }
    if (tag == "$CL0") {
        return LzCl0(payload, usize);
    }
    if (tag == "$CLH") {
        const Bytes inner = HuffCh0(payload);
        const std::string itag = Tag(inner, 0);
        const std::uint32_t iu = BE32(inner, 4), isz = BE32(inner, 8);
        (void)BE32(inner, 12);
        return CmpChunk(itag, iu, Slice(inner, 16, isz));
    }
    throw FormatError("unknown $CMP chunk");
}

void WalkInto(Bytes data, const std::string& prefix, Leaves& out,
              std::unordered_map<std::string, std::size_t>& index) {
    data = Uncmp(std::move(data));
    if (IsPack(data)) {
        for (auto& [name, sub] : ReadPack(std::move(data))) {
            WalkInto(std::move(sub), prefix.empty() ? name : prefix + "/" + name, out, index);
        }
        return;
    }
    if (const auto it = index.find(prefix); it != index.end()) {
        out[it->second].second = std::move(data);
    } else {
        index.emplace(prefix, out.size());
        out.emplace_back(prefix, std::move(data));
    }
}

} // namespace

Bytes LzCl0(ByteView src, std::size_t usize) {
    Bytes out;
    out.reserve(usize);
    std::size_t i = 0;
    const std::size_t n = src.size();
    while (i < n && out.size() < usize) {
        const std::uint8_t b = src[i];
        if (!(b & 1)) {
            const std::size_t k = b >> 1;
            const ByteView lit = Slice(src, i + 1, i + 1 + k);
            out.insert(out.end(), lit.begin(), lit.end());
            i += 1 + k;
        } else {
            const std::size_t ln = (b >> 1) & 0x1F;
            Need(src, i + 1, 1);
            const std::size_t dist = (std::size_t{static_cast<std::uint8_t>(b >> 6)} << 8) | src[i + 1];
            i += 2;
            if (dist == 0 || dist > out.size()) {
                throw FormatError("$CL0: bad distance");
            }
            const std::size_t start = out.size() - dist;
            for (std::size_t k = 0; k < ln; ++k) {
                out.push_back(out[start + k]);
            }
        }
    }
    if (out.size() != usize) {
        throw FormatError("$CL0: size mismatch");
    }
    return out;
}

Bytes HuffDecode(std::size_t osize, std::uint32_t nsym, ByteView body) {
    // (length, code) -> byte; a later entry of the same key replaces an earlier one. Lengths up to
    // 20 use a flat table indexed by (1 << length) | code; longer ones a map.
    constexpr int kFlatBits = 20;
    int maxlen = 0;
    for (std::uint32_t k = 0; k < nsym; ++k) {
        maxlen = std::max(maxlen, static_cast<int>((LE32(body, 4 * std::size_t{k}) >> 19) & 0x1F));
    }
    std::vector<std::int16_t> flat(std::size_t{2} << std::min(maxlen, kFlatBits), -1);
    std::unordered_map<std::uint64_t, std::uint8_t> wide;
    int first = -1;
    std::uint64_t first_key = 0;
    for (std::uint32_t k = 0; k < nsym; ++k) {
        const std::uint32_t v = LE32(body, 4 * std::size_t{k});
        const int ln = static_cast<int>((v >> 19) & 0x1F);
        const std::uint32_t code = v & 0x7FFFF;
        const auto sym = static_cast<std::uint8_t>(v >> 24);
        const std::uint64_t key = (std::uint64_t{static_cast<std::uint32_t>(ln)} << 32) | code;
        if (k == 0) {
            first_key = key;
        }
        if (key == first_key) {
            first = sym;
        }
        if (ln <= kFlatBits) {
            if (code < (1u << ln)) { // a longer code can never match the bits read so far
                flat[(std::size_t{1} << ln) | code] = sym;
            }
        } else {
            wide[key] = sym;
        }
    }
    if (maxlen == 0) {
        if (first < 0) {
            throw FormatError("$CH0: empty table");
        }
        return Bytes(osize, static_cast<std::uint8_t>(first));
    }
    Bytes out;
    out.reserve(osize);
    if (osize == 0) {
        throw FormatError("$CH0: short output");
    }
    std::uint64_t acc = 0;
    int ln = 0;
    for (std::size_t p = 4 * std::size_t{nsym}; p < body.size(); ++p) {
        const std::uint8_t byte = body[p];
        for (int sh = 7; sh >= 0; --sh) {
            acc = (acc << 1) | ((byte >> sh) & 1);
            ++ln;
            int s = -1;
            if (ln > maxlen) {
                // no code this long: falls through to the error below
            } else if (ln <= kFlatBits) {
                s = flat[(std::size_t{1} << ln) | acc];
            } else if (!wide.empty()) {
                const auto it = wide.find((std::uint64_t{static_cast<std::uint32_t>(ln)} << 32) | acc);
                if (it != wide.end()) {
                    s = it->second;
                }
            }
            if (s >= 0) {
                out.push_back(static_cast<std::uint8_t>(s));
                if (out.size() == osize) {
                    return out;
                }
                acc = 0;
                ln = 0;
            } else if (ln > maxlen) {
                throw FormatError("$CH0: bad code");
            }
        }
    }
    throw FormatError("$CH0: short output");
}

Bytes Uncmp(Bytes data) {
    if (!StartsWith(data, "$CMP")) {
        return data;
    }
    const std::size_t total = BE32(data, 0x10);
    Bytes out;
    out.reserve(total);
    std::size_t pos = 0x20;
    while (out.size() < total) {
        const std::string tag = Tag(data, pos);
        const std::uint32_t usize = BE32(data, pos + 4), csize = BE32(data, pos + 8);
        if (csize == 0) {
            throw FormatError("$CMP: empty chunk");
        }
        Bytes part;
        if (tag == "$CH0") { // top level: the extra field is the symbol count
            part = HuffDecode(usize, BE32(data, pos + 12), Slice(data, pos + 16, pos + csize));
        } else {
            part = CmpChunk(tag, usize, Slice(data, pos + 16, pos + csize));
        }
        out.insert(out.end(), part.begin(), part.end());
        pos += csize;
    }
    return out;
}

bool IsPack(ByteView data) {
    return StartsWith(data, "KPTS") || StartsWith(data, "STPK");
}

std::vector<std::pair<std::string, Bytes>> ReadPack(Bytes in) {
    const Bytes data = Uncmp(std::move(in));
    if (!IsPack(data)) {
        throw FormatError("not a pack");
    }
    const std::uint32_t n = LE32(data, 8);
    std::vector<std::pair<std::string, Bytes>> items;
    for (std::uint32_t k = 0; k < n; ++k) {
        const std::size_t p = 16 + std::size_t{k} * 48;
        const std::uint32_t off = LE32(data, p), size = LE32(data, p + 4);
        Need(data, p + 16, 32);
        const std::string name = CString(Slice(data, p + 16, p + 48), 0);
        const ByteView d = Slice(data, off, std::size_t{off} + size);
        items.emplace_back(name, Bytes(d.begin(), d.end()));
    }
    return items;
}

Leaves Walk(Bytes data) {
    Leaves out;
    std::unordered_map<std::string, std::size_t> index;
    WalkInto(std::move(data), "", out, index);
    return out;
}

std::vector<SrdBlock> SrdBlocks(ByteView data, std::size_t pos, std::optional<std::size_t> end_opt) {
    std::size_t end = end_opt.value_or(data.size());
    end = std::min(end, data.size());
    std::vector<SrdBlock> out;
    while (pos + 16 <= end) {
        const std::string tag = Tag(data, pos);
        const std::size_t dlen = BE32(data, pos + 4), slen = BE32(data, pos + 8);
        const std::size_t d0 = pos + 16, d1 = d0 + dlen;
        const std::size_t s0 = d0 + ((dlen + 15) & ~std::size_t{15});
        const std::size_t s1 = s0 + slen;
        out.push_back(SrdBlock{tag, Slice(data, d0, d1), s0, s1});
        pos = s0 + ((slen + 15) & ~std::size_t{15});
    }
    return out;
}

std::vector<TextureRec> SrdTextures(ByteView srd) {
    std::vector<TextureRec> out;
    for (const auto& blk : SrdBlocks(srd)) {
        if (blk.tag != "$TXR") {
            continue;
        }
        const ByteView b = blk.body;
        Need(b, 0, 16);
        TextureRec rec;
        rec.tiling = LE16(b, 4);
        rec.width = LE16(b, 6);
        rec.height = LE16(b, 8);
        rec.pitch = LE16(b, 10);
        rec.format = b[12];
        rec.mips = b[13];
        for (const auto& sub : SrdBlocks(srd, blk.s0, blk.s1)) {
            if (sub.tag != "$RSI") {
                continue;
            }
            const ByteView sb = sub.body;
            Need(sb, 0, 16);
            const std::uint8_t cnt = sb[3];
            rec.name = CString(sb, LE32(sb, 12));
            for (std::size_t k = 0; k < cnt; ++k) {
                const std::uint32_t a = LE32(sb, 16 + 16 * k), sz = LE32(sb, 20 + 16 * k);
                rec.pieces.push_back(TexturePiece{a >> 28, a & 0x0FFFFFFF, sz});
            }
        }
        out.push_back(std::move(rec));
    }
    return out;
}

std::vector<std::pair<std::string, Bytes>> SrdExtras(ByteView srd) {
    std::vector<std::pair<std::string, Bytes>> out;
    for (const auto& blk : SrdBlocks(srd)) {
        for (const auto& sub : SrdBlocks(srd, blk.s0, blk.s1)) {
            const ByteView sb = sub.body;
            if (sub.tag != "$RSI" || sb.size() < 16) {
                continue;
            }
            const std::uint32_t nextra = LE32(sb, 4), xoff = LE32(sb, 8);
            for (std::size_t k = 0; k < nextra; ++k) {
                const std::size_t e = std::size_t{xoff} + 16 * k;
                const std::uint32_t noff = LE32(sb, e), doff = LE32(sb, e + 4), dlen = LE32(sb, e + 8);
                const std::string name = CString(sb, noff);
                const ByteView d = Slice(sb, doff, std::size_t{doff} + dlen);
                const auto it = std::find_if(out.begin(), out.end(),
                                             [&](const auto& x) { return x.first == name; });
                if (it != out.end()) {
                    it->second.assign(d.begin(), d.end());
                } else {
                    out.emplace_back(name, Bytes(d.begin(), d.end()));
                }
            }
        }
    }
    return out;
}

std::optional<std::string> PairVName(const std::string& mname, const Leaves& vleaves) {
    const auto has = [&](const std::string& k) {
        return std::any_of(vleaves.begin(), vleaves.end(), [&](const auto& x) { return x.first == k; });
    };
    auto parts = Split(mname, '/');
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        parts[i] = ReplaceAll(ReplaceAll(parts[i], "_m.pak", "_v.pak"), "_m.pa", "_v.pa");
    }
    const std::string leaf = parts.back();
    std::string base;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        base += (i ? "/" : "") + parts[i];
    }
    std::vector<std::string> cands{leaf + "v"};
    if (leaf.size() >= 4 && leaf.ends_with(".stx")) {
        cands.push_back(leaf.substr(0, leaf.size() - 4) + ".srdv");
    }
    cands.push_back(leaf);
    for (const auto& c : cands) {
        const std::string k = base.empty() ? c : base + "/" + c;
        if (has(k)) {
            return k;
        }
    }
    // truncated names: same parent and the same 24-character prefix
    const std::string lp = leaf.substr(0, 24);
    for (const auto& [k, _] : vleaves) {
        const std::size_t slash = k.rfind('/');
        const std::string parent = slash == std::string::npos ? k : k.substr(0, slash);
        const std::string kleaf = slash == std::string::npos ? k : k.substr(slash + 1);
        if (parent == base && kleaf.substr(0, 24) == lp) {
            return k;
        }
    }
    return std::nullopt;
}

std::vector<SrdPair> SrdPairs(const Leaves& mleaves, const Leaves& vleaves) {
    std::vector<SrdPair> out;
    for (const auto& [name, d] : mleaves) {
        if (!StartsWith(d, "$CFH")) {
            continue;
        }
        const Bytes* v = nullptr;
        if (const auto vn = PairVName(name, vleaves)) {
            for (const auto& [k, vd] : vleaves) {
                if (k == *vn) {
                    v = &vd;
                    break;
                }
            }
        }
        out.push_back(SrdPair{name, &d, v});
    }
    return out;
}

bool SrdMatches(const std::string& path, const std::string& srd_file) {
    const std::size_t slash = path.rfind('/');
    const std::string leaf = slash == std::string::npos ? path : path.substr(slash + 1);
    if (leaf == srd_file) {
        return true;
    }
    std::string stem = leaf;
    while (!stem.empty() && stem.back() == '.') {
        stem.pop_back();
    }
    return leaf.size() >= 24 && srd_file.starts_with(stem);
}

} // namespace JStars::Assets
