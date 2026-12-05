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
inline constexpr uint32_t kTableVersion = 2;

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
// Sticks: q(lx), q(-ly), q(rx'), q(-ry') of the deadzoned floats, rx' / ry' negated per the OWNING player's camera
// invert option (ctrl+0x37c bit 0 rx, bit 1 ry; player options 0x274380; the address per player is TBD: not inverted
// until then, the same on both PCs). q = 0x34350: clamp [-1, 1], (u8)trunc((f + 1) / (2 / 255)); neutral 127.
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

// ---- per-PC state (restored on rewind as this PC's own value, never hashed or compared across PCs) -----------------
// G+0x48150 / +0x48154: the viewers (offline: v1, v2; online: 0x3c370 returns me, -1), G+0x48158: me. One range.
inline constexpr const char* kViewWords = "eboot+0x7e4fe8->0x48150";
inline constexpr uint32_t kViewWordsSize = 12;
// Share pad SP = *(NM+0x3bc18), NM = *(eboot+0x808ee8) (not in the fight-state regions; listed so a future region that
// covers it still never hashes it): +0x7ec sync state (2 normal), +0x7f0 active, +0x7f4 start request, +0x7f8 ?,
// +0x7fc handshake done. Kept live (never rewound).
inline constexpr const char* kSharePad = "eboot+0x808ee8->0x3bc18->0x0"; // = SP
inline constexpr uint32_t kSharePadWords = 0x7ec, kSharePadWordsSize = 0x14;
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

/// One guarded instruction patch: `expected` must read back at eboot+offset (all patches are checked before any is
/// written; one mismatch refuses the whole table). `confirmed` = proven at run time by the address lane; an
/// unconfirmed entry is never applied (logged as skipped), so a guess cannot reach the game.
struct PatchDef {
    const char* name;
    uint64_t offset; // eboot-relative
    uint8_t size;    // bytes of expected / repl used (<= 16), whole instructions only
    uint8_t expected[16];
    uint8_t repl[16];
    bool confirmed;
    const char* note;
};
// Expected bytes read from the v1.02 eboot. Main thread only: the battle mode's update runs on it, and the glue writes
// at a frame boundary on that thread.
inline constexpr PatchDef kPatches[] = {
    {"pad take", kPadTake, 6, {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50}, {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3}, false,
     "0xab780 (mode vtable slot 4): push rbp; mov rbp,rsp; push rbx; push rax -> mov eax,1; ret (records come "
     "from the sink)"},
};

/// Online battle scene: G+4 == kBattleKindOnline AND the scene manager's key reads 0 (the battle scene, no_pause.h).

} // namespace JStars::Net::NativeAddr
