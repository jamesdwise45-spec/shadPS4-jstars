// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/gfx/dds.h"

#include <algorithm>
#include <cstring>

#include "jstars/gfx/tex_formats.h"

namespace JStars::Gfx {

namespace {

constexpr std::uint32_t kMagic = 0x20534444; // "DDS "
constexpr std::size_t kHeaderSize = 124;
constexpr std::size_t kDx10Size = 20;

// DDS_HEADER field offsets (relative to the start of the file, i.e. after the 4-byte magic).
constexpr std::size_t kSize = 4, kFlags = 8, kHeight = 12, kWidth = 16, kPitch = 20, kDepth = 24, kMipCount = 28,
                      kPfSize = 76, kPfFlags = 80, kPfFourCC = 84, kPfBits = 88, kPfR = 92, kPfG = 96, kPfB = 100,
                      kPfA = 104, kCaps = 108, kCaps2 = 112;

constexpr std::uint32_t DDSD_CAPS = 0x1, DDSD_HEIGHT = 0x2, DDSD_WIDTH = 0x4, DDSD_PIXELFORMAT = 0x1000,
                        DDSD_MIPMAPCOUNT = 0x20000, DDSD_LINEARSIZE = 0x80000, DDSD_DEPTH = 0x800000;
constexpr std::uint32_t DDPF_ALPHAPIXELS = 0x1, DDPF_FOURCC = 0x4, DDPF_RGB = 0x40;
constexpr std::uint32_t DDSCAPS_COMPLEX = 0x8, DDSCAPS_TEXTURE = 0x1000, DDSCAPS_MIPMAP = 0x400000;
constexpr std::uint32_t DDSCAPS2_CUBEMAP_ALL = 0x200 | 0xFC00, DDSCAPS2_VOLUME = 0x200000;
constexpr std::uint32_t DIM_TEXTURE2D = 3, DIM_TEXTURE3D = 4, MISC_TEXTURECUBE = 0x4;

constexpr std::uint32_t FourCC(char a, char b, char c, char d) {
    return std::uint32_t(std::uint8_t(a)) | (std::uint32_t(std::uint8_t(b)) << 8) |
           (std::uint32_t(std::uint8_t(c)) << 16) | (std::uint32_t(std::uint8_t(d)) << 24);
}

std::uint32_t Rd(const std::uint8_t* p, std::size_t off) {
    std::uint32_t v;
    std::memcpy(&v, p + off, 4);
    return v;
}

void Wr(std::vector<std::uint8_t>& v, std::size_t off, std::uint32_t x) {
    std::memcpy(v.data() + off, &x, 4);
}

bool Fail(std::string* error, const char* msg) {
    if (error) {
        *error = msg;
    }
    return false;
}

std::uint32_t LegacyDxgi(const std::uint8_t* d) {
    const std::uint32_t pf_flags = Rd(d, kPfFlags);
    if (pf_flags & DDPF_FOURCC) {
        switch (Rd(d, kPfFourCC)) {
        case FourCC('D', 'X', 'T', '1'):
            return Dxgi::Bc1;
        case FourCC('D', 'X', 'T', '2'):
        case FourCC('D', 'X', 'T', '3'):
            return Dxgi::Bc2;
        case FourCC('D', 'X', 'T', '4'):
        case FourCC('D', 'X', 'T', '5'):
            return Dxgi::Bc3;
        case FourCC('A', 'T', 'I', '1'):
        case FourCC('B', 'C', '4', 'U'):
            return Dxgi::Bc4;
        case FourCC('A', 'T', 'I', '2'):
        case FourCC('B', 'C', '5', 'U'):
            return Dxgi::Bc5;
        default:
            return 0;
        }
    }
    if (pf_flags & DDPF_RGB) {
        const std::uint32_t bits = Rd(d, kPfBits), r = Rd(d, kPfR), g = Rd(d, kPfG), b = Rd(d, kPfB),
                            a = (pf_flags & DDPF_ALPHAPIXELS) ? Rd(d, kPfA) : 0;
        if (bits == 32 && r == 0xFF && g == 0xFF00 && b == 0xFF0000 && (a == 0xFF000000 || a == 0)) {
            return Dxgi::Rgba8;
        }
        if (bits == 32 && r == 0xFF0000 && g == 0xFF00 && b == 0xFF && (a == 0xFF000000 || a == 0)) {
            return Dxgi::Bgra8;
        }
        if (bits == 16 && r == 0xF800 && g == 0x07E0 && b == 0x001F) {
            return Dxgi::B5G6R5;
        }
    }
    return 0;
}

} // namespace

bool ParseDds(const std::uint8_t* d, std::size_t size, DdsInfo& out, std::string* error) {
    out = DdsInfo{};
    if (!d || size < 4 + kHeaderSize) {
        return Fail(error, "file too small for a DDS header");
    }
    if (Rd(d, 0) != kMagic) {
        return Fail(error, "missing DDS magic");
    }
    if (Rd(d, kSize) != kHeaderSize || Rd(d, kPfSize) != 32) {
        return Fail(error, "bad DDS header size");
    }
    const std::uint32_t flags = Rd(d, kFlags);
    if ((flags & (DDSD_WIDTH | DDSD_HEIGHT)) != (DDSD_WIDTH | DDSD_HEIGHT)) {
        return Fail(error, "DDS header without width/height");
    }
    out.width = Rd(d, kWidth);
    out.height = Rd(d, kHeight);
    out.depth = (flags & DDSD_DEPTH) ? std::max<std::uint32_t>(Rd(d, kDepth), 1) : 1;
    out.mips = (flags & DDSD_MIPMAPCOUNT) ? std::max<std::uint32_t>(Rd(d, kMipCount), 1) : 1;
    if (out.width == 0 || out.height == 0 || out.width > 32768 || out.height > 32768) {
        return Fail(error, "DDS dimensions out of range");
    }
    if (out.mips > 16 || (1u << (out.mips - 1)) > std::max(out.width, out.height)) {
        return Fail(error, "DDS mip count out of range");
    }
    const std::uint32_t caps2 = Rd(d, kCaps2);
    std::size_t offset = 4 + kHeaderSize;

    const bool dx10 = (Rd(d, kPfFlags) & DDPF_FOURCC) && Rd(d, kPfFourCC) == FourCC('D', 'X', '1', '0');
    if (dx10) {
        if (size < offset + kDx10Size) {
            return Fail(error, "file too small for the DX10 header");
        }
        out.dxgi = Rd(d, offset);
        const std::uint32_t dim = Rd(d, offset + 4);
        const std::uint32_t misc = Rd(d, offset + 8);
        const std::uint32_t array = Rd(d, offset + 12);
        if (dim == DIM_TEXTURE3D) {
            return Fail(error, "volume textures are not supported");
        }
        if (dim != DIM_TEXTURE2D) {
            return Fail(error, "only 2D DDS resources are supported");
        }
        if (array == 0 || array > 2048) {
            return Fail(error, "DDS array size out of range");
        }
        out.cube = (misc & MISC_TEXTURECUBE) != 0;
        out.array_size = out.cube ? array * 6 : array;
        offset += kDx10Size;
    } else {
        if (caps2 & DDSCAPS2_VOLUME) {
            return Fail(error, "volume textures are not supported");
        }
        out.dxgi = LegacyDxgi(d);
        if ((caps2 & DDSCAPS2_CUBEMAP_ALL) == DDSCAPS2_CUBEMAP_ALL) {
            out.cube = true;
            out.array_size = 6;
        } else if (caps2 & 0x200) {
            return Fail(error, "partial cube maps are not supported");
        }
    }
    if (out.depth != 1) {
        return Fail(error, "volume textures are not supported");
    }
    const FormatInfo* f = FromDxgi(out.dxgi);
    if (!f) {
        return Fail(error, "unsupported DDS pixel format");
    }
    out.data_offset = offset;
    out.data_bytes = ChainBytes(*f, out.width, out.height, out.mips, out.array_size);
    if (size < offset || size - offset < out.data_bytes) {
        return Fail(error, "DDS payload is truncated");
    }
    return true;
}

std::vector<std::uint8_t> MakeDdsHeader(std::uint32_t dxgi, std::uint32_t width, std::uint32_t height,
                                        std::uint32_t mips, std::uint32_t array_size, bool cube) {
    std::vector<std::uint8_t> h(4 + kHeaderSize + kDx10Size, 0);
    const FormatInfo* f = FromDxgi(dxgi);
    mips = std::max<std::uint32_t>(mips, 1);
    array_size = std::max<std::uint32_t>(array_size, 1);
    Wr(h, 0, kMagic);
    Wr(h, kSize, kHeaderSize);
    std::uint32_t flags = DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PIXELFORMAT | DDSD_MIPMAPCOUNT;
    std::uint32_t pitch = 0;
    if (f) {
        if (f->block > 1) {
            flags |= DDSD_LINEARSIZE;
            pitch = static_cast<std::uint32_t>(MipBytes(*f, width, height));
        } else {
            flags |= 0x8; // DDSD_PITCH
            pitch = width * f->bytes;
        }
    }
    Wr(h, kFlags, flags);
    Wr(h, kHeight, height);
    Wr(h, kWidth, width);
    Wr(h, kPitch, pitch);
    Wr(h, kDepth, 0);
    Wr(h, kMipCount, mips);
    Wr(h, kPfSize, 32);
    Wr(h, kPfFlags, DDPF_FOURCC);
    Wr(h, kPfFourCC, FourCC('D', 'X', '1', '0'));
    std::uint32_t caps = DDSCAPS_TEXTURE;
    if (mips > 1) {
        caps |= DDSCAPS_COMPLEX | DDSCAPS_MIPMAP;
    }
    if (cube || array_size > 1) {
        caps |= DDSCAPS_COMPLEX;
    }
    Wr(h, kCaps, caps);
    Wr(h, kCaps2, cube ? DDSCAPS2_CUBEMAP_ALL : 0);
    const std::size_t x = 4 + kHeaderSize;
    Wr(h, x + 0, dxgi);
    Wr(h, x + 4, DIM_TEXTURE2D);
    Wr(h, x + 8, cube ? MISC_TEXTURECUBE : 0);
    Wr(h, x + 12, cube ? std::max<std::uint32_t>(array_size / 6, 1) : array_size);
    Wr(h, x + 16, 0);
    return h;
}

std::vector<std::uint8_t> MipMajorToLayerMajor(const std::uint8_t* src, std::size_t src_size,
                                               const std::vector<std::uint64_t>& mip_bytes, std::uint32_t layers) {
    layers = std::max<std::uint32_t>(layers, 1);
    std::uint64_t total = 0;
    for (const auto b : mip_bytes) {
        total += b * layers;
    }
    if (!src || src_size < total) {
        return {};
    }
    std::vector<std::uint8_t> out(static_cast<std::size_t>(total));
    std::size_t dst = 0;
    for (std::uint32_t l = 0; l < layers; ++l) {
        std::uint64_t mip_base = 0;
        for (const auto b : mip_bytes) {
            std::memcpy(out.data() + dst, src + mip_base + b * l, static_cast<std::size_t>(b));
            dst += static_cast<std::size_t>(b);
            mip_base += b * layers;
        }
    }
    return out;
}

} // namespace JStars::Gfx
