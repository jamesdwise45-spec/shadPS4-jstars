// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Libraries::Pad {
struct OrbisPadData;
}

namespace JStars::PadScript {

// Scripted pad input for automated tests. Enabled by the environment variable
// JSTARS_PAD_SCRIPT=<file>. Each non-empty line that does not start with '#':
//
//   <start seconds> <duration seconds> <pad 1-4> <buttons|-> [lx ly]
//
// buttons: '+'-joined names (CROSS, CIRCLE, SQUARE, TRIANGLE, L1, R1, L2, R2, L3, R3,
// OPTIONS, UP, DOWN, LEFT, RIGHT, TOUCHPAD) or '-' for none. lx/ly: left stick 0-255.
// Time counts from the first pad read. While a step is active its buttons are OR-ed into
// that pad's data and its stick replaces the left stick. Pad N is the N-th handle opened.
//
// Markers: "<t> MARK <name> [volatile]", "<t> END", "<t> FRAMEZERO".
// A time written f<N> counts gameplay frames (frame clock, JSTARS_FRAME_LOG) since FRAMEZERO
// fired; a step starting at f<N> takes its duration in frames ("f120 6 1 CROSS"). Frame times
// make inputs land on the same frame in every run, which determinism tests need.
bool Enabled();

// Applies active steps to `num` entries of pad data read for `handle`.
void Apply(s32 handle, Libraries::Pad::OrbisPadData* data, int num);

} // namespace JStars::PadScript
