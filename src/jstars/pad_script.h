// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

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
// OPTIONS, UP, DOWN, LEFT, RIGHT, TOUCHPAD) or '-' for none. lx/ly: left stick 0-255; an optional rx ry after
// them: right stick 0-255.
// Time counts from the first pad read. While a step is active its buttons are OR-ed into
// that pad's data and its stick replaces the left stick. Pad N is the N-th handle opened.
//
// Markers: "<t> MARK <name> [volatile]", "<t> END", "<t> FRAMEZERO".
// A time written f<N> counts gameplay frames (frame clock, JSTARS_FRAME_LOG) since FRAMEZERO
// fired; a step starting at f<N> takes its duration in frames ("f120 6 1 CROSS"). Frame times
// make inputs land on the same frame in every run, which determinism tests need.
//
// Several FRAMEZERO lines split the script into segments, each with its own frame 0, and a
// FRAMEZERO may wait for a game state before it sets frame 0 ("<t> FRAMEZERO quiet 30",
// "... when <spec> <type> <op> <value>", "... fight", "... now", optional "max <N>"); f<N> times
// count from the segment of the last FRAMEZERO above them. See pad_script_core.h.
bool Enabled();

// Applies active steps to `num` entries of pad data read for `handle`.
void Apply(s32 handle, Libraries::Pad::OrbisPadData* data, int num);

// Gameplay frames since FRAMEZERO fired, or -1 before that (or without a script).
s64 FramesSinceZero();
// Netplay: time the game spent waiting for the other PC does not count, so scripted presses
// still land on the screens they were written for.
void PauseClock(double seconds);

// JSTARS_ZERO_WATCH: FRAMEZERO arms (ZeroArmed), and the watcher in jstars/m0 calls
// ZeroAtNextFrame when the watched guest value matches, so frame 0 is a game event, not a time.
bool ZeroArmed();
void ZeroAtNextFrame();

// Latency probe: a step line may end with the word "probe" ("f300 4 1 CROSS probe"): its first frame is a tagged
// press for the input-latency probe (jstars/latency_probe.h), which then times the pressing player's fighter reaction.
// "<buttons>" names joined by '+' -> button bits (0 if none is known).
u32 ParseButtons(const std::string& names);

// A MARK may carry extra words after its name: "dump" (memory dump at that frame boundary) and
// "window" (per-frame dump window); both feed the netplay M0 probes (jstars/m0/m0.h).

} // namespace JStars::PadScript
