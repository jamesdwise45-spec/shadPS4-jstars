// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// One-view screen for a Free Battle 2P fight. See solo_screen.h; the static analysis is
// research/ONLINE_BATTLE_MODE_PLAN.md (section 8).

#include "jstars/net/glue/solo_screen.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "common/logging/log.h"
#include "common/types.h"
#include "jstars/m0/safe_copy.h"
#include "jstars/net/game_link.h"
#include "jstars/net/native_online.h"
#include "jstars/net/netplay_profile.h"
#include "jstars/net/online_mode_addr.h"
#include "jstars/resim/rewind_common.h"

namespace JStars::Net::SoloScreen {

namespace A = OnlineAddr;

namespace {

// View list builder (called by 0x177c0, which then copies G+0x48150 to G+0x48144).
constexpr u64 kViewAssign = 0x177f0;
constexpr std::array<u8, 13> kViewAssignPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                                    0x56, 0x53, 0x50, 0x49, 0x89, 0xfe};
// Fighter input init (reads the per-view save option through 0x3c420).
constexpr u64 kInputInit = 0x84900;
constexpr std::array<u8, 13> kInputInitPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53,
                                                   0x48, 0x89, 0xfb, 0x89, 0x73, 0x08};
// Right-stick invert re-read (ctrl+0x37c from the per-view save option; no direct caller found).
constexpr u64 kInvertInit = 0x849a0;
constexpr std::array<u8, 21> kInvertInitPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x49, 0x89, 0xfe, 0x41,
                                                    0xc7, 0x86, 0x7c, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
// Not hooked: 0x86ce0 / 0x87b90 (per-frame per-view screen effects, presentation only; review S3).
constexpr u64 kTeam0List = 0x34; // s32 x4 battle player indices, -1 = none
constexpr u64 kTeam1List = 0x4c;
constexpr u64 kGViewsCopy = 0x48144;
constexpr u64 kGTwoViewsCopy = 0x3f8; // header copy (0x174e0 copies the header to G+0x3e0)

using Fn6 = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64);

u64 g_base = 0;
std::atomic<bool> g_tried{false};
Fn6 g_view_assign = nullptr;
Fn6 g_input_init = nullptr;
Fn6 g_invert_init = nullptr;

std::atomic<bool> g_active{false}; // the current battle has the solo screen
std::atomic<int> g_split0{-1}, g_split1{-1}, g_me{-1};
std::atomic<u32> g_fight{0};
std::atomic<u32> g_lists{0}; // log only: solo lists installed this session (fight 2 / a rematch come in as rebuilds)
std::atomic<u32> g_scoped{0}; // split-mapped calls logged in the current fight
std::atomic<u32> g_ctrl_logged{0}; // fight number whose controller line is out

template <class T>
T RdOr(u64 addr, T dflt) {
    T v{};
    return addr >= 0x10000 && JStars::M0::SafeCopy(&v, reinterpret_cast<const void*>(addr), sizeof(T)) ? v : dflt;
}
template <class T>
bool Wr(u64 addr, T v) {
    return addr >= 0x10000 && JStars::M0::SafeWrite(reinterpret_cast<void*>(addr), &v, sizeof(T));
}

u64 G() {
    return RdOr<u64>(g_base + A::kGSlot, 0);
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
bool EntryHook(u64 off, const std::array<u8, N>& prologue, void* hook, Fn6* orig, const char* name) {
    static_assert(N >= 12);
    u8* fn = reinterpret_cast<u8*>(g_base + off);
    if (std::memcmp(fn, prologue.data(), N) != 0) {
        LOG_WARNING(Lib_Pad, "jstars solo screen: {} (eboot+{:#x}) is not the v1.02 code; hook refused", name, off);
        return false;
    }
    u8* tramp = static_cast<u8*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (tramp == nullptr) {
        LOG_WARNING(Lib_Pad, "jstars solo screen: no trampoline memory for {}; hook refused", name);
        return false;
    }
    std::memcpy(tramp, prologue.data(), N);
    PutAbsJump(tramp + N, reinterpret_cast<u64>(fn + N));
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    DWORD old = 0;
    if (!VirtualProtect(fn, N, PAGE_EXECUTE_READWRITE, &old)) {
        LOG_WARNING(Lib_Pad, "jstars solo screen: cannot write {}; hook refused", name);
        return false;
    }
    std::array<u8, N> patch{};
    patch.fill(0x90);
    PutAbsJump(patch.data(), reinterpret_cast<u64>(hook));
    *orig = reinterpret_cast<Fn6>(tramp);
    std::memcpy(fn, patch.data(), N);
    DWORD ignored = 0;
    VirtualProtect(fn, N, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), fn, N);
    return true;
}
#endif

// The first human (control 1, role != 3) in a team list, or -1.
int TeamHuman(u64 g, u64 list) {
    for (int k = 0; k < 4; ++k) {
        const s32 p = RdOr<s32>(g + list + 4 * u64(k), -1);
        if (p < 0 || p >= A::kPlayers) {
            break;
        }
        const u64 pl = g + A::kGPlayers + u64(p) * A::kPlayerStride;
        if (RdOr<s32>(pl + A::kPlRole, 0) != 3 && RdOr<s32>(pl + A::kPlCtrl, 0) == 1) {
            return p;
        }
    }
    return -1;
}

// This PC's player: 0 = team 0 human, 1 = team 1 human. JSTARS_NETPLAY_NATIVE_ME = 0 / 1 overrides; otherwise the
// session role (JSTARS_NETPLAY host... = 0, join... = 1; the replay player: 0).
int MeIndex() {
    // One source with the per-PC ranges and the ownership check (netplay_profile.h); offline-test: ME or 0.
    static const int me = [] {
        const int p = Profile::SoloScreenPlayer();
        return p >= 0 ? p : NativeOnline::MeSetting(std::getenv(NativeOnline::kEnvMe), 0);
    }();
    return me;
}

void LogLayout(u64 g, const char* when) {
    LOG_INFO(Lib_Pad, "jstars solo screen: {}: kind {} two-views {} (copy {}) views {} {} copy {} {}", when,
             RdOr<s32>(g + A::kGKind, -9), RdOr<s32>(g + A::kGTwoViews, -9), RdOr<s32>(g + kGTwoViewsCopy, -9),
             RdOr<s32>(g + A::kGViewers, -9),
             RdOr<s32>(g + A::kGViewers + 4, -9), RdOr<s32>(g + kGViewsCopy, -9), RdOr<s32>(g + kGViewsCopy + 4, -9));
}

PS4_SYSV_ABI u64 ViewAssignHook(u64 g, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    const s32 kind = RdOr<s32>(g + A::kGKind, -1);
    const s32 two = RdOr<s32>(g + A::kGTwoViews, -1);
    const int h0 = TeamHuman(g, kTeam0List), h1 = TeamHuman(g, kTeam1List);
    // A 2P Free Battle comes in with two-views 1; a later rebuild of the same battle (0x1d8b60) comes in with the 0
    // this hook left, while the solo screen is up.
    const bool fresh = two == 1;
    const bool again = two == 0 && g_active.load();
    if (kind != 0 || !(fresh || again) || h0 < 0 || h1 < 0) {
        g_active.store(false);
        LOG_INFO(Lib_Pad, "jstars solo screen: view list left as it is (kind {} two-views {} humans {} {})", kind, two,
                 h0, h1);
        return g_view_assign(g, a1, a2, a3, a4, a5);
    }
    // Split-screen run first: the per-player flags it sets (+0x74 bit 0 from the per-view save option) are then the
    // same on both PCs.
    Wr<s32>(g + A::kGTwoViews, 1);
    const u64 r = g_view_assign(g, a1, a2, a3, a4, a5);
    LogLayout(g, fresh ? "split list" : "split list (rebuild)");
    const u32 fight = fresh ? g_fight.fetch_add(1) : g_fight.load() - 1;
    if (fresh) {
        g_scoped.store(0);
    }
    const int me = MeIndex() == 0 ? h0 : h1;
    g_split0.store(h0);
    g_split1.store(h1);
    g_me.store(me);
    Wr<s32>(g + A::kGTwoViews, 0);
    Wr<s32>(g + kGTwoViewsCopy, 0);
    Wr<s32>(g + A::kGViewers, me);
    Wr<s32>(g + A::kGViewers + 4, -1);
    g_active.store(true);
    LogLayout(g, "solo list");
    LOG_INFO(Lib_Pad, "jstars netplay: solo screen: me={} index={} split={} {} fight={} ({}, fresh-build count {})", me,
             MeIndex(), h0, h1, g_lists.fetch_add(1) + 1, fresh ? "fresh" : "rebuild", fight + 1);
    return r;
}

// Runs `orig` with the split layout (two-views 1, views = (team 0 human, team 1 human)), then puts the solo layout back.
u64 SplitScope(Fn6 orig, u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    const u64 g = g_active.load() ? G() : 0;
    if (g == 0) {
        return orig(a0, a1, a2, a3, a4, a5);
    }
    const s32 two = RdOr<s32>(g + A::kGTwoViews, 0), two_copy = RdOr<s32>(g + kGTwoViewsCopy, 0);
    const s32 v0 = RdOr<s32>(g + A::kGViewers, -1), v1 = RdOr<s32>(g + A::kGViewers + 4, -1);
    Wr<s32>(g + A::kGTwoViews, 1);
    Wr<s32>(g + kGTwoViewsCopy, 1);
    Wr<s32>(g + A::kGViewers, g_split0.load());
    Wr<s32>(g + A::kGViewers + 4, g_split1.load());
    const u64 r = orig(a0, a1, a2, a3, a4, a5);
    Wr<s32>(g + A::kGTwoViews, two);
    Wr<s32>(g + kGTwoViewsCopy, two_copy);
    Wr<s32>(g + A::kGViewers, v0);
    Wr<s32>(g + A::kGViewers + 4, v1);
    const u32 n = g_scoped.fetch_add(1);
    if (n < 16) {
        LOG_INFO(Lib_Pad, "jstars solo screen: split-mapped call {} (args {:#x} {:#x} {:#x} {:#x})",
                 orig == g_input_init ? "input init" : "invert init", a0, a1, a2, a3);
    }
    return r;
}

PS4_SYSV_ABI u64 InputInitHook(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    return SplitScope(g_input_init, a0, a1, a2, a3, a4, a5);
}
PS4_SYSV_ABI u64 InvertInitHook(u64 a0, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5) {
    return SplitScope(g_invert_init, a0, a1, a2, a3, a4, a5);
}

void Install() {
#ifdef _WIN32
    if (!JStars::Resim::Rewind::ModuleBase("eboot", &g_base)) {
        LOG_WARNING(Lib_Pad, "jstars solo screen: no eboot base; solo screen off");
        return;
    }
    if (!EntryHook(kViewAssign, kViewAssignPrologue, reinterpret_cast<void*>(&ViewAssignHook), &g_view_assign,
                   "view list builder")) {
        LOG_WARNING(Lib_Pad, "jstars solo screen: solo screen off");
        return;
    }
    const bool init = EntryHook(kInputInit, kInputInitPrologue, reinterpret_cast<void*>(&InputInitHook),
                                &g_input_init, "fighter input init");
    const bool inv = EntryHook(kInvertInit, kInvertInitPrologue, reinterpret_cast<void*>(&InvertInitHook),
                               &g_invert_init, "invert init");
    LOG_INFO(Lib_Pad, "jstars solo screen: on ({}): view list hooked, input init {}, invert init {}; this PC's "
                      "player = team {} human",
             JStars::Net::GameLink::Enabled() ? "linked session" : "offline test", init ? "hooked" : "OFF",
             inv ? "hooked" : "OFF", MeIndex());
#else
    LOG_WARNING(Lib_Pad, "jstars solo screen: not built on this platform");
#endif
}

// Once per solo fight: each human fighter's input controller (port, player, type, ctrl+0x37c right-stick invert) and
// the player +0x74 flags, for the pair check (both PCs must log the same values).
void LogControllers(u64 g) {
    const u32 fight = g_fight.load();
    if (!g_active.load() || g_ctrl_logged.load() == fight) {
        return;
    }
    const u64 battle = RdOr<u64>(g_base + A::kBattleSlot, 0);
    if (battle == 0) {
        return;
    }
    int found = 0;
    for (int k = 0; k < 9; ++k) {
        const u64 root = RdOr<u64>(battle + 0xd0 + 8 * u64(k), 0);
        for (u64 off = 0x60; root && off <= 0x118; off += 8) {
            const u64 comp = RdOr<u64>(root + off, 0);
            const u64 vt = comp ? RdOr<u64>(comp, 0) : 0;
            const u64 cvt = vt >= g_base ? vt - g_base : 0;
            if (cvt == A::kVptrFighterInput || cvt == A::kVptrFighterInput + 0x10) {
                const u64 c = comp + A::kCtrlOff;
                const s32 player = RdOr<s32>(c + 0x10, -9);
                LOG_INFO(Lib_Pad, "jstars solo screen: fighter {}: player {} port {} type {} invert(+0x37c) {} "
                                  "player+0x74 {:#x}",
                         k, player, RdOr<s32>(c + 0x08, -9), RdOr<s32>(c + 0x14, -9), RdOr<s32>(c + 0x37c, -9),
                         player >= 0 && player < A::kPlayers
                             ? RdOr<u32>(g + A::kGPlayers + u64(player) * A::kPlayerStride + 0x74, 0)
                             : 0u);
                ++found;
                break;
            }
        }
    }
    if (found > 0) {
        g_ctrl_logged.store(fight);
    }
}

void Observe() {
    static u64 last = ~0ull;
    const u64 g = G();
    if (g == 0) {
        return;
    }
    LogControllers(g);
    const u64 key = (u64(u32(RdOr<s32>(g + A::kGTwoViews, -9))) << 40) ^
                    (u64(u32(RdOr<s32>(g + A::kGViewers, -9))) << 20) ^ u64(u32(RdOr<s32>(g + A::kGViewers + 4, -9)));
    if (key != last) {
        last = key;
        LogLayout(g, "layout change");
    }
}

} // namespace

bool On() {
    // "1": only in a linked netplay session (JSTARS_NETPLAY set); offline two-pad Free Battle stays split (review S4).
    // "offline-test": also offline, for single-PC tests only.
    static const bool on = [] {
        const char* v = std::getenv("JSTARS_NETPLAY_NATIVE_SCREEN");
        if (v == nullptr) {
            return false;
        }
        if (std::strcmp(v, "offline-test") == 0) {
            // Single-PC tests only: in a session the screen would run without the per-PC ranges and without the
            // handshake word, so it stays off there (review M1).
            if (Profile::SoloSession(std::getenv("JSTARS_NETPLAY"))) {
                LOG_WARNING(Lib_Pad, "jstars solo screen: JSTARS_NETPLAY_NATIVE_SCREEN=offline-test ignored in a "
                                     "netplay session (use 1)");
                return false;
            }
            return true;
        }
        return Profile::SoloScreen(); // "1" in a linked session or the replay player (netplay_profile.h)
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
    if (g_base != 0 && boundary) {
        Observe();
    }
}

} // namespace JStars::Net::SoloScreen
