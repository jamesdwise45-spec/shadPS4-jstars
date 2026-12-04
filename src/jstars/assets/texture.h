// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <optional>

#include "jstars/assets/bytes.h"
#include "jstars/assets/containers.h"

// Texture decoding for the SRD $TXR formats: BGRA8, RGB565, BGRA4 and BC1/2/3/4/5/7 (BC1-BC5 per
// Microsoft's "Block Compression (Direct3D 10)", BC7 per the Khronos Data Format Specification),
// with the two PS4 storage layouts worked out from the data: 8x8 element tiles in Z (Morton)
// order stored row by row, or a whole-surface Z-order swizzle padded to powers of two (used with
// mip chains). Only the first mip level is decoded.
namespace JStars::Assets {

struct Image {
    int w = 0, h = 0;
    Bytes rgba; // w * h * 4, straight alpha
};

struct FormatInfo {
    const char* kind;
    int esize; // bytes per element (pixel or 4x4 block)
    int edge;  // element edge in pixels
};
/// The format byte's description, or nullptr if the format is not handled.
const FormatInfo* FindFormat(std::uint8_t format);

enum class Layout { Tiled, Morton, Ambiguous, Linear };
/// How a texture's elements are stored, judged from the size of its first data piece.
Layout TextureLayout(const TextureRec& rec);

using Block = std::array<std::array<std::uint8_t, 4>, 16>; // 16 RGBA texels, row major
Block DecodeBc1(const std::uint8_t* b);
Block DecodeBc2(const std::uint8_t* b);
Block DecodeBc3(const std::uint8_t* b);
Block DecodeBc4(const std::uint8_t* b);
Block DecodeBc5(const std::uint8_t* b);
Block DecodeBc7(const std::uint8_t* b);

/// Undoes the 8x8-tile layout (ew, eh already multiples of 8).
Bytes UntilePs4(ByteView data, int ew, int eh, int esize);
/// Undoes the whole-surface Z-order swizzle; returns the padded surface and its width.
Bytes UnswizzleMorton(ByteView data, int ew, int eh, int esize, int& padded_w);
/// Mean step between neighbouring pixels (colour weighted by alpha); picks between two layouts
/// that both fit the data exactly.
double Roughness(const Image& img);

/// Decodes the first mip level of a texture whose data is in srdv. Throws FormatError.
Image DecodeTexture(const TextureRec& rec, ByteView srdv,
                    std::optional<Layout> layout = std::nullopt);

/// Additive texture -> straight alpha (alpha = brightest channel, colour divided by it), so normal
/// blending looks like the game's additive blend as far as one layer can.
void AdditiveToAlpha(Bytes& rgba);

} // namespace JStars::Assets
