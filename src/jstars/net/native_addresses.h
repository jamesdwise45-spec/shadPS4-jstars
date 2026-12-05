// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_addresses.h -- EVERY guest address the native Online Battle path uses (JSTARS_NETPLAY_NATIVE_ONLINE=1,
// native_online.h), in one place so the address hunt's findings drop in here and nowhere else.
// Game: J-Stars Victory VS+ v1.02 (CUSA01593). All addresses are eboot-relative; chains use the sync-item chain form
// (state_sync.h ParseChain: "eboot+0xBASE->off->off", each "->" reads a pointer and adds the offset).
//
// Status (2026-12-04): partial static map from the address lane (research/ONLINE_BATTLE_MODE_PLAN.md when ready),
// NOT yet confirmed at run time. An empty chain / unconfirmed patch means "not known yet": the glue then refuses the
// part that needs it (logged) instead of guessing.
#pragma once

#include <cstdint>

namespace JStars::Net::NativeAddr {

/// Bumped whenever anything below changes; part of the handshake config text ("native=<version>"), so two PCs with
/// different tables never link.
inline constexpr uint32_t kTableVersion = 4;

// ---- battle globals ------------------------------------------------------------------------------------------------
// G = *(eboot+0x7e4fe8). G+4: battle kind (1 Free Battle, 2 Online Battle).
inline constexpr const char* kBattleKind = "eboot+0x7e4fe8->0x4";
inline constexpr uint32_t kBattleKindOnline = 2;
// Battle player table: G+0x60+i*0x94, i = 0..5: +0x70 s32 net slot (-1 = COM / no net player), +0x78 u16 room member id.
inline constexpr const char* kPlayerTable = "eboot+0x7e4fe8->0x60";
inline constexpr uint32_t kPlayerCount = 6, kPlayerStride = 0x94, kPlayerNetSlot = 0x70, kPlayerMember = 0x78;
// me: s32 at G+0x48158, the battle player this PC plays (and whose view is drawn); set by the builder 0x1d96d0 at
// 0x1d9d23 by matching this PC's member id. The getter 0x3c370 returns it only when G+4 == 2.
inline constexpr const char* kMe = "eboot+0x7e4fe8->0x48158";
// The fighter whose view is drawn (per-view camera owner). Not found yet: the ownership check then uses `me` (the
// builder's own "me" is the drawn player in the PS3 version) and says so in its log line.
inline constexpr const char* kViewFighter = "";

// ---- room records (validation of the pad -> fighter map) ------------------------------------------------------------
// R = *(eboot+0x7ee450); record r (0..3) at R+0x68+0x24*r: +0x08 u16 member id, +0x0e character, +0x16 team, +0x1a COM.
inline constexpr const char* kRoomRecords = "eboot+0x7ee450->0x68";
inline constexpr uint32_t kRecStride = 0x24, kRecMember = 0x08, kRecTeam = 0x16, kRecCom = 0x1a;

// ---- the per-slot input buffer (the input sink) ---------------------------------------------------------------------
// Online mode object = *(Y+0x40), Y = *(*S+0x90), S = *(eboot+0x7e6f40) (vtable eboot+0x7b8070, ctor 0xab070, size
// 0x1c0). Records at mode+0x168 + slot*20, 4 records; slot = NET SLOT (the fighter controller 0x84f40 with
// ctrl+0x14 == 2 reads mode+0x168+netslot*20, netslot = G+0xd0+playerIdx*0x94 = the player table's +0x70).
inline constexpr const char* kSlotBuffer = "eboot+0x7e6f40->0x0->0x90->0x40->0x168";
inline constexpr uint32_t kSlotStride = 20, kSlotCount = 4;
// Record layout (ONLINE_BATTLE_MODE_PLAN.md 1.5): +0x00 u32 COMMAND bits (not ScePad bits), +0x04 four stick bytes,
// +0x08 u32 flags, +0x0C previous command, +0x10 newly pressed = cur & ~prev.
// Command (0x85300 offline, 0x85ac0 online sender): 29 u32 masks, bit i set when mask_i != 0 and (game & mask_i) ==
// mask_i; bit 20 (0x100000) also while game & 0xF000. The online sender reads the global table at eboot+0x80935c
// (bss, filled at boot; the fighter's ctrl+0x2f8..0x368 copy holds the same defaults): read live, logged.
// Sticks: q(lx), q(-ly), q(rx'), q(-ry') of the deadzoned floats; q = 0x34350: clamp [-1, 1],
// (u8)trunc((f + 1) / (2 / 255)); neutral 127. rx' / ry' = rx / ry negated by the SENDER's own camera invert options,
// as the game's online sender 0x85ac0 does: this PC inverts its own pad before netcore sends it (the input sent,
// recorded and replayed is the post-invert value), so every PC writes identical records without any per-player
// option. This PC's options: ctrl(me)+0x37c (bit 0 rx, bit 1 ry), which in online mode only me's controller gets
// (from the player-options object 0x3b770(me), vcalls +0xd8 / +0xe0).
// The fighter controller 0x84ff3 forces bytes 4..5 neutral itself while bit 0x100000 is clear.
inline constexpr const char* kCommandTable = "eboot+0x80935c";
inline constexpr uint32_t kCommandMasks = 29;
inline constexpr uint32_t kDefaultCommandMasks[29] = {
    0x1000, 0x2000, 0x4000, 0x8000, 0x80,  0x10,     0x20,     0x40,  0x200, 0x800, 0x400, 0x200000, 0x100, 0x80, 0x280,
    0x10,   0x210,  0x20,   0x1020, 0x220, 0xF000,   0x400000, 0x240, 0x100000, 0x200000, 0x1, 0x2, 0x4, 0x8};
inline constexpr int kRecButtons = 0x00, kRecSticks = 0x04, kRecFlags = 0x08, kRecPrev = 0x0C, kRecPressed = 0x10;
// +0x08: 0 = ok (the sender ORs flags from 0xaac30 for other states).
inline constexpr bool kRecFlagsKnown = true;
inline constexpr uint32_t kRecFlagsValue = 0;

// ---- fighter controllers (logging, the source-type gate, the camera options) ----------------------------------------
// battle = *(eboot+0x7e5bb8); fighter root k (0..8) = *(battle+0xd0+8*k); in each root one qword of +0x60..+0x118
// points to the input component (vptr eboot+0x7b1e20 or +0x7b1e30); ctrl = component+0x200: +0x10 battle player
// index, +0x14 source type (1 pad, 2 online records, 3 CPU, 4 replay), +0x37c camera options (per-PC online).
inline constexpr uint64_t kBattle = 0x7e5bb8;
inline constexpr uint32_t kFighterRoots = 0xd0, kFighterRootCount = 9, kRootScanLo = 0x60, kRootScanHi = 0x118;
inline constexpr uint64_t kInputVptrA = 0x7b1e20, kInputVptrB = 0x7b1e30;
inline constexpr uint32_t kCtrl = 0x200, kCtrlPlayer = 0x10, kCtrlSource = 0x14, kCtrlCamera = 0x37c;
// ctrl+0x08: the pad port the controller reads (solo_screen.cpp LogControllers "port"); expected 0-based = the pad read
// index (scePadRead user 0 / 1). The ownership check requires it; a run's log line shows the values.
inline constexpr uint32_t kCtrlPort = 0x08;
inline constexpr int32_t kSourceOnline = 2;

// ---- single view in Free Battle 2P (direction 2026-12-04: fights stay in Free Battle, each PC draws its own player) ---
// G+0x18: the two-views flag (1 in 2P Free Battle; about 40 readers; setter 0x177b0, called at 0x121346 / 0x13e02f with
// 0). The solo screen (net/glue/solo_screen.h) sets it to 0 on BOTH PCs, so it is equal on both; it is excluded anyway
// (written by our hook, not the fight; harmless, loses one compare). Its copy G+0x3f8 is also set to 0 on both PCs by
// the hook (ViewAssignHook): compared, not listed here. What really differs per PC: the view list copy G+0x48144..4b
// and the view words + me G+0x48150..5b (this PC's player).
inline constexpr const char* kTwoViews = "eboot+0x7e4fe8->0x18";
inline constexpr uint32_t kTwoViewsSize = 4;
// The drawn fighter for the ownership check: view word 0 (G+0x48150) while one view is drawn (G+0x18 == 0). View
// getter 0x3c370, 0x3c420(player) = view index. Provisional: confirmed when the single-view lane's run shows it.
inline constexpr const char* kViewWord0 = "eboot+0x7e4fe8->0x48150";
// G+0x48144 / +0x48148: the view list copy (0x177c0 copies G+0x48150 there): per-PC. G+0x4814c stays hashed.
inline constexpr const char* kViewWordA = "eboot+0x7e4fe8->0x48144";
inline constexpr uint32_t kViewWordASize = 8;
// Team lists (s32 x4 battle player indices, -1 none) and the player fields the solo screen picks its player with.
inline constexpr const char* kTeamLists = "eboot+0x7e4fe8->0x34"; // team 0 at +0, team 1 at +0x18
inline constexpr uint32_t kTeamListStride = 0x18, kTeamListLen = 4;
inline constexpr uint32_t kPlayerRole = 0x08, kPlayerCtrl = 0x20; // role 3 = not a fighter; control 1 = local human
// NOT per-PC (camera lane, MOVE_DIRECTION_CAMERA.md): the per-fighter type-2 battle cameras (vptr eboot+0x7b11b0,
// ctor 0x46170) are simulation state (movement direction comes from them): they stay hashed, compared and rewound.
// ctrl+0x37c is made identical on both PCs (split mapping at spawn): it stays compared, a difference is a bug.
// Per-PC but not listed yet (heap objects, addresses to come): the render cameras (vptr eboot+0x7d0080) and the
// viewport rect / visible flag (outputs of 0x79620 / 0x7a890).
// The pad source type of a fighter driven by a local pad (ctrl+0x14): what both injected pads drive in Free Battle.
inline constexpr int32_t kSourcePad = 1;

// ---- per-PC state (restored on rewind as this PC's own value, never hashed or compared across PCs) -----------------
// G+0x48150 / +0x48154: the viewers (offline: v1, v2; online: 0x3c370 returns me, -1), G+0x48158: me. One range.
inline constexpr const char* kViewWords = "eboot+0x7e4fe8->0x48150";
inline constexpr uint32_t kViewWordsSize = 12;
// Share pad SP = *(NM+0x3bc18), NM = *(eboot+0x808ee8) (not in the fight-state regions; listed so a future region that
// covers it still never hashes it): +0x7ec sync state (2 normal), +0x7f0 active, +0x7f4 start request, +0x7f8 ?,
// +0x7fc handshake done. Kept live (never rewound).
inline constexpr const char* kSharePad = "eboot+0x808ee8->0x3bc18->0x0"; // = SP
inline constexpr uint32_t kSharePadWords = 0x7ec, kSharePadWordsSize = 0x14;
// ctrl+0x37c of every fighter controller (above): per-PC (save-local) in the PARKED online mode only; NOT in Free
// Battle single view (see kViewWordA above). G+0x18 and G+0x48144 (above): Free Battle single view.
// Camera / view and HUD (the 16 callers of 0x3c370, camera code 0x4a700, render caches): TBD from run B2 (the "me
// diff"); add them to native_glue.cpp LocalItems().

// ---- the game's own online netcode ---------------------------------------------------------------------------------
// Arm (right after the online mode ctor 0xab070 built the share pad), the owner's PS3 arm with the PS4 words: SP
// +0x7fc = 1 (handshake done), +0x7f0 = 0 (not active), +0x7f4 = 0 (no start request), +0x7ec = 2 (sync normal). Then
// the SP update 0x2e93b0 returns at once (no send 0x2e9200, no timers, no error 0x2c) and the stall check 0xab4b0
// (slot 2 via 0xab740) returns at once (SP inactive): no pause, no wait window. Disarm writes the old values back.
struct WordWrite {
    const char* name;
    uint32_t offset; // from SP
    uint32_t value;  // u32
};
inline constexpr WordWrite kArmWrites[] = {
    {"handshake done", 0x7fc, 1},
    {"active", 0x7f0, 0},
    {"start request", 0x7f4, 0},
    {"sync state", 0x7ec, 2},
};

// Pad take: vtable slot 4 (entry eboot+0x7b8090) = 0xab780 -> 0xab5f0, pops 12 bytes per human from the share pad
// queue by member id (0x2e9810) into rec(slot); returns 1 ok, 2 inactive, 3 base not ready, 4 no share pad, 5 paused,
// 6 queue empty. Takeover: 0xab780 returns 1 at once (x86: patching the entry catches direct calls too); the sink
// wrote the records at the frame boundary, before the battle mode's update runs.
inline constexpr uint64_t kPadTake = 0xab780;
// Error report 0x2c38c0(NM, code, ..., file, line), 45 call sites: share pad / peer codes (0x2c at least) must be
// dropped while armed, the others kept. Not a byte patch (it needs the code): TBD, a filtering hook.
inline constexpr uint64_t kErrorReport = 0x2c38c0;

/// One guarded instruction patch: `expected` (check_size bytes, more than the write: a generic prologue alone is a weak
/// version guard) must read back at eboot+offset; all patches are checked before any is written; one mismatch refuses
/// the whole table. `size` bytes of `repl` are written over the start. `confirmed` = proven at run time by the address
/// lane; an unconfirmed entry refuses the whole takeover (unless allowed for a test run), so a guess cannot reach the
/// game.
struct PatchDef {
    const char* name;
    uint64_t offset;    // eboot-relative
    uint8_t size;       // bytes of repl written (<= 8: one aligned 8-byte store), whole instructions only
    uint8_t check_size; // bytes of expected compared (>= size, <= 16)
    uint8_t expected[16];
    uint8_t repl[16];
    bool confirmed;
    const char* note;
};
// Expected bytes read from the v1.02 eboot. 0xab780 is 16-aligned, so the 6-byte write goes out as one 8-byte store.
inline constexpr PatchDef kPatches[] = {
    {"pad take", kPadTake, 6, 16,
     {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89, 0xfb, 0xe8, 0x02, 0x80, 0x02, 0x00, 0x48, 0x89},
     {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3}, false,
     "0xab780 (mode vtable slot 4): push rbp; mov rbp,rsp; push rbx; push rax; mov rbx,rdi; call ... -> mov eax,1; ret "
     "(records come from the sink)"},
};

/// The online mode object's vtable (ctor 0xab070): checked before arming, before every record write and before the
/// share pad words are written back.
inline constexpr uint64_t kOnlineModeVptr = 0x7b8070;
/// The mode object itself (the record base minus 0x168): same chain without the last offset.
inline constexpr const char* kModeObject = "eboot+0x7e6f40->0x0->0x90->0x40->0x0";
inline constexpr uint32_t kModeRecords = 0x168;

/// Online battle scene: G+4 == kBattleKindOnline AND the scene manager's key reads 0 (the battle scene, no_pause.h).

} // namespace JStars::Net::NativeAddr
