// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "jstars/mode/mode.h"

// <user>/jstars/launcher.json, shared with tools/launcher/Start-JStars.ps1 (same keys, same
// meaning). Keys this code does not know are kept when it writes the file back. Pure: no files.
//   { "schema": 1, "game_dir": "...", "game": { "title_id", "app_ver", "eboot_sha256",
//     "eboot_known", "npbind" } | null, "online": false, "record_perf": true, "keep_sessions": 10,
//     "art_built": false, "online_name": "", "signal_url": "", "mode": "base" | "enhanced" }
namespace JStars::Launcher {

struct GameStamp {
    std::string title_id;
    std::string app_ver;
    std::string eboot_sha256; // upper-case hex, as Get-FileHash writes it
    bool eboot_known = false;
    bool npbind = false;
};

struct Settings {
    std::string game_dir; // UTF-8
    std::optional<GameStamp> game;
    bool online = false; // fresh installs are offline
    bool record_perf = true;
    int keep_sessions = 10;
    bool art_built = false;
    std::string online_name;
    // The meeting server (tools/jstars-lobby/cloudflare): "" = none; then online games connect without it (home
    // network, VPN app, IPv6, router port) and have no hole punching or relay.
    std::string signal_url;
    Mode::Mode mode = Mode::Mode::Base;
};

/// Reads launcher.json text. Missing or bad values take their defaults; `note` (optional) says what
/// could not be read ("" when all was fine).
Settings ParseSettings(std::string_view text, std::string* note = nullptr);

/// launcher.json text for `s`, keeping the keys of `previous` (the file as last read) that this
/// code does not know.
std::string DumpSettings(const Settings& s, std::string_view previous = {});

} // namespace JStars::Launcher
