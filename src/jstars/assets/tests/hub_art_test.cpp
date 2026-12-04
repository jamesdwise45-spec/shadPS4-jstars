// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of the hub art reader (src/jstars/assets). Synthetic checks need nothing but this
// program; with --py-blocks it also compares the block decoders and layouts against reference
// output of tools/assets/jsassets.py, and with --game/--py it extracts from the player's game copy
// and requires every sprite to match the Python tool's output pixel for pixel. No game data is
// stored anywhere: the game folder is read at run time and the checks skip when it is absent.
//
// Usage: hub_art_test --work <scratch dir> [--py-blocks <file>] [--game <game dir>
//        --py <art folder written by jsassets.py hub-art> --layout <tools/assets/hub_layout.json>]

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include <stb_image.h>
#include <stb_image_write.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "jstars/assets/containers.h"
#include "jstars/assets/cpk.h"
#include "jstars/assets/hub_art_builder.h"
#include "jstars/assets/texture.h"

namespace fs = std::filesystem;
using namespace JStars::Assets;

namespace {

int g_checks = 0, g_failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        ++g_checks;                                                                                \
        if (!(cond)) {                                                                             \
            ++g_failures;                                                                          \
            std::printf("CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
        }                                                                                          \
    } while (0)

// Set by --no-throw-checks: skips the checks that throw on purpose (for sanitizer builds whose
// runtime cannot unwind C++ exceptions).
bool g_no_throw = false;

#define CHECK_THROWS(fn)                                                                           \
    do {                                                                                           \
        if (!g_no_throw) {                                                                         \
            CHECK(Throws(fn));                                                                     \
        }                                                                                          \
    } while (0)

template <class F>
bool Throws(F&& f) {
    try {
        f();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

// ---- byte builders -----------------------------------------------------------------------------

void PutBE32(Bytes& b, std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) {
        b.push_back(static_cast<std::uint8_t>(v >> s));
    }
}
void PutBE16(Bytes& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v));
}
void PutLE32(Bytes& b, std::uint32_t v) {
    for (int s = 0; s < 32; s += 8) {
        b.push_back(static_cast<std::uint8_t>(v >> s));
    }
}
void PutLE16(Bytes& b, std::uint16_t v) {
    b.push_back(static_cast<std::uint8_t>(v));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
}
void PutLE64(Bytes& b, std::uint64_t v) {
    PutLE32(b, static_cast<std::uint32_t>(v));
    PutLE32(b, static_cast<std::uint32_t>(v >> 32));
}
void SetLE32(Bytes& b, std::size_t p, std::uint32_t v) {
    for (int k = 0; k < 4; ++k) {
        b[p + k] = static_cast<std::uint8_t>(v >> (8 * k));
    }
}
void Append(Bytes& b, const Bytes& x) {
    b.insert(b.end(), x.begin(), x.end());
}
void Append(Bytes& b, std::string_view s) {
    b.insert(b.end(), s.begin(), s.end());
}
Bytes B(std::string_view s) {
    return Bytes(s.begin(), s.end());
}

// An @UTF table with per-row columns. Types: 4 (u32), 6 (u64), 0xA (string).
struct UtfCol {
    std::string name;
    int type;
};
using UtfCell = std::pair<std::uint64_t, std::string>;
Bytes MakeUtf(const std::string& name, const std::vector<UtfCol>& cols,
              const std::vector<std::vector<UtfCell>>& rows) {
    Bytes strings = B(std::string("<NULL>") + '\0');
    const auto s = [&](const std::string& t) {
        const auto o = static_cast<std::uint32_t>(strings.size());
        Append(strings, t);
        strings.push_back(0);
        return o;
    };
    const std::uint32_t name_off = s(name);
    Bytes colb;
    int row_w = 0;
    for (const auto& c : cols) {
        colb.push_back(static_cast<std::uint8_t>(0x50 | c.type));
        PutBE32(colb, s(c.name));
        row_w += c.type == 6 ? 8 : 4;
    }
    Bytes rowb;
    for (const auto& r : rows) {
        for (std::size_t k = 0; k < cols.size(); ++k) {
            if (cols[k].type == 0xA) {
                PutBE32(rowb, s(r[k].second));
            } else if (cols[k].type == 6) {
                PutBE32(rowb, static_cast<std::uint32_t>(r[k].first >> 32));
                PutBE32(rowb, static_cast<std::uint32_t>(r[k].first));
            } else {
                PutBE32(rowb, static_cast<std::uint32_t>(r[k].first));
            }
        }
    }
    const auto rows_off = static_cast<std::uint32_t>(24 + colb.size());
    const auto strs_off = static_cast<std::uint32_t>(rows_off + rowb.size());
    const auto data_off = static_cast<std::uint32_t>(strs_off + strings.size());
    Bytes body;
    PutBE16(body, 1);
    PutBE16(body, static_cast<std::uint16_t>(rows_off));
    PutBE32(body, strs_off);
    PutBE32(body, data_off);
    PutBE32(body, name_off);
    PutBE16(body, static_cast<std::uint16_t>(cols.size()));
    PutBE16(body, static_cast<std::uint16_t>(row_w));
    PutBE32(body, static_cast<std::uint32_t>(rows.size()));
    Append(body, colb);
    Append(body, rowb);
    Append(body, strings);
    Bytes out = B("@UTF");
    PutBE32(out, static_cast<std::uint32_t>(body.size()));
    Append(out, body);
    return out;
}

// CRILAYLA: literals for the last `lit` bytes of the compressed part, then (optionally) one copy
// covering the rest with distance `dist`.
Bytes MakeCrilayla(const Bytes& full, std::size_t lit, std::size_t dist) {
    const Bytes prefix(full.begin(), full.begin() + 0x100);
    const Bytes d(full.begin() + 0x100, full.end());
    std::vector<int> bits;
    const auto put = [&](std::uint32_t v, int n) {
        for (int k = n - 1; k >= 0; --k) {
            bits.push_back((v >> k) & 1);
        }
    };
    std::int64_t w = static_cast<std::int64_t>(d.size()) - 1;
    for (std::size_t k = 0; k < lit && w >= 0; ++k, --w) {
        put(0, 1);
        put(d[static_cast<std::size_t>(w)], 8);
    }
    if (w >= 0) {
        put(1, 1);
        put(static_cast<std::uint32_t>(dist - 3), 13);
        std::uint64_t v = static_cast<std::uint64_t>(w + 1) - 3;
        bool done = false;
        for (const int n : {2, 3, 5, 8}) {
            const std::uint64_t mx = (1u << n) - 1, t = std::min(v, mx);
            put(static_cast<std::uint32_t>(t), n);
            v -= t;
            if (t != mx) {
                done = true;
                break;
            }
        }
        while (!done) {
            const std::uint64_t t = std::min<std::uint64_t>(v, 255);
            put(static_cast<std::uint32_t>(t), 8);
            v -= t;
            done = t != 255;
        }
    }
    while (bits.size() % 8) {
        bits.push_back(0);
    }
    const std::size_t nbytes = bits.size() / 8;
    Bytes out = B("CRILAYLA");
    PutLE32(out, static_cast<std::uint32_t>(d.size()));
    PutLE32(out, static_cast<std::uint32_t>(nbytes));
    out.resize(0x10 + nbytes);
    for (std::size_t k = 0; k < nbytes; ++k) {
        std::uint8_t byte = 0;
        for (int i = 0; i < 8; ++i) {
            byte = static_cast<std::uint8_t>((byte << 1) | bits[k * 8 + i]);
        }
        out[0x10 + nbytes - 1 - k] = byte;
    }
    Append(out, prefix);
    return out;
}

Bytes MakeCpk(const std::vector<std::pair<std::string, Bytes>>& files, bool mask_header) {
    constexpr std::uint64_t toc_off = 0x800, content = 0x2000; // the TOC must fit between them
    std::vector<std::vector<UtfCell>> rows;
    Bytes blob;
    for (const auto& [name, data] : files) {
        const std::size_t slash = name.rfind('/');
        const std::string d = slash == std::string::npos ? "" : name.substr(0, slash);
        const std::string f = slash == std::string::npos ? name : name.substr(slash + 1);
        rows.push_back({{0, d}, {0, f}, {data.size(), ""}, {data.size() + 7, ""},
                        {content - toc_off + blob.size(), ""}});
        Append(blob, data);
    }
    const Bytes toc = MakeUtf("CpkTocInfo",
                              {{"DirName", 0xA}, {"FileName", 0xA}, {"FileSize", 4},
                               {"ExtractSize", 4}, {"FileOffset", 6}},
                              rows);
    Bytes head = MakeUtf("CpkHeader", {{"TocOffset", 6}, {"ContentOffset", 6}},
                         {{{toc_off, ""}, {content, ""}}});
    if (mask_header) {
        head = UtfUnmask(head);
    }
    Bytes out = B("CPK ");
    PutLE32(out, 0);
    PutLE64(out, head.size());
    Append(out, head);
    out.resize(toc_off, 0);
    Append(out, "TOC ");
    PutLE32(out, 0);
    PutLE64(out, toc.size());
    Append(out, toc);
    out.resize(content, 0);
    Append(out, blob);
    return out;
}

Bytes MakePack(const std::vector<std::pair<std::string, Bytes>>& items) {
    Bytes out = B("KPTS");
    PutLE32(out, 1);
    PutLE32(out, static_cast<std::uint32_t>(items.size()));
    PutLE32(out, 16);
    std::size_t off = 16 + 48 * items.size();
    Bytes data;
    for (const auto& [name, d] : items) {
        PutLE32(out, static_cast<std::uint32_t>(off + data.size()));
        PutLE32(out, static_cast<std::uint32_t>(d.size()));
        out.resize(out.size() + 8, 0);
        Bytes nm = B(name);
        nm.resize(32, 0);
        Append(out, nm);
        Append(data, d);
    }
    Append(out, data);
    return out;
}

// $CMP holding the data as one stored chunk.
Bytes MakeCmpStored(const Bytes& data) {
    Bytes out = B("$CMP");
    PutBE32(out, 0);
    out.resize(0x10, 0);
    PutBE32(out, static_cast<std::uint32_t>(data.size()));
    PutBE32(out, 0);
    out.resize(0x20, 0);
    Append(out, "$CR0");
    PutBE32(out, static_cast<std::uint32_t>(data.size()));
    PutBE32(out, static_cast<std::uint32_t>(data.size() + 16));
    PutBE32(out, 0);
    Append(out, data);
    return out;
}

Bytes SrdBlock(std::string_view tag, const Bytes& data, const Bytes& subs = {}) {
    Bytes out = B(tag);
    PutBE32(out, static_cast<std::uint32_t>(data.size()));
    PutBE32(out, static_cast<std::uint32_t>(subs.size()));
    PutBE32(out, 0);
    Append(out, data);
    out.resize((out.size() + 15) & ~std::size_t{15}, 0);
    Append(out, subs);
    out.resize((out.size() + 15) & ~std::size_t{15}, 0);
    return out;
}

// $RSI body: one data piece and, optionally, one named extra blob.
Bytes MakeRsi(const std::string& name, std::uint32_t size, const std::string& extra_name = "",
              const Bytes& extra = {}) {
    Bytes b{0, 0, 0, 1};
    PutLE32(b, extra.empty() ? 0 : 1);
    PutLE32(b, 0); // extras table offset, patched below
    PutLE32(b, 0); // name offset, patched below
    PutLE32(b, 0x40000000);
    PutLE32(b, size);
    PutLE32(b, 0);
    PutLE32(b, 0);
    SetLE32(b, 12, static_cast<std::uint32_t>(b.size()));
    Append(b, name);
    b.push_back(0);
    if (!extra.empty()) {
        while (b.size() % 4) {
            b.push_back(0);
        }
        const std::size_t xoff = b.size();
        SetLE32(b, 8, static_cast<std::uint32_t>(xoff));
        b.resize(xoff + 16, 0);
        SetLE32(b, xoff, static_cast<std::uint32_t>(b.size()));
        Append(b, extra_name);
        b.push_back(0);
        SetLE32(b, xoff + 4, static_cast<std::uint32_t>(b.size()));
        SetLE32(b, xoff + 8, static_cast<std::uint32_t>(extra.size()));
        Append(b, extra);
    }
    return b;
}

Bytes TxrBody(int w, int h, std::uint8_t fmt, int mips = 1) {
    Bytes b;
    PutLE32(b, 1);
    PutLE16(b, 2);
    PutLE16(b, static_cast<std::uint16_t>(w));
    PutLE16(b, static_cast<std::uint16_t>(h));
    PutLE16(b, static_cast<std::uint16_t>(w * 4));
    b.push_back(fmt);
    b.push_back(static_cast<std::uint8_t>(mips));
    b.push_back(0);
    b.push_back(0);
    return b;
}

// SRD with one texture per (name, size) at offsets laid out back to back in the .srdv.
Bytes MakeSrd(const std::vector<std::tuple<std::string, int, int, std::uint32_t>>& texs,
              const std::string& extra_name = "", const Bytes& extra = {}) {
    Bytes out = SrdBlock("$CFH", {});
    std::uint32_t off = 0;
    for (std::size_t i = 0; i < texs.size(); ++i) {
        const auto& [name, w, h, size] = texs[i];
        Bytes rsi = MakeRsi(name, size, i == 0 ? extra_name : "", i == 0 ? extra : Bytes{});
        SetLE32(rsi, 16, 0x40000000 | off);
        Append(out, SrdBlock("$TXR", TxrBody(w, h, 0x01), SrdBlock("$RSI", rsi)));
        off += size;
    }
    Append(out, SrdBlock("$CT0", {}));
    return out;
}

// Image (BGRA8) -> the 8x8-tile layout.
Bytes TileBgra8(const Bytes& bgra, int w, int h) {
    const int tw = (w + 7) / 8 * 8, th = (h + 7) / 8 * 8;
    Bytes out(static_cast<std::size_t>(tw) * th * 4, 0);
    std::size_t src = 0;
    for (int ty = 0; ty < th / 8; ++ty) {
        for (int tx = 0; tx < tw / 8; ++tx) {
            for (int i = 0; i < 64; ++i) {
                int mx = 0, my = 0;
                for (int bit = 0; bit < 3; ++bit) {
                    mx |= ((i >> (2 * bit)) & 1) << bit;
                    my |= ((i >> (2 * bit + 1)) & 1) << bit;
                }
                const int x = tx * 8 + mx, y = ty * 8 + my;
                if (x < w && y < h) {
                    std::memcpy(out.data() + src, bgra.data() + (static_cast<std::size_t>(y) * w + x) * 4, 4);
                }
                src += 4;
            }
        }
    }
    return out;
}

Bytes SpftBlob() {
    constexpr int nwords = 3;
    const std::uint32_t rank_off = 0x2C + 4 * nwords, rec_off = rank_off + 4 * nwords;
    const std::uint32_t name_off = rec_off + 16;
    Bytes b(name_off, 0);
    std::memcpy(b.data(), "SpFt", 4);
    SetLE32(b, 4, 6);
    SetLE32(b, 8, 0x5F);
    SetLE32(b, 0x10, name_off);
    SetLE32(b, 0x14, 2);
    SetLE32(b, 0x18, rec_off);
    SetLE32(b, 0x1C, 24);
    SetLE32(b, 0x20, rank_off);
    b[0x24] = 30;
    b[0x26] = 22;
    SetLE32(b, 0x2C + 8, 0b110); // code points 65 and 66
    const std::uint8_t r0[8] = {1, 0x10, 0, 3, 4, 1, 0xFF, 4};
    const std::uint8_t r1[8] = {4, 0, 0, 3, 4, 2, 1, 4};
    std::memcpy(b.data() + rec_off, r0, 8);
    std::memcpy(b.data() + rec_off + 8, r1, 8);
    // name: "Tést" in UTF-16 LE, then NUL
    for (const std::uint16_t u : {std::uint16_t{'T'}, std::uint16_t{0xE9}, std::uint16_t{'s'},
                                  std::uint16_t{'t'}, std::uint16_t{0}}) {
        PutLE16(b, u);
    }
    return b;
}

void WriteFile(const fs::path& p, const Bytes& b) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f.write(reinterpret_cast<const char*>(b.data()), static_cast<std::streamsize>(b.size()));
}

Bytes ReadFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

std::string Normalised(const fs::path& p) {
    const Bytes b = ReadFile(p);
    std::string s;
    for (const auto c : b) {
        if (c != '\r') {
            s.push_back(static_cast<char>(c));
        }
    }
    return s;
}

Image ReadPng(const fs::path& p) {
    const Bytes b = ReadFile(p);
    int w = 0, h = 0, n = 0;
    Image img;
    if (b.empty()) {
        return img;
    }
    unsigned char* px = stbi_load_from_memory(b.data(), static_cast<int>(b.size()), &w, &h, &n, 4);
    if (px != nullptr) {
        img.w = w;
        img.h = h;
        img.rgba.assign(px, px + static_cast<std::size_t>(w) * h * 4);
        stbi_image_free(px);
    }
    return img;
}

// ---- synthetic checks --------------------------------------------------------------------------

void TestUtfAndCpk(const fs::path& work) {
    const Bytes t = MakeUtf("T", {{"A", 4}, {"S", 0xA}, {"Q", 6}},
                            {{{7, ""}, {0, "x"}, {0x123456789ull, ""}}, {{9, ""}, {0, "yz"}, {1, ""}}});
    for (const bool masked : {false, true}) {
        const UtfTable u = ReadUtf(masked ? UtfUnmask(t) : t);
        CHECK(u.name == "T");
        CHECK(u.rows.size() == 2);
        CHECK(u.rows[0].at("A").Int() == 7 && u.rows[1].at("A").Int() == 9);
        CHECK(u.rows[1].at("S").s == "yz");
        CHECK(u.rows[0].at("Q").Int() == 0x123456789ull);
    }
    CHECK(UtfUnmask(UtfUnmask(t)) == t);
    CHECK_THROWS([] { ReadUtf(B("nope nope nope nope nope nope nope")); });

    // CRILAYLA: literals only, and literals + one long overlapping copy
    Bytes full(0x100 + 300);
    for (std::size_t i = 0; i < full.size(); ++i) {
        full[i] = static_cast<std::uint8_t>(i * 7 + 3);
    }
    CHECK(Crilayla(MakeCrilayla(full, 1000, 0)) == full);
    Bytes rep(0x100 + 600);
    for (std::size_t i = 0; i < rep.size(); ++i) {
        rep[i] = static_cast<std::uint8_t>("ABCDE"[i % 5]);
    }
    CHECK(Crilayla(MakeCrilayla(rep, 5, 5)) == rep);
    CHECK_THROWS([] { Crilayla(B("CRILAYLX0000000000000000")); });

    // CPK: plain and CRILAYLA entries, masked header
    const Bytes plain = B("hello, archive");
    const fs::path p = work / "unit.cpk";
    WriteFile(p, MakeCpk({{"dir/a.bin", plain}, {"b.bin", MakeCrilayla(full, 1000, 0)}}, true));
    Cpk c(p);
    CHECK(c.Files().size() == 2);
    CHECK(c.Files()[0].name == "dir/a.bin" && c.Files()[1].name == "b.bin");
    CHECK(c.Files()[0].extract == plain.size() + 7);
    const CpkEntry* a = c.Find("dir/a.bin");
    CHECK(a != nullptr && c.Read(*a) == plain);
    const CpkEntry* b = c.Find("b.bin");
    CHECK(b != nullptr && c.Read(*b) == full);
    CHECK(c.Find("nope") == nullptr);
}

void TestCompression() {
    // $CL0: literal run, then an overlapping copy
    const Bytes lz{0x06, 'a', 'b', 'c', static_cast<std::uint8_t>((5 << 1) | 1), 3};
    CHECK(LzCl0(lz, 8) == B("abcabcab"));
    CHECK_THROWS([&] { LzCl0(lz, 9); });
    CHECK_THROWS([] { LzCl0(Bytes{0x03, 9}, 1); });

    // Huffman: a = 0, b = 10, c = 11 ; "abcab" = 0 10 11 0 10 -> 0101 1010 (padded)
    Bytes h;
    PutLE32(h, 0 | (1u << 19) | (std::uint32_t{'a'} << 24));
    PutLE32(h, 2 | (2u << 19) | (std::uint32_t{'b'} << 24));
    PutLE32(h, 3 | (2u << 19) | (std::uint32_t{'c'} << 24));
    h.push_back(0x5A);
    CHECK(HuffDecode(5, 3, h) == B("abcab"));
    CHECK_THROWS([&] { HuffDecode(9, 3, h); });
    Bytes one;
    PutLE32(one, std::uint32_t{'z'} << 24);
    CHECK(HuffDecode(4, 1, one) == B("zzzz"));

    // $CMP with all chunk kinds: $CR0, $CL0, top-level $CH0 (8-bit codes), $CLH
    Bytes ch_table;
    for (std::uint32_t s = 0; s < 256; ++s) {
        PutLE32(ch_table, s | (8u << 19) | (s << 24));
    }
    const auto chunk = [](std::string_view tag, std::uint32_t usize, const Bytes& payload,
                          std::uint32_t extra) {
        Bytes c = B(tag);
        PutBE32(c, usize);
        PutBE32(c, static_cast<std::uint32_t>(payload.size() + 16));
        PutBE32(c, extra);
        Append(c, payload);
        return c;
    };
    Bytes ch_payload = ch_table;
    Append(ch_payload, "HUF!");
    // $CLH: a $CH0 block whose output is the $CL0 chunk for "abcabcab"
    const Bytes inner_cl0 = chunk("$CL0", 8, lz, 0);
    Bytes ch0 = B("$CH0");
    PutBE32(ch0, static_cast<std::uint32_t>(inner_cl0.size()));
    PutBE32(ch0, static_cast<std::uint32_t>(ch_table.size() + inner_cl0.size()));
    PutBE32(ch0, 256);
    Append(ch0, ch_table);
    Append(ch0, inner_cl0);
    Bytes body;
    Append(body, chunk("$CR0", 3, B("xyz"), 0));
    Append(body, chunk("$CL0", 8, lz, 0));
    Append(body, chunk("$CH0", 4, ch_payload, 256));
    Append(body, chunk("$CLH", 8, ch0, 0));
    Bytes cmp = B("$CMP");
    PutBE32(cmp, static_cast<std::uint32_t>(body.size() + 0x20));
    cmp.resize(0x10, 0);
    PutBE32(cmp, 3 + 8 + 4 + 8);
    PutBE32(cmp, 0);
    cmp.resize(0x20, 0);
    Append(cmp, body);
    CHECK(Uncmp(cmp) == B("xyzabcabcabHUF!abcabcab"));
    CHECK(Uncmp(B("plain")) == B("plain"));

    // packs: nested and compressed; repeated paths keep their first position, last bytes
    const Bytes inner = MakePack({{"x.srd", B("$CFHx")}, {"y.bin", B("y")}});
    const Bytes outer = MakePack({{"sub_m.pak", MakeCmpStored(inner)}, {"z", B("z1")}, {"z", B("z2")}});
    const Leaves lv = Walk(MakeCmpStored(outer));
    CHECK(lv.size() == 3);
    CHECK(lv[0].first == "sub_m.pak/x.srd" && lv[0].second == B("$CFHx"));
    CHECK(lv[1].first == "sub_m.pak/y.bin");
    CHECK(lv[2].first == "z" && lv[2].second == B("z2"));
    CHECK(Walk(B("leaf")).size() == 1 && Walk(B("leaf"))[0].first.empty());

    // texture-data pairing and SRD name matching
    Leaves vl;
    vl.emplace_back("sub_v.pak/x.srdv", B("v"));
    vl.emplace_back("sub_v.pak/f.srdv", B("f"));
    vl.emplace_back("sub_v.pak/a_very_long_file_name_cut_here_x", B("t"));
    CHECK(PairVName("sub_m.pak/x.srd", vl) == std::optional<std::string>("sub_v.pak/x.srdv"));
    CHECK(PairVName("sub_m.pak/f.stx", vl) == std::optional<std::string>("sub_v.pak/f.srdv"));
    CHECK(PairVName("sub_m.pak/a_very_long_file_name_cut_here_m", vl) ==
          std::optional<std::string>("sub_v.pak/a_very_long_file_name_cut_here_x"));
    CHECK(!PairVName("other/x.srd", vl).has_value());
    CHECK(SrdMatches("p/q/online_bg.srd", "online_bg.srd"));
    CHECK(SrdMatches("p/online_kensaku_kekka_US.s", "online_kensaku_kekka_US.srd"));
    CHECK(SrdMatches("p/online_kensaku_kekka_US.", "online_kensaku_kekka_US.srd"));
    CHECK(!SrdMatches("p/short.s", "short.srd"));
    CHECK(Stem("pl_000.tga") == "pl_000" && Stem("a.b.c") == "a.b" && Stem(".rc") == ".rc" &&
          Stem("noext") == "noext");
}

void TestTextures() {
    // BC1: red / blue endpoints, 4-colour mode; and 3-colour mode with transparent texel
    std::uint8_t bc1[8] = {0x00, 0xF8, 0x1F, 0x00, 0b11100100, 0, 0, 0};
    Block k = DecodeBc1(bc1);
    CHECK((k[0] == std::array<std::uint8_t, 4>{255, 0, 0, 255}));
    CHECK((k[1] == std::array<std::uint8_t, 4>{0, 0, 255, 255}));
    CHECK((k[2] == std::array<std::uint8_t, 4>{170, 0, 85, 255}));
    CHECK((k[3] == std::array<std::uint8_t, 4>{85, 0, 170, 255}));
    std::uint8_t bc1a[8] = {0x1F, 0x00, 0x00, 0xF8, 0b11100100, 0, 0, 0};
    k = DecodeBc1(bc1a);
    CHECK((k[2] == std::array<std::uint8_t, 4>{127, 0, 127, 255}));
    CHECK((k[3] == std::array<std::uint8_t, 4>{0, 0, 0, 0}));
    // BC4 both palettes
    std::uint8_t bc4[8] = {200, 100, 0b10001000, 0, 0, 0, 0, 0}; // idx0=0, idx1=1, idx2=2
    k = DecodeBc4(bc4);
    CHECK(k[0][0] == 200 && k[1][0] == 100 && k[2][0] == (6 * 200 + 100) / 7 && k[0][3] == 255);
    std::uint8_t bc4b[8] = {100, 200, 0xF6, 0x01, 0, 0, 0, 0}; // indices 6, 6, 7
    k = DecodeBc4(bc4b);
    CHECK(k[0][0] == 0 && k[1][0] == 0 && k[2][0] == 255);
    // BC2 alpha nibbles, BC3 = BC4 alpha + BC1 colour, BC5 = two BC4 channels
    std::uint8_t bc2[16] = {0x21, 0, 0, 0, 0, 0, 0, 0xF0, 0x00, 0xF8, 0x1F, 0x00, 0, 0, 0, 0};
    k = DecodeBc2(bc2);
    CHECK(k[0][3] == 17 && k[1][3] == 34 && k[15][3] == 255 && k[0][0] == 255);
    std::uint8_t bc3[16] = {200, 100, 0b10001000, 0, 0, 0, 0, 0, 0x00, 0xF8, 0x1F, 0x00, 1, 0, 0, 0};
    k = DecodeBc3(bc3);
    CHECK(k[0][3] == 200 && k[1][3] == 100 && k[0][2] == 255 && k[1][0] == 255);
    std::uint8_t bc5[16] = {200, 100, 0, 0, 0, 0, 0, 0, 10, 20, 0, 0, 0, 0, 0, 0};
    k = DecodeBc5(bc5);
    CHECK(k[0][0] == 200 && k[0][1] == 10 && k[0][2] == 0 && k[0][3] == 255);
    // BC7 mode 6: all endpoints 127 with P = 1 -> solid white; reserved mode -> zeros
    std::uint8_t bc7[16] = {};
    {
        int pos = 0;
        const auto put = [&](std::uint32_t v, int n) {
            for (int i = 0; i < n; ++i, ++pos) {
                if ((v >> i) & 1) {
                    bc7[pos >> 3] |= static_cast<std::uint8_t>(1 << (pos & 7));
                }
            }
        };
        put(1u << 6, 7);
        for (int i = 0; i < 8; ++i) {
            put(127, 7);
        }
        put(1, 1);
        put(1, 1);
    }
    k = DecodeBc7(bc7);
    CHECK((k[0] == std::array<std::uint8_t, 4>{255, 255, 255, 255}));
    CHECK((k[15] == std::array<std::uint8_t, 4>{255, 255, 255, 255}));
    std::uint8_t bc7z[16] = {};
    k = DecodeBc7(bc7z);
    CHECK((k[7] == std::array<std::uint8_t, 4>{0, 0, 0, 0}));

    // tiled layout round trip through DecodeTexture (24x8 BGRA8: tiled size 768, Z-order 1024)
    Bytes bgra(24 * 8 * 4);
    std::mt19937 rng(7);
    for (auto& v : bgra) {
        v = static_cast<std::uint8_t>(rng());
    }
    TextureRec rec;
    rec.width = 24, rec.height = 8, rec.pitch = 96, rec.format = 0x01, rec.mips = 1;
    const Bytes tiled = TileBgra8(bgra, 24, 8);
    rec.pieces.push_back({4, 0, static_cast<std::uint32_t>(tiled.size())});
    CHECK(TextureLayout(rec) == Layout::Tiled);
    Image img = DecodeTexture(rec, tiled);
    bool same = img.w == 24 && img.h == 8;
    for (int i = 0; same && i < 24 * 8; ++i) {
        same = img.rgba[i * 4] == bgra[i * 4 + 2] && img.rgba[i * 4 + 1] == bgra[i * 4 + 1] &&
               img.rgba[i * 4 + 2] == bgra[i * 4] && img.rgba[i * 4 + 3] == bgra[i * 4 + 3];
    }
    CHECK(same);
    // linear layout (data smaller than a tile row), Z-order with mips, ambiguous
    rec.pieces[0].size = 24 * 7 * 4;
    CHECK(TextureLayout(rec) == Layout::Linear);
    CHECK_THROWS([&] { DecodeTexture(rec, tiled); }); // rows run past the data
    rec.pieces[0].size = 32 * 8 * 4 + 16 * 4 * 4 + 8 * 2 * 4 + 4 * 1 * 4;
    rec.mips = 4;
    CHECK(TextureLayout(rec) == Layout::Morton);
    rec.width = 16, rec.mips = 1, rec.pieces[0].size = 16 * 8 * 4;
    CHECK(TextureLayout(rec) == Layout::Ambiguous);
    rec.format = 0x42;
    CHECK_THROWS([&] { DecodeTexture(rec, tiled); });
    // Z-order: element i of a 4x4 square sits at x = odd bits, y = even bits
    Bytes z(16);
    for (int i = 0; i < 16; ++i) {
        z[i] = static_cast<std::uint8_t>(i);
    }
    int pw = 0;
    const Bytes uz = UnswizzleMorton(z, 4, 4, 1, pw);
    CHECK(pw == 4 && uz[1] == 2 && uz[4] == 1 && uz[5] == 3);

    Bytes add{255, 0, 0, 255, 100, 50, 0, 255, 0, 0, 0, 255};
    AdditiveToAlpha(add);
    CHECK((add == Bytes{255, 0, 0, 255, 255, 127, 0, 100, 0, 0, 0, 0}));
}

void TestFont() {
    const FontInfo f = ParseSpft(SpftBlob());
    CHECK(f.version == 6 && f.size == 24 && f.line_height == 30 && f.ascent == 22);
    CHECK(f.glyph_count == 2 && f.glyphs.size() == 2);
    CHECK(f.source_font == "T\xC3\xA9st");
    CHECK(f.glyphs[0].first == 65 && f.glyphs[0].second.x == 1 && f.glyphs[0].second.y == 1);
    CHECK(f.glyphs[0].second.right == -1 && f.glyphs[0].second.advance == 1 + 3 - 1);
    CHECK(f.glyphs[1].first == 66 && f.glyphs[1].second.x == 4 && f.glyphs[1].second.advance == 6);
    CHECK_THROWS([] { ParseSpft(B("NOPE0000000000000000000000000000000000000000000000")); });
}

// A small game folder with the hub's resident packs: two sprites and the font.
void TestLauncherList() {
    Image img;
    img.w = 5, img.h = 4;
    img.rgba.assign(5 * 4 * 4, 0);
    CHECK(OpaqueRect(img) == (std::array<int, 4>{0, 0, 5, 4})); // nothing drawn: the whole image
    img.rgba[(2 * 5 + 1) * 4 + 3] = 1;
    img.rgba[(3 * 5 + 3) * 4 + 3] = 255;
    CHECK(OpaqueRect(img) == (std::array<int, 4>{1, 2, 3, 2}));
    // every launcher sprite name is new (no clash with the hub's) and every pack it names exists
    const auto names = LauncherSpriteNames();
    CHECK(names.size() == 25);
    for (const auto& n : names) {
        CHECK(n.rfind("ln_", 0) == 0);
        for (const auto& h : HubSprites()) {
            CHECK(h.name != n);
        }
    }
    for (const auto& sp : LauncherSprites()) {
        bool found = false;
        for (const auto& pk : LauncherPacks()) {
            found = found || pk.key == sp.pack;
        }
        CHECK(found);
    }
}

void TestBuildSynthetic(const fs::path& work) {
    const fs::path game = work / "game";
    const fs::path data = game / "data" / "PS4";
    Bytes win(24 * 8 * 4), glow(24 * 8 * 4);
    for (std::size_t i = 0; i < win.size(); i += 4) {
        win[i] = 40, win[i + 1] = 80, win[i + 2] = 200, win[i + 3] = 255; // BGRA
        glow[i] = 0, glow[i + 1] = 50, glow[i + 2] = 100, glow[i + 3] = 255;
    }
    const Bytes tw = TileBgra8(win, 24, 8), tg = TileBgra8(glow, 24, 8);
    const auto sz = static_cast<std::uint32_t>(tw.size());
    const Bytes srd = MakeSrd({{"window_000.tga", 24, 8, sz}, {"carsol_000.tga", 24, 8, sz}});
    Bytes srdv = tw;
    Append(srdv, tg);
    const Bytes font = MakeSrd({{"font.bmp", 24, 8, sz}}, "font_table", SpftBlob());
    const Bytes m = MakePack({{"hanyou_window.srd", srd}});
    const Bytes v = MakePack({{"hanyou_window.srdv", srdv}});
    const Bytes fm = MakePack({{"font.stx", font}});
    const Bytes fv = MakePack({{"font.srdv", tw}});
    // the texture half is stored CRILAYLA-compressed, as some of the game's entries are
    WriteFile(data / "partition_op_game_ps4.cpk",
              MakeCpk({{"game/resident/game_resident_ALL_m.pak", MakeCmpStored(m)},
                       {"game/resident/game_resident_ALL_v.pak", MakeCrilayla(MakeCmpStored(v), 1000000, 0)},
                       {"game/resident/game_resident_US_m.pak", fm},
                       {"game/resident/game_resident_US_v.pak", fv}},
                      false));

    // launcher art: the paper from the menu background pack, and the logo only in the EU pack (the
    // US one is the first choice, so this is the fallback), drawn in the middle of a clear image
    Bytes logo(24 * 8 * 4, 0);
    for (int y = 2; y < 6; ++y) {
        for (int x = 4; x < 12; ++x) {
            const std::size_t p = (static_cast<std::size_t>(y) * 24 + x) * 4;
            logo[p] = 10, logo[p + 1] = 200, logo[p + 2] = 250, logo[p + 3] = 255;
        }
    }
    const Bytes tl = TileBgra8(logo, 24, 8);
    WriteFile(data / "partition_op_progress_ps4.cpk",
              MakeCpk({{"progress/bg/progress_bg_ALL_m.pak",
                        MakePack({{"common_bg.srd", MakeSrd({{"bg_000.tga", 24, 8, sz}})}})},
                       {"progress/bg/progress_bg_ALL_v.pak", MakePack({{"common_bg.srdv", tw}})},
                       {"progress/title/progress_scene_title_logo_EU_ALL_m.pak",
                        MakePack({{"title_logo_texture_EU.srd",
                                   MakeSrd({{"title_logo_tx_logo_OUSHU.tga", 24, 8, sz}})}})},
                       {"progress/title/progress_scene_title_logo_EU_ALL_v.pak",
                        MakePack({{"title_logo_texture_EU.srdv", tl}})}},
                      false));

    CHECK(FindGameData(game) == std::optional<fs::path>(data));
    CHECK(!FindGameData(work / "nowhere").has_value());

    const fs::path art = work / "art";
    fs::remove_all(art); // a fresh folder each run
    CHECK(NeedsBuild(art));
    {
        const BuildResult probe = BuildHubArt(data, work / "probe");
        if (probe.sprites != 2) {
            for (const auto& n : probe.notes) {
                std::printf("  note: %s\n", n.c_str());
            }
        }
        fs::remove_all(work / "probe");
    }
    const BuildResult r = PrepareHubArt(data, art);
    CHECK(r.sprites == 2);
    CHECK(r.font);
    CHECK(r.missing.size() == HubSprites().size() - 2);
    CHECK(r.launcher_sprites == 2);
    CHECK(r.launcher_missing.size() == LauncherSpriteNames().size() - 2);
    CHECK(std::find(r.launcher_missing.begin(), r.launcher_missing.end(), "ln_logo") ==
          r.launcher_missing.end());
    CHECK(!fs::exists(work / "art.new"));
    CHECK(!NeedsBuild(art));

    const auto j = nlohmann::json::parse(Normalised(art / "manifest.json"));
    CHECK(j.at("version") == 1);
    CHECK(j.at("extractor") == kExtractorVersion);
    CHECK(j.at("sprites").size() == 2);
    CHECK(j.at("sprites").at("dlg_left").at("nine") == nlohmann::json({0, 40, 0, 40}));
    CHECK(j.at("sprites").at("dlg_left").at("size") == nlohmann::json({24, 8}));
    CHECK(!j.at("sprites").at("btn_focus").contains("nine"));
    CHECK(j.at("font").at("glyphs") == 2);
    const auto& ls = j.at("launcher").at("sprites");
    CHECK(ls.size() == 2);
    CHECK(ls.at("ln_paper").at("size") == nlohmann::json({24, 8}));
    CHECK(!ls.at("ln_paper").contains("rect"));
    CHECK(ls.at("ln_logo").at("rect") == nlohmann::json({4, 2, 8, 4}));
    const Image lg = ReadPng(art / "sprites" / "ln_logo.png");
    CHECK(lg.w == 24 && lg.h == 8 && lg.rgba[3] == 0);
    CHECK(j.at("layout") == "hub_layout.json");
    const Image dl = ReadPng(art / "sprites" / "dlg_left.png");
    CHECK(dl.w == 24 && dl.h == 8 && dl.rgba[0] == 200 && dl.rgba[1] == 80 && dl.rgba[2] == 40);
    const Image bf = ReadPng(art / "sprites" / "btn_focus.png");
    CHECK(bf.w == 24 && bf.rgba[0] == 255 && bf.rgba[1] == 127 && bf.rgba[2] == 0 && bf.rgba[3] == 100);
    const Image fa = ReadPng(art / "font" / "font_atlas.png");
    CHECK(fa.w == 24 && fa.rgba[0] == 255 && fa.rgba[3] == 200);
    const auto fj = nlohmann::ordered_json::parse(Normalised(art / "font" / "font_metrics.json"));
    CHECK(fj.at("source_font") == "T\xC3\xA9st");
    CHECK(fj.at("glyphs").at("0041").at("advance") == 3);
    CHECK(fj.at("atlas").at("format") == "bgra8");
    CHECK(fj.begin().key() == "version" && std::prev(fj.end()).key() == "atlas");
    const Bytes lay = ReadFile(art / "hub_layout.json");
    CHECK(std::string(lay.begin(), lay.end()) == HubLayoutJson());
    CHECK(!nlohmann::json::parse(HubLayoutJson()).empty());

    // an older extractor's folder (or a hand-made one) is rebuilt; a broken manifest too
    {
        auto old = j;
        old["extractor"] = 0;
        std::ofstream(art / "manifest.json") << old.dump(1);
    }
    CHECK(NeedsBuild(art));
    if (!g_no_throw) { // the JSON parser reports this with an exception
        std::ofstream(art / "manifest.json") << "{ not json";
        CHECK(NeedsBuild(art));
    }
    // rebuilding over an existing folder keeps unrelated files and replaces ours
    WriteFile(art / "notes.txt", B("mine"));
    WriteFile(art / "sprites" / "stale.png", B("x"));
    PrepareHubArt(data, art);
    CHECK(!NeedsBuild(art));
    CHECK(fs::exists(art / "notes.txt"));
    CHECK(!fs::exists(art / "sprites" / "stale.png"));
    // no game data: nothing extracted, folder untouched
    CHECK_THROWS([&] { PrepareHubArt(work / "nowhere", art); });
    CHECK(!NeedsBuild(art));
}

// ---- comparison with the Python tool -----------------------------------------------------------

// Reference records written by the test script with jsassets.py: kind, params, input, output.
void TestPyBlocks(const fs::path& file) {
    const Bytes all = ReadFile(file);
    if (all.empty()) {
        std::printf("CHECK FAILED: no reference blocks in %s\n", file.string().c_str());
        ++g_checks, ++g_failures;
        return;
    }
    std::size_t p = 0;
    std::map<int, std::pair<int, int>> stats; // kind -> (records, mismatches)
    while (p + 17 <= all.size()) {
        const int kind = all[p];
        const std::uint32_t a = LE32(all, p + 1), b = LE32(all, p + 5);
        const std::uint32_t c = LE32(all, p + 9), nin = LE32(all, p + 13);
        p += 17;
        const ByteView in(all.data() + p, nin);
        p += nin;
        const std::uint32_t nout = LE32(all, p);
        p += 4;
        const ByteView want(all.data() + p, nout);
        p += nout;
        Bytes got;
        switch (kind) {
        case 1: case 2: case 3: case 4: case 5: case 6: {
            using Fn = Block (*)(const std::uint8_t*);
            const Fn fns[] = {DecodeBc1, DecodeBc2, DecodeBc3, DecodeBc4, DecodeBc5, DecodeBc7};
            const Block k = fns[kind - 1](in.data());
            for (const auto& px : k) {
                got.insert(got.end(), px.begin(), px.end());
            }
            break;
        }
        case 7:
            got.assign(in.begin(), in.end());
            AdditiveToAlpha(got);
            break;
        case 8:
            got = UntilePs4(in, static_cast<int>(a), static_cast<int>(b), static_cast<int>(c));
            break;
        case 9: {
            int pw = 0;
            got = UnswizzleMorton(in, static_cast<int>(a), static_cast<int>(b), static_cast<int>(c), pw);
            got.push_back(static_cast<std::uint8_t>(pw));
            break;
        }
        case 10: {
            Image img{static_cast<int>(a), static_cast<int>(b), Bytes(in.begin(), in.end())};
            const double r = Roughness(img);
            got.resize(8);
            std::memcpy(got.data(), &r, 8);
            break;
        }
        case 11: { // a whole $TXR record decoded: in = TXR header + data
            TextureRec rec;
            rec.tiling = LE16(in, 4), rec.width = LE16(in, 6), rec.height = LE16(in, 8);
            rec.pitch = LE16(in, 10), rec.format = in[12], rec.mips = in[13];
            rec.pieces.push_back({4, 0, static_cast<std::uint32_t>(nin - 16)});
            try {
                const Image img = DecodeTexture(rec, in.subspan(16));
                got = img.rgba;
            } catch (const std::exception&) {
                got = B("ERROR");
            }
            break;
        }
        default:
            std::printf("CHECK FAILED: unknown reference kind %d\n", kind);
            ++g_failures;
            return;
        }
        auto& st = stats[kind];
        ++st.first;
        ++g_checks;
        if (!std::equal(got.begin(), got.end(), want.begin(), want.end())) {
            ++st.second;
            ++g_failures;
            if (st.second <= 3) {
                std::printf("CHECK FAILED: reference kind %d record %d differs\n", kind, st.first);
            }
        }
    }
    const char* names[] = {"", "bc1", "bc2", "bc3", "bc4", "bc5", "bc7", "additive", "untile",
                           "morton", "roughness", "texture"};
    for (const auto& [k, st] : stats) {
        std::printf("RESULT py_ref_%s %d/%d equal\n", names[k], st.first - st.second, st.first);
    }
}

void TestGame(const fs::path& game, const fs::path& py, const fs::path& layout, const fs::path& work) {
    const auto data = FindGameData(game);
    if (!data) {
        std::printf("RESULT game skipped (no game data under %s)\n", game.string().c_str());
        return;
    }
    const fs::path out = work / "cpp_art";
    const auto t0 = std::chrono::steady_clock::now();
    const BuildResult r = BuildHubArt(*data, out);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("RESULT extraction_seconds %.2f\n", secs);
    std::printf("RESULT cpp_sprites %d (font %s)\n", r.sprites, r.font ? "yes" : "no");
    for (const auto& n : r.notes) {
        std::printf("  note: %s\n", n.c_str());
    }
    // the second run must be just as fast-ish and give the same files: covered by the comparison
    CHECK(r.sprites > 0);
    CHECK(r.font);
    // the launcher's art: every piece found in the player's copy, pictures trimmed to their panel
    std::printf("RESULT launcher_sprites %d (missing %zu)\n", r.launcher_sprites, r.launcher_missing.size());
    for (const auto& n : r.launcher_missing) {
        std::printf("  launcher missing: %s\n", n.c_str());
    }
    CHECK(r.launcher_missing.empty());
    {
        std::ifstream lin(out / "manifest.json");
        const auto lj = nlohmann::json::parse(lin).at("launcher").at("sprites");
        CHECK(lj.size() == LauncherSpriteNames().size());
        for (const auto& [name, ent] : lj.items()) {
            const Image im = ReadPng(out / ent.at("file").get<std::string>());
            CHECK(im.w > 0 && im.h > 0);
            if (ent.contains("rect")) {
                const auto rc = ent.at("rect");
                CHECK(rc[0].get<int>() + rc[2].get<int>() <= im.w && rc[1].get<int>() + rc[3].get<int>() <= im.h);
            }
        }
    }

    if (!layout.empty()) {
        CHECK(Normalised(layout) == HubLayoutJson()); // the built-in layout is the tool's file
    }
    if (py.empty()) {
        return;
    }
    std::ifstream pin(py / "manifest.json"), cin(out / "manifest.json");
    auto pj = nlohmann::json::parse(pin);
    auto cj = nlohmann::json::parse(cin);
    const auto norm = [](nlohmann::json j) {
        for (const char* k : {"source", "extractor", "layout_hash", "launcher"}) {
            j.erase(k);
        }
        return j;
    };
    CHECK(norm(pj) == norm(cj));
    CHECK(pj.at("sprites").size() == cj.at("sprites").size());
    int equal = 0, total = 0;
    long long px_total = 0, px_diff = 0;
    int max_delta = 0;
    for (const auto& [name, ent] : pj.at("sprites").items()) {
        ++total;
        const std::string file = ent.at("file").get<std::string>();
        const Image a = ReadPng(py / file), b = ReadPng(out / file);
        bool same = a.w == b.w && a.h == b.h && a.w > 0 && a.rgba.size() == b.rgba.size();
        if (same) {
            long long d = 0;
            for (std::size_t i = 0; i < a.rgba.size(); ++i) {
                const int delta = std::abs(int{a.rgba[i]} - int{b.rgba[i]});
                max_delta = std::max(max_delta, delta);
                d += delta != 0;
            }
            px_total += static_cast<long long>(a.rgba.size() / 4);
            px_diff += d;
            same = d == 0;
        }
        ++g_checks;
        if (same) {
            ++equal;
        } else {
            ++g_failures;
            std::printf("CHECK FAILED: sprite %s differs (%dx%d vs %dx%d)\n", name.c_str(), a.w, a.h,
                        b.w, b.h);
        }
    }
    std::printf("RESULT sprites_pixel_equal %d/%d (%lld pixels, %lld channel values differ, max delta %d)\n",
                equal, total, px_total, px_diff, max_delta);
    std::printf("RESULT python_missing %d cpp_missing %zu\n",
                static_cast<int>(HubSprites().size()) - total, r.missing.size() - (r.font ? 0 : 1));
    // font atlas, metrics, layout
    const Image fa = ReadPng(py / "font" / "font_atlas.png"), fb = ReadPng(out / "font" / "font_atlas.png");
    const bool fsame = fa.w > 0 && fa.w == fb.w && fa.h == fb.h && fa.rgba == fb.rgba;
    CHECK(fsame);
    std::printf("RESULT font_atlas %dx%d %s\n", fa.w, fa.h, fsame ? "pixel equal" : "DIFFERS");
    const bool msame = Normalised(py / "font" / "font_metrics.json") ==
                       Normalised(out / "font" / "font_metrics.json");
    CHECK(msame);
    std::printf("RESULT font_metrics_json %s\n", msame ? "byte equal (line ends aside)" : "DIFFERS");
    const bool lsame = Normalised(py / "hub_layout.json") == Normalised(out / "hub_layout.json");
    CHECK(lsame);
    std::printf("RESULT hub_layout_json %s\n", lsame ? "byte equal" : "DIFFERS");
    std::printf("RESULT manifest %s\n", norm(pj) == norm(cj) ? "equal (source/extractor/layout_hash aside)" : "DIFFERS");
}

} // namespace

int main(int argc, char** argv) {
    fs::path work = fs::temp_directory_path() / "hub_art_test", game, py, layout, blocks;
    for (int i = 1; i < argc; ++i) {
        if (std::string(argv[i]) == "--no-throw-checks") {
            g_no_throw = true;
        }
    }
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string a = argv[i];
        if (a == "--no-throw-checks") {
            --i;
            continue;
        }
        (a == "--work" ? work : a == "--game" ? game : a == "--py" ? py : a == "--layout" ? layout
                                                                    : blocks) = fs::path(argv[i + 1]);
    }
    fs::create_directories(work);
    try {
        TestUtfAndCpk(work);
        TestCompression();
        TestTextures();
        TestFont();
        TestLauncherList();
        TestBuildSynthetic(work);
        if (!blocks.empty()) {
            TestPyBlocks(blocks);
        }
        if (!game.empty()) {
            TestGame(game, py, layout, work);
        }
    } catch (const std::exception& e) {
        std::printf("CHECK FAILED: exception: %s\n", e.what());
        ++g_failures;
    }
    std::printf("hub_art_test: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
