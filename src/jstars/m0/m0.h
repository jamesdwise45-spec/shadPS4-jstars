// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>

#include "common/types.h"

// Netplay groundwork probes (milestone M0). Everything here is off unless an environment
// variable turns it on; with none set every hook is one relaxed atomic load.
//
//   JSTARS_M0_PROBES=<dir>      per-frame counters (kernel objects, mappings, file reads, thread
//                               creation, time sources, host maths) -> <dir>/probes.csv,
//                               <dir>/files.csv, <dir>/times.csv (per thread); thread census at
//                               every frame boundary -> <dir>/census.csv; one "jstars m0:" log
//                               line every JSTARS_M0_LOG_EVERY frames (default 300).
//   JSTARS_MEMDUMP_DIR=<dir>    pad-script marks "<t> MARK <name> dump" write every writable guest
//                               mapping (non-zero 64 KiB chunks) to <dir>/<name>/ with
//                               regions.tsv and index.json, at the frame boundary on the main
//                               thread. "<t> MARK <name> window" starts a per-frame window:
//                               JSTARS_MEMDUMP_COUNT frames (default 30), one every
//                               JSTARS_MEMDUMP_EVERY boundaries (default 1); each writes the 4 KiB
//                               pages changed since the previous one plus dirty-page counts.
//   JSTARS_M0_HASH=<file>       hash listed guest ranges at every boundary -> <dir>/hash.csv
//                               (needs JSTARS_M0_PROBES for the output folder). Specs are
//                               re-resolved every frame. JSTARS_M0_RAW=1 also writes the bytes
//                               of every part up to 64 KiB to <dir>/parts.bin.
//   JSTARS_ZERO_WATCH="<addr> <type> <op> <value>"
//                               pad-script FRAMEZERO only arms; frame 0 is the frame after the
//                               first boundary where the guest value matches (see m0.cpp).
//
// All of this needs the frame clock (JSTARS_FRAME_LOG): the boundary is its boundary.
namespace JStars::M0 {

enum class Ev : u8 {
    MutexCreate,
    MutexDestroy,
    CondCreate,
    CondDestroy,
    SemaCreate,
    SemaDestroy,
    EventFlagCreate,
    EventFlagDestroy,
    EqueueCreate,
    EqueueDestroy,
    Map,
    Unmap,
    Protect,
    FileRead,
    ThreadCreate,
    // Time sources and host maths: also counted per thread (times.csv).
    TimeProcess,
    TimeTsc,
    TimeCounter,
    TimeClock,
    TimeOfDay,
    TimeRtc,
    HostMath,
    Count,
};
constexpr u32 kFirstPerThreadEv = static_cast<u32>(Ev::TimeProcess);

enum class Wait : u8 {
    None,
    Mutex,
    Cond,
    EventFlag,
    Sema,
    Equeue,
    Sleep,
    Count,
};

extern std::atomic<bool> g_probes_on;

void CountSlow(Ev ev, u64 bytes, s32 fd);
void WaitBegin(Wait kind, const char* what, Wait* prev);
void WaitEnd(Wait prev);

/// Counts one event (create/destroy/map/read...). `bytes` and `fd` only matter for file reads.
inline void Count(Ev ev, u64 bytes = 0, s32 fd = -1) {
    if (g_probes_on.load(std::memory_order_relaxed)) [[unlikely]] {
        CountSlow(ev, bytes, fd);
    }
}

/// Marks the calling thread as blocked in `kind` (on the object named `what`) for its scope.
class ScopedWait {
public:
    ScopedWait(Wait kind, const char* what) {
        if (g_probes_on.load(std::memory_order_relaxed)) [[unlikely]] {
            active = true;
            WaitBegin(kind, what, &prev);
        }
    }
    ~ScopedWait() {
        if (active) {
            WaitEnd(prev);
        }
    }
    ScopedWait(const ScopedWait&) = delete;
    ScopedWait& operator=(const ScopedWait&) = delete;

private:
    bool active = false;
    Wait prev = Wait::None;
};

/// A guest thread started (called on the new thread, before its entry point runs).
void OnThreadStart(const char* name, u64 stack_addr, u64 stack_size);

/// Called from scePadRead on a frame boundary (main thread), after the pad script ran.
void OnBoundary();

/// A pad-script mark fired with extra words ("dump", "window").
void OnScriptMark(const char* name, bool dump, bool window);

} // namespace JStars::M0
