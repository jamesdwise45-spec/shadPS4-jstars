// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// move_v1.h -- movement overhaul prototype v1 (research/MOVEMENT_OVERHAUL_PLAN.md section H; results in
// research/MOVEMENT_V1_RESULTS.md). On only in Enhanced mode AND with JSTARS_MOVE_V1=1; Base never installs anything.
//
// How it runs: two entry hooks in the eboot (checked against the v1.02 bytes, off on a mismatch):
//  - the action arbiter's per-frame pick (0x512a0, msg 2 of the battle tick, after the input read of msg 7): for every
//    player-controlled fighter (controller source pad / online / replay; CPU fighters untouched) the rules of
//    move_core.h run before the pick (native action requests through 0x2eea0, gravity) and after it (velocity,
//    facing, stamina);
//  - the attacker's hit record copy (0x2b790, msg 0x22): marks "this action connected" for the dash cancel.
// The rules run inside the game's own tick, so resim re-runs them with the game; their state is the Block of
// move_core.h, kept in the unused tail of the eboot's .bss mapping (inside the snapshot and the fight hash).
// Tuning: <user>/jstars/movement_tuning.json when present (any subset of the keys), else built-in defaults; re-read
// live (every 30 frames, when the file changed) outside netplay sessions.
#pragma once

#include <cstdint>

namespace JStars::Move {

/// Enhanced mode and JSTARS_MOVE_V1=1 (read once).
bool On();

/// Every scePadRead: installs the hooks once the eboot is loaded; at boundaries re-reads a changed tuning file.
void OnPadRead(bool boundary);

/// eboot-relative offset of the state block (0 before install / when off).
std::uint64_t BlockOffset();

} // namespace JStars::Move
