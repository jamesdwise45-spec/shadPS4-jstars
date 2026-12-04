// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// The game folder check, the same rules and words as Test-JStarsGame in
// tools/launcher/Start-JStars.ps1: title id and version from sce_sys/param.sfo and the files the
// game needs. Reads a few files, copies and changes nothing. Pure apart from reading those files
// (host tests).
namespace JStars::Launcher {

inline constexpr std::string_view kTitleId = "CUSA01593";
inline constexpr std::string_view kAppVer = "01.02";

struct Sfo {
    std::map<std::string, std::string> strings;
    std::map<std::string, std::uint32_t> numbers;
};

/// Parses a param.sfo. nullopt when it is not one.
std::optional<Sfo> ParseSfo(std::span<const std::uint8_t> bytes);

/// The folder holding eboot.bin, from what the player picked: the folder, its parent (with a
/// CUSA01593, CUSA01593-app or CUSA01593-patch folder inside) or eboot.bin itself. Anything else
/// comes back unchanged so CheckGame can say why it is refused.
std::filesystem::path ResolveGameFolder(const std::filesystem::path& picked);

struct GameCheck {
    bool ok = false;
    std::vector<std::string> problems; // why the game cannot start from this folder
    std::vector<std::string> warnings; // it can, but
    std::string title_id, app_ver; // app_ver is the update's when a sibling update folder is used
    std::filesystem::path update_dir; // the sibling <folder>-UPDATE / <folder>-patch in use, or empty
    std::string base_app_ver;          // the picked folder's own version when update_dir is set
    std::string eboot_sha256; // upper-case hex
    bool eboot_known = false;
    bool npbind = false;
    int cpk_count = 0;
};

/// The sibling update folder the emulator lays over `dir`: `<dir>-UPDATE`, else `<dir>-patch` (the
/// same order as the emulator's mount). Empty when neither exists.
std::filesystem::path SiblingUpdateFolder(const std::filesystem::path& dir);

/// Checks an unpacked game folder. A base folder older than 01.02 is accepted when its sibling
/// update folder (SiblingUpdateFolder) is CUSA01593 version 01.02: the emulator reads both. When
/// the player picked an update folder on its own, the one problem says which folder to pick. `known_eboots` are optional upper-case SHA-256 hex strings
/// supplied by the caller; the build carries none, so by default eboot_known stays false.
GameCheck CheckGame(const std::filesystem::path& dir,
                    std::span<const std::string_view> known_eboots = {});

/// SHA-256 of a file in upper-case hex ("" when it cannot be read).
std::string FileSha256(const std::filesystem::path& file);

} // namespace JStars::Launcher
