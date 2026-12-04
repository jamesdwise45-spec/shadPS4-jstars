// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// dds.h -- DDS container: header parsing (legacy FourCC/RGB-mask headers and the DX10 extension) and a writer that
// always emits the DX10 extension. Pure code, no file I/O.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace JStars::Gfx {

struct DdsInfo {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 1;
    std::uint32_t mips = 1;
    std::uint32_t array_size = 1; // faces included for cube maps
    std::uint32_t dxgi = 0;
    bool cube = false;
    std::uint64_t data_offset = 0; // first byte of pixel data
    std::uint64_t data_bytes = 0;  // bytes the header says follow (all layers, all mips)
};

// Parses the header at `data`. Checks that the whole payload the header describes is present. On failure returns
// false and fills `error`.
bool ParseDds(const std::uint8_t* data, std::size_t size, DdsInfo& out, std::string* error);

// Header (magic + DDS_HEADER + DDS_HEADER_DXT10) for a 2D texture, array or cube map. For a cube, `array_size` counts
// faces (a multiple of 6).
std::vector<std::uint8_t> MakeDdsHeader(std::uint32_t dxgi, std::uint32_t width, std::uint32_t height,
                                        std::uint32_t mips, std::uint32_t array_size, bool cube);

// GPU readback order is mip-major (for each mip: every layer); DDS wants layer-major (for each layer: every mip).
// `mip_bytes[m]` is the size of one layer of mip m. Returns an empty vector if `src` is too small.
std::vector<std::uint8_t> MipMajorToLayerMajor(const std::uint8_t* src, std::size_t src_size,
                                               const std::vector<std::uint64_t>& mip_bytes, std::uint32_t layers);

} // namespace JStars::Gfx
