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
//     "eboot_known", "npbind" } | null, "online": false, "record_perf": true, "keep_sessions": 30,
//     "art_built": false, "online_name": "", "mode": "base" | "enhanced", "signal_url": "",
//     "install_id": "" }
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
    int keep_sessions = 30; // a lobby match makes 2 session folders: about 15 matches kept
    bool art_built = false;
    std::string online_name;
    Mode::Mode mode = Mode::Mode::Base;
    // The meeting Worker (rooms, quick match, signalling, relay; research LOBBY_ROOMS_API.md). "" = none: no rooms, no
    // quick match, and online games connect without it (home network, VPN app, IPv6, router port), with no hole
    // punching or relay. Only https:// (or http://127.0.0.1 for local tests) is kept. See EffectiveSignalUrl.
    std::string signal_url;
    // Anonymous install id for the meeting Worker (32 lower-case hex, made once; not a secret, never shown).
    std::string install_id;
    // The release's lobby server, from release_defaults.json beside shadps4.exe (filled in by the packager). Used when
    // signal_url is empty; never written to launcher.json, so the next release's URL takes over.
    std::string release_signal_url;
};

/// The file beside shadps4.exe that the packager fills in: { "signal_url": "https://..." }. Empty in the source tree.
inline constexpr const char* kReleaseDefaultsFile = "release_defaults.json";

/// The lobby server from release_defaults.json text ("" when missing, unreadable or not an accepted address).
std::string ReleaseSignalUrl(std::string_view text);

/// The lobby server the launcher uses: the player's own (launcher.json) if set, else the release's.
inline const std::string& EffectiveSignalUrl(const Settings& s) {
    return s.signal_url.empty() ? s.release_signal_url : s.signal_url;
}

/// Reads launcher.json text. Missing or bad values take their defaults; `note` (optional) says what
/// could not be read ("" when all was fine).
Settings ParseSettings(std::string_view text, std::string* note = nullptr);

/// launcher.json text for `s`, keeping the keys of `previous` (the file as last read) that this
/// code does not know.
std::string DumpSettings(const Settings& s, std::string_view previous = {});

} // namespace JStars::Launcher
