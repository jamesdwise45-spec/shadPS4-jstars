// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Native Online Battle mode, phase B1. See online_mode_flip.h; addresses in online_mode_addr.h; the static analysis is
// research/ONLINE_BATTLE_MODE_PLAN.md.

#include "jstars/net/online_mode_flip.h"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "common/logging/log.h"
#include "common/types.h"
#include "core/libraries/pad/pad.h"
#include "jstars/m0/safe_copy.h"
#include "jstars/net/online_mode_addr.h"
#include "jstars/resim/rewind_common.h"

namespace JStars::Net::OnlineModeFlip {

namespace A = OnlineAddr;

namespace {

using FactoryFn = u64(PS4_SYSV_ABI*)(u64);
using TakeFn = u32(PS4_SYSV_ABI*)(u64);
using ErrorFn = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64);
using ViewersFn = void(PS4_SYSV_ABI*)(s32*, s32*);
using RoomFn = u64(PS4_SYSV_ABI*)();
using QuantFn = u8(PS4_SYSV_ABI*)(float);

u64 g_base = 0;
FactoryFn g_factory = nullptr;
TakeFn g_take = nullptr;
ErrorFn g_error = nullptr;
ViewersFn g_viewers = nullptr;
bool g_tried = false;

// The flipped battle (set by the factory hook on the game thread; read by the other hooks).
std::atomic<u64> g_mode{0};          // online mode object of the flipped battle, 0 = none
std::atomic<int> g_me{-1};           // battle player index of this PC's own fighter
std::atomic<int> g_me_slot{-1};
std::atomic<int> g_me_team{-1};
std::atomic<int> g_me_member{0};
std::array<std::atomic<int>, A::kModeRecCount> g_slot_port{}; // net slot -> local pad port (B1 stub)
std::atomic<u32> g_fight_no{0};
std::atomic<u32> g_view_logged{0};   // fight number whose "online view" line is out

// Newest pad state per port (buttons, lx, ly, rx, ry), written by scePadRead, read by the pad take.
std::array<std::atomic<u64>, 4> g_pad{};

// View counting (0x3c370 callers while flipped).
std::atomic<u64> g_view_calls{0}, g_view_two{0};
std::atomic<u32> g_err_dropped{0};

template <class T>
bool Rd(u64 addr, T* out) {
    return addr >= 0x10000 && JStars::M0::SafeCopy(out, reinterpret_cast<const void*>(addr), sizeof(T));
}
template <class T>
T RdOr(u64 addr, T dflt) {
    T v{};
    return Rd(addr, &v) ? v : dflt;
}
template <class T>
bool Wr(u64 addr, T v) {
    return addr >= 0x10000 && JStars::M0::SafeWrite(reinterpret_cast<void*>(addr), &v, sizeof(T));
}

u64 Eoff(u64 p) {
    return p >= g_base ? p - g_base : 0;
}

#ifdef _WIN32
void PutAbsJump(u8* at, u64 target) {
    at[0] = 0x48; // mov rax, imm64
    at[1] = 0xB8;
    std::memcpy(at + 2, &target, 8);
    at[10] = 0xFF; // jmp rax
    at[11] = 0xE0;
}

// Entry hook in the style of voice_hook.cpp: the first N bytes (whole instructions, no rip-relative operand) are
// checked, copied to a trampoline followed by a jump back, and replaced by a jump to `hook`.
template <size_t N>
bool EntryHook(u64 off, const std::array<u8, N>& prologue, void* hook, void** orig, const char* name) {
    static_assert(N >= 12);
    u8* fn = reinterpret_cast<u8*>(g_base + off);
    if (std::memcmp(fn, prologue.data(), N) != 0) {
        LOG_WARNING(Lib_Pad, "jstars native online: {} (eboot+{:#x}) is not the v1.02 code; hook refused", name, off);
        return false;
    }
    u8* tramp = static_cast<u8*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (tramp == nullptr) {
        LOG_WARNING(Lib_Pad, "jstars native online: no trampoline memory for {}; hook refused", name);
        return false;
    }
    std::memcpy(tramp, prologue.data(), N);
    PutAbsJump(tramp + N, reinterpret_cast<u64>(fn + N));
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    DWORD old = 0;
    if (!VirtualProtect(fn, N, PAGE_EXECUTE_READWRITE, &old)) {
        LOG_WARNING(Lib_Pad, "jstars native online: cannot write {}; hook refused", name);
        return false;
    }
    std::array<u8, N> patch{};
    patch.fill(0x90); // nop the tail of the replaced instructions
    PutAbsJump(patch.data(), reinterpret_cast<u64>(hook));
    *orig = tramp;
    std::memcpy(fn, patch.data(), N);
    DWORD ignored = 0;
    VirtualProtect(fn, N, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), fn, N);
    return true;
}

// Vtable slot hook: the slot must hold the expected function.
bool SlotHook(u64 slot_off, u64 expect_off, void* hook, void** orig, const char* name) {
    u64* slot = reinterpret_cast<u64*>(g_base + slot_off);
    if (*slot != g_base + expect_off) {
        LOG_WARNING(Lib_Pad, "jstars native online: {} slot eboot+{:#x} holds eboot+{:#x}, not +{:#x}; hook refused",
                    name, slot_off, Eoff(*slot), expect_off);
        return false;
    }
    DWORD old = 0;
    if (!VirtualProtect(slot, 8, PAGE_READWRITE, &old)) {
        LOG_WARNING(Lib_Pad, "jstars native online: cannot write {} slot; hook refused", name);
        return false;
    }
    *orig = reinterpret_cast<void*>(*slot);
    *slot = reinterpret_cast<u64>(hook);
    DWORD ignored = 0;
    VirtualProtect(slot, 8, old, &ignored);
    return true;
}
#endif

int MeMember() {
    const char* v = std::getenv("JSTARS_NETPLAY_NATIVE_ME");
    const int m = v && *v ? std::atoi(v) : 1;
    return m >= 1 && m <= 4 ? m : 1;
}
int HumanCtrl() {
    const char* v = std::getenv("JSTARS_NETPLAY_NATIVE_HUMAN_CTRL");
    return v && *v ? std::atoi(v) : 1;
}

struct Player {
    u16 chr;
    s32 role, team, ctrl, net;
    u16 member;
};

Player ReadPlayer(u64 g, int i) {
    const u64 p = g + A::kGPlayers + u64(i) * A::kPlayerStride;
    return Player{RdOr<u16>(p + A::kPlChar, 0), RdOr<s32>(p + A::kPlRole, 0), RdOr<s32>(p + A::kPlTeam, 0),
                  RdOr<s32>(p + A::kPlCtrl, 0), RdOr<s32>(p + A::kPlNetSlot, 0), RdOr<u16>(p + A::kPlMember, 0)};
}

void LogPlayers(u64 g, const char* when) {
    for (int i = 0; i < A::kPlayers; ++i) {
        const Player p = ReadPlayer(g, i);
        LOG_INFO(Lib_Pad, "jstars native online: {} player {}: char {:#x} role {} team {} ctrl {} net {} member {}", when,
                 i, p.chr, p.role, p.team, p.ctrl, p.net, p.member);
    }
}

// Free Battle -> Online, before the mode ctor. Returns true when G and R were rewritten.
bool Flip(u64 g) {
    const s32 kind = RdOr<s32>(g + A::kGKind, -1);
    LOG_INFO(Lib_Pad, "jstars native online: battle build: kind {} two-views {} viewers {} {} me {}", kind,
             RdOr<s32>(g + A::kGTwoViews, -1), RdOr<s32>(g + A::kGViewers, -1), RdOr<s32>(g + A::kGViewers + 4, -1),
             RdOr<s32>(g + A::kGMe, -9));
    LogPlayers(g, "before");
    if (kind != 1) {
        LOG_INFO(Lib_Pad, "jstars native online: not a Free Battle (kind {}); battle left as it is", kind);
        return false;
    }
    const u64 nm = RdOr<u64>(g_base + A::kNetMgrSlot, 0);
    if (nm == 0) {
        LOG_WARNING(Lib_Pad, "jstars native online: no net manager object; flip refused (the online mode would crash)");
        return false;
    }
    // Humans in placement order: team 0 first, then team 1, each in player order (the online builder's rule).
    const int hctrl = HumanCtrl();
    std::array<int, A::kPlayers> order{};
    int humans = 0;
    for (int t = 0; t <= 1; ++t) {
        for (int i = 0; i < A::kPlayers && humans < A::kModeRecCount; ++i) {
            const Player p = ReadPlayer(g, i);
            if (p.ctrl == hctrl && p.team == t) {
                order[humans++] = i;
            }
        }
    }
    if (humans == 0) {
        LOG_WARNING(Lib_Pad, "jstars native online: no human player (ctrl {}) in teams 0/1; flip refused "
                             "(JSTARS_NETPLAY_NATIVE_HUMAN_CTRL picks the control value)", hctrl);
        return false;
    }
    const RoomFn room_fn = reinterpret_cast<RoomFn>(g_base + 0x1ac4e0);
    const u64 r = room_fn();
    if (r == 0) {
        LOG_WARNING(Lib_Pad, "jstars native online: no room record object; flip refused");
        return false;
    }
    // Net slots and member ids, in both player tables.
    for (int i = 0; i < A::kPlayers; ++i) {
        int slot = -1;
        for (int k = 0; k < humans; ++k) {
            if (order[k] == i) {
                slot = k;
            }
        }
        for (const u64 tab : {A::kGPlayers, A::kGPlayersCopy}) {
            const u64 p = g + tab + u64(i) * A::kPlayerStride;
            Wr<s32>(p + A::kPlNetSlot, slot);
            Wr<u16>(p + A::kPlMember, slot >= 0 ? u16(slot + 1) : u16(0));
        }
    }
    // Room records: record k = human k (member k+1); the others empty.
    for (int k = 0; k < 4; ++k) {
        const u64 rec = r + A::kRRecords + u64(k) * A::kRRecStride;
        if (k < humans) {
            const Player p = ReadPlayer(g, order[k]);
            Wr<u16>(rec + A::kRecMember, u16(k + 1));
            Wr<u16>(rec + A::kRecChar, p.chr);
            Wr<u8>(rec + A::kRecTeam, u8(p.team));
            Wr<u8>(rec + A::kRecCom, 0);
        } else {
            Wr<u16>(rec + A::kRecMember, 0);
        }
    }
    const int me_member = MeMember() <= humans ? MeMember() : 1;
    const int me = order[me_member - 1];
    g_me.store(me);
    g_me_slot.store(me_member - 1);
    g_me_team.store(ReadPlayer(g, me).team);
    g_me_member.store(me_member);
    for (int s = 0; s < A::kModeRecCount; ++s) {
        g_slot_port[s].store(s < humans ? s : -1); // B1 stub: human k plays on pad port k
    }
    // me = -1 while the ctor runs: its member walk needs a live NP room (crash offline); set right after it.
    Wr<s32>(g + A::kGMe, -1);
    Wr<s32>(g + A::kGKind, 2);
    LOG_INFO(Lib_Pad, "jstars native online: flipped Free Battle -> Online: {} human(s), me = player {} (member {})",
             humans, me, me_member);
    LogPlayers(g, "after");
    return true;
}

void ArmSharePad() {
    const u64 nm = RdOr<u64>(g_base + A::kNetMgrSlot, 0);
    const u64 sp = nm ? RdOr<u64>(nm + A::kNmSharePad, 0) : 0;
    if (sp == 0) {
        return;
    }
    // Handshake "done", inactive, no start request: the share pad update returns at once and the stall check never
    // pauses (research note 1.6).
    if (RdOr<u32>(sp + A::kSpHandshake, 0) != 1) {
        Wr<u32>(sp + A::kSpHandshake, 1);
    }
    if (RdOr<u32>(sp + A::kSpActive, 0) != 0) {
        Wr<u32>(sp + A::kSpActive, 0);
    }
    if (RdOr<u32>(sp + A::kSpStartReq, 0) != 0) {
        Wr<u32>(sp + A::kSpStartReq, 0);
    }
}

PS4_SYSV_ABI u64 FactoryHook(u64 scene) {
    const u64 g = RdOr<u64>(g_base + A::kGSlot, 0);
    const bool flipped = g != 0 && Flip(g);
    const u64 mode = g_factory(scene);
    const u64 vt = Eoff(RdOr<u64>(mode, 0));
    const char* what = vt == A::kVptrOnlineMode    ? "ONLINE"
                       : vt == A::kVptrFreeBattleA ? "Free Battle A"
                       : vt == A::kVptrFreeBattleB ? "Free Battle B"
                                                   : "other";
    if (flipped && vt == A::kVptrOnlineMode) {
        Wr<s32>(g + A::kGMe, g_me.load());
        ArmSharePad();
        g_view_calls = 0;
        g_view_two = 0;
        g_fight_no.fetch_add(1);
        g_mode.store(mode);
    } else {
        g_mode.store(0);
        if (flipped) {
            LOG_WARNING(Lib_Pad, "jstars native online: flipped, but the mode is {} (eboot+{:#x}); hooks stay off", what, vt);
        }
    }
    LOG_INFO(Lib_Pad, "jstars native online: mode object built: vptr eboot+{:#x} ({}), kind {}, me {}", vt, what,
             g ? RdOr<s32>(g + A::kGKind, -1) : -1, g ? RdOr<s32>(g + A::kGMe, -9) : -9);
    return mode;
}

// ---- B1 stub: one local pad -> the game's 12-byte command sample ----
u32 GameBits(u32 b) {
    static constexpr std::array<std::pair<u32, u32>, 16> kMap = {{{0x10, 0x1},
                                                                   {0x40, 0x2},
                                                                   {0x80, 0x4},
                                                                   {0x20, 0x8},
                                                                   {0x1000, 0x10},
                                                                   {0x2000, 0x20},
                                                                   {0x4000, 0x40},
                                                                   {0x8000, 0x80},
                                                                   {0x400, 0x100},
                                                                   {0x800, 0x200},
                                                                   {0x100, 0x400},
                                                                   {0x200, 0x800},
                                                                   {0x2, 0x100000},
                                                                   {0x4, 0x200000},
                                                                   {0x8, 0x400000},
                                                                   {0x100000, 0x1000000}}};
    u32 g = 0;
    for (const auto& [ps, gb] : kMap) {
        if (b & ps) {
            g |= gb;
        }
    }
    return g;
}

// The pad reader's radial deadzone (0.25) and direction bits (0.5), as 0x34f5e0 does it.
void Stick(u8 bx, u8 by, float* fx, float* fy, u32* dirs, u32 up, u32 down, u32 left, u32 right) {
    float x = bx / 255.0f * 2.0f - 1.0f, y = by / 255.0f * 2.0f - 1.0f;
    const float m = std::sqrt(x * x + y * y), mc = m < 1.0f ? m : 1.0f;
    if (mc <= 0.25f) {
        x = 0.0f;
        y = 0.0f;
    } else {
        const float s = ((mc - 0.25f) / 0.75f) / m;
        x *= s;
        y *= s;
    }
    *fx = x;
    *fy = y;
    if (y < -0.5f) *dirs |= up;
    if (y > 0.5f) *dirs |= down;
    if (x < -0.5f) *dirs |= left;
    if (x > 0.5f) *dirs |= right;
}

void BuildSample(u64 packed, u32* cmd, std::array<u8, 4>* sticks) {
    const u32 buttons = u32(packed);
    const u8 lx = u8(packed >> 32), ly = u8(packed >> 40), rx = u8(packed >> 48), ry = u8(packed >> 56);
    u32 bits = GameBits(buttons);
    float flx, fly, frx, fry;
    Stick(lx, ly, &flx, &fly, &bits, 0x1000, 0x2000, 0x4000, 0x8000);
    Stick(rx, ry, &frx, &fry, &bits, 0x10000, 0x20000, 0x40000, 0x80000);
    const u32* table = reinterpret_cast<const u32*>(g_base + A::kButtonTable);
    u32 c = 0;
    for (int i = 0; i < 29; ++i) {
        const u32 m = table[i];
        if (m != 0 && (bits & m) == m) {
            c |= 1u << i;
        }
    }
    if (bits & 0xf000) {
        c |= 0x100000;
    }
    const QuantFn q = reinterpret_cast<QuantFn>(g_base + A::kQuantise);
    (*sticks)[0] = q(flx);
    (*sticks)[1] = q(-fly);
    (*sticks)[2] = q(frx);
    (*sticks)[3] = q(-fry);
    *cmd = c;
}

// Online mode vtable slot 4 (pad take). Flipped battle: fill the records, never wait for the share pad.
PS4_SYSV_ABI u32 TakeHook(u64 mode) {
    if (mode == 0 || mode != g_mode.load(std::memory_order_acquire)) {
        return g_take(mode);
    }
    ArmSharePad();
    const u64 g = RdOr<u64>(g_base + A::kGSlot, 0);
    u32 seen = 0;
    for (int i = 0; g != 0 && i < A::kPlayers; ++i) {
        const s32 slot = RdOr<s32>(g + A::kGPlayers + u64(i) * A::kPlayerStride + A::kPlNetSlot, -1);
        if (slot < 0 || slot >= A::kModeRecCount || (seen & (1u << slot))) {
            continue;
        }
        seen |= 1u << slot;
        const int port = g_slot_port[slot].load();
        const u64 packed = port >= 0 ? g_pad[port].load(std::memory_order_relaxed) : 0x8080808000000000ull;
        u32 cmd = 0;
        std::array<u8, 4> st{};
        BuildSample(packed, &cmd, &st);
        const u64 rec = mode + A::kModeRecords + u64(slot) * A::kModeRecStride;
        const u32 old_prev = RdOr<u32>(rec + 0x0c, 0);
        Wr<u32>(rec + 0x00, cmd);
        Wr<std::array<u8, 4>>(rec + 0x04, st);
        Wr<u32>(rec + 0x08, 0);
        Wr<u32>(rec + 0x0c, cmd);
        Wr<u32>(rec + 0x10, cmd & ~old_prev);
    }
    return 1;
}

PS4_SYSV_ABI u64 ErrorHook(u64 nm, u64 code, u64 a2, u64 a3, u64 a4, u64 a5) {
    if (g_mode.load(std::memory_order_acquire) != 0) {
        const u32 n = g_err_dropped.fetch_add(1);
        if (n < 40) {
            LOG_WARNING(Lib_Pad, "jstars native online: net error report code {:#x} dropped (flipped battle)", u32(code));
        }
        return 0;
    }
    return g_error(nm, code, a2, a3, a4, a5);
}

PS4_SYSV_ABI void ViewersHook(s32* v1, s32* v2) {
    g_viewers(v1, v2);
    if (g_mode.load(std::memory_order_relaxed) == 0) {
        return;
    }
    const u64 n = g_view_calls.fetch_add(1) + 1;
    if (v2 != nullptr && *v2 != -1) {
        g_view_two.fetch_add(1);
    }
    if (n == 1 || n % 3000 == 0) {
        LOG_INFO(Lib_Pad, "jstars native online: views: first view {} second view {} ({} of {} calls had a second view)",
                 v1 ? *v1 : -2, v2 ? *v2 : -2, g_view_two.load(), n);
    }
}

void Install() {
    g_tried = true;
    for (auto& p : g_pad) {
        p.store(0x8080808000000000ull); // no buttons, sticks centred
    }
#ifdef _WIN32
    if (!JStars::Resim::Rewind::ModuleBase("eboot", &g_base)) {
        LOG_WARNING(Lib_Pad, "jstars native online: no eboot base; native online mode off");
        return;
    }
    if (!EntryHook(A::kModeFactory, A::kFactoryPrologue, reinterpret_cast<void*>(&FactoryHook),
                   reinterpret_cast<void**>(&g_factory), "mode factory")) {
        LOG_WARNING(Lib_Pad, "jstars native online: native online mode off");
        return;
    }
    const bool take = SlotHook(A::kVtSlot4Entry, A::kPadTakeWrap, reinterpret_cast<void*>(&TakeHook),
                               reinterpret_cast<void**>(&g_take), "online pad take");
    const bool err = EntryHook(A::kNetErrorReport, A::kErrorPrologue, reinterpret_cast<void*>(&ErrorHook),
                               reinterpret_cast<void**>(&g_error), "net error report");
    const bool view = EntryHook(A::kViewers, A::kViewersPrologue, reinterpret_cast<void*>(&ViewersHook),
                                reinterpret_cast<void**>(&g_viewers), "viewers");
    LOG_INFO(Lib_Pad, "jstars native online: on (JSTARS_NETPLAY_NATIVE_ONLINE=1): mode factory hooked, pad take {}, "
                      "error report {}, views {}; B1 input = local pads (temporary stub)",
             take ? "hooked" : "OFF", err ? "hooked" : "OFF", view ? "hooked" : "OFF");
#else
    LOG_WARNING(Lib_Pad, "jstars native online: not built on this platform");
#endif
}

// Scene keys and fighter controllers, at boundaries (logs only).
void Observe() {
    static u32 last_id = 0xffffffffu;
    static u64 last_vt = ~0ull;
    const u64 sm = RdOr<u64>(g_base + A::kSceneMgrSlot, 0);
    const u32 id = sm ? RdOr<u32>(sm + 0x214, 0xffffffffu) : 0xffffffffu;
    const u64 sv = sm ? RdOr<u64>(sm + 0x218, 0) : 0;
    const u64 vt = sv ? Eoff(RdOr<u64>(sv, 0)) : 0;
    const u64 g = RdOr<u64>(g_base + A::kGSlot, 0);
    if (id != last_id || vt != last_vt) {
        last_id = id;
        last_vt = vt;
        LOG_INFO(Lib_Pad, "jstars native online: scene {} vt eboot+{:#x} (kind {}, flipped {})", id, vt,
                 g ? RdOr<s32>(g + A::kGKind, -1) : -1, g_mode.load() != 0);
    }
    const u32 fight = g_fight_no.load();
    if (g_mode.load() == 0 || g_view_logged.load() == fight) {
        return;
    }
    // Fighter roots -> input component -> controller (+0x08 port, +0x10 battle player, +0x14 source type).
    const u64 battle = RdOr<u64>(g_base + A::kBattleSlot, 0);
    if (battle == 0) {
        return;
    }
    int me_fighter = -1, found = 0;
    std::array<int, 9> player{}, type{}, port{};
    for (int k = 0; k < 9; ++k) {
        player[k] = type[k] = port[k] = -9;
        const u64 root = RdOr<u64>(battle + 0xd0 + 8 * u64(k), 0);
        for (u64 off = 0x60; root && off <= 0x118; off += 8) {
            const u64 comp = RdOr<u64>(root + off, 0);
            const u64 cvt = comp ? Eoff(RdOr<u64>(comp, 0)) : 0;
            if (cvt == A::kVptrFighterInput || cvt == A::kVptrFighterInput + 0x10) {
                const u64 c = comp + A::kCtrlOff;
                port[k] = RdOr<s32>(c + 0x08, -9);
                player[k] = RdOr<s32>(c + 0x10, -9);
                type[k] = RdOr<s32>(c + 0x14, -9);
                ++found;
                if (player[k] == g_me.load() && me_fighter < 0) {
                    me_fighter = k;
                }
                break;
            }
        }
    }
    if (found == 0) {
        return;
    }
    g_view_logged.store(fight);
    for (int k = 0; k < 9; ++k) {
        if (player[k] != -9) {
            LOG_INFO(Lib_Pad, "jstars native online: fighter {}: battle player {} control type {} port {}", k, player[k],
                     type[k], port[k]);
        }
    }
    LOG_INFO(Lib_Pad, "jstars netplay: online view: me={} slot={} team={} fighter={} member={}", g_me.load(),
             g_me_slot.load(), g_me_team.load(), me_fighter, g_me_member.load());
}

} // namespace

bool On() {
    static const bool on = [] {
        const char* v = std::getenv("JSTARS_NETPLAY_NATIVE_ONLINE");
        return v != nullptr && std::strcmp(v, "1") == 0;
    }();
    return on;
}

void OnPadRead(int pad_index, bool boundary, const Libraries::Pad::OrbisPadData* data, int count) {
    if (!On()) {
        return;
    }
    if (!g_tried) {
        static std::mutex m;
        std::lock_guard lk(m);
        if (!g_tried) {
            Install();
        }
    }
    if (g_base == 0) {
        return;
    }
    if (data != nullptr && count > 0 && pad_index >= 0 && pad_index < 4) {
        const auto& d = data[count - 1];
        const u64 packed = u64(static_cast<u32>(d.buttons)) | (u64(d.leftStick.x) << 32) | (u64(d.leftStick.y) << 40) |
                           (u64(d.rightStick.x) << 48) | (u64(d.rightStick.y) << 56);
        g_pad[pad_index].store(packed, std::memory_order_relaxed);
    }
    if (boundary) {
        Observe();
    }
}

} // namespace JStars::Net::OnlineModeFlip
