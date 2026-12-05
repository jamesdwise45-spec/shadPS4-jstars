// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// solo_screen.h -- the game's one-view (Online Battle style) screen for a Free Battle 2P fight
// (JSTARS_NETPLAY_NATIVE_SCREEN=1, default off; only in a linked netplay session, "offline-test" for single-PC tests).
//
// The battle stays a Free Battle (G+4 == 0, base mode object, both pads as today). Only the screen changes:
//  - the view list builder (eboot 0x177f0, called by the battle loading scene 0x90920 through 0x177c0, and again by
//    0x1d8b60 in the same battle) runs as for the split screen (G+0x18 = 1, so the per-player flags it sets are the
//    same on every PC), then the layout flag G+0x18 (and its header copy G+0x3f8) is set to 0 (one view) and the view
//    list to (this PC's player, -1);
//  - the spawn-time fighter input init (0x84900) and the right-stick invert read (0x849a0), which read a per-view save
//    option, run with the split mapping (team 0 human -> view 0, team 1 human -> view 1), so both PCs set up both
//    fighters the same way. The per-frame per-view screen effects (0x86ce0 / 0x87b90) are presentation and not hooked.
// This PC's player: the session role (host = team 0 human, join = team 1 human); JSTARS_NETPLAY_NATIVE_ME = 0 / 1
// overrides it. Every hook checks the bytes it replaces and stays off (logged) on a mismatch.
#pragma once

namespace JStars::Net::SoloScreen {

// JSTARS_NETPLAY_NATIVE_SCREEN == "1".
bool On();

// Every scePadRead: installs the hooks once the eboot is loaded; at boundaries logs layout / view changes.
void OnPadRead(bool boundary);

} // namespace JStars::Net::SoloScreen
