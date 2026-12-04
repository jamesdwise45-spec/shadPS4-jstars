// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "common/types.h"
#include "jstars/snapshot/gpu_cow.h"
#include "jstars/snapshot/region_set.h"

// What the in-game synctest (synctest_glue.cpp) and the resim netplay link (resim_link.cpp) share
// to save and rewind the game: resolving the fight-state region list at a frame boundary (its
// run-time kinds, see synctest_regions.h), the GPU-mapped ranges the copy-on-first-write journal
// covers, and the fight-state hashes (the 20 netplay sync items) used as the cross-PC checksum.
namespace JStars::Resim::Rewind {

/// One resolution of the region list (JSON or text) at a frame boundary on the main thread.
struct RegionLoad {
    Snapshot::RegionSet regions;
    u64 boundary_rsp = 0;
    u64 main_stack_top = 0;
    bool stack_from_list = false;
    bool pending = false;    // a required chain did not resolve yet (the fight has not started)
    bool check_only = false; // only the require entries are evaluated (nothing is added)
    bool clock_fallback = false; // a fight-clock require entry was met by the fighters' motion (SetFightClockHint)
    std::string note;        // why the last entry did not resolve
    const char* tag = "synctest"; // log prefix: "jstars <tag>: ..."
};

/// Main thread stack from `rsp` up to its top.
bool MainStack(u64 rsp, u64* addr, u64* size);
/// Module base by name ("eboot", "eboot.bin").
bool ModuleBase(std::string_view mod, u64* out);
/// MemoryProt::CpuExec.
bool Executable(u32 prot);
/// The SynctestRegions resolver for RegionSet::ParseJson (`ctx` = RegionLoad*).
bool ResolveRegion(void* ctx, std::string_view name, std::string_view kind, u64* addr, u64* size);

/// Parses `text` into `rl.regions` (adds the main stack above rl.boundary_rsp if the list did not
/// name it). False: `rl.pending` (not there yet) or a bad list (`*error`).
bool Parse(RegionLoad& rl, const std::string& text, std::string* error);
/// True when every require entry of the list resolves now (cheap; adds nothing).
bool RequirementsMet(const std::string& text, std::string* note);

/// What the fight clock (resim_link, fight_clock.h) knows, for the region list's require entries on the
/// fight-clock chains (fight_root.h prefix): `proven` = the timer counted since the last scene change;
/// `motion` = the fighters moved within the last few frames. An unproven timer (found through a stale
/// path, or not found) is trusted only while the fighters move; an elapsed counter of 0 still holds
/// the configuration back (fight intro).
void SetFightClockHint(bool proven, bool motion);

/// GPU-mapped, CPU-writable, non-executable guest ranges (the region walk leaves them out).
std::vector<Snapshot::CowJournal::Range> GpuRanges(u64* bytes);

/// Fight-state hashes: one per netplay sync item (Net::DefaultItemsV102), 0 when the item's chain
/// does not resolve (before the fight). Main thread, at a boundary.
std::vector<u64> FightHashes();
/// Names of the items whose hashes differ.
std::string FightDiff(const std::vector<u64>& a, const std::vector<u64>& b);
size_t FightItemCount();
/// Index of the item `name` in FightHashes(), -1 if there is none.
int FightItemIndex(std::string_view name);
/// Names of the items behind folded checksum part `part` (Driver::FoldRegions: one item per part,
/// the last part holds the rest).
std::string FightPartNames(int part, int parts);

/// Guest ranges behind the fight-state items, for the divergence finder: every object a chain
/// passes through (`object_bytes` from the pointer it read) and the item block itself. Items that
/// do not resolve are left out. Main thread, at a boundary.
struct ItemRange {
    std::string name; // "<item>" for the block, "<item>.o<hop>" for an object on the way
    u64 addr = 0;
    u64 size = 0;
};
std::vector<ItemRange> FightItemRanges(u64 object_bytes);

/// Diagnostic (JSTARS_NETPLAY_SOUNDLOG=A-B): at frame boundaries A..B, logs every change of the
/// game's sound players (SpSoundPlayer, vtable eboot+0x7d88b0: game status +0x90, CRI player +0x28
/// whose status is at +0x10) and the sceAudioOutOutput buffers per port since the last boundary.
/// The players are found by one scan of CPU-writable memory at the first boundary in the range.
void SoundProbe(u64 frame);

/// Starts a batch of fight-state reads (forgets the cached readable ranges). FightHashes() calls it.
void BeginReads();
/// Fighter i's position (transform x, z) from the fight-state items; false when not resolvable.
bool FighterXZ(int i, float* x, float* z);

/// What the latency probe (jstars/latency_probe.*) watches on fighter i, from the tf<i> / st<i> items
/// (FIGHT_STATE_MAP section 2): transform +0x90 position, +0xb0 velocity per frame; status +0xfc time in the current
/// animation, +0x110 state id. False when an item does not resolve. Chains parsed once; readable ranges cached
/// across calls until a guest unmap / read-removing protect (jstars/resim/fighter_reader.h). No BeginReads() needed.
struct FighterProbe {
    s32 state = 0;
    float anim_t = 0;
    float pos[3]{};
    float vel[3]{};
};
bool ReadFighterProbe(int i, FighterProbe* out);

} // namespace JStars::Resim::Rewind
