// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// tex_formats.h -- texture format table for the HD texture dump/replacement path. Pure code: plain VkFormat and
// DXGI_FORMAT numbers, no Vulkan headers, so it builds in the host tests.
#pragma once

#include <cstdint>

namespace JStars::Gfx {

enum class Family : std::uint8_t {
    None,
    Rgba8,
    Bgra8,
    Bc1,
    Bc2,
    Bc3,
    Bc4,
    Bc5,
    Bc7,
    R5G6B5,
    A1R5G5B5,
    R8,
    R8G8,
    Rgb10A2,
};

struct FormatInfo {
    std::uint32_t vk;     // VkFormat value
    std::uint32_t dxgi;   // DXGI_FORMAT value with the same memory layout
    std::uint8_t block;   // 4 for block-compressed formats, 1 otherwise
    std::uint8_t bytes;   // bytes per block (or per pixel)
    bool srgb;
    Family family;
};

// VkFormat values used below (checked against vulkan_core.h in tex_replace.cpp).
namespace VkFmt {
inline constexpr std::uint32_t R5G6B5 = 4, B5G6R5 = 5, A1R5G5B5 = 8, R8 = 9, R8G8 = 16, Rgba8 = 37, Rgba8Srgb = 43,
                               Bgra8 = 44, Bgra8Srgb = 50, A2B10G10R10 = 64, Bc1Rgb = 131, Bc1RgbSrgb = 132, Bc1 = 133,
                               Bc1Srgb = 134, Bc2 = 135, Bc2Srgb = 136, Bc3 = 137, Bc3Srgb = 138, Bc4 = 139, Bc5 = 141,
                               Bc7 = 145, Bc7Srgb = 146;
}
namespace Dxgi {
inline constexpr std::uint32_t Rgb10A2 = 24, Rgba8 = 28, Rgba8Srgb = 29, R8G8 = 49, R8 = 61, Bc1 = 71, Bc1Srgb = 72,
                               Bc2 = 74, Bc2Srgb = 75, Bc3 = 77, Bc3Srgb = 78, Bc4 = 80, Bc5 = 83, B5G6R5 = 85,
                               B5G5R5A1 = 86, Bgra8 = 87, Bgra8Srgb = 91, Bc7 = 98, Bc7Srgb = 99;
}

const FormatInfo* FromVk(std::uint32_t vk_format);
const FormatInfo* FromDxgi(std::uint32_t dxgi_format);

// Bytes of one mip level / of a full chain of `levels` mips times `layers` layers.
std::uint64_t MipBytes(const FormatInfo& f, std::uint32_t width, std::uint32_t height);
std::uint64_t ChainBytes(const FormatInfo& f, std::uint32_t width, std::uint32_t height, std::uint32_t levels,
                         std::uint32_t layers);

// Families whose colour data may be swapped for an upscaled copy (colour art; packed data formats are left alone).
bool IsReplaceableSource(Family f);
// Families a replacement file may use.
bool IsReplacementFormat(Family f);
// VkFormat to create a replacement with: the replacement's family with the sRGB-ness the game samples with.
std::uint32_t ReplacementVk(Family replacement, bool srgb);

} // namespace JStars::Gfx
