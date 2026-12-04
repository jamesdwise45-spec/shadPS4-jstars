// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Emulator glue for cri_clock.h (JSTARS_NETPLAY_DET_CRI=1): two eboot patches in the style of voice_hook.cpp.
//
//   .text+0x4a2ca0  CRI's TSC wrapper: `jmp <sceKernelReadTsc PLT>` in a 16-byte slot. Replaced whole by
//                   `mov rax, <TscHook>; jmp rax`. The hook gives the frame clock while the audio gate is engaged,
//                   else the real sceKernelReadTsc. It also logs the random seeds CRI takes from its millisecond
//                   clock (.text+0x4a1590 called from .text+0x505b0d).
//   .text+0x4a0e40  the CRI Server Manager's timed wait (13-byte prologue, no rip-relative operand). The hook calls
//                   the original through a trampoline unless the gate is engaged; then it waits for a boundary kick.
// The bytes are checked before patching; anything else (another game version) leaves both off.

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <intrin.h>
#include <windows.h>
#endif

#include "common/logging/log.h"
#include "common/thread.h"
#include "common/types.h"
#include "core/libraries/kernel/time.h"
#include "jstars/net/audio_gate.h"
#include "jstars/net/cri_clock.h"
#include "jstars/net/load_hooks.h"
#include "jstars/resim/rewind_common.h"

namespace JStars::Net::CriClock {

namespace {

constexpr u64 kTscWrap = 0x4a2ca0;    // CRI's only sceKernelReadTsc caller
constexpr u64 kServerWait = 0x4a0e40; // CRI Server Manager: sleep until the next 60 Hz pass
constexpr u64 kMsClockRet = 0x4a1599; // return address inside the ms clock 0x4a1590 (push rbp; mov rbp,rsp; call)
constexpr u64 kSeedRet = 0x505b12;    // return address of the ms-clock call at 0x505b0d (random seed)
constexpr u64 kTsc0 = 0x825538;       // CRI's TSC base (set at its init)
constexpr u64 kFreq = 0x825540;       // CRI's TSC frequency

// jmp rel32 (to 0x53a2d0); 11-byte nop
constexpr std::array<u8, 16> kTscBytes = {0xe9, 0x2b, 0x76, 0x09, 0x00, 0x66, 0x66, 0x2e,
                                          0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00};
// push rbp; mov rbp,rsp; push r15; push r14; push rbx; push rax; mov r15,rdi
constexpr std::array<u8, 13> kWaitPrologue = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41,
                                              0x56, 0x53, 0x50, 0x49, 0x89, 0xff};

using WaitFn = void(PS4_SYSV_ABI*)(u64);

u64 g_base = 0;
WaitFn g_wait_original = nullptr;
std::atomic<bool> g_installed{false};
bool g_tried = false;

u64 ReadGuest(u64 off) {
    return *reinterpret_cast<const volatile u64*>(g_base + off);
}

bool Engaged() {
    return AudioGate::On() && AudioGate::Global().Engaged();
}

bool FrameTicks(u64& out) {
    if (!Engaged()) {
        return false;
    }
    const u64 freq = ReadGuest(kFreq);
    if (freq == 0) {
        return false; // CRI not initialised yet
    }
    out = TicksFor(ReadGuest(kTsc0), freq, FrameUs(AudioGate::Global().Units()));
    return true;
}

void NoteSeed(u64 ticks, bool det) {
    const u64 freq = ReadGuest(kFreq);
    if (freq == 0) {
        return;
    }
    const u32 seed = static_cast<u32>(CriMs(ticks, ReadGuest(kTsc0), freq));
    Stats& st = GlobalStats();
    const u64 n = st.seeds.fetch_add(1, std::memory_order_relaxed) + 1;
    u64 h = st.seed_hash.load(std::memory_order_relaxed);
    while (!st.seed_hash.compare_exchange_weak(h, (h ^ seed) * 0x100000001b3ull + n, std::memory_order_relaxed)) {
    }
    if (n <= 32 || n % 64 == 0) {
        LOG_INFO(Lib_Pad, "jstars cri: random seed #{} = {} ({} clock, {} game frames released)", n, seed,
                 det ? "frame" : "real", AudioGate::Global().Units());
    }
}

PS4_SYSV_ABI u64 TscHook() {
    u64 t = 0;
    const bool det = FrameTicks(t);
    if (det) {
        GlobalStats().det_reads.fetch_add(1, std::memory_order_relaxed);
    } else {
        t = Libraries::Kernel::sceKernelReadTsc();
        GlobalStats().real_reads.fetch_add(1, std::memory_order_relaxed);
    }
#ifdef _WIN32
    // Entered by a jump from the patched wrapper: [rsp] = our caller's return address. From the ms clock that is
    // 0x4a1599, and above it sit the clock's saved rbp and its own return address.
    const u64* ra = static_cast<const u64*>(_AddressOfReturnAddress());
    if (ra[0] == g_base + kMsClockRet && ra[2] == g_base + kSeedRet) {
        NoteSeed(t, det);
    }
#endif
    return t;
}

PS4_SYSV_ABI void ServerWaitHook(u64 manager) {
    if (!Engaged() || !LoadSync::HooksOn()) {
        GlobalStats().real_waits.fetch_add(1, std::memory_order_relaxed);
        g_wait_original(manager);
        return;
    }
    // Same bookkeeping as a ticker sleep in time.cpp: the pass that ran before this wait is finished.
    LoadSync::HookWaitBegin(true);
    const u64 token = LoadSync::HookTickerSleepBegin();
    if (token == 0) {
        LoadSync::HookWaitEnd(true);
        GlobalStats().real_waits.fetch_add(1, std::memory_order_relaxed);
        g_wait_original(manager);
        return;
    }
    const auto start = std::chrono::steady_clock::now();
    bool held = false, kicked = false;
    for (;;) {
        if (LoadSync::HookTickerKicked(token)) {
            kicked = true;
            break;
        }
        if (AudioGate::Global().HoldTicker(held)) {
            held = true;
        } else if (std::chrono::steady_clock::now() - start >= std::chrono::microseconds(16667)) {
            break; // valve: the main thread is stuck outside a boundary; one pass per 60 Hz period as the game does
        }
        Common::AccurateSleep(std::chrono::microseconds(500), nullptr, false);
    }
    LoadSync::HookWaitEnd(true);
    (kicked ? GlobalStats().kicked_waits : GlobalStats().valve_waits).fetch_add(1, std::memory_order_relaxed);
}

void PutAbsJump(u8* at, u64 target) {
    at[0] = 0x48; // mov rax, imm64
    at[1] = 0xB8;
    std::memcpy(at + 2, &target, 8);
    at[10] = 0xFF; // jmp rax
    at[11] = 0xE0;
}

#ifdef _WIN32
bool Patch(u8* at, u64 target) {
    DWORD old = 0;
    if (!VirtualProtect(at, 12, PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    std::array<u8, 12> patch{};
    PutAbsJump(patch.data(), target);
    std::memcpy(at, patch.data(), patch.size());
    DWORD ignored = 0;
    VirtualProtect(at, 12, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), at, 12);
    return true;
}
#endif

} // namespace

bool On() {
    static const bool on = ParseOn(std::getenv("JSTARS_NETPLAY"), std::getenv("JSTARS_NETPLAY_DET_CRI"));
    return on;
}

bool Installed() {
    return g_installed.load(std::memory_order_acquire);
}

Stats& GlobalStats() {
    static Stats s;
    return s;
}

void Install() {
    if (g_tried || !On()) {
        return;
    }
    g_tried = true;
#ifdef _WIN32
    if (!Resim::Rewind::ModuleBase("eboot", &g_base)) {
        LOG_WARNING(Lib_Pad, "jstars cri: no eboot base; CRI frame clock off");
        return;
    }
    u8* tsc = reinterpret_cast<u8*>(g_base + kTscWrap);
    u8* wait = reinterpret_cast<u8*>(g_base + kServerWait);
    if (std::memcmp(tsc, kTscBytes.data(), kTscBytes.size()) != 0 ||
        std::memcmp(wait, kWaitPrologue.data(), kWaitPrologue.size()) != 0) {
        LOG_WARNING(Lib_Pad, "jstars cri: CRI's clock / server wait not where v1.02 has them; CRI frame clock off");
        return;
    }
    u8* tramp = static_cast<u8*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (tramp == nullptr) {
        LOG_WARNING(Lib_Pad, "jstars cri: no trampoline memory; CRI frame clock off");
        return;
    }
    std::memcpy(tramp, kWaitPrologue.data(), kWaitPrologue.size());
    PutAbsJump(tramp + kWaitPrologue.size(), reinterpret_cast<u64>(wait + kWaitPrologue.size()));
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    g_wait_original = reinterpret_cast<WaitFn>(tramp);
    if (!Patch(wait, reinterpret_cast<u64>(&ServerWaitHook))) {
        LOG_WARNING(Lib_Pad, "jstars cri: cannot write the game's code; CRI frame clock off");
        return;
    }
    if (!Patch(tsc, reinterpret_cast<u64>(&TscHook))) {
        LOG_WARNING(Lib_Pad, "jstars cri: cannot patch CRI's clock (server wait hooked; it passes through)");
        return;
    }
    g_installed.store(true, std::memory_order_release);
    LOG_INFO(Lib_Pad,
             "jstars cri: CRI server on the frame clock (JSTARS_NETPLAY_DET_CRI=1): CRI's TSC is {} us + {} us per "
             "released game frame while frame-paced audio is engaged, and its server runs one pass per boundary "
             "kick{}",
             kBaseUs, kStepUs,
             AudioGate::On() ? "" : "; frame-paced audio is OFF (JSTARS_NETPLAY_DET_AUDIO=1), so it never engages");
#else
    LOG_WARNING(Lib_Pad, "jstars cri: hook not built on this platform; CRI frame clock off");
#endif
}

void LogStats() {
    if (!Installed()) {
        return;
    }
    const Stats& st = GlobalStats();
    LOG_INFO(Lib_Pad,
             "jstars cri: {} TSC reads from the frame clock, {} real; server waits: {} ended by a boundary kick, {} "
             "by the valve timer, {} run by the game; {} random seeds (hash {:016x})",
             st.det_reads.load(), st.real_reads.load(), st.kicked_waits.load(), st.valve_waits.load(),
             st.real_waits.load(), st.seeds.load(), st.seed_hash.load());
}

} // namespace JStars::Net::CriClock
