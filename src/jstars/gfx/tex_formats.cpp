// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/gfx/tex_formats.h"

#include <algorithm>
#include <array>

namespace JStars::Gfx {

namespace {

constexpr std::array<FormatInfo, 22> kFormats{{
    {VkFmt::Rgba8, Dxgi::Rgba8, 1, 4, false, Family::Rgba8},
    {VkFmt::Rgba8Srgb, Dxgi::Rgba8Srgb, 1, 4, true, Family::Rgba8},
    {VkFmt::Bgra8, Dxgi::Bgra8, 1, 4, false, Family::Bgra8},
    {VkFmt::Bgra8Srgb, Dxgi::Bgra8Srgb, 1, 4, true, Family::Bgra8},
    {VkFmt::Bc1, Dxgi::Bc1, 4, 8, false, Family::Bc1},
    {VkFmt::Bc1Srgb, Dxgi::Bc1Srgb, 4, 8, true, Family::Bc1},
    {VkFmt::Bc1Rgb, Dxgi::Bc1, 4, 8, false, Family::Bc1},
    {VkFmt::Bc1RgbSrgb, Dxgi::Bc1Srgb, 4, 8, true, Family::Bc1},
    {VkFmt::Bc2, Dxgi::Bc2, 4, 16, false, Family::Bc2},
    {VkFmt::Bc2Srgb, Dxgi::Bc2Srgb, 4, 16, true, Family::Bc2},
    {VkFmt::Bc3, Dxgi::Bc3, 4, 16, false, Family::Bc3},
    {VkFmt::Bc3Srgb, Dxgi::Bc3Srgb, 4, 16, true, Family::Bc3},
    {VkFmt::Bc4, Dxgi::Bc4, 4, 8, false, Family::Bc4},
    {VkFmt::Bc5, Dxgi::Bc5, 4, 16, false, Family::Bc5},
    {VkFmt::Bc7, Dxgi::Bc7, 4, 16, false, Family::Bc7},
    {VkFmt::Bc7Srgb, Dxgi::Bc7Srgb, 4, 16, true, Family::Bc7},
    // R5G6B5_UNORM_PACK16 has red in the top bits, the same memory layout as DXGI B5G6R5_UNORM.
    {VkFmt::R5G6B5, Dxgi::B5G6R5, 1, 2, false, Family::R5G6B5},
    // A1R5G5B5_UNORM_PACK16 matches DXGI B5G5R5A1_UNORM bit for bit.
    {VkFmt::A1R5G5B5, Dxgi::B5G5R5A1, 1, 2, false, Family::A1R5G5B5},
    {VkFmt::R8, Dxgi::R8, 1, 1, false, Family::R8},
    {VkFmt::R8G8, Dxgi::R8G8, 1, 2, false, Family::R8G8},
    // A2B10G10R10_UNORM_PACK32 has red in the low bits, like DXGI R10G10B10A2_UNORM.
    {VkFmt::A2B10G10R10, Dxgi::Rgb10A2, 1, 4, false, Family::Rgb10A2},
    // Sentinel so the table size is easy to keep in step; never matched (vk 0 is UNDEFINED).
    {0, 0, 1, 1, false, Family::None},
}};

} // namespace

const FormatInfo* FromVk(std::uint32_t vk_format) {
    if (vk_format == 0) {
        return nullptr;
    }
    for (const auto& f : kFormats) {
        if (f.vk == vk_format) {
            return &f;
        }
    }
    return nullptr;
}

const FormatInfo* FromDxgi(std::uint32_t dxgi_format) {
    if (dxgi_format == 0) {
        return nullptr;
    }
    for (const auto& f : kFormats) {
        if (f.dxgi == dxgi_format) {
            return &f; // first entry wins: BC1 maps to the RGBA variant
        }
    }
    return nullptr;
}

std::uint64_t MipBytes(const FormatInfo& f, std::uint32_t width, std::uint32_t height) {
    const std::uint64_t w = std::max<std::uint32_t>(width, 1);
    const std::uint64_t h = std::max<std::uint32_t>(height, 1);
    const std::uint64_t b = f.block;
    return ((w + b - 1) / b) * ((h + b - 1) / b) * f.bytes;
}

std::uint64_t ChainBytes(const FormatInfo& f, std::uint32_t width, std::uint32_t height, std::uint32_t levels,
                         std::uint32_t layers) {
    std::uint64_t total = 0;
    for (std::uint32_t m = 0; m < levels; ++m) {
        total += MipBytes(f, std::max<std::uint32_t>(width >> m, 1), std::max<std::uint32_t>(height >> m, 1));
    }
    return total * std::max<std::uint32_t>(layers, 1);
}

bool IsReplaceableSource(Family f) {
    switch (f) {
    case Family::Rgba8:
    case Family::Bgra8:
    case Family::Bc1:
    case Family::Bc2:
    case Family::Bc3:
    case Family::Bc7:
    case Family::R5G6B5:
    case Family::A1R5G5B5:
        return true;
    default:
        return false;
    }
}

bool IsReplacementFormat(Family f) {
    switch (f) {
    case Family::Rgba8:
    case Family::Bgra8:
    case Family::Bc1:
    case Family::Bc2:
    case Family::Bc3:
    case Family::Bc7:
        return true;
    default:
        return false;
    }
}

std::uint32_t ReplacementVk(Family replacement, bool srgb) {
    switch (replacement) {
    case Family::Rgba8:
        return srgb ? VkFmt::Rgba8Srgb : VkFmt::Rgba8;
    case Family::Bgra8:
        return srgb ? VkFmt::Bgra8Srgb : VkFmt::Bgra8;
    case Family::Bc1:
        return srgb ? VkFmt::Bc1Srgb : VkFmt::Bc1;
    case Family::Bc2:
        return srgb ? VkFmt::Bc2Srgb : VkFmt::Bc2;
    case Family::Bc3:
        return srgb ? VkFmt::Bc3Srgb : VkFmt::Bc3;
    case Family::Bc7:
        return srgb ? VkFmt::Bc7Srgb : VkFmt::Bc7;
    default:
        return 0;
    }
}

} // namespace JStars::Gfx
