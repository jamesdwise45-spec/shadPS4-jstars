// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// fightstate_v102.h -- the fight-state region list for game version 01.02, built into the exe (JSTARS_FIGHTSTATE=
// builtin:v102, the default under netplay). Same format and regions as the research list synctest_regions_v102.json
// (variant A: every CPU-writable guest mapping except GPU-mapped memory, executable mappings and thread stacks, plus
// the main thread's live stack), which passed the in-game synctest.
//
// Contents: only names, region kinds, offsets and sizes we derived ourselves (pointer chains from the eboot's load
// base). No game bytes and no hashes of game files.
#pragma once

#include <string_view>

namespace JStars::Net::FightState {

// Bump the version word when the regions change: it is part of the netplay config digest (both PCs must agree).
inline constexpr std::string_view kBuiltinName = "v102";

inline constexpr std::string_view kBuiltinV102 = R"json({
  "version": 1,
  "game": "CUSA01593",
  "game_version": "01.02",
  "variant": "A: mapping-level coverage (built in)",
  "notes": [
    "Built-in fight-state list for netplay. The two require entries hold the configuration back until the battle object exists and the fight timer counts."
  ],
  "regions": [
    { "name": "gate_battle", "kind": "require:eboot+0x7e5bb8->0x0" },
    { "name": "gate_fight_timer", "kind": "require_nonzero:eboot+0x7f1bd0->0xf0->0x10->0x10->0x188->0x80->0x30" },
    { "name": "main_stack", "kind": "main_stack" },
    { "name": "eboot_data", "kind": "eboot_data", "size": "0xfc000", "exclude": [] },
    { "name": "map", "kind": "all_cpu_writable" }
  ],
  "exclude": []
}
)json";

} // namespace JStars::Net::FightState
