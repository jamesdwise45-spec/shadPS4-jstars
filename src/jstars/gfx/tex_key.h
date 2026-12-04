// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// tex_key.h -- the stable key that names a texture in dumps and packs: a 64-bit hash of the guest bytes (as stored,
// tiled) mixed with the format, size, mip and tiling description. The same texture loaded at another address or in
// another run gets the same key; any change to its bytes or layout gives a new key.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace JStars::Gfx {

// Bump to invalidate every existing dump and pack (e.g. if the description fields change).
inline constexpr std::uint32_t kKeyVersion = 1;

struct TexDesc {
    std::uint32_t vk_format = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 1;
    std::uint32_t levels = 1;
    std::uint32_t layers = 1;
    std::uint32_t type = 0;      // AmdGpu::ImageType value
    std::uint32_t tile_mode = 0; // AmdGpu::TileMode value
    std::uint32_t pitch = 0;
    std::uint32_t num_bits = 0;
    std::uint32_t guest_size = 0;
};

// XXH3-64 of a byte range (seed 0); equal to the streaming digest the texture cache computes page by page.
std::uint64_t HashBytes(const void* data, std::size_t size);

// Mixes the data hash with the description. Never returns 0 (0 means "no key").
std::uint64_t MakeKey(std::uint64_t data_hash, const TexDesc& desc);

// 16 lower-case hex digits.
std::string KeyHex(std::uint64_t key);
// Accepts exactly 16 hex digits (either case).
bool ParseKeyHex(std::string_view text, std::uint64_t& key);

} // namespace JStars::Gfx
