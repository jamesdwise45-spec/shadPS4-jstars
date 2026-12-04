// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jstars/assets/bytes.h"

// The game's own containers, as worked out from the data:
//   $CMP  chunked compression (big endian): "$CMP", u32 packed size, 8 zero bytes, u32 unpacked
//         size, u32 packed size, 8 bytes of settings, then chunks of {tag, u32 unpacked size,
//         u32 chunk size (header included), u32 extra}. Tags: $CR0 stored, $CL0 byte LZ,
//         $CH0 Huffman bytes, $CLH a $CH0 block whose output is a complete $CL0 chunk.
//   packs "STPK" (stored as KPTS): u32 magic, u32 version, u32 count, u32 header size, then
//         count x {u32 offset, u32 size, 8 zero bytes, char name[32]}; packs nest.
//   SRD   resource blocks: 4-byte tag, u32 BE data size, u32 BE sub-block size, u32 0; data
//         (padded to 16) then sub-blocks (padded to 16). $TXR texture header (little endian:
//         u32 1, u16 tiling, u16 width, u16 height, u16 row pitch, u8 format, u8 mips, u8 palette,
//         u8 palette id) with a $RSI sub-block naming the texture and its data pieces in the
//         paired .srdv file.
namespace JStars::Assets {

/// $CL0 LZ: control byte bit 0 clear = literal run of (b >> 1) bytes; set = copy of
/// ((b >> 1) & 31) bytes from distance ((b >> 6) << 8 | next byte).
Bytes LzCl0(ByteView src, std::size_t usize);
/// Huffman bytes: one LE u32 per symbol (bits 0-18 code, 19-23 length, 24-31 byte), then the bit
/// stream, most significant bit first. A table whose codes are all length 0 repeats that byte.
Bytes HuffDecode(std::size_t osize, std::uint32_t nsym, ByteView body);
/// Expands a $CMP stream; any other data comes back unchanged.
Bytes Uncmp(Bytes data);

bool IsPack(ByteView data);
/// The items of a pack (after $CMP expansion): (name, bytes).
std::vector<std::pair<std::string, Bytes>> ReadPack(Bytes data);

/// Every leaf of a (possibly nested, possibly compressed) pack as (path, bytes), paths joined
/// with '/'. Like a name -> bytes map built in order: a repeated path keeps its first position
/// and its last bytes.
using Leaves = std::vector<std::pair<std::string, Bytes>>;
Leaves Walk(Bytes data);

struct SrdBlock {
    std::string tag;   // 4 bytes
    ByteView body;     // the data part
    std::size_t s0, s1; // sub-block range in the same buffer
};
std::vector<SrdBlock> SrdBlocks(ByteView data, std::size_t pos = 0,
                                std::optional<std::size_t> end = std::nullopt);

struct TexturePiece {
    std::uint32_t location; // top 4 bits of the address
    std::uint32_t offset;
    std::uint32_t size;
};

struct TextureRec {
    std::uint16_t width = 0, height = 0, pitch = 0, tiling = 0;
    std::uint8_t format = 0, mips = 0;
    std::string name;
    std::vector<TexturePiece> pieces;
};

std::vector<TextureRec> SrdTextures(ByteView srd);
/// Named data blobs carried in $RSI blocks (the last of a name wins), in first-seen order.
std::vector<std::pair<std::string, Bytes>> SrdExtras(ByteView srd);

/// The texture-data leaf paired with an SRD leaf of a "_m" pack, from the "_v" pack's leaves.
std::optional<std::string> PairVName(const std::string& mname, const Leaves& vleaves);

struct SrdPair {
    std::string path;
    const Bytes* srd;
    const Bytes* srdv; // may be null
};
/// Every SRD (leaf starting "$CFH") of a pack with its texture data. Pointers refer into the given
/// leaf lists.
std::vector<SrdPair> SrdPairs(const Leaves& mleaves, const Leaves& vleaves);

/// True if a pack path names this SRD file (pack names are cut at 32 bytes: a leaf of 24+
/// characters matches when the file name starts with it, trailing dots dropped).
bool SrdMatches(const std::string& path, const std::string& srd_file);

} // namespace JStars::Assets
