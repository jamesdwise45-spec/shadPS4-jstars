// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>

#include "common/types.h"

// Input bridge between the game's pad reads and the J-Stars Online hub overlay.
//
// Off unless JSTARS_HUB=1 (new behaviour stays off by default). The hub reads the pad where the
// game does (scePadRead), so real pads, keyboard bindings and scripted test input all drive it the
// same way. While the hub is open the game receives a neutral, "intercepted" pad: no button and no
// stick reaches the game, and nothing in the game's menus is ever pressed on the player's behalf.
//
// Opening: Cross on the game's own "Online Battle" item of the main menu (the Online Battle entry, below), hold TOUCHPAD
// for half a second, or press F2 on the keyboard (RequestOpen). The hub closes itself through RequestClose().
//
// The Online Battle entry (JSTARS_ONLINE_MENU_ENTRY, on unless "0"): when Cross is newly pressed while the menu probe
// (jstars/net/menu_probe.h: scene manager [eboot+0x7e7060]+0x218 = the main menu scene, list ready, no dialog, cursor
// +0x64 = target.online, 4 on v1.02) says the cursor is on Online Battle, that read's press is taken by the hub and the
// hub opens. The game never sees the Cross, so its own Online Battle flow (PSN / network checks and their dialogs) does
// not start: it stays on the main menu with the cursor on Online Battle, and is there again when the hub closes.
// Nothing in the game's code or memory is changed; with the entry off ("0") Online Battle is the game's own again.
// Never in a linked game (JSTARS_NETPLAY, or the lobby's linked autostart that drives the menus itself).
namespace JStars::Overlay::Bridge {

enum class Input : u8 {
    Up,
    Down,
    Left,
    Right,
    Cross,
    Circle,
    Square,
    Triangle,
    L1,
    R1,
    Options,
    Touchpad,
};

bool Enabled();

/// The Online Battle entry is on (the hub is on and JSTARS_ONLINE_MENU_ENTRY is not "0").
bool MenuEntryEnabled();

/// Called from scePadRead with the pad's raw buttons (real pad and scripted test input, before any
/// interception). `any_buttons`: every button down in any sample of this read (a press and release inside one read
/// still counts for the Online Battle entry). Returns true when the game must get a neutral pad for this read.
bool OnPadRead(u32 raw_buttons, u32 any_buttons = 0);

/// True while the hub is open (and owns the pad).
bool IsOpen();

/// Inputs since the last call: presses, plus repeats for held directions. Called by the overlay
/// on the render thread.
std::vector<Input> TakeInputs();

/// The overlay asks to close (Circle on the top page, or a Close action from the hub model).
void RequestClose();

/// The keyboard's hub key (F2, the emulator's hotkey_toggle_friends binding while the hub is on): opens the hub at
/// the next pad read, as holding the touchpad does. Any thread.
void RequestOpen();

const char* InputName(Input input);

} // namespace JStars::Overlay::Bridge
