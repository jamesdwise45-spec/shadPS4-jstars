// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// tex_pack.h -- replacement pack index, the rules a replacement must meet to be used, and the dump sidecar text.
// Pure code: no file I/O, no Vulkan.
//
// Pack layout: a folder of "<key>.dds" files (key = 16 hex digits, see tex_key.h), optionally "<key>_<note>.dds",
// plus an optional "index.tsv" written by the pack tool. When index.tsv exists it is the whole index:
//   # comment
//   <key>\t<file>\t<width>\t<height>\t<mips>\t<dxgi>\t<bytes>
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jstars/gfx/dds.h"
#include "jstars/gfx/tex_formats.h"
#include "jstars/gfx/tex_key.h"

namespace JStars::Gfx {

struct PackEntry {
    std::uint64_t key = 0;
    std::string file; // relative to the pack folder
    std::uint32_t width = 0, height = 0, mips = 0, dxgi = 0;
    std::uint64_t bytes = 0; // 0 = unknown until loaded
};

class PackIndex {
public:
    // Parses index.tsv text. Returns the number of entries added; bad lines are reported in `errors`.
    std::size_t LoadTsv(std::string_view text, std::vector<std::string>* errors = nullptr);
    // Adds a file found by a folder scan. Returns false if the name does not carry a key.
    bool AddFile(std::string_view file_name);

    const PackEntry* Find(std::uint64_t key) const {
        const auto it = entries_.find(key);
        return it == entries_.end() ? nullptr : &it->second;
    }
    std::size_t Size() const {
        return entries_.size();
    }
    std::uint64_t KnownBytes() const {
        return known_bytes_;
    }

private:
    std::unordered_map<std::uint64_t, PackEntry> entries_;
    std::uint64_t known_bytes_ = 0;
};

// What the game's texture is, as far as a replacement cares.
struct OrigTex {
    std::uint32_t width = 0, height = 0, levels = 1;
    Family family = Family::None;
};

struct Fit {
    bool ok = false;
    std::uint32_t scale = 0;
    const char* reason = "";
};

inline constexpr std::uint32_t kMaxReplacementDim = 16384;
inline constexpr std::uint32_t kMaxScale = 8;

// A replacement fits when: the original is colour art of a replaceable format; the file is a single 2D image in an
// allowed format; its size is the original times one integer scale (1..8, same factor on both axes); and it has at
// least as many mips as the original (so every LOD the game can sample exists).
Fit CheckFit(const OrigTex& orig, const DdsInfo& repl);

// Dump sidecar (JSON) for one texture.
struct DumpMeta {
    std::uint64_t key = 0;
    TexDesc desc;
    std::uint32_t backing_vk_format = 0;
    std::uint32_t dxgi = 0;
    bool srgb = false;
    bool cube = false;
    std::uint64_t bytes = 0;
    std::uint64_t first_tick = 0;
};
std::string DumpJson(const DumpMeta& m);

} // namespace JStars::Gfx
