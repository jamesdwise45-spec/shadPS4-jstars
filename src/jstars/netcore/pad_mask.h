// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// pad_mask.h -- does a wrong prediction change anything the game can see? Used only to decide whether a predicted
// input needs a re-run; the inputs fed to the game and sent to the other PC stay complete. A wrong "equal" answer
// shows up as a checksum mismatch (the cross-PC chain), never silently.
//
// Facts (J-Stars Victory VS+ v1.02 eboot, research/PAD_FIELDS_USED.md):
// - Only one function reads the pad data the game gets from scePadReadState (.text+0x34f5e0). It reads the buttons
//   word, the four stick bytes and the two analog trigger bytes. Button bit 0x0001 is never read.
// - Each stick goes through a radial deadzone: v = byte/255*2-1, magnitude m; m <= 0.25 gives exactly 0 for both axes,
//   so every position inside that circle looks the same to the game (deadzone 0.25 set at .text+0x34ef49, its setter
//   .text+0x34fe80 is never called).
// - The fight's command packer (.text+0x84e20) zeroes the left-stick analog bytes unless a left-stick direction bit is
//   held (rescaled axis beyond 0.5, threshold set at .text+0x84939). Level StickGate uses that; it assumes the button
//   config keeps action 20 on "left stick any direction" (the default), so it is opt-in.
// Analog triggers are not part of Input8 (the glue derives them from the L2/R2 bits); touch and motion are not either.
#pragma once

#include <cstdint>

#include "types.h"

namespace JStars::Netcore {

enum class PadMask : uint8_t {
    Exact = 0,     // every byte but aux must match
    Deadzone = 1,  // + unread button bits; sticks inside the game's deadzone are equal
    StickGate = 2, // + left stick: equal while neither input holds a left-stick direction
};

inline constexpr uint16_t kUnreadButtons = 0x0001; // never translated by the game's pad reader

// Conservative tests (a margin inside each boundary, so float rounding in the game can never disagree).
// Inside the game's radial stick deadzone (radius 0.25; tested with 0.24).
bool StickInDeadzone(uint8_t x, uint8_t y);
// No left-stick direction bit (rescaled axes within +-0.5; tested with 0.45).
bool StickNoDirection(uint8_t x, uint8_t y);

// True when the game sees the same thing from `a` and `b` under `mask`. The aux byte never counts.
bool SameForGame(const Input8& a, const Input8& b, PadMask mask);

} // namespace JStars::Netcore
