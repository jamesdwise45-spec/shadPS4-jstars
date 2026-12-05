// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// online_mode_addr.h -- every eboot address the native Online Battle mode work uses (J-Stars Victory VS+ v1.02,
// CUSA01593). Offsets are from the eboot base (.text va = offset; .data starts at 0x734000). A vtable is given as the
// vptr VALUE stored in objects (Itanium label + 0x10). Static analysis: research/ONLINE_BATTLE_MODE_PLAN.md.
#pragma once

#include <array>
#include <cstdint>

namespace JStars::Net::OnlineAddr {

// ---- globals (pointer slots) ----
constexpr uint64_t kGSlot = 0x7e4fe8;      // G = battle setup (getter 0x17220)
constexpr uint64_t kRoomSlot = 0x7ee450;   // R = room records singleton (getter/creator 0x1ac4e0)
constexpr uint64_t kNetMgrSlot = 0x808ee8; // NM = net manager (getter 0x2bba50)
constexpr uint64_t kSceneMgrSlot = 0x7e7060; // scene keys: ->0x214 id, ->0x218->0 vptr (resim_link)
constexpr uint64_t kBattleSlot = 0x7e5bb8;   // battle object; +0xd0 = 9 fighter roots
constexpr uint64_t kButtonTable = 0x80935c;  // default 29-entry command table (bss, filled at boot), used by 0x85ac0

// ---- G layout ----
constexpr uint64_t kGKind = 0x4;          // 0 Free Battle (factory default), 2 Online
constexpr uint64_t kGTwoViews = 0x18;     // 1 = two local players (split screen)
constexpr uint64_t kGPlayers = 0x60;      // player i at G + 0x60 + i*0x94 (copy at G + 0x440)
constexpr uint64_t kGPlayersCopy = 0x440;
constexpr uint64_t kPlayerStride = 0x94;
constexpr int kPlayers = 6;
constexpr uint64_t kPlChar = 0x00;  // u16
constexpr uint64_t kPlRole = 0x08;  // s32 1 lead / 2 partner
constexpr uint64_t kPlTeam = 0x0c;  // s32
constexpr uint64_t kPlCtrl = 0x20;  // s32 control type (online builder: 2 human, 3 COM)
constexpr uint64_t kPlNetSlot = 0x70; // s32, -1 = no net player
constexpr uint64_t kPlMember = 0x78;  // u16 room member id
constexpr uint64_t kGViewers = 0x48150; // s32 x2 offline viewers
constexpr uint64_t kGMe = 0x48158;      // s32 me (battle player index)

// ---- R layout ----
constexpr uint64_t kRRecords = 0x68;
constexpr uint64_t kRRecStride = 0x24;
constexpr uint64_t kRecMember = 0x08; // u16
constexpr uint64_t kRecChar = 0x0e;   // u16
constexpr uint64_t kRecTeam = 0x16;   // u8
constexpr uint64_t kRecCom = 0x1a;    // u8

// ---- mode objects ----
constexpr uint64_t kVptrOnlineMode = 0x7b8070;
constexpr uint64_t kVptrFreeBattleA = 0x7b8b70; // ctor 0xac6e0 (G+0x18 == 0)
constexpr uint64_t kVptrFreeBattleB = 0x7b7c70; // ctor 0xaa830
constexpr uint64_t kModeRecords = 0x168; // rec(slot) = mode + 0x168 + slot*20
constexpr uint64_t kModeRecStride = 20;
constexpr int kModeRecCount = 4;
constexpr uint64_t kVtSlot4Entry = 0x7b8090; // online vtable slot 4 (pad take wrapper 0xab780)
constexpr uint64_t kPadTakeWrap = 0xab780;

// ---- share pad (SP = *(NM + 0x3bc18)) ----
constexpr uint64_t kNmSharePad = 0x3bc18;
constexpr uint64_t kSpActive = 0x7f0;     // u32 (written as a qword with +0x7f4)
constexpr uint64_t kSpStartReq = 0x7f4;
constexpr uint64_t kSpHandshake = 0x7fc;

// ---- fighter input component (controller at +0x200: +0x08 port, +0x10 player, +0x14 source type) ----
constexpr uint64_t kVptrFighterInput = 0x7b1e20;
constexpr uint64_t kCtrlOff = 0x200;

// ---- functions ----
constexpr uint64_t kModeFactory = 0x9fb10;  // entry hook (flip before the mode ctor)
constexpr uint64_t kNetErrorReport = 0x2c38c0; // entry hook (silence while flipped)
constexpr uint64_t kViewers = 0x3c370;      // entry hook (count views)
constexpr uint64_t kQuantise = 0x34350;     // u8 f(float), stick byte

// Expected first bytes at each entry hook (whole instructions, no rip-relative operand).
// 0x9fb10: push rbp; mov rbp,rsp; push r15; push r14; push rbx; push rax; mov rbx,rdi
constexpr std::array<uint8_t, 13> kFactoryPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                                      0x56, 0x53, 0x50, 0x48, 0x89, 0xfb};
// 0x2c38c0: push rbp; mov rbp,rsp; push r15; push r14; push r13; push r12
constexpr std::array<uint8_t, 12> kErrorPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57,
                                                    0x41, 0x56, 0x41, 0x55, 0x41, 0x54};
// 0x3c370: push rbp; mov rbp,rsp; push r15; push r14; push rbx; push rax; mov r14,rsi
constexpr std::array<uint8_t, 13> kViewersPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                                      0x56, 0x53, 0x50, 0x49, 0x89, 0xf6};

} // namespace JStars::Net::OnlineAddr
