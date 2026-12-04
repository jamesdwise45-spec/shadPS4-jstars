// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// cri_clock.h -- the CRI server on the netplay frame clock (CRI_VOICE_END_ANALYSIS.md fix A). Pure and fmt-free; the
// eboot hooks are in src/jstars/cri_clock_hook.cpp.
//
// Why: in pair 094318/094325 a game-issued Stop (frame 11248 on both PCs) became STOP on frame 11312 on one PC and
// 11313 on the other. CRI times the Stop's fade-out (500 ms) and end delay (500 ms) with milliseconds from
// sceKernelReadTsc, read on the CRI Server Manager thread, so the end landed wherever 1000 real milliseconds fell.
// With JSTARS_NETPLAY_DET_CRI=1 (off by default) and the audio gate engaged:
//   (1) CRI's TSC wrapper (eboot .text+0x4a2ca0, the library's only sceKernelReadTsc caller: its millisecond clock,
//       its AtomEx microsecond timer, the Server Manager's wait math) returns a frame clock that is the same on every
//       thread and constant within a frame:
//           ticks(u) = tsc0 + ceil((kBaseUs + u x kStepUs) x freq / 1e6)
//       u = game frames the audio gate has released (a rewind puts it back), tsc0 / freq = CRI's own base and
//       frequency (read from its globals). The ceil makes CRI's floor((ticks - tsc0) x 1000 / freq) exactly
//       kBaseUs/1000 + floor(u x kStepUs / 1000) ms on every PC whatever the TSC frequency, so both PCs agree on
//       every millisecond value, the random seeds CRI takes from it included. kStepUs is one 30 Hz frame rounded
//       up, so the AtomEx timer's step always reaches its 33 333 us clamp. kBaseUs (1 h) is above any real time
//       before the first netplay frame, so the switch to the frame clock is a step forward (clamped by CRI).
//   (2) The Server Manager's timed wait (.text+0x4a0e40) ends only when a boundary kicks it (one server pass per
//       kick: the audio step's before / after passes and the load gate's), instead of on its own 17 ms timer. Valve:
//       when the main thread has been outside a boundary for the audio gate's ticker_hold_us, it waits ~17 ms as
//       before (counted).
// Not engaged (before the first netplay frame, DET_AUDIO=0, after the match): CRI reads the real clock.
#pragma once

#include <atomic>
#include <cstdint>

namespace JStars::Net::CriClock {

inline constexpr uint64_t kBaseUs = 3'600'000'000ull; // 1 h
inline constexpr uint64_t kStepUs = 33'334;           // one 30 Hz frame, rounded up

// Pure parse (nullptr = unset): on only with `netplay` set (not "0") and `det_cri` starting with '1'.
bool ParseOn(const char* netplay, const char* det_cri);

// Frame clock in microseconds after `units` released game frames.
uint64_t FrameUs(uint64_t units);
// TSC ticks for `us` after CRI's base `tsc0` (rounded up, see above). freq > 0.
uint64_t TicksFor(uint64_t tsc0, uint64_t freq, uint64_t us);
// CRI's millisecond clock (.text+0x4a1590): (ticks - tsc0) x 1000 / freq, truncated to 32 bits by its callers.
uint64_t CriMs(uint64_t ticks, uint64_t tsc0, uint64_t freq);
// CRI's AtomEx timer step (.text+0x4c3c80): (ticks - last) x 1e6 / freq, before its clamp.
uint64_t CriUsStep(uint64_t ticks, uint64_t last, uint64_t freq);

struct Stats {
    std::atomic<uint64_t> det_reads{0};   // TSC reads answered from the frame clock
    std::atomic<uint64_t> real_reads{0};  // ... from the real clock (not engaged)
    std::atomic<uint64_t> kicked_waits{0}; // server waits ended by a boundary kick
    std::atomic<uint64_t> valve_waits{0};  // ... by the timer (main thread outside a boundary too long)
    std::atomic<uint64_t> real_waits{0};   // waits run by the game's own code (not engaged)
    std::atomic<uint64_t> seeds{0};        // random seeds CRI took from its millisecond clock
    std::atomic<uint64_t> seed_hash{0};    // order-sensitive hash of those seeds (compare between the PCs)
};

// ---- emulator glue (cri_clock_hook.cpp)

// JSTARS_NETPLAY set and JSTARS_NETPLAY_DET_CRI=1.
bool On();
// Patches the two eboot functions (once; checks their bytes first, stays off on any mismatch).
void Install();
bool Installed();
Stats& GlobalStats();
void LogStats();

} // namespace JStars::Net::CriClock
