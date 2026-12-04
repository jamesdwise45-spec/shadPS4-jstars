// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// match_glue.h -- the emulator-side pieces game_link.cpp needs around a netplay match: the player's own eboot hash,
// the release's build label, the session folder, the on-screen status / end line (through the overlay's status
// strip), and the clean close after a match ended. Netplay only: nothing here runs without JSTARS_NETPLAY.
#pragma once

#include <array>
#include <string>

#include "common/types.h"

namespace JStars::Net::Glue {

/// SHA-256 of the running game's eboot.bin (the player's own file; computed here, compared with the other PC,
/// never stored). False when the module or its file can't be found.
bool EbootSha256(std::array<u8, 32>& out);

/// "tb1-1a2b3c4" from BUILD.json next to the game (the packaged release), else "dev-<revision>".
std::string BuildLabel();

/// The emulator's user folder (UTF-8).
std::string UserDir();

/// The emulator's home folder (<home>/<user id>/savedata/<title>; UTF-8), for the session replay's save digest.
std::string HomeDir();

/// Users logged in now (each one a pad the game can open).
int LoggedInUsers();

/// "YYYYMMDD-HHMMSS", local time.
std::string LocalStamp();

/// The in-match status line (top right, in the game's own strip art). quality 0..5.
void ShowLinkStatus(int ping_ms, int delay_frames, bool interrupted);

/// The in-match ping readout (top left, every online match): the 1 s average in ms; -1 hides it.
void ShowPing(int ms);

/// The end line: stays on screen until the game closes. `desync`: drawn in the notice colour.
void ShowEnd(const std::string& text, bool warn);

/// Closes the game cleanly (as the window's close button does) after `seconds`; 0 = never. Once.
void CloseGameAfter(int seconds);

} // namespace JStars::Net::Glue
