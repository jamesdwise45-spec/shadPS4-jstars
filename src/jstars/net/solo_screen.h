// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// solo_screen.h -- the game's one-view (Online Battle style) screen for a Free Battle 2P fight
// (JSTARS_NETPLAY_NATIVE_SCREEN=1, default off).
//
// The battle stays a Free Battle (G+4 == 0, base mode object, both pads as today). Only the screen changes:
//  - the view list builder (eboot 0x177f0, called by the battle loading scene 0x90920 through 0x177c0) runs as for the
//    split screen (G+0x18 = 1, so the per-player flags it sets are the same on every PC), then the layout flag G+0x18
//    is set to 0 (one view) and the view list to (this PC's player, -1);
//  - spawn-time code that reads a per-view save option (fighter input init 0x84900; 0x86ce0 / 0x87b90) runs with the
//    split mapping (team 0 human -> view 0, team 1 human -> view 1), so both PCs set up both fighters the same way.
// This PC's player: JSTARS_NETPLAY_NATIVE_ME = 0 (team 0 human, default) or 1 (team 1 human); "alt" alternates per
// fight (0 first). Every hook checks the bytes it replaces and stays off (logged) on a mismatch.
#pragma once

namespace JStars::Net::SoloScreen {

// JSTARS_NETPLAY_NATIVE_SCREEN == "1".
bool On();

// Every scePadRead: installs the hooks once the eboot is loaded; at boundaries logs layout / view changes.
void OnPadRead(bool boundary);

} // namespace JStars::Net::SoloScreen
