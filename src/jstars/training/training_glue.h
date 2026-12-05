// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// training_glue.h -- ENHANCEMENT: Training mode basics on the PS4 build (rules in training_core.h). On only in
// Enhanced mode (GameplayChanges) AND with JSTARS_TRAINING=1, and never with netplay / a replay / the synctest:
// Base never reads or writes anything here. Meant for Free Battle 2 Players with the partners set to "Don't
// participate" and the second user idle (JSTARS_PAD_USERS=2): the second pad's fighter is the dummy.
//
// Once per game frame (the pad-read boundary, on the game thread) the player's fighter (index 0) and the dummy (the
// player's lock target, P+0xc; JSTARS_TRAINING_DUMMY=<index> forces one) are read through the fighter table
// [[eboot+0x7e5bb8]+0x90][f] (component table +0x18: slot 0 transform, 4 action player, 6 status; vtables checked
// against v1.02) and the core's writes go back: status +0xac HP, +0xb0 red HP, +0xb8 stamina; transform +0x90 /
// +0xa0 position (and the previous position, so no velocity jump), +0xc4 facing.
// Switches: JSTARS_TRAINING_REFILL=0 (no refill), JSTARS_TRAINING_STAMINA=0 (normal stamina),
// JSTARS_TRAINING_FLOOR=<percent> (KO floor, default 30), JSTARS_TRAINING_PANEL=0 (no on-screen readout).
#pragma once

#include <string>
#include <vector>

namespace Libraries::Pad {
struct OrbisPadData;
}

namespace JStars::Training {

/// Enhanced + JSTARS_TRAINING=1 + offline (read once).
bool On();

/// scePadRead after the pad script and the overlay: `pad_index` 0 = the player, 1 = the dummy's pad.
void OnPadRead(int pad_index, bool boundary, Libraries::Pad::OrbisPadData* data, int count);

/// The on-screen panel (overlay thread): visible while a training fight runs.
bool PanelVisible();
std::vector<std::string> PanelLines();

} // namespace JStars::Training
