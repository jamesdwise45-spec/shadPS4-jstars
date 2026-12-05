// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// move_v1.cpp -- see move_v1.h. Addresses: research/MOVEMENT_CODE_MAP.md, measured fields:
// research/MOVEMENT_BASELINE.md.

#include "jstars/move/move_v1.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <fmt/format.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "common/types.h"
#include "core/linker.h"
#include "jstars/m0/safe_copy.h"
#include "jstars/mode/mode.h"
#include "jstars/move/move_core.h"
#include "jstars/net/game_link.h"

namespace JStars::Move {

namespace {

// ---- eboot v1.02 addresses ----------------------------------------------------------------------------------------
constexpr u64 kBattleSlot = 0x7e5bb8; // battle object; +0x90 fighter table, +0x50 tick (message clock)
constexpr u64 kPick = 0x512a0;        // arbiter per-frame pick (msg 2)
constexpr std::array<u8, 13> kPickPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                              0x56, 0x41, 0x55, 0x41, 0x54, 0x53};
constexpr u64 kHitCopy = 0x2b790; // attacker: hit record -> P+0xc10 (msg 0x22)
constexpr std::array<u8, 13> kHitCopyPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                                 0x56, 0x53, 0x50, 0x48, 0x89, 0xfb};
constexpr u64 kRequest = 0x2eea0; // request(P, kind, kind, prio): msg 0x17 to the arbiter
constexpr std::array<u8, 11> kRequestPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53};
constexpr u64 kAnimHolder = 0x3cec0; // animation holder of a fighter index (probe reads only)
constexpr std::array<u8, 12> kAnimHolderPrologue = {0x55, 0x48, 0x89, 0xe5, 0x89, 0xf8, 0x83, 0xf8, 0xff, 0x74, 0x39, 0x48};
constexpr u64 kSnap = 0x2e680; // snap facing to a stick (P, &stick): the game's camera-relative direction
constexpr std::array<u8, 10> kSnapPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x81, 0xec};

// fighter object: +0x8 index, +0x18 component table. Components (slot): 0 transform, 1 input, 3 arbiter, 4 action
// player wrapper (+0x28 = P), 6 status, 8 gravity, 9 ground.
constexpr u32 kTfPos = 0x90, kTfVel = 0xb0, kTfYaw = 0xc4, kTfSetDirSlot = 0xa0;
constexpr u32 kCtrl = 0x200, kCtrlSource = 0x14, kCtrlHeld = 0x1c, kCtrlPressed = 0x24, kCtrlLx = 0x2e8,
              kCtrlRy = 0x2f4, kCtrlCamera = 0x37c;
constexpr u32 kCmdSquare = 4, kCmdCross = 7, kCmdR1 = 8, kCmdR2 = 9, kCmdL2 = 10;
constexpr u32 kPIdx = 0x8, kPTarget = 0xc, kPAction = 0xb4, kPPhaseKind = 0x160, kPA70 = 0xa70, kPA80 = 0xa80,
              kPDecay = 0xad0, kPHold = 0xad4, kPBe4 = 0xbe4, kPTurn = 0xc04;
constexpr u32 kStStamina = 0xb8, kStCost = 0x118, kStDrain = 0x11c;
constexpr u32 kGravT = 0x28, kGravScale = 0x30;
constexpr u32 kGroundBits = 0x80, kGrounded = 1u << 2;
constexpr u32 kArbQueueCount = 0x80, kArbQueueMax = 8;

using PickFn = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64);
using RequestFn = u32(PS4_SYSV_ABI*)(u64, u32, u32, float);
using SnapFn = void(PS4_SYSV_ABI*)(u64, u64);
using SetDirFn = void(PS4_SYSV_ABI*)(u64, u64);
using AnimHolderFn = u64(PS4_SYSV_ABI*)(s32);

u64 g_base = 0;
u64 g_block = 0; // absolute address of the Block
PickFn g_pick = nullptr;
PickFn g_hit = nullptr;
RequestFn g_request = nullptr;
AnimHolderFn g_anim_holder = nullptr; // 0x3cec0(fighter index): the motion's animation holder (read-only lookup)
SnapFn g_snap = nullptr;
std::atomic<bool> g_tried{false};
std::atomic<bool> g_active{false};

Tuning g_tuning;        // read and written on the game's main thread only (pad read and battle tick)
std::uint64_t g_digest = 0;
std::filesystem::file_time_type g_tuning_time{};
bool g_tuning_file = false;
u64 g_boundaries = 0;
std::atomic<u32> g_log_lines{0};
constexpr u32 kMaxLogLines = 4000;

template <class T>
T Rd(u64 a, T dflt = T{}) {
    T v{};
    return a >= 0x10000 && M0::SafeCopy(&v, reinterpret_cast<const void*>(a), sizeof(T)) ? v : dflt;
}
template <class T>
void Wr(u64 a, T v) {
    if (a >= 0x10000) {
        M0::SafeWrite(reinterpret_cast<void*>(a), &v, sizeof(T));
    }
}

std::filesystem::path TuningPath() {
    return Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "jstars" / "movement_tuning.json";
}

void LoadTuning(bool first) {
    const auto path = TuningPath();
    std::error_code ec;
    const bool exists = std::filesystem::exists(path, ec);
    if (!exists) {
        if (first || g_tuning_file) {
            g_tuning = Tuning{};
            g_tuning_file = false;
            g_digest = g_tuning.Digest();
            LOG_INFO(Lib_Pad, "jstars move: tuning: built-in defaults (no {}), digest {:016x}", path.string(),
                     g_digest);
        }
        return;
    }
    const auto when = std::filesystem::last_write_time(path, ec);
    if (!first && g_tuning_file && when == g_tuning_time) {
        return;
    }
    std::ifstream in{path, std::ios::binary};
    std::ostringstream ss;
    ss << in.rdbuf();
    Tuning t;
    std::string note;
    if (!ParseTuning(ss.str(), &t, &note)) {
        LOG_ERROR(Lib_Pad, "jstars move: tuning file {} not used: {}", path.string(), note);
        g_tuning_time = when; // do not retry until it changes
        g_tuning_file = true;
        return;
    }
    g_tuning = t;
    g_tuning_time = when;
    g_tuning_file = true;
    g_digest = g_tuning.Digest();
    LOG_INFO(Lib_Pad, "jstars move: tuning {} from {} (digest {:016x}){}{}: {}", first ? "loaded" : "re-loaded",
             path.string(), g_digest, note.empty() ? "" : "; ", note, TuningJson(g_tuning));
}

#ifdef _WIN32
void PutAbsJump(u8* at, u64 target) {
    at[0] = 0x48; // mov rax, imm64
    at[1] = 0xB8;
    std::memcpy(at + 2, &target, 8);
    at[10] = 0xFF; // jmp rax
    at[11] = 0xE0;
}

template <size_t N>
bool Matches(u64 off, const std::array<u8, N>& bytes) {
    return std::memcmp(reinterpret_cast<const void*>(g_base + off), bytes.data(), N) == 0;
}

template <size_t N>
bool EntryHook(u64 off, const std::array<u8, N>& prologue, void* hook, PickFn* orig, const char* name) {
    static_assert(N >= 12);
    u8* fn = reinterpret_cast<u8*>(g_base + off);
    if (!Matches(off, prologue)) {
        LOG_WARNING(Lib_Pad, "jstars move: {} (eboot+{:#x}) is not the v1.02 code; hook refused", name, off);
        return false;
    }
    u8* tramp = static_cast<u8*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (tramp == nullptr) {
        return false;
    }
    std::memcpy(tramp, prologue.data(), N);
    PutAbsJump(tramp + N, reinterpret_cast<u64>(fn + N));
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    DWORD old = 0;
    if (!VirtualProtect(fn, N, PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    std::array<u8, N> patch{};
    patch.fill(0x90);
    PutAbsJump(patch.data(), reinterpret_cast<u64>(hook));
    *orig = reinterpret_cast<PickFn>(tramp);
    std::memcpy(fn, patch.data(), N);
    DWORD ignored = 0;
    VirtualProtect(fn, N, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), fn, N);
    return true;
}
#endif

// The unused tail of the eboot's writable PT_LOAD mapping (between p_vaddr + p_memsz and the p_align end): the game
// never addresses it, it reads zero at boot, and it is inside the eboot_data region of the snapshot and fight hash.
u64 FindBlock() {
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0;; ++i) {
        Core::Module* m = linker->GetModule(i);
        if (m == nullptr) {
            return 0;
        }
        if (m->GetBaseAddress() != g_base) {
            continue;
        }
        for (const auto& ph : m->elf.GetProgramHeader()) {
            if (static_cast<u32>(ph.p_type) != 1 || (static_cast<u32>(ph.p_flags) & 2) == 0 || ph.p_align == 0) {
                continue;
            }
            const u64 used = ph.p_vaddr + ph.p_memsz;
            const u64 end = (used + ph.p_align - 1) & ~(ph.p_align - 1);
            const u64 start = (used + 0xff) & ~u64(0xff);
            if (end >= start && end - start >= sizeof(Block)) {
                LOG_INFO(Lib_Pad, "jstars move: state block at eboot+{:#x} ({} bytes; .bss ends at eboot+{:#x}, "
                                  "mapping at eboot+{:#x})",
                         start, sizeof(Block), used, end);
                return g_base + start;
            }
            LOG_WARNING(Lib_Pad, "jstars move: .bss tail eboot+{:#x}..{:#x} too small for the state block ({} bytes)",
                        used, end, sizeof(Block));
        }
        return 0;
    }
}

// ---- per-fighter view ------------------------------------------------------------------------------------------------

struct Fighter {
    int idx = -1;
    u64 comps = 0, tf = 0, input = 0, ctrl = 0, arb = 0, P = 0, status = 0, grav = 0, ground = 0;
};

u64 Comp(u64 comps, u32 slot) {
    return Rd<u64>(comps + 8ull * slot);
}

bool Lookup(u64 arb, Fighter* f) {
    const u64 fobj = Rd<u64>(arb + 0x10);
    if (fobj == 0) {
        return false;
    }
    f->idx = Rd<s32>(fobj + 0x8, -1);
    f->comps = Rd<u64>(fobj + 0x18);
    if (f->idx < 0 || f->idx >= kMaxFighters || f->comps == 0) {
        return false;
    }
    f->arb = arb;
    f->tf = Comp(f->comps, 0);
    f->input = Comp(f->comps, 1);
    const u64 wrap = Comp(f->comps, 4);
    f->P = wrap ? Rd<u64>(wrap + 0x28) : 0;
    f->status = Comp(f->comps, 6);
    f->grav = Comp(f->comps, 8);
    f->ground = Comp(f->comps, 9);
    f->ctrl = f->input ? f->input + kCtrl : 0;
    return f->tf && f->input && f->P && f->status && f->grav && f->ground &&
           Rd<s32>(f->P + kPIdx, -1) == f->idx;
}

// Controller source: 1 local pad, 2 online records, 3 CPU, 4 replay.
bool PlayerControlled(const Fighter& f) {
    const s32 src = Rd<s32>(f.ctrl + kCtrlSource, 0);
    return src == 1 || src == 2 || src == 4;
}

u32 Tick() {
    const u64 battle = Rd<u64>(g_base + kBattleSlot);
    return battle ? static_cast<u32>(Rd<u64>(battle + 0x50)) : 0;
}

// The controller's held / pressed words are command bits (bit i = command i), already mapped from the pad through
// the mask table at ctrl+0x2f8 (in game-bit space); measured 12-05: R2 held = bit 9, R1 = bit 8, Cross = bit 7.
Buttons Btn(const Fighter& f, u32 cmd) {
    const u32 bit = 1u << cmd;
    Buttons b;
    b.held = (Rd<u32>(f.ctrl + kCtrlHeld) & bit) != 0;
    b.pressed = b.held && (Rd<u32>(f.ctrl + kCtrlPressed) & bit) != 0;
    return b;
}

float Yaw(const Fighter& f) {
    return Rd<float>(f.tf + kTfYaw);
}

void SetYaw(const Fighter& f, float yaw) {
    alignas(16) float dir[4] = {std::sin(yaw), 0.0f, std::cos(yaw), 0.0f};
    const u64 vt = Rd<u64>(f.tf);
    const u64 fn = vt ? Rd<u64>(vt + kTfSetDirSlot) : 0;
    if (fn != 0) {
        reinterpret_cast<SetDirFn>(fn)(f.tf, reinterpret_cast<u64>(dir));
    }
}

bool StickActive(const Fighter& f, const Tuning& t) {
    const float lx = Rd<float>(f.ctrl + kCtrlLx), ly = Rd<float>(f.ctrl + kCtrlLx + 4);
    return std::hypot(lx, ly) >= t.stick_deadzone;
}

// The world yaw of the left stick by the game's own camera math (0x2e680 turns the facing to it); the facing is put
// back by the caller (or replaced).
bool StickYaw(const Fighter& f, const Tuning& t, float* out) {
    if (!StickActive(f, t) || Rd<float>(f.P + kPBe4) <= 1e-6f) {
        return false;
    }
    g_snap(f.P, f.ctrl + kCtrlLx);
    *out = Yaw(f);
    return true;
}

bool TargetYaw(const Fighter& f, float* out) {
    const s32 tgt = Rd<s32>(f.P + kPTarget, -1);
    if (tgt < 0 || tgt >= kMaxFighters || tgt == f.idx) {
        return false;
    }
    const u64 battle = Rd<u64>(g_base + kBattleSlot);
    const u64 table = battle ? Rd<u64>(battle + 0x90) : 0;
    const u64 tobj = table ? Rd<u64>(table + 8ull * tgt) : 0;
    const u64 tcomps = tobj ? Rd<u64>(tobj + 0x18) : 0;
    const u64 ttf = tcomps ? Comp(tcomps, 0) : 0;
    if (ttf == 0) {
        return false;
    }
    const float dx = Rd<float>(ttf + kTfPos) - Rd<float>(f.tf + kTfPos);
    const float dz = Rd<float>(ttf + kTfPos + 8) - Rd<float>(f.tf + kTfPos + 8);
    if (dx * dx + dz * dz < 1e-4f) {
        return false;
    }
    *out = std::atan2(dx, dz);
    return true;
}

Block* GetBlock() {
    return reinterpret_cast<Block*>(g_block);
}

void LogEvent(const FighterState& s, int fighter, u32 tick, int action, u32 events_before) {
    if (s.events == events_before || g_log_lines.load() >= kMaxLogLines) {
        return;
    }
    g_log_lines.fetch_add(1);
    LOG_INFO(Lib_Pad, "jstars move: tick {} fighter {} action {} event {} (dash spd {:.2f} yaw {:.1f} age {})", tick,
             fighter, action, s.last_event, s.dash_spd, s.dash_yaw * 57.2958f, s.dash_age);
}

// H11 probe: what the game holds for every fighter when a switch is asked for (controller source, input class,
// AI brain component, camera component, action player class and action, position). The switch itself is not done.
void LogSwitchProbe(int fighter, u32 tick, u32 mask) {
    if (g_log_lines.load() >= kMaxLogLines) {
        return;
    }
    g_log_lines.fetch_add(1);
    const u64 battle = Rd<u64>(g_base + kBattleSlot);
    const u64 table = battle ? Rd<u64>(battle + 0x90) : 0;
    std::string line;
    for (int i = 0; i < kMaxFighters && table; ++i) {
        const u64 fobj = Rd<u64>(table + 8ull * i);
        const u64 comps = fobj ? Rd<u64>(fobj + 0x18) : 0;
        if (comps == 0) {
            continue;
        }
        const u64 input = Comp(comps, 1), wrap = Comp(comps, 4), tf = Comp(comps, 0);
        const u64 P = wrap ? Rd<u64>(wrap + 0x28) : 0;
        line += fmt::format(" [f{} src {} in_vt {:#x} ai {:#x} cam {:#x} P_vt {:#x} act {} pos ({:.1f},{:.1f},{:.1f}) "
                            "speed {:.2f}]",
                            i, input ? Rd<s32>(input + kCtrl + kCtrlSource) : -1, input ? Rd<u64>(input) - g_base : 0,
                            Comp(comps, 0x10), Comp(comps, 5), P ? Rd<u64>(P) - g_base : 0,
                            P ? Rd<s32>(P + kPAction) : -1, Rd<float>(tf + kTfPos), Rd<float>(tf + kTfPos + 4),
                            Rd<float>(tf + kTfPos + 8), Rd<float>(fobj + 0x10));
    }
    LOG_INFO(Lib_Pad, "jstars move: leader switch asked: tick {} fighter {} buffered bits {:#x};{}", tick, fighter, mask,
             line);
    // raw words for the partner-switch design: the fighter object, its component table, the controller head, the
    // input component head and the AI component head of every fighter
    auto hex = [](u64 a, u32 n) {
        std::string h;
        for (u32 o = 0; o < n && a >= 0x10000; o += 4) {
            h += fmt::format("{:x}{}", Rd<u32>(a + o), (o % 16 == 12) ? "|" : ".");
        }
        return h;
    };
    for (int i = 0; i < kMaxFighters && table; ++i) {
        const u64 fobj = Rd<u64>(table + 8ull * i);
        const u64 comps = fobj ? Rd<u64>(fobj + 0x18) : 0;
        if (comps == 0) {
            continue;
        }
        const u64 input = Comp(comps, 1), ai = Comp(comps, 0x10);
        LOG_INFO(Lib_Pad, "jstars move: ls raw f{} obj {} | comps {} | ctrl {} | in {} | ai {}", i, hex(fobj, 0x40),
                 hex(comps, 0xa0), hex(input + kCtrl, 0x40), hex(input, 0x40), hex(ai, 0x40));
    }
}

// H11 partner (ls1 raw dumps, 2 vs 2): battle fighters have fighter object +0xc = 0 (supports / spare slots 1); the
// controller head is +0x8 pad index, +0xc fighter index, +0x10 player slot (P1 0, P2 1, P1 partner 2, P2 partner 3),
// +0x14 source (1 pad, 3 COM: reads the COM's virtual pad of slot +0x10 via 0xf390), +0x18 replay slot. Partners
// have no slot-0x10 component (the COM brain lives in the AI list at *(eboot+0x7e4cf8), keyed by player slot).
// Team = player slot & 1 [R].
u64 FighterObj(int i) {
    const u64 battle = Rd<u64>(g_base + kBattleSlot);
    const u64 table = battle ? Rd<u64>(battle + 0x90) : 0;
    return table && i >= 0 && i < kMaxFighters ? Rd<u64>(table + 8ull * i) : 0;
}
u64 CtrlOf(int i) {
    const u64 fobj = FighterObj(i);
    const u64 comps = fobj ? Rd<u64>(fobj + 0x18) : 0;
    const u64 input = comps ? Comp(comps, 1) : 0;
    return input ? input + kCtrl : 0;
}
int FindPartner(int self) {
    const u64 mine = CtrlOf(self);
    if (mine == 0) {
        return -1;
    }
    const s32 team = Rd<s32>(mine + 0x10) & 1;
    for (int i = 0; i < kMaxFighters; ++i) {
        const u64 fobj = i == self ? 0 : FighterObj(i);
        const u64 c = fobj ? CtrlOf(i) : 0;
        if (c == 0 || Rd<s32>(fobj + 0xc) != 0 || Rd<s32>(c + 0x14) != 3 || (Rd<s32>(c + 0x10) & 1) != team) {
            continue;
        }
        const u64 comps = Rd<u64>(fobj + 0x18);
        const u64 wrap = Comp(comps, 4);
        const u64 P = wrap ? Rd<u64>(wrap + 0x28) : 0;
        if (P && Rd<s32>(P + kPAction) >= 0) {
            return i;
        }
    }
    return -1;
}

// The fighter battle camera (type 2) of a fighter's camera component (slot 5, id at +0x34), looked up in the camera
// manager *( *(eboot+0x7e6fe8) + 0x20 ) like 0x2682b0: sorted u32 keys, u64 values, count at +0x20.
u64 Cam2Of(int i) {
    const u64 fobj = FighterObj(i);
    const u64 comps = fobj ? Rd<u64>(fobj + 0x18) : 0;
    const u64 cc = comps ? Comp(comps, 5) : 0;
    const u64 root = Rd<u64>(g_base + 0x7e6fe8);
    const u64 mgr = root ? Rd<u64>(root + 0x20) : 0;
    const u64 r9 = mgr ? Rd<u64>(mgr + 0x8) : 0;
    if (cc == 0 || r9 == 0) {
        return 0;
    }
    const u32 id = Rd<u32>(cc + 0x34);
    const u64 keys = Rd<u64>(r9), vals = Rd<u64>(r9 + 0x10);
    s32 lo = 0, hi = Rd<s32>(r9 + 0x20) - 1;
    while (lo <= hi && hi < 4096) {
        const s32 mid = (lo + hi) >> 1;
        const u32 k = Rd<u32>(keys + 4ull * u64(mid));
        if (k == id) {
            return Rd<u64>(vals + 8ull * u64(mid));
        }
        if (k > id) {
            hi = mid - 1;
        } else {
            lo = mid + 1;
        }
    }
    return 0;
}

// The player object of a player slot (ctrl+0x10), as 0x38810 finds it: manager = 0xd3930(*(eboot+0x7e6f40)),
// player = *(mgr + 0x20 + 8 * slot); *(player + 0x8) = the fighter object it controls (+0x8 = fighter index).
// The HUD (0x39250 -> 0x3b920(slot)), the team lists and every "fighter of player N" lookup go through it.
u64 PlayerObj(s32 slot) {
    if (slot < 0 || slot > 7) {
        return 0;
    }
    const u64 root = Rd<u64>(g_base + 0x7e6f40);
    if (root == 0) {
        return 0;
    }
    u64 x = Rd<u64>(root + 0x8);
    if (x == 0) {
        const u64 r0 = Rd<u64>(root);
        x = r0 ? Rd<u64>(r0 + 0x88) : 0;
    }
    const u64 mgr = x ? Rd<u64>(x + 0x30) : 0;
    return mgr ? Rd<u64>(mgr + 0x20 + 8ull * u64(slot)) : 0;
}

// H11 experiment (probe runs only): exp 1 swaps the controller source; exp 2 swaps pad index, player slot, source and
// replay slot (the outgoing fighter then reads the COM's virtual pad of the partner's slot) and points the outgoing
// fighter's battle camera at the partner (+0xf4). The AI list nodes are logged for the next step.
void SwapControl(int a, int b, int exp) {
    const u64 ca = CtrlOf(a), cb = CtrlOf(b);
    if (ca == 0 || cb == 0) {
        return;
    }
    // the player objects of both slots: each points at the fighter it controls; swapped with the slots below, so
    // "player 0's fighter" (HUD face, name, bars, team lists) becomes the incoming fighter. Only when both point
    // where we expect (else the layout is not the one 0x38810 reads and nothing is touched).
    const s32 slot_a = Rd<s32>(ca + 0x10), slot_b = Rd<s32>(cb + 0x10);
    const u64 pa = exp >= 2 ? PlayerObj(slot_a) : 0, pb = exp >= 2 ? PlayerObj(slot_b) : 0;
    const u64 fa = FighterObj(a), fb = FighterObj(b);
    const bool players_ok = pa && pb && fa && fb && Rd<u64>(pa + 0x8) == fa && Rd<u64>(pb + 0x8) == fb;
    if (players_ok && g_tuning.ls_hud_swap) {
        Wr<u64>(pa + 0x8, fb);
        Wr<u64>(pb + 0x8, fa);
    }
    LOG_INFO(Lib_Pad, "jstars move: switch players slot {} p {:#x} -> f{} | slot {} p {:#x} -> f{} | {}", slot_a, pa,
             pa ? Rd<s32>(Rd<u64>(pa + 0x8) + 0x8, -1) : -1, slot_b, pb,
             pb ? Rd<s32>(Rd<u64>(pb + 0x8) + 0x8, -1) : -1,
             players_ok ? (g_tuning.ls_hud_swap ? "swapped" : "match, not swapped") : "layout mismatch");
    const u32 offs2[] = {0x8, 0x10, 0x14, 0x18};
    const u32 offs1[] = {0x14};
    const u32* offs = exp >= 2 ? offs2 : offs1;
    const int n = exp >= 2 ? 4 : 1;
    for (int k = 0; k < n; ++k) {
        const s32 va = Rd<s32>(ca + offs[k]), vb = Rd<s32>(cb + offs[k]);
        Wr<s32>(ca + offs[k], vb);
        Wr<s32>(cb + offs[k], va);
    }
    // both team cameras frame the incoming fighter (the team's view is bound to the first leader's camera; ls2: the
    // partner has a battle camera of its own too)
    u64 cam = 0;
    s32 old_target = -1;
    if (exp >= 2) {
        cam = Cam2Of(a);
        if (cam) {
            old_target = Rd<s32>(cam + 0xf4);
            Wr<s32>(cam + 0xf4, b);
        }
        if (const u64 cb2 = Cam2Of(b)) {
            Wr<s32>(cb2 + 0xf4, b);
        }
    }
    std::string ai;
    const u64 sys = Rd<u64>(g_base + 0x7e4cf8);
    const u64 hold = sys ? Rd<u64>(sys + 0x8) : 0;
    const u64 head = hold ? Rd<u64>(hold) : 0;
    u64 node = head ? Rd<u64>(head + 0x10) : 0;
    for (int k = 0; k < 8 && node >= 0x10000; ++k) {
        ai += fmt::format(" [slot {} ", Rd<s32>(node + 0x28));
        for (u32 o = 0x20; o < 0x80; o += 4) {
            ai += fmt::format("{:x}.", Rd<u32>(node + o));
        }
        ai += "]";
        node = Rd<u64>(node + 0x10);
    }
    LOG_INFO(Lib_Pad, "jstars move: ls experiment {}: f{} <-> f{} swapped; cam2 of f{} {:#x} target {} -> {}; AI list:{}",
             exp, a, b, a, cam, old_target, cam ? b : -1, ai);
}

// H9 probe: the script phase time (0x26450) is the timer at <script context>+0x10: +0x8 state (1 / 2 running), +0xc
// elapsed s (0x2f2c50). On a dash start, scan P, the fighter's components and one more pointer level for contexts
// whose +0x18 is 1 / 2 and +0x1c a small time, and log them; 5 ticks later log the same addresses again (the right
// one grew by 5/30 s and restarted at the action start). Host-side list: probe only, nothing written to the game.
struct TimerCand {
    u64 path_a = 0, path_b = 0, ctx = 0;
    float t0 = 0;
};
std::vector<TimerCand> g_timer_cands;
u32 g_timer_tick = 0;

bool TimerLike(u64 q, float* t) {
    if (q < 0x10000 || (q & 7) != 0) {
        return false;
    }
    const u32 st = Rd<u32>(q + 0x18, 0);
    const float el = Rd<float>(q + 0x1c, -1.0f);
    if ((st == 1 || st == 2) && el >= 0.0f && el < 5.0f) {
        *t = el;
        return true;
    }
    return false;
}

void ProbePhaseTimer(const Fighter& f, u32 tick, bool start) {
    if (start) {
        g_timer_cands.clear();
        g_timer_tick = tick;
        std::array<u64, 12> roots{f.P};
        for (u32 k = 0; k < 11; ++k) {
            roots[k + 1] = Comp(f.comps, k);
        }
        // path: root (0 = P, k + 1 = component slot k) << 16 | offset, then the second-level offset
        for (u32 r = 0; r < roots.size(); ++r) {
            const u64 root = roots[r];
            if (root == 0) {
                continue;
            }
            const u32 span = root == f.P ? 0xd00 : 0x400;
            for (u32 o = 0; o < span && g_timer_cands.size() < 64; o += 8) {
                const u64 q = Rd<u64>(root + o);
                float el = 0;
                if (TimerLike(q, &el)) {
                    g_timer_cands.push_back({(u64(r) << 16) | o, ~0ull, q, el});
                }
                if (q < 0x10000 || (q & 7) != 0) {
                    continue;
                }
                for (u32 o2 = 0; o2 < 0x200 && g_timer_cands.size() < 64; o2 += 8) {
                    const u64 q2 = Rd<u64>(q + o2);
                    if (TimerLike(q2, &el)) {
                        g_timer_cands.push_back({(u64(r) << 16) | o, o2, q2, el});
                    }
                }
            }
        }
        LOG_INFO(Lib_Pad, "jstars move: H9 probe: dash start tick {} fighter {}: {} timer-like contexts", tick, f.idx,
                 g_timer_cands.size());
        return;
    }
    if (g_timer_cands.empty() || tick != g_timer_tick + 5) {
        return;
    }
    std::string line;
    for (const auto& c : g_timer_cands) {
        line += fmt::format(" [{:#x}/{:#x} ctx {:#x}: {:.3f} -> {:.3f} st {}]", c.path_a, c.path_b, c.ctx, c.t0,
                            Rd<float>(c.ctx + 0x1c, -1.0f), Rd<u32>(c.ctx + 0x18, 0));
    }
    LOG_INFO(Lib_Pad, "jstars move: H9 probe: +5 ticks:{}", line);
    g_timer_cands.clear();
}

// H11 partner switch (owner 12-05): control, camera, buffer, entry slide. Everything is read from and written to the
// fight state inside the pick hook of the switching fighter, so both PCs of a session do the same on the same tick.

// H9: the action's script phase timer is *(P+0x150) +0x10 (found by the run b probe: elapsed +0x1c went 0 -> 0.167 s in
// 5 dash ticks, state +0x18 = 1). Pushing elapsed past the dash-in length lets the script's phase-time branch (op 6,
// 0x26450) move to the dash loop on the next update. Only below `below` (a fresh timer), never backwards.
// The fighter's playing animation, as the motion component's getters reach it (0x4c000 / 0x4c080 / 0x4c0c0):
// anim = *( *(0x3cec0(idx) + 0x30) + 0x20 ): +0x10 time (float), +0x60 bit 0 finished, +0x64 frame, *(+0) + 0x38
// length. The script's phase branches test it: op 1 = finished (motion vslot +0x28), op 16 = frame (vslot +0x38),
// op 6 = the phase timer (ctx + 0x10, run e: not what ends the dash-in).
u64 AnimOf(u32 idx) {
    if (g_anim_holder == nullptr) {
        return 0;
    }
    const u64 h = g_anim_holder(s32(idx));
    const u64 m = h ? Rd<u64>(h + 0x30) : 0;
    return m ? Rd<u64>(m + 0x20) : 0;
}

bool SkipDashIn(const Fighter& f, const Tuning& t, float below) {
    const u64 ctx = Rd<u64>(f.P + 0x150);
    if (ctx < 0x10000) {
        return false;
    }
    const u32 st = Rd<u32>(ctx + 0x18);
    const float el = Rd<float>(ctx + 0x1c, -1.0f);
    if (Rd<s32>(f.P + kPPhaseKind) != 1) {
        return false; // only the dash start phase (run c: kind 0 requests start in phase 1; kind 11 started in the loop)
    }
    if ((st == 1 || st == 2) && el >= 0 && el < below && el < t.dash_in_seconds) {
        Wr<float>(ctx + 0x1c, t.dash_in_seconds);
        return true;
    }
    return false;
}

// Probe: the arbiter queue (descs of 0xa0 at +0x90, count +0x80; 0x34be0 fills +0x0 kind, +0x4 action id, +0x8 rec
// flags, +0xc prio, +0x10 has-phase, +0x20 phase id, +0x70 flag bits). Which kind the game's own requests use.
void LogQueue(u64 arb, u64 input, u32 idx, u32 tick, int action) {
    const s32 n = Rd<s32>(arb + kArbQueueCount);
    if (n <= 0 || n > s32(kArbQueueMax)) {
        return;
    }
    std::string line;
    for (s32 i = 0; i < n; ++i) {
        const u64 d = arb + 0x90 + u64(i) * 0xa0;
        line += fmt::format(" [kind {} id {} fl {:#x} prio {} ph {} {} b70 {:#x}]", Rd<s32>(d), Rd<s32>(d + 4),
                            Rd<u32>(d + 8), Rd<float>(d + 0xc), Rd<s32>(d + 0x10), Rd<s32>(d + 0x20),
                            Rd<u32>(d + 0x70));
    }
    if (line.find(" id 8 ") != std::string::npos && input >= 0x10000) {
        // a jump request: the input component's buffered press counts (+0x30.., script op 4) for the jump probe
        line += " | in+0x20:";
        for (u32 o = 0x20; o < 0x80; o += 4) {
            line += fmt::format(" {:x}", Rd<u32>(input + o));
        }
    }
    LOG_INFO(Lib_Pad, "jstars move: queue f{} t{} act {}:{}", idx, tick, action, line);
}

// Nesting of the pick (it re-enters itself through 0x51c40); only the battle tick (the game's main thread) runs it.
int t_depth = 0;

PS4_SYSV_ABI u64 PickHook(u64 arb, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    Fighter f;
    const bool outer = t_depth == 0;
    bool run = false;
    int pre_action = 0;
    u32 tick = 0;
    FighterState* s = nullptr;
    const Tuning& t = g_tuning;
    if (outer && g_active.load(std::memory_order_relaxed) && Lookup(arb, &f) && PlayerControlled(f)) {
        tick = Tick();
        Block* b = GetBlock();
        if (b->magic != kBlockMagic) {
            std::memset(b, 0, sizeof(Block));
            b->magic = kBlockMagic;
            b->version = 2;
        }
        if (b->tuning_digest != g_digest) {
            b->tuning_digest = g_digest;
        }
        s = &b->f[f.idx];
        pre_action = Rd<s32>(f.P + kPAction);
        if (s->magic != kStateMagic || tick + 1 < s->done_tick) {
            // first use, or a new battle (its clock starts again)
            std::memset(s, 0, sizeof(FighterState));
            s->magic = kStateMagic;
            s->prev_action = pre_action;
            s->action_tick = tick;
        }
        run = s->done_tick != tick + 1;
    }
    if (run) {
        ++GetBlock()->ticks;
        PreIn in;
        in.tick = tick;
        in.action = pre_action;
        in.phase_kind = Rd<s32>(f.P + kPPhaseKind);
        in.grounded = (Rd<u32>(f.ground + kGroundBits) & kGrounded) != 0;
        in.cross = Btn(f, kCmdCross);
        in.r1 = Btn(f, kCmdR1);
        in.r2 = Btn(f, kCmdR2);
        in.square = Btn(f, kCmdSquare);
        in.l2 = Btn(f, kCmdL2);
        in.pressed_bits = Rd<u32>(f.ctrl + kCtrlPressed);
        in.rx = Rd<float>(f.ctrl + kCtrlRy - 4);
        in.pos_y = Rd<float>(f.tf + kTfPos + 4);
        in.lx = Rd<float>(f.ctrl + kCtrlLx);
        in.ly = Rd<float>(f.ctrl + kCtrlLx + 4);
        // controller ry is up = +1 (measured 12-05: stick pushed down reads -1); the rules use down = +1
        in.ry = -Rd<float>(f.ctrl + kCtrlRy);
        if (Rd<s32>(f.ctrl + kCtrlSource) == 1 && (Rd<u32>(f.ctrl + kCtrlCamera) & 2) != 0) {
            in.ry = -in.ry; // the local-pad path applied this player's camera invert
        }
        in.yaw = Yaw(f);
        // The stick's world yaw (the game's own camera math; finding it turns the facing, put back below) and the
        // target direction: every tick, the rules use them in the dash, cancels, slides, air drift and wavedash.
        in.stick_yaw_ok = StickYaw(f, t, &in.stick_yaw);
        in.target_ok = TargetYaw(f, &in.target_yaw);
        const float be4 = Rd<float>(f.P + kPBe4);
        if (be4 > 1e-6f) {
            in.vel_x = Rd<float>(f.tf + kTfVel) / be4;
            in.vel_z = Rd<float>(f.tf + kTfVel + 8) / be4;
        }
        in.a70_x = Rd<float>(f.P + kPA70);
        in.a70_z = Rd<float>(f.P + kPA70 + 8);
        in.stamina = Rd<s32>(f.status + kStStamina);
        in.queue_full = Rd<s32>(arb + kArbQueueCount) >= s32(kArbQueueMax);
        const u32 ev0 = s->events;
        const PreOut out = Pre(t, *s, in);
        if (out.set_yaw) {
            SetYaw(f, out.yaw);
        } else if (in.stick_yaw_ok) {
            SetYaw(f, in.yaw);
        }
        if (out.set_gravity_scale) {
            Wr<float>(f.grav + kGravScale, out.gravity_scale);
        }
        if (out.kick_gravity_t && Rd<float>(f.grav + kGravT) < out.gravity_t) {
            Wr<float>(f.grav + kGravT, out.gravity_t);
        }
        if (out.request >= 0 && Rd<s32>(arb + kArbQueueCount) < s32(kArbQueueMax)) {
            const int kind = out.request == kActStep   ? (t.step_request_kind >= 0 ? t.step_request_kind : out.request)
                             : out.request == kActJump ? (t.jump_request_kind >= 0 ? t.jump_request_kind : out.request)
                                                       : (t.request_kind >= 0 ? t.request_kind : out.request);
            g_request(f.P, u32(out.request), u32(kind), t.request_prio);
        }
        LogEvent(*s, f.idx, tick, in.action, ev0);
        if (t.dash_in_skip && in.action == kActDash && (s->flags & kFlagDash) != 0 && s->dash_age == 1) {
            SkipDashIn(f, t, 0.1f); // the start-tick write was reset by the phase start: once more [R]
        }
        if (t.probe_phase_timer) {
            ProbePhaseTimer(f, tick, false);
            if (in.action == kActDash && s->dash_age < 24) {
                const u64 ctx = Rd<u64>(f.P + 0x150);
                const u64 anim = AnimOf(f.idx);
                const u64 adata = anim ? Rd<u64>(anim) : 0;
                LOG_INFO(Lib_Pad,
                         "jstars move: H9 dash t{} age {} phase {} row {} timer st {} el {:.3f} anim {:#x} t {:.3f} "
                         "fin {} frame {} len {:.3f}",
                         tick, s->dash_age, Rd<s32>(f.P + kPPhaseKind), Rd<s32>(f.P + 0x16c), Rd<u32>(ctx + 0x18),
                         Rd<float>(ctx + 0x1c, -1.0f), anim, anim ? Rd<float>(anim + 0x10) : -1.0f,
                         anim ? (Rd<u32>(anim + 0x60) & 1) : 9u, anim ? Rd<s32>(anim + 0x64) : -1,
                         adata ? Rd<float>(adata + 0x38) : -1.0f);
            }
        }
        bool suppress = out.suppress_l2;
        if (out.leader_switch) {
            if (t.ls_experiment == 9) {
                LogSwitchProbe(f.idx, tick, s->ls_mask); // raw dumps
            }
            const int partner = FindPartner(f.idx);
            if (partner >= 0) {
                SwapControl(f.idx, partner, t.ls_experiment == 1 ? 1 : 2);
                // the incoming fighter's state: the switch's L2 stays hidden, no second switch from the same inputs
                Block* b = GetBlock();
                FighterState* r = &b->f[partner];
                const u64 rfobj = FighterObj(partner);
                const u64 rcomps = rfobj ? Rd<u64>(rfobj + 0x18) : 0;
                const u64 rwrap = rcomps ? Comp(rcomps, 4) : 0;
                const u64 rP = rwrap ? Rd<u64>(rwrap + 0x28) : 0;
                if (r->magic != kStateMagic || tick + 1 < r->done_tick) {
                    std::memset(r, 0, sizeof(FighterState));
                    r->magic = kStateMagic;
                    r->prev_action = rP ? Rd<s32>(rP + kPAction) : 0;
                    r->action_tick = tick;
                }
                // its old flags are from an earlier turn under our control; the switch's L2 stays hidden on it
                r->flags = (Rd<u32>(f.ctrl + kCtrlHeld) & (1u << kCmdL2)) != 0 || (s->flags & kFlagL2Hold) ? kFlagL2Hold
                                                                                                          : 0u;
                r->ls_tick = tick + 1;
                r->l2_tick = r->rflick_tick = 0;
                r->rmag1 = r->rmag2 = 1.0f; // the flick that switched is not a new flick for it
                // entry slide toward the opponent (ls_slide_target 0) or toward the outgoing fighter's spot (1)
                const u64 rtf = rcomps ? Comp(rcomps, 0) : 0;
                const s32 tgt = rP ? Rd<s32>(rP + kPTarget) : -1;
                const u64 tobj = t.ls_slide_target == 1 ? FighterObj(f.idx) : FighterObj(tgt);
                const u64 ttf = tobj ? Comp(Rd<u64>(tobj + 0x18), 0) : 0;
                if (t.ls_slide_speed > 0 && rtf && ttf && rP) {
                    const float dx = Rd<float>(ttf + kTfPos) - Rd<float>(rtf + kTfPos);
                    const float dz = Rd<float>(ttf + kTfPos + 8) - Rd<float>(rtf + kTfPos + 8);
                    const float len = std::hypot(dx, dz);
                    if (len > 1e-3f) {
                        r->flags |= kFlagSlide;
                        r->slide_x = dx / len * t.ls_slide_speed;
                        r->slide_z = dz / len * t.ls_slide_speed;
                        r->slide_fric = t.ls_slide_friction;
                        Wr<float>(rP + kPA80, r->slide_x);
                        Wr<float>(rP + kPA80 + 8, r->slide_z);
                        Wr<float>(rP + kPDecay, 0.0f);
                        Wr<float>(rP + kPHold, 0.0f);
                    }
                }
                // switch buffer: what was pressed in the last ls_buffer_ticks stays with the outgoing fighter, who
                // now runs as COM: it performs that action once (Square > Cross > R2 > R1)
                const u32 m = s->ls_mask;
                int req = -1;
                if (m & (1u << kCmdSquare)) {
                    req = t.followup_attack;
                } else if (m & (1u << kCmdCross)) {
                    req = kActJump;
                } else if (m & (1u << kCmdR2)) {
                    req = kActDash;
                } else if (m & (1u << kCmdR1)) {
                    req = kActGuard;
                }
                if (req >= 0 && Rd<s32>(arb + kArbQueueCount) < s32(kArbQueueMax)) {
                    const int kind = req == kActJump ? std::max(0, t.jump_request_kind) : std::max(0, t.request_kind);
                    g_request(f.P, u32(req), u32(kind), t.request_prio);
                }
                s->flags = 0; // the outgoing fighter leaves our control: its rule state starts clean next time
                LOG_INFO(Lib_Pad, "jstars move: partner switch t{} f{} -> f{} buffered {:#x} -> action {} slide {:.1f}",
                         tick, f.idx, partner, m, req, (r->flags & kFlagSlide) ? t.ls_slide_speed : 0.0f);
            } else {
                // no partner (1 vs 1, partner out): the switch is off and L2 stays the support call
                s->flags &= ~kFlagL2Hold;
                suppress = false;
                LOG_INFO(Lib_Pad, "jstars move: switch asked t{} f{}: no partner (1 vs 1 or partner out): off", tick,
                         f.idx);
            }
        }
        if (suppress) {
            // the stock support call reads L2 (command 10) in the arbiter's msg 8; hide it on the switch tick and
            // while that L2 stays held [R: whether msg 8 runs after the pick in the tick]
            Wr<u32>(f.ctrl + kCtrlPressed, Rd<u32>(f.ctrl + kCtrlPressed) & ~(1u << kCmdL2));
            Wr<u32>(f.ctrl + kCtrlHeld, Rd<u32>(f.ctrl + kCtrlHeld) & ~(1u << kCmdL2));
        }
    }
    if (run && t.probe_queue) {
        LogQueue(arb, f.input, f.idx, tick, pre_action);
    }
    ++t_depth;
    const u64 r = g_pick(arb, a1, a2, a3, a4, a5);
    --t_depth;
    if (run) {
        PostIn in;
        in.tick = tick;
        in.action = Rd<s32>(f.P + kPAction);
        in.phase_kind = Rd<s32>(f.P + kPPhaseKind);
        in.yaw = Yaw(f);
        if (t.dash && in.action == kActDash && (in.action != pre_action || (s->flags & kFlagDash) == 0)) {
            in.stick_yaw_ok = StickYaw(f, t, &in.stick_yaw);
            in.target_ok = TargetYaw(f, &in.target_yaw);
        }
        in.a70_x = Rd<float>(f.P + kPA70);
        in.a70_z = Rd<float>(f.P + kPA70 + 8);
        in.a80_x = Rd<float>(f.P + kPA80);
        in.a80_z = Rd<float>(f.P + kPA80 + 8);
        in.stamina = Rd<s32>(f.status + kStStamina);
        const u32 ev0 = s->events;
        if (t.dash_in_skip && t.dash && in.action == kActDash && in.action != pre_action) {
            in.dash_in_skipped = SkipDashIn(f, t, 1e9f);
        }
        if (t.dash_in_anim_skip && t.dash && in.action == kActDash && in.action != pre_action &&
            in.phase_kind == 1) {
            const u64 anim = AnimOf(f.idx);
            const u64 adata = anim ? Rd<u64>(anim) : 0;
            const float len = adata ? Rd<float>(adata + 0x38) : 0.0f;
            if (len > 0.05f && len < 10.0f) {
                Wr<float>(anim + 0x10, len - 1.0f / 30.0f); // finishes on the motion's next update
                LOG_INFO(Lib_Pad, "jstars move: H9 anim skip t{} f{} len {:.3f}", tick, f.idx, len);
            }
        }
        const PostOut out = Post(t, *s, in, pre_action);
        if (t.probe_phase_timer && s->last_event == kEvDashStart && s->last_event_tick == tick) {
            ProbePhaseTimer(f, tick, true);
        }
        if (out.set_yaw) {
            SetYaw(f, out.yaw);
        } else if (in.stick_yaw_ok) {
            SetYaw(f, in.yaw);
        }
        if (out.set_impulse) {
            Wr<float>(f.P + kPA80, out.imp_x);
            Wr<float>(f.P + kPA80 + 8, out.imp_z);
            Wr<float>(f.P + kPDecay, out.decay);
            Wr<float>(f.P + kPHold, out.hold);
        }
        if (out.set_turn_rate) {
            Wr<float>(f.P + kPTurn, out.turn_rate);
        }
        if (out.zero_costs) {
            Wr<s32>(f.status + kStCost, 0);
            Wr<s32>(f.status + kStDrain, 0);
        }
        if (out.set_stamina) {
            Wr<s32>(f.status + kStStamina, out.stamina);
        }
        if (out.set_gravity_scale) {
            Wr<float>(f.grav + kGravScale, out.gravity_scale);
        }
        if (out.add_pos && f.tf) {
            Wr<float>(f.tf + kTfPos, Rd<float>(f.tf + kTfPos) + out.pos_dx);
            Wr<float>(f.tf + kTfPos + 8, Rd<float>(f.tf + kTfPos + 8) + out.pos_dz);
        }
        LogEvent(*s, f.idx, tick, in.action, ev0);
    }
    return r;
}

PS4_SYSV_ABI u64 HitHook(u64 P, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    if (g_active.load(std::memory_order_relaxed)) {
        const s32 idx = Rd<s32>(P + kPIdx, -1);
        if (idx >= 0 && idx < kMaxFighters) {
            Block* b = GetBlock();
            if (b->magic == kBlockMagic && b->f[idx].magic == kStateMagic) {
                OnConnect(b->f[idx], Tick(), Rd<s32>(P + kPAction));
            }
        }
    }
    return g_hit(P, a1, a2, a3, a4, a5);
}

void Install() {
#ifdef _WIN32
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0;; ++i) {
        Core::Module* m = linker->GetModule(i);
        if (m == nullptr) {
            break;
        }
        if (m->name == "eboot.bin" || m->name == "eboot" || m->file.stem().string() == "eboot") {
            g_base = m->GetBaseAddress();
            break;
        }
    }
    if (g_base == 0) {
        LOG_WARNING(Lib_Pad, "jstars move: no eboot yet");
        return;
    }
    if (!Matches(kRequest, kRequestPrologue) || !Matches(kSnap, kSnapPrologue)) {
        LOG_WARNING(Lib_Pad, "jstars move: request / snap code is not v1.02; movement v1 off");
        return;
    }
    g_block = FindBlock();
    if (g_block == 0) {
        LOG_WARNING(Lib_Pad, "jstars move: no room for the state block; movement v1 off");
        return;
    }
    g_request = reinterpret_cast<RequestFn>(g_base + kRequest);
    g_anim_holder = Matches(kAnimHolder, kAnimHolderPrologue) ? reinterpret_cast<AnimHolderFn>(g_base + kAnimHolder)
                                                              : nullptr;
    g_snap = reinterpret_cast<SnapFn>(g_base + kSnap);
    LoadTuning(true);
    if (!EntryHook(kHitCopy, kHitCopyPrologue, reinterpret_cast<void*>(&HitHook), &g_hit, "hit record copy") ||
        !EntryHook(kPick, kPickPrologue, reinterpret_cast<void*>(&PickHook), &g_pick, "arbiter pick")) {
        LOG_WARNING(Lib_Pad, "jstars move: movement v1 off");
        return;
    }
    g_active.store(true);
    LOG_INFO(Lib_Pad, "jstars move: movement v1 ON (Enhanced, JSTARS_MOVE_V1=1): arbiter pick and hit copy hooked; "
                      "player fighters only");
#else
    LOG_WARNING(Lib_Pad, "jstars move: not built on this platform");
#endif
}

} // namespace

bool On() {
    static const bool on = [] {
        const char* v = std::getenv("JSTARS_MOVE_V1");
        const bool env = v != nullptr && v[0] == '1';
        const bool enhanced = JStars::Mode::Allows(JStars::Mode::Feature::GameplayChanges);
        if (env && !enhanced) {
            LOG_INFO(Lib_Pad, "jstars move: JSTARS_MOVE_V1=1 ignored in Base mode");
        }
        return env && enhanced;
    }();
    return on;
}

void OnPadRead(bool boundary) {
    if (!On()) {
        return;
    }
    if (!g_tried.load(std::memory_order_acquire)) {
        static std::mutex m;
        std::lock_guard lk(m);
        if (!g_tried.load(std::memory_order_relaxed)) {
            Install();
            g_tried.store(true, std::memory_order_release);
        }
    }
    // Live tuning, offline only: a netplay session keeps the table it started with (both PCs must run the same rules).
    if (boundary && g_active.load() && ++g_boundaries % 30 == 0 && !JStars::Net::GameLink::Enabled()) {
        LoadTuning(false);
    }
}

std::uint64_t BlockOffset() {
    return g_block ? g_block - g_base : 0;
}

} // namespace JStars::Move
