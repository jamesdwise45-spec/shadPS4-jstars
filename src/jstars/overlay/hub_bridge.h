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
// Opening: hold TOUCHPAD for half a second, or press F2 on the keyboard (RequestOpen). The hub closes itself through
// RequestClose().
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

/// Called from scePadRead with the pad's raw buttons (real pad and scripted test input, before any
/// interception). Returns true when the game must get a neutral pad for this read.
bool OnPadRead(u32 raw_buttons);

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
