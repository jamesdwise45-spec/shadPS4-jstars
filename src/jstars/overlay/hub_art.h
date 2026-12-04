// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

// The hub's art: sprites cut from the game's own textures, decoded from the player's copy into an
// art folder with a manifest. The emulator does this itself on a worker thread the first time the
// hub needs the art (jstars/assets, hub_art_job.h); tools/assets/jsassets.py (hub-art) writes the
// same folder. Nothing from the game ships with the emulator.
//
// Art folder: JSTARS_ART_DIR if set, else <user dir>/jstars/art. manifest.json:
//   { "version": 1,
//     "sprites": { "<name>": { "file": "<png relative to the folder>", "rect": [x, y, w, h],
//                              "nine": [left, top, right, bottom] } },
//     "font": { "atlas": "font/font_atlas.png", "metrics": "font/font_metrics.json" },
//     "layout": "hub_layout.json" }
// "rect" defaults to the whole image; "nine" (optional) gives the borders kept unscaled when the
// sprite is stretched. "font" is the game's own menu font: a white glyph atlas (coverage in alpha)
// and its metrics (line height, ascent, per glyph atlas rect, bearings and advance).
//
// Drawing happens in a 1920 x 1080 design space scaled to the window (Scale(), ToScreen()).
namespace JStars::Overlay::Art {

/// An image made by an ImageLoader: its ImGui texture and size in pixels.
struct Image {
    ImTextureID id = nullptr;
    unsigned width = 0, height = 0;
};
using ImageLoader = Image (*)(const std::filesystem::path& png);
/// For drawing outside the emulator's renderer (the launcher's window, open before the game
/// starts): every image of the art folder goes through `loader`. Set before the first Load().
/// Without it the images go to the emulator's ImGui texture manager.
void SetImageLoader(ImageLoader loader);

/// For the launcher: PNGs decode on a worker thread and `uploader` turns each into a texture
/// during Pump(), on the thread that draws. Set before the first Load(); it replaces the
/// ImageLoader. A sprite whose image has not arrived yet counts as not ready (draws nothing).
using PixelUploader = Image (*)(const unsigned char* rgba, int width, int height);
void SetPixelUploader(PixelUploader uploader);
/// Hands decoded images to the PixelUploader, at most `max_uploads` per call. Call every frame.
void Pump(int max_uploads = 8);
/// Images still being decoded or waiting for Pump().
int ImagesPending();
/// Also load the manifest's "launcher" sprites (ln_*). Set before the first Load().
void SetLauncherArt(bool on);

/// Loads the manifest and starts decoding its images (once; safe to call every frame).
void Load();
/// True once the manifest loaded (images may still be decoding).
bool HasManifest();
/// Why the art is missing, for the hub's fallback notice. Empty when the manifest loaded.
const std::string& MissingReason();
/// The art folder (where manifest.json and hub_layout.json live).
const std::filesystem::path& Dir();
/// True if the sprite is known and its image is ready to draw.
bool Ready(const std::string& name);
/// The sprite's size in source pixels (0,0 when unknown).
ImVec2 Size(const std::string& name);
/// True if every named sprite is ready.
bool AllReady(const std::vector<std::string>& names);

/// Design space (1920 x 1080, letterboxed) to screen.
float Scale();
ImVec2 ToScreen(ImVec2 design);

/// Draws a sprite into the design-space rectangle [p0, p1]. Unknown or not-ready sprites draw
/// nothing (never a placeholder box).
void Sprite(ImDrawList* dl, const std::string& name, ImVec2 p0, ImVec2 p1,
            ImU32 tint = IM_COL32_WHITE);
/// Draws part of a sprite: uv0/uv1 are 0..1 within the sprite.
void SpriteUV(ImDrawList* dl, const std::string& name, ImVec2 p0, ImVec2 p1, ImVec2 uv0,
              ImVec2 uv1, ImU32 tint = IM_COL32_WHITE);
/// Draws a sprite of size x size design pixels centred on `centre`, turned by `angle` radians.
void SpriteRotated(ImDrawList* dl, const std::string& name, ImVec2 centre, float size, float angle,
                   ImU32 tint = IM_COL32_WHITE);
/// Draws a sprite stretched with its nine-slice borders drawn at `border_scale` design pixels per
/// source pixel (borders shrink when the rectangle is smaller than both borders).
void Nine(ImDrawList* dl, const std::string& name, ImVec2 p0, ImVec2 p1,
          ImU32 tint = IM_COL32_WHITE, float border_scale = 1.0f);
/// Nine-slice whose borders scale with the rectangle's height (strips, tabs, rows).
void HNine(ImDrawList* dl, const std::string& name, ImVec2 p0, ImVec2 p1,
           ImU32 tint = IM_COL32_WHITE);
/// A horizontal strip from three sprites (left cap, stretched middle, right cap). With
/// vertical_scale == 0 the caps keep their aspect at the strip's height and every piece is
/// stretched; otherwise the caps are drawn at vertical_scale and each piece is a nine-slice at that
/// scale (so the pieces' own top and bottom borders stay sharp).
void Three(ImDrawList* dl, const std::string& left, const std::string& mid,
           const std::string& right, ImVec2 p0, ImVec2 p1, ImU32 tint = IM_COL32_WHITE,
           float vertical_scale = 0.0f);

// ---- the game font -----------------------------------------------------------------------------

/// How a line of text is drawn, the way the game's menus draw theirs: a fill (top colour fading to
/// fill2 at the baseline), an outline of outline_px, a faux bold (the fill drawn again bold pixels
/// to the right), an italic slant (x moves italic * height above the baseline) and a drop shadow.
/// Sizes are design pixels; size is the font's em size.
struct TextStyle {
    float size = 36.0f;
    ImU32 fill = IM_COL32_WHITE;
    ImU32 fill2 = IM_COL32_WHITE;
    ImU32 outline = IM_COL32(0, 0, 0, 255);
    float outline_px = 0.0f;
    float bold = 0.0f;
    float italic = 0.0f;
    ImU32 shadow = 0;
    ImVec2 shadow_off{2.0f, 2.0f};
};

/// Where the middle of the capitals sits below the line top, in font sizes (text anchors use it so
/// text centres on a plate).
inline constexpr float kCapMiddle = 0.568f;

/// True once the font metrics loaded and the atlas is ready.
bool FontReady();
/// Width of a line in design pixels. Characters the game font lacks count as nothing.
float TextWidth(std::string_view utf8, const TextStyle& style);
/// Draws one line. at.x is the anchor (align 0 left, 0.5 centre, 1 right), at.y the middle of the
/// capitals. max_w > 0 shrinks the text to fit. Characters the game font lacks are not drawn
/// (logged once each); there is never a fallback font.
void Text(ImDrawList* dl, std::string_view utf8, ImVec2 at, const TextStyle& style,
          float align = 0.0f, float max_w = 0.0f, float alpha = 1.0f);
/// Splits text into lines no wider than max_w (at spaces).
std::vector<std::string> Wrap(std::string_view utf8, const TextStyle& style, float max_w);

} // namespace JStars::Overlay::Art
