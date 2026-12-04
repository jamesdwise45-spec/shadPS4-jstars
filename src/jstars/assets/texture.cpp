// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "jstars/assets/texture.h"

namespace JStars::Assets {

namespace {

using RGB = std::array<int, 3>;

RGB Rgb565(unsigned c) {
    const int r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    return {(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)};
}

unsigned Le16(const std::uint8_t* b) {
    return b[0] | (b[1] << 8);
}
std::uint64_t Le64(const std::uint8_t* b) {
    std::uint64_t v = 0;
    for (int i = 7; i >= 0; --i) {
        v = (v << 8) | b[i];
    }
    return v;
}

Block Bc1Colors(const std::uint8_t* b, bool bc1_alpha) {
    const unsigned c0 = Le16(b), c1 = Le16(b + 2);
    const std::uint32_t idx = b[4] | (b[5] << 8) | (b[6] << 16) | (std::uint32_t{b[7]} << 24);
    const RGB a = Rgb565(c0), c = Rgb565(c1);
    std::array<std::array<std::uint8_t, 4>, 4> pal{};
    const auto set = [&](int k, int r, int g, int bl, int al) {
        pal[k] = {static_cast<std::uint8_t>(r), static_cast<std::uint8_t>(g),
                  static_cast<std::uint8_t>(bl), static_cast<std::uint8_t>(al)};
    };
    set(0, a[0], a[1], a[2], 255);
    set(1, c[0], c[1], c[2], 255);
    if (c0 > c1 || !bc1_alpha) {
        set(2, (2 * a[0] + c[0]) / 3, (2 * a[1] + c[1]) / 3, (2 * a[2] + c[2]) / 3, 255);
        set(3, (a[0] + 2 * c[0]) / 3, (a[1] + 2 * c[1]) / 3, (a[2] + 2 * c[2]) / 3, 255);
    } else {
        set(2, (a[0] + c[0]) / 2, (a[1] + c[1]) / 2, (a[2] + c[2]) / 2, 255);
        set(3, 0, 0, 0, 0);
    }
    Block out;
    for (int i = 0; i < 16; ++i) {
        out[i] = pal[(idx >> (2 * i)) & 3];
    }
    return out;
}

std::array<std::uint8_t, 16> Bc4Values(const std::uint8_t* b) {
    const int a0 = b[0], a1 = b[1];
    std::uint64_t bits = 0;
    for (int i = 7; i >= 2; --i) {
        bits = (bits << 8) | b[i];
    }
    int pal[8];
    pal[0] = a0;
    pal[1] = a1;
    if (a0 > a1) {
        for (int i = 1; i <= 6; ++i) {
            pal[1 + i] = ((7 - i) * a0 + i * a1) / 7;
        }
    } else {
        for (int i = 1; i <= 4; ++i) {
            pal[1 + i] = ((5 - i) * a0 + i * a1) / 5;
        }
        pal[6] = 0;
        pal[7] = 255;
    }
    std::array<std::uint8_t, 16> v{};
    for (int i = 0; i < 16; ++i) {
        v[i] = static_cast<std::uint8_t>(pal[(bits >> (3 * i)) & 7]);
    }
    return v;
}

// ---- BC7 ---------------------------------------------------------------------------------------

struct Bc7Mode {
    int ns, pb, rb, isb, cb, ab, epb, spb, ib, ib2;
};
constexpr Bc7Mode kModes[8] = {
    {3, 4, 0, 0, 4, 0, 1, 0, 3, 0}, {2, 6, 0, 0, 6, 0, 0, 1, 3, 0}, {3, 6, 0, 0, 5, 0, 0, 0, 2, 0},
    {2, 6, 0, 0, 7, 0, 1, 0, 2, 0}, {1, 0, 2, 1, 5, 6, 0, 0, 2, 3}, {1, 0, 2, 0, 7, 8, 0, 0, 2, 2},
    {1, 0, 0, 0, 7, 7, 1, 0, 4, 0}, {2, 6, 0, 0, 5, 5, 1, 0, 2, 0},
};

constexpr std::uint16_t kP2[64] = {
    0xcccc, 0x8888, 0xeeee, 0xecc8, 0xc880, 0xfeec, 0xfec8, 0xec80, 0xc800, 0xffec, 0xfe80,
    0xe800, 0xffe8, 0xff00, 0xfff0, 0xf000, 0xf710, 0x008e, 0x7100, 0x08ce, 0x008c, 0x7310,
    0x3100, 0x8cce, 0x088c, 0x3110, 0x6666, 0x366c, 0x17e8, 0x0ff0, 0x718e, 0x399c, 0xaaaa,
    0xf0f0, 0x5a5a, 0x33cc, 0x3c3c, 0x55aa, 0x9696, 0xa55a, 0x73ce, 0x13c8, 0x324c, 0x3bdc,
    0x6996, 0xc33c, 0x9966, 0x0660, 0x0272, 0x04e4, 0x4e40, 0x2720, 0xc936, 0x936c, 0x39c6,
    0x639c, 0x9336, 0x9cc6, 0x817e, 0xe718, 0xccf0, 0x0fcc, 0x7744, 0xee22};

constexpr const char* kP3[64] = {
    "0011001102210222", "0001001122112221", "0000200122112211", "0222002200110111",
    "0000000011221122", "0011001100220022", "0022002211111111", "0011001122112211",
    "0000000011112222", "0000111111112222", "0000111122222222", "0012001200120012",
    "0112011201120112", "0122012201220122", "0011011211221222", "0011200122002220",
    "0001001101121122", "0111001120012200", "0000112211221122", "0022002200221111",
    "0111011102220222", "0001000122212221", "0000001101220122", "0000110022102210",
    "0122012200110000", "0012001211222222", "0110122112210110", "0000011012211221",
    "0022110211020022", "0110011020022222", "0011012201220011", "0000200022112221",
    "0000000211221222", "0222002200120011", "0011001200220222", "0120012001200120",
    "0000111122220000", "0120120120120120", "0120201212010120", "0011220011220011",
    "0011112222000011", "0101010122222222", "0000000021212121", "0022112200221122",
    "0022001100220011", "0220122102201221", "0101222222220101", "0000212121212121",
    "0101010101012222", "0222011102220111", "0002111200021112", "0000211221122112",
    "0222011101110222", "0002111211120002", "0110011001102222", "0000000021122112",
    "0110011022222222", "0022001100110022", "0022112211220022", "0000000000002112",
    "0002000100020001", "0222122202221222", "0101222222222222", "0111201122012220",
};

constexpr int kA2[64] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
                         15, 2,  8,  2,  2,  8,  8,  15, 2,  8,  2,  2,  8,  8,  2,  2,
                         15, 15, 6,  8,  2,  8,  15, 15, 2,  8,  2,  2,  2,  15, 15, 6,
                         6,  2,  6,  8,  15, 15, 2,  2,  15, 15, 15, 15, 15, 2,  2,  15};
constexpr int kA3a[64] = {3,  3,  15, 15, 8,  3,  15, 15, 8,  8,  6,  6,  6,  5,  3,  3,
                          3,  3,  8,  15, 3,  3,  6,  10, 5,  8,  8,  6,  8,  5,  15, 15,
                          8,  15, 3,  5,  6,  10, 8,  15, 15, 3,  15, 5,  15, 15, 15, 15,
                          3,  15, 5,  5,  5,  8,  5,  10, 5,  10, 8,  13, 15, 12, 3,  3};
constexpr int kA3b[64] = {15, 8,  8,  3,  15, 15, 3,  8,  15, 15, 15, 15, 15, 15, 15, 8,
                          15, 8,  15, 3,  15, 8,  15, 8,  3,  15, 6,  10, 15, 15, 10, 8,
                          15, 3,  15, 10, 10, 8,  9,  10, 6,  15, 8,  15, 3,  6,  6,  8,
                          15, 3,  15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3,  15, 15, 8};

constexpr int kW2[4] = {0, 21, 43, 64};
constexpr int kW3[8] = {0, 9, 18, 27, 37, 46, 55, 64};
constexpr int kW4[16] = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

const int* Weights(int bits) {
    return bits == 2 ? kW2 : bits == 3 ? kW3 : kW4;
}

// ---- layouts -----------------------------------------------------------------------------------

int Ceil(int a, int b) {
    return (a + b - 1) / b * b;
}
std::uint64_t Pow2(std::uint64_t n) {
    std::uint64_t p = 1;
    while (p < n) {
        p <<= 1;
    }
    return p;
}

std::uint64_t MortonSize(std::uint64_t ew, std::uint64_t eh, int esize, int mips) {
    std::uint64_t total = 0;
    for (int k = 0; k < std::max(1, mips); ++k) {
        total += Pow2(ew) * Pow2(eh) * static_cast<std::uint64_t>(esize);
        ew = std::max<std::uint64_t>(1, (ew + 1) / 2);
        eh = std::max<std::uint64_t>(1, (eh + 1) / 2);
    }
    return total;
}

constexpr FormatInfo kBgra8{"bgra8", 4, 1}, kRgb565{"rgb565", 2, 1}, kBgra4{"bgra4", 2, 1},
    kBc1{"bc1", 8, 4}, kBc2{"bc2", 16, 4}, kBc3{"bc3", 16, 4}, kBc4{"bc4", 8, 4}, kBc5{"bc5", 16, 4},
    kBc7{"bc7", 16, 4};

} // namespace

const FormatInfo* FindFormat(std::uint8_t f) {
    switch (f) {
    case 0x01:
        return &kBgra8;
    case 0x02:
        return &kRgb565;
    case 0x05:
        return &kBgra4;
    case 0x0F:
        return &kBc1;
    case 0x10:
        return &kBc2;
    case 0x11:
        return &kBc3;
    case 0x14:
        return &kBc4;
    case 0x16:
        return &kBc5;
    case 0x1C:
        return &kBc7;
    default:
        return nullptr;
    }
}

Block DecodeBc1(const std::uint8_t* b) {
    return Bc1Colors(b, true);
}

Block DecodeBc2(const std::uint8_t* b) {
    Block cols = Bc1Colors(b + 8, false);
    const std::uint64_t al = Le64(b);
    for (int i = 0; i < 16; ++i) {
        cols[i][3] = static_cast<std::uint8_t>(((al >> (4 * i)) & 15) * 17);
    }
    return cols;
}

Block DecodeBc3(const std::uint8_t* b) {
    const auto al = Bc4Values(b);
    Block cols = Bc1Colors(b + 8, false);
    for (int i = 0; i < 16; ++i) {
        cols[i][3] = al[i];
    }
    return cols;
}

Block DecodeBc4(const std::uint8_t* b) {
    const auto v = Bc4Values(b);
    Block out;
    for (int i = 0; i < 16; ++i) {
        out[i] = {v[i], v[i], v[i], 255};
    }
    return out;
}

Block DecodeBc5(const std::uint8_t* b) {
    const auto r = Bc4Values(b), g = Bc4Values(b + 8);
    Block out;
    for (int i = 0; i < 16; ++i) {
        out[i] = {r[i], g[i], 0, 255};
    }
    return out;
}

Block DecodeBc7(const std::uint8_t* b) {
    Block out{};
    int mode = 0;
    while (mode < 8 && !((b[mode >> 3] >> (mode & 7)) & 1)) {
        ++mode;
    }
    if (mode == 8) {
        return out; // all zero
    }
    int pos = mode + 1;
    const auto take = [&](int n) {
        unsigned r = 0;
        for (int k = 0; k < n; ++k, ++pos) {
            if (pos < 128) {
                r |= static_cast<unsigned>((b[pos >> 3] >> (pos & 7)) & 1) << k;
            }
        }
        return static_cast<int>(r);
    };
    const Bc7Mode& m = kModes[mode];
    const int part = take(m.pb);
    const int rot = take(m.rb);
    const int isel = take(m.isb);
    const int ne = m.ns * 2;
    int ep[6][4];
    for (int e = 0; e < ne; ++e) {
        ep[e][0] = ep[e][1] = ep[e][2] = 0;
        ep[e][3] = 255;
    }
    for (int c = 0; c < 3; ++c) {
        for (int e = 0; e < ne; ++e) {
            ep[e][c] = take(m.cb);
        }
    }
    if (m.ab) {
        for (int e = 0; e < ne; ++e) {
            ep[e][3] = take(m.ab);
        }
    }
    int cbits = m.cb, abits = m.ab;
    if (m.epb) {
        for (int e = 0; e < ne; ++e) {
            const int p = take(1);
            for (int c = 0; c < (m.ab ? 4 : 3); ++c) {
                ep[e][c] = (ep[e][c] << 1) | p;
            }
        }
        ++cbits;
        if (m.ab) {
            ++abits;
        }
    } else if (m.spb) {
        for (int s = 0; s < m.ns; ++s) {
            const int p = take(1);
            for (const int e : {2 * s, 2 * s + 1}) {
                for (int c = 0; c < 3; ++c) {
                    ep[e][c] = (ep[e][c] << 1) | p;
                }
            }
        }
        ++cbits;
    }
    for (int e = 0; e < ne; ++e) {
        for (int c = 0; c < 3; ++c) {
            const int x = ep[e][c] << (8 - cbits);
            ep[e][c] = x | (x >> cbits);
        }
        if (m.ab) {
            const int x = ep[e][3] << (8 - abits);
            ep[e][3] = x | (x >> abits);
        }
    }
    int sub[16] = {};
    int anchors[3] = {0, 0, 0};
    if (m.ns == 2) {
        for (int i = 0; i < 16; ++i) {
            sub[i] = (kP2[part] >> i) & 1;
        }
        anchors[1] = kA2[part];
    } else if (m.ns == 3) {
        for (int i = 0; i < 16; ++i) {
            sub[i] = kP3[part][i] - '0';
        }
        anchors[1] = kA3a[part];
        anchors[2] = kA3b[part];
    }
    int idx[16], idx2[16] = {};
    for (int i = 0; i < 16; ++i) {
        idx[i] = take(i == anchors[sub[i]] ? m.ib - 1 : m.ib);
    }
    if (m.ib2) {
        for (int i = 0; i < 16; ++i) {
            idx2[i] = take(i == 0 ? m.ib2 - 1 : m.ib2);
        }
    }
    for (int i = 0; i < 16; ++i) {
        const int s = sub[i];
        const int* e0 = ep[2 * s];
        const int* e1 = ep[2 * s + 1];
        int cw, aw;
        if (m.ib2) {
            const int ci = isel ? idx2[i] : idx[i];
            const int ai = isel ? idx[i] : idx2[i];
            cw = Weights(isel ? m.ib2 : m.ib)[ci];
            aw = Weights(isel ? m.ib : m.ib2)[ai];
        } else {
            cw = aw = Weights(m.ib)[idx[i]];
        }
        int px[4];
        for (int c = 0; c < 3; ++c) {
            px[c] = ((64 - cw) * e0[c] + cw * e1[c] + 32) >> 6;
        }
        px[3] = ((64 - aw) * e0[3] + aw * e1[3] + 32) >> 6;
        if (rot) {
            std::swap(px[rot - 1], px[3]);
        }
        for (int c = 0; c < 4; ++c) {
            out[i][c] = static_cast<std::uint8_t>(px[c]);
        }
    }
    return out;
}

Bytes UntilePs4(ByteView data, int ew, int eh, int esize) {
    Bytes out(data.size());
    const std::size_t es = static_cast<std::size_t>(esize);
    std::size_t src = 0;
    for (int ty = 0; ty < eh / 8; ++ty) {
        for (int tx = 0; tx < ew / 8; ++tx) {
            for (int i = 0; i < 64; ++i) {
                int mx = 0, my = 0;
                for (int bit = 0; bit < 3; ++bit) {
                    mx |= ((i >> (2 * bit)) & 1) << bit;
                    my |= ((i >> (2 * bit + 1)) & 1) << bit;
                }
                const std::size_t d =
                    (static_cast<std::size_t>(ty * 8 + my) * static_cast<std::size_t>(ew) +
                     static_cast<std::size_t>(tx * 8 + mx)) * es;
                if (src + es > data.size() || d + es > out.size()) {
                    throw FormatError("tiled texture data too short");
                }
                std::memcpy(out.data() + d, data.data() + src, es);
                src += es;
            }
        }
    }
    return out;
}

Bytes UnswizzleMorton(ByteView data, int ew, int eh, int esize, int& padded_w) {
    const std::uint64_t W = Pow2(static_cast<std::uint64_t>(ew)), H = Pow2(static_cast<std::uint64_t>(eh));
    const std::uint64_t m = std::min(W, H);
    int nb = 0;
    while ((std::uint64_t{1} << (nb + 1)) <= m) {
        ++nb;
    }
    std::vector<std::uint64_t> lut(m);
    for (std::uint64_t v = 0; v < m; ++v) {
        std::uint64_t z = 0;
        for (int b = 0; b < nb; ++b) {
            z |= ((v >> b) & 1) << (2 * b);
        }
        lut[v] = z;
    }
    const std::size_t es = static_cast<std::size_t>(esize);
    Bytes out(W * H * es);
    const std::uint64_t per_row = W >> nb;
    for (std::uint64_t y = 0; y < H; ++y) {
        const std::uint64_t ly = lut[y & (m - 1)];
        const std::uint64_t sy = (y >> nb) * per_row;
        for (std::uint64_t x = 0; x < W; ++x) {
            const std::uint64_t i = ((sy + (x >> nb)) * m * m + (ly | (lut[x & (m - 1)] << 1))) * es;
            if (i + es > data.size()) {
                throw FormatError("swizzled texture data too short");
            }
            std::memcpy(out.data() + (y * W + x) * es, data.data() + i, es);
        }
    }
    padded_w = static_cast<int>(W);
    return out;
}

Layout TextureLayout(const TextureRec& rec) {
    const FormatInfo* f = FindFormat(rec.format);
    if (f == nullptr || rec.pieces.empty()) {
        throw FormatError("texture without a known format or data");
    }
    const int ew = (rec.width + f->edge - 1) / f->edge;
    const int eh = (rec.height + f->edge - 1) / f->edge;
    const std::uint64_t size = rec.pieces[0].size;
    const std::uint64_t tiled =
        static_cast<std::uint64_t>(Ceil(ew, 8)) * static_cast<std::uint64_t>(Ceil(eh, 8)) *
        static_cast<std::uint64_t>(f->esize);
    const std::uint64_t morton = MortonSize(static_cast<std::uint64_t>(ew),
                                            static_cast<std::uint64_t>(eh), f->esize, rec.mips);
    if (size == morton && (size != tiled || rec.mips > 1)) {
        return Layout::Morton;
    }
    if (size == morton && morton == tiled) {
        return Layout::Ambiguous;
    }
    if (size >= tiled) {
        return Layout::Tiled;
    }
    return Layout::Linear;
}

double Roughness(const Image& img) {
    const std::int64_t w = img.w, h = img.h;
    const auto& px = img.rgba;
    std::int64_t tot = 0, n = 0;
    const std::int64_t step = std::max<std::int64_t>(1, (w * h) / 20000);
    for (std::int64_t i = 0; i < w * h - w - 1; i += step) {
        const std::uint8_t* a = px.data() + i * 4;
        for (const std::int64_t j : {i + 1, i + w}) {
            const std::uint8_t* b = px.data() + j * 4;
            tot += std::abs(a[0] * a[3] - b[0] * b[3]) + std::abs(a[1] * a[3] - b[1] * b[3]) +
                   std::abs(a[3] - b[3]) * 255;
            ++n;
        }
    }
    return static_cast<double>(tot) / static_cast<double>(std::max<std::int64_t>(1, n));
}

Image DecodeTexture(const TextureRec& rec, ByteView srdv, std::optional<Layout> forced) {
    const FormatInfo* f = FindFormat(rec.format);
    if (f == nullptr) {
        char msg[48];
        std::snprintf(msg, sizeof(msg), "pixel format 0x%02x not handled", rec.format);
        throw FormatError(msg);
    }
    if (rec.pieces.empty()) {
        throw FormatError("texture has no data pieces");
    }
    const int w = rec.width, h = rec.height;
    const auto& piece = rec.pieces[0];
    ByteView data = Slice(srdv, piece.offset, std::size_t{piece.offset} + piece.size);
    if (data.size() < piece.size) {
        throw FormatError("texture data too short");
    }
    const int esize = f->esize, edge = f->edge;
    const int ew = (w + edge - 1) / edge;
    const int eh = (h + edge - 1) / edge;
    const Layout layout = forced.value_or(TextureLayout(rec));
    if (layout == Layout::Ambiguous) {
        // both layouts fit the data exactly: keep the one that looks smoother
        Image a = DecodeTexture(rec, srdv, Layout::Tiled);
        Image b = DecodeTexture(rec, srdv, Layout::Morton);
        return Roughness(a) <= Roughness(b) ? std::move(a) : std::move(b);
    }
    Bytes buf;
    std::size_t pitch = 0;
    if (layout == Layout::Morton) {
        int tw = 0;
        buf = UnswizzleMorton(data, ew, eh, esize, tw);
        pitch = static_cast<std::size_t>(tw) * esize;
        data = buf;
    } else if (layout == Layout::Tiled) {
        const int tw = Ceil(ew, 8), th = Ceil(eh, 8);
        buf = UntilePs4(Slice(data, 0, static_cast<std::size_t>(tw) * th * esize), tw, th, esize);
        pitch = static_cast<std::size_t>(tw) * esize;
        data = buf;
    } else {
        pitch = std::max<std::size_t>(rec.pitch, static_cast<std::size_t>(ew) * esize);
        if (eh > 0 && data.size() < (static_cast<std::size_t>(eh) - 1) * pitch +
                                        static_cast<std::size_t>(ew) * esize) {
            throw FormatError("texture data too short");
        }
    }
    Image img;
    img.w = w;
    img.h = h;
    img.rgba.assign(static_cast<std::size_t>(w) * h * 4, 0);
    if (edge == 1) {
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* line = data.data() + y * pitch;
            for (int x = 0; x < w; ++x) {
                std::uint8_t* o = img.rgba.data() + (static_cast<std::size_t>(y) * w + x) * 4;
                if (f == &kBgra8) {
                    const std::uint8_t* p = line + x * 4;
                    o[0] = p[2], o[1] = p[1], o[2] = p[0], o[3] = p[3];
                } else if (f == &kBgra4) {
                    const unsigned v = Le16(line + x * 2);
                    o[2] = static_cast<std::uint8_t>((v & 15) * 17);
                    o[1] = static_cast<std::uint8_t>(((v >> 4) & 15) * 17);
                    o[0] = static_cast<std::uint8_t>(((v >> 8) & 15) * 17);
                    o[3] = static_cast<std::uint8_t>(((v >> 12) & 15) * 17);
                } else {
                    const RGB c = Rgb565(Le16(line + x * 2));
                    o[0] = static_cast<std::uint8_t>(c[0]);
                    o[1] = static_cast<std::uint8_t>(c[1]);
                    o[2] = static_cast<std::uint8_t>(c[2]);
                    o[3] = 255;
                }
            }
        }
        return img;
    }
    Block (*fn)(const std::uint8_t*) = f == &kBc1   ? DecodeBc1
                                       : f == &kBc2 ? DecodeBc2
                                       : f == &kBc3 ? DecodeBc3
                                       : f == &kBc4 ? DecodeBc4
                                       : f == &kBc5 ? DecodeBc5
                                                    : DecodeBc7;
    for (int by = 0; by < eh; ++by) {
        for (int bx = 0; bx < ew; ++bx) {
            const Block px = fn(data.data() + by * pitch + static_cast<std::size_t>(bx) * esize);
            for (int i = 0; i < 16; ++i) {
                const int x = bx * 4 + (i & 3), y = by * 4 + (i >> 2);
                if (x < w && y < h) {
                    std::memcpy(img.rgba.data() + (static_cast<std::size_t>(y) * w + x) * 4,
                                px[i].data(), 4);
                }
            }
        }
    }
    return img;
}

void AdditiveToAlpha(Bytes& px) {
    for (std::size_t i = 0; i + 3 < px.size(); i += 4) {
        const int r = px[i], g = px[i + 1], b = px[i + 2], a0 = px[i + 3];
        const int m = std::max({r, g, b});
        if (m == 0) {
            px[i] = px[i + 1] = px[i + 2] = px[i + 3] = 0;
        } else {
            px[i] = static_cast<std::uint8_t>(r * 255 / m);
            px[i + 1] = static_cast<std::uint8_t>(g * 255 / m);
            px[i + 2] = static_cast<std::uint8_t>(b * 255 / m);
            px[i + 3] = static_cast<std::uint8_t>(m * a0 / 255);
        }
    }
}

} // namespace JStars::Assets
