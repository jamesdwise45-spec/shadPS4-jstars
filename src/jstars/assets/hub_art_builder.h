// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "jstars/assets/bytes.h"
#include "jstars/assets/texture.h"

// Builds the online hub's art folder from the player's own game copy: the menu sprites the hub
// paints with, the game's menu font (white glyph atlas + metrics) and the hub layout, with a
// manifest.json in the format overlay/hub_art.h reads. Nothing from the game ships with the
// emulator; this reads the CPK archives under <game>/data/PS4 at run time.
//
// Folder contents (the same as tools/assets/jsassets.py hub-art writes):
//   manifest.json      {"version": 1, "extractor": N, "layout_hash": "...", "source": "...",
//                       "sprites": {name: {"file", "size": [w, h], "nine"?}},
//                       "launcher": {"sprites": {name: {"file", "size", "rect"?}}},
//                       "font": {"atlas", "metrics", "glyphs"}, "layout": "hub_layout.json"}
//   sprites/<name>.png one per sprite (the launcher's main page art is named ln_*)
//   font/font_atlas.png, font/font_metrics.json
//   hub_layout.json    the hub's own layout constants (built in)
namespace JStars::Assets {

/// Bump when the folder this code writes changes, so older folders are rebuilt.
inline constexpr int kExtractorVersion = 2;

struct PackSpec {
    std::string_view key, cpk, entry;
};
struct SpriteSpec {
    std::string_view name, pack, srd_file, texture;
    std::array<int, 4> nine; // left, top, right, bottom kept unscaled; all 0 = none
    bool additive;           // the game blends it additively: turned into straight alpha
    bool trim = false;       // the manifest gets a "rect" around the drawn (non-clear) pixels
};

/// The packs and sprites the hub uses.
const std::vector<PackSpec>& HubPacks();
const std::vector<SpriteSpec>& HubSprites();
/// The launcher's main page art (manifest "launcher"). A name listed more than once is tried in
/// order (another region's pack, say) until one is found.
const std::vector<PackSpec>& LauncherPacks();
const std::vector<SpriteSpec>& LauncherSprites();
/// The distinct names of LauncherSprites(), in order.
std::vector<std::string> LauncherSpriteNames();
/// The pack holding the game's menu font.
inline constexpr std::string_view kHubFontPack = "resident_us";

/// The hub layout written next to the art (hub_layout.json), and a short hash of it.
std::string_view HubLayoutJson();
std::string HubLayoutHash();

/// The folder holding the game's CPKs: <game>/data/PS4, <game>/PS4 or <game> itself.
std::optional<std::filesystem::path> FindGameData(const std::filesystem::path& game);

/// True if the art folder has no usable manifest or one written by an older extractor or with a
/// different layout.
bool NeedsBuild(const std::filesystem::path& art_dir);

struct BuildResult {
    int sprites = 0;
    bool font = false;
    std::vector<std::string> missing; // sprite names (and "font") left out
    std::vector<std::string> notes;   // why, one line each
    int launcher_sprites = 0;
    std::vector<std::string> launcher_missing; // launcher sprite names left out
};

/// Writes the art folder into `out` (created if needed; files are overwritten).
BuildResult BuildHubArt(const std::filesystem::path& data_dir, const std::filesystem::path& out,
                        std::string_view source = "jstars hub-art");

/// Builds into a staging folder next to art_dir and moves the result in (manifest last), so an
/// interrupted run never leaves a current-looking manifest over half-written files. Throws
/// std::exception if nothing at all could be extracted.
BuildResult PrepareHubArt(const std::filesystem::path& data_dir,
                          const std::filesystem::path& art_dir);

// ---- pieces exposed for tests -----------------------------------------------------------------

/// os.path.splitext(name)[0] semantics.
std::string Stem(std::string_view name);
/// Writes an 8-bit RGBA PNG. Throws on I/O errors.
void WritePng(const std::filesystem::path& path, const Image& img);
/// The smallest rectangle {x, y, w, h} holding every pixel with alpha > 0 (the whole image when
/// none is).
std::array<int, 4> OpaqueRect(const Image& img);

struct FontGlyph {
    std::uint32_t x, y, w, h;
    int left, right, top, advance;
};
struct FontInfo {
    std::uint32_t version = 0, size = 0, glyph_count = 0;
    std::uint16_t line_height = 0, ascent = 0;
    std::string source_font; // UTF-8
    std::vector<std::pair<std::uint32_t, FontGlyph>> glyphs; // ascending code points
};
/// Parses an "SpFt" glyph table (little endian): +4 version, +8 last code point, +0x10 name
/// offset (UTF-16), +0x14 glyph count, +0x18 record offset, +0x1C font size, +0x20 rank table
/// offset, +0x24 line height, +0x26 ascent, +0x2C presence bitmap (one bit per code point; the rank
/// table holds the glyph count before each bitmap word). Records: u24 x | y << 12, u8 w, u8 h,
/// s8 left, s8 right, u8 top.
FontInfo ParseSpft(ByteView blob);

} // namespace JStars::Assets
