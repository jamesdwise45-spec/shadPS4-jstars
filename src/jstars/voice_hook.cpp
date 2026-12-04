// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Emulator glue for voice_agree.h: an entry hook on the game's criAtomExPlayer_GetStatus.
//
// The function (eboot .text+0x4b40e0, v1.02) begins with a 12-byte prologue that has no
// rip-relative operand. It is replaced by `mov rax, <hook>; jmp rax`; the hook calls the original
// through a trampoline (the 12 bytes, then a jump to +12) and gives the game Voice::Agree's answer.
// The bytes are checked before patching; anything else (another game version) leaves the hook off.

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
#include "jstars/net/voice_agree.h"
#include "jstars/resim/rewind_common.h"

namespace JStars::Net::Voice {

namespace {

constexpr u64 kGetStatus = 0x4b40e0; // .text offset from the eboot base
// push rbp; mov rbp,rsp; push rbx; push rax; mov rbx,rdi; test rbx,rbx
constexpr std::array<u8, 12> kPrologue = {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50,
                                          0x48, 0x89, 0xfb, 0x48, 0x85, 0xdb};

using GetStatusFn = u32(PS4_SYSV_ABI*)(u64);

Agree& Global() {
    static Agree a;
    return a;
}

GetStatusFn g_original = nullptr;
std::atomic<bool> g_installed{false};
bool g_tried = false;

PS4_SYSV_ABI u32 GetStatusHook(u64 player) {
    const u32 real = g_original(player);
    if (player == 0) {
        return real;
    }
    return Global().OnStatus(player, real);
}

void PutAbsJump(u8* at, u64 target) {
    at[0] = 0x48; // mov rax, imm64
    at[1] = 0xB8;
    std::memcpy(at + 2, &target, 8);
    at[10] = 0xFF; // jmp rax
    at[11] = 0xE0;
}

} // namespace

bool On() {
    static const bool on = ParseOn(std::getenv("JSTARS_NETPLAY"), std::getenv("JSTARS_NETPLAY_DET_VOICE"));
    return on;
}

void Install() {
    if (g_tried || !On()) {
        return;
    }
    g_tried = true;
#ifdef _WIN32
    u64 base = 0;
    if (!Resim::Rewind::ModuleBase("eboot", &base)) {
        LOG_WARNING(Lib_Pad, "jstars voice: no eboot base; voice-line agreement off");
        return;
    }
    u8* fn = reinterpret_cast<u8*>(base + kGetStatus);
    if (std::memcmp(fn, kPrologue.data(), kPrologue.size()) != 0) {
        LOG_WARNING(Lib_Pad, "jstars voice: criAtomExPlayer_GetStatus not where v1.02 has it; voice-line "
                             "agreement off");
        return;
    }
    u8* tramp = static_cast<u8*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (tramp == nullptr) {
        LOG_WARNING(Lib_Pad, "jstars voice: no trampoline memory; voice-line agreement off");
        return;
    }
    std::memcpy(tramp, kPrologue.data(), kPrologue.size());
    PutAbsJump(tramp + kPrologue.size(), reinterpret_cast<u64>(fn + kPrologue.size()));
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);
    g_original = reinterpret_cast<GetStatusFn>(tramp);
    DWORD old = 0;
    if (!VirtualProtect(fn, kPrologue.size(), PAGE_EXECUTE_READWRITE, &old)) {
        LOG_WARNING(Lib_Pad, "jstars voice: cannot write the game's code; voice-line agreement off");
        return;
    }
    std::array<u8, 12> patch{};
    PutAbsJump(patch.data(), reinterpret_cast<u64>(&GetStatusHook));
    std::memcpy(fn, patch.data(), patch.size());
    DWORD ignored = 0;
    VirtualProtect(fn, kPrologue.size(), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), fn, kPrologue.size());
    g_installed.store(true, std::memory_order_release);
    LOG_INFO(Lib_Pad,
             "jstars voice: voice-line ends are agreed between the PCs before the game sees them "
             "(JSTARS_NETPLAY_DET_VOICE=0 turns it off)");
#else
    LOG_WARNING(Lib_Pad, "jstars voice: hook not built on this platform; voice-line agreement off");
#endif
}

void OnFrame(int64_t frame, uint8_t aux0, uint8_t aux1, int me) {
    if (!g_installed.load(std::memory_order_acquire)) {
        return;
    }
    Global().OnFrame(frame, aux0, aux1, me);
}

void OnFrameUnknown(int64_t frame) {
    if (g_installed.load(std::memory_order_acquire)) {
        Global().OnFrameUnknown(frame);
    }
}

uint8_t LocalAux() {
    return g_installed.load(std::memory_order_acquire) ? Global().LocalAux() : 0;
}

Agree::Stats GetStats() {
    return g_installed.load(std::memory_order_acquire) ? Global().GetStats() : Agree::Stats{};
}

void LogStats() {
    if (!g_installed.load(std::memory_order_acquire)) {
        return;
    }
    const auto& st = Global().GetStats();
    LOG_INFO(Lib_Pad,
             "jstars voice: {} line ends seen, {} released by agreement (longest wait {} frames), {} timeouts, "
             "{} taken back (active again first), {} rewinds, {} reads answered with the previous status",
             st.ends_seen, st.ends_released, st.max_wait, st.timeouts, st.cancelled, st.rewinds, st.masked_reads);
}

} // namespace JStars::Net::Voice
