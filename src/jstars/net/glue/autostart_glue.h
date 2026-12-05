// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// autostart_glue.h -- the emulator side of the linked autostart (net/autostart_core.h) and of the lobby session's
// return path. Off unless JSTARS_NETPLAY is set AND JSTARS_NETPLAY_AUTOSTART=charsel (the lobby hand-off sets both;
// INGAME_LOBBY_DESIGN.md 1b). Nothing here runs in offline play or in a Host/Join-by-code match.
//
//   * Route: once per frame boundary the menu probe (net/menu_probe.h, built-in map or JSTARS_MENU_PROBE) is read and
//     the route's buttons are ORed into the LOCAL pad read (controller 0) before the netplay link takes it, while the
//     player's own pad is masked. So the presses travel in the linked input stream and both games run them on the same
//     frames. JSTARS_NETPLAY_AUTOSTART_PROBE=0 forces the timeline route (no probe).
//   * Cover: "Connecting..." in the game's own art (hub painter, Connecting screen) over boot and menus until the route
//     ends; step k of 6, the peer's name (JSTARS_LOBBY_PEER), the link's status line and the time so far.
//   * Leave: Circle held 2 s on the cover leaves (the mask lets the hold through to this glue, not to the game).
//   * Caps: the cover gives up after JSTARS_NETPLAY_AUTOSTART_CAP_S (default 240 s) from the first pad read: the
//     route stops and, in a lobby session, the game goes back to the lobby.
//   * Return (JSTARS_LOBBY_SESSION=1): when the linked session ends (either player left, the post-match menu's "Return
//     to main menu" reached the main menu on both PCs, link lost, desync, setup failed, cap, Circle hold) the game
//     writes <JSTARS_SESSION_DIR>/lobby_handoff.json kind "return" with a plain reason ("" = a normal leave) and
//     closes itself (exit 0). The launcher relaunches it unlinked into the lobby.
// Pad scripts: "FRAMEZERO screen <name>" gates read the same probe (OnScreen), with or without the autostart.
#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "common/types.h"

namespace Libraries::Pad {
struct OrbisPadData;
}

namespace JStars::Net::AutostartGlue {

/// JSTARS_NETPLAY + JSTARS_NETPLAY_AUTOSTART=charsel (decided once).
bool Enabled();
/// JSTARS_LOBBY_SESSION=1 (the linked game was started by the lobby hand-off).
bool LobbySession();
/// AvPlayer: the opening movie ends as soon as it starts (its normal end-of-file path, no frames) while the
/// autostart runs, on both PCs alike (the handshake's "auto" word carries ".movie" when one keeps it).
/// JSTARS_NETPLAY_AUTOSTART_MOVIE=1 keeps the movie.
bool SkipMovie(std::string_view path);

/// scePadRead, after the pad script and before the hub bridge and the netplay link. `pad_index`: the controller
/// index (0 = the local player), `raw_buttons`: the real pad's buttons of this read (for the Circle hold).
void OnPadRead(int pad_index, bool boundary, Libraries::Pad::OrbisPadData* data, int count, u32 raw_buttons);
/// True while the route masks the local pad (netplay's early "suggestion" of live presses must not leak it).
bool MaskingLocalPad();

struct Cover {
    bool show = false;
    int step = 0, steps = 6;
    std::string title;    // "Connecting to <peer>..." or "Connecting..."
    std::string detail;   // the route step in plain words
    std::string message;  // help band: the link status / a notice
    int elapsed_s = 0;
};
/// The cover as it should be drawn now (render thread).
Cover GetCover();

/// Pad scripts' "screen <name>" gate: 1 when the probe reads screen <name> and it takes input, 0 otherwise,
/// nullopt for an unknown name or a broken probe config.
std::optional<double> ScreenValue(const std::string& name);

/// The Online Battle entry (jstars/overlay/hub_bridge.cpp): the main menu's list takes input with its cursor on
/// Online Battle (menu probe, target.online). False with no probe or a broken probe config. Any thread.
bool OnOnlineBattleItem();

/// GameLink: the linked session ended (Finish). Writes the return hand-off in a lobby session and makes sure the
/// game closes (end_exit_s <= 0 would keep it open).
void OnLinkEnded(int end_kind, bool by_local_leave, const std::string& end_line, int end_exit_s);
/// GameLink: the link could not be set up.
void OnLinkFailed(const std::string& why, int end_exit_s);

} // namespace JStars::Net::AutostartGlue
