// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

#include "jstars/overlay/hub_bridge.h"

// The in-game lobby (research INGAME_LOBBY_DESIGN.md) inside the J-Stars Online hub: runs the pure lobby flow
// (online/lobby_flow.h) against the meeting Worker over HTTPS (a worker thread), paints its screens with the hub's
// painter in the game's own art, and carries out the hand-off: lobby_handoff.json in the session folder, then a normal
// quit, so the launcher relaunches the game linked (INGAME_LOBBY_DESIGN 1b).
// Render thread only (the hub layer's Draw), except the HTTP worker, which only touches its queues.
namespace JStars::Overlay::LobbyController {

/// What the hub knows about the player, for the lobby's requests.
struct Player {
    std::string name;   // the online name (profile bound to controller 1, else "Player")
};

/// True while a lobby screen (or the one-time notice) owns the hub.
bool Active();
/// Opens the lobby flow at a home item (Lobby::Entry order, the hub's ActionKind::OpenLobby).
void Open(int entry, const Player& player);
/// After a "return" relaunch with JSTARS_LOBBY_REMATCH=<sid>: asks the server for a room with the same player (once).
void OpenRematch(const Player& player);
/// One hub input while Active().
void Feed(Bridge::Input input);
/// Once per drawn frame: time, HTTP answers, the flow's requests and the hand-off.
void Poll();
/// TEST ONLY: once per drawn frame while the hub is open, before Poll. Does nothing unless JSTARS_LOBBY_AUTOPILOT is set
/// (online/lobby_autopilot.h; one warning line when it is).
void AutopilotTick();
/// Paints the current lobby screen. False when nothing was painted (not active).
bool Paint(double now);
/// The hub closed or the game quits: leave the room / cancel the search.
void Shutdown();
/// SDL's event thread, before the game's keyboard mapping (UX review A9): while Join by Code is on screen, typed letters
/// and digits, Backspace, Ctrl+V and Esc go to the code (Esc = back) and never act as game buttons. True = swallowed.
/// `sdl_event` is a const SDL_Event* (kept opaque here).
bool OnKeyEvent(const void* sdl_event);
/// The lobby home's gating for the hub: mode Enhanced, a server set, Quick Match in Base (owner switch).
bool Enhanced();
bool ServerSet();
bool QuickInBase();
/// The launcher started this game (JSTARS_SESSION_DIR and JSTARS_LAUNCH_ID set): only then can a lobby hand off.
bool Launcher();
/// After a "return" relaunch: JSTARS_LOBBY_OPEN=1 opens the hub at the lobby home, and JSTARS_LOBBY_REASON (if any) is
/// shown once in a dialog. True when the hub should open by itself.
bool AutoOpen();

} // namespace JStars::Overlay::LobbyController
