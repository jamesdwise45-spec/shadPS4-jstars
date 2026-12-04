// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// DDS: the writer's headers parse back; legacy FourCC and RGB-mask headers (as texconv writes for BC1/BC3/RGBA)
// parse; malformed or truncated files are rejected; mip-major readback reorders to the DDS layer-major layout.

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "jstars/gfx/dds.h"
#include "jstars/gfx/tests/check.h"
#include "jstars/gfx/tex_formats.h"

using namespace JStars::Gfx;

namespace {

void Put(std::vector<std::uint8_t>& v, std::size_t off, std::uint32_t x) {
    std::memcpy(v.data() + off, &x, 4);
}

// Legacy 128-byte header without DX10 extension.
std::vector<std::uint8_t> Legacy(std::uint32_t w, std::uint32_t h, std::uint32_t mips, std::uint32_t pf_flags,
                                 std::uint32_t fourcc, std::uint32_t bits, std::uint32_t r, std::uint32_t g,
                                 std::uint32_t b, std::uint32_t a, std::uint32_t caps2 = 0) {
    std::vector<std::uint8_t> v(128, 0);
    Put(v, 0, 0x20534444);
    Put(v, 4, 124);
    Put(v, 8, 0x1 | 0x2 | 0x4 | 0x1000 | (mips > 1 ? 0x20000 : 0));
    Put(v, 12, h);
    Put(v, 16, w);
    Put(v, 28, mips);
    Put(v, 76, 32);
    Put(v, 80, pf_flags);
    Put(v, 84, fourcc);
    Put(v, 88, bits);
    Put(v, 92, r);
    Put(v, 96, g);
    Put(v, 100, b);
    Put(v, 104, a);
    Put(v, 108, 0x1000);
    Put(v, 112, caps2);
    return v;
}

constexpr std::uint32_t FCC(const char* s) {
    return std::uint32_t(std::uint8_t(s[0])) | (std::uint32_t(std::uint8_t(s[1])) << 8) |
           (std::uint32_t(std::uint8_t(s[2])) << 16) | (std::uint32_t(std::uint8_t(s[3])) << 24);
}

std::vector<std::uint8_t> WithPayload(std::vector<std::uint8_t> header, std::uint64_t bytes) {
    header.resize(header.size() + static_cast<std::size_t>(bytes), 0xAB);
    return header;
}

} // namespace

int main() {
    std::string err;
    DdsInfo info;

    // Writer round trips.
    struct Case {
        std::uint32_t dxgi, w, h, mips, array;
        bool cube;
    } cases[] = {
        {Dxgi::Bc7, 512, 256, 10, 1, false}, {Dxgi::Bc1, 256, 256, 9, 1, false},
        {Dxgi::Bc3, 100, 60, 7, 1, false},   {Dxgi::Rgba8, 64, 32, 1, 1, false},
        {Dxgi::Bgra8Srgb, 16, 16, 5, 4, false}, {Dxgi::Bc1, 32, 32, 6, 6, true},
        {Dxgi::Bc4, 8, 8, 4, 1, false},
    };
    for (const auto& c : cases) {
        const FormatInfo* f = FromDxgi(c.dxgi);
        CHECK(f != nullptr, "format %u missing", c.dxgi);
        if (!f) {
            continue;
        }
        const std::uint64_t bytes = ChainBytes(*f, c.w, c.h, c.mips, c.array);
        const auto file = WithPayload(MakeDdsHeader(c.dxgi, c.w, c.h, c.mips, c.array, c.cube), bytes);
        const bool ok = ParseDds(file.data(), file.size(), info, &err);
        CHECK(ok, "round trip dxgi %u: %s", c.dxgi, err.c_str());
        CHECK(info.width == c.w && info.height == c.h && info.mips == c.mips, "dims dxgi %u", c.dxgi);
        CHECK(info.array_size == c.array && info.cube == c.cube, "array/cube dxgi %u (%u)", c.dxgi,
              info.array_size);
        CHECK(info.dxgi == c.dxgi && info.data_offset == 148 && info.data_bytes == bytes, "payload dxgi %u", c.dxgi);
        // One byte short must be rejected.
        CHECK(!ParseDds(file.data(), file.size() - 1, info, &err), "truncated accepted dxgi %u", c.dxgi);
    }

    // Known sizes.
    CHECK(ChainBytes(*FromDxgi(Dxgi::Bc1), 256, 256, 9, 1) == 43704, "BC1 256 chain");
    CHECK(ChainBytes(*FromDxgi(Dxgi::Bc7), 4096, 4096, 13, 1) == 22369648,"BC7 4096 chain %llu",
          static_cast<unsigned long long>(ChainBytes(*FromDxgi(Dxgi::Bc7), 4096, 4096, 13, 1)));
    CHECK(MipBytes(*FromDxgi(Dxgi::Bc3), 6, 3) == 32, "BC3 partial blocks");
    CHECK(MipBytes(*FromDxgi(Dxgi::Rgba8), 3, 5) == 60, "RGBA8 mip");

    // Legacy headers as texconv writes them.
    {
        const auto dxt1 = WithPayload(Legacy(64, 64, 7, 0x4, FCC("DXT1"), 0, 0, 0, 0, 0),
                                      ChainBytes(*FromDxgi(Dxgi::Bc1), 64, 64, 7, 1));
        CHECK(ParseDds(dxt1.data(), dxt1.size(), info, &err) && info.dxgi == Dxgi::Bc1 && info.mips == 7 &&
                  info.data_offset == 128,
              "DXT1: %s", err.c_str());
        const auto dxt5 = WithPayload(Legacy(128, 64, 1, 0x4, FCC("DXT5"), 0, 0, 0, 0, 0),
                                      ChainBytes(*FromDxgi(Dxgi::Bc3), 128, 64, 1, 1));
        CHECK(ParseDds(dxt5.data(), dxt5.size(), info, &err) && info.dxgi == Dxgi::Bc3 && info.mips == 1,
              "DXT5: %s", err.c_str());
        const auto rgba = WithPayload(Legacy(8, 8, 1, 0x41, 0, 32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000), 256);
        CHECK(ParseDds(rgba.data(), rgba.size(), info, &err) && info.dxgi == Dxgi::Rgba8, "RGBA mask: %s",
              err.c_str());
        const auto bgra = WithPayload(Legacy(8, 8, 1, 0x41, 0, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000), 256);
        CHECK(ParseDds(bgra.data(), bgra.size(), info, &err) && info.dxgi == Dxgi::Bgra8, "BGRA mask: %s",
              err.c_str());
        const auto cube = WithPayload(Legacy(16, 16, 1, 0x4, FCC("DXT1"), 0, 0, 0, 0, 0, 0x200 | 0xFC00),
                                      ChainBytes(*FromDxgi(Dxgi::Bc1), 16, 16, 1, 6));
        CHECK(ParseDds(cube.data(), cube.size(), info, &err) && info.cube && info.array_size == 6, "legacy cube: %s",
              err.c_str());
    }

    // Rejections.
    {
        auto good = WithPayload(MakeDdsHeader(Dxgi::Bc7, 64, 64, 1, 1, false), 4096);
        auto bad = good;
        bad[0] = 'X';
        CHECK(!ParseDds(bad.data(), bad.size(), info, &err), "bad magic accepted");
        bad = good;
        Put(bad, 4, 100);
        CHECK(!ParseDds(bad.data(), bad.size(), info, &err), "bad header size accepted");
        bad = good;
        Put(bad, 28, 9); // 9 mips on 64x64 would need 256
        Put(bad, 8, 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000);
        CHECK(!ParseDds(bad.data(), bad.size(), info, &err), "too many mips accepted");
        bad = good;
        Put(bad, 128 + 4, 4); // TEXTURE3D
        CHECK(!ParseDds(bad.data(), bad.size(), info, &err), "volume accepted");
        bad = good;
        Put(bad, 128, 2); // R32G32B32A32_FLOAT: not in the table
        CHECK(!ParseDds(bad.data(), bad.size(), info, &err), "unsupported format accepted");
        bad = good;
        Put(bad, 16, 0);
        CHECK(!ParseDds(bad.data(), bad.size(), info, &err), "zero width accepted");
        CHECK(!ParseDds(good.data(), 100, info, &err), "short file accepted");
        CHECK(!ParseDds(nullptr, 0, info, &err), "null accepted");
        const auto unknown = WithPayload(Legacy(8, 8, 1, 0x4, FCC("ABCD"), 0, 0, 0, 0, 0), 64);
        CHECK(!ParseDds(unknown.data(), unknown.size(), info, &err), "unknown FourCC accepted");
    }

    // Mip-major to layer-major.
    {
        const std::vector<std::uint64_t> mips{4, 2, 1};
        // mip0: L0=AAAA L1=BBBB ; mip1: L0=cc L1=dd ; mip2: L0=e L1=f
        const std::string src = "AAAABBBBccddef";
        const auto out = MipMajorToLayerMajor(reinterpret_cast<const std::uint8_t*>(src.data()), src.size(), mips, 2);
        CHECK(std::string(out.begin(), out.end()) == "AAAAcceBBBBddf", "reorder: %s",
              std::string(out.begin(), out.end()).c_str());
        CHECK(MipMajorToLayerMajor(reinterpret_cast<const std::uint8_t*>(src.data()), src.size() - 1, mips, 2)
                  .empty(),
              "short source accepted");
        const auto one = MipMajorToLayerMajor(reinterpret_cast<const std::uint8_t*>(src.data()), 7, mips, 1);
        CHECK(std::string(one.begin(), one.end()) == "AAAABBB", "single layer is identity");
    }

    return Check::Finish("dds_test");
}
