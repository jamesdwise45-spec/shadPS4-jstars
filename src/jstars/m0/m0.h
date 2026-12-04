// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <string>

#include "common/types.h"
#include "jstars/net/load_hooks.h"
#include "jstars/resim/park.h"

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
    Count, // park.h numbers its extra park points (yield, audio) after this
};

extern std::atomic<bool> g_probes_on;
// Guest file reads so far (always counted; the pad script's "quiet" gate watches it).
extern std::atomic<u64> g_file_reads;
// Reads the guest value at `spec` (ResolveSpec syntax) as `type` (u8|u16|u32|s32|f32, or eoff: a u64 pointer as an
// offset into eboot.bin, -1 when it points elsewhere). False if the
// spec does not resolve (a null pointer on the way, unknown module).
bool ReadWatchValue(const std::string& spec, const std::string& type, double* out);

void CountSlow(Ev ev, u64 bytes, s32 fd);
void WaitBegin(Wait kind, const char* what, Wait* prev);
void WaitEnd(Wait prev);

/// Counts one event (create/destroy/map/read...). `bytes` and `fd` only matter for file reads.
inline void Count(Ev ev, u64 bytes = 0, s32 fd = -1) {
    if (ev == Ev::FileRead) {
        g_file_reads.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_probes_on.load(std::memory_order_relaxed)) [[unlikely]] {
        CountSlow(ev, bytes, fd);
    }
    if (Park::g_on.load(std::memory_order_relaxed)) [[unlikely]] {
        // The synctest's kernel-object check: a window with any of these is not rewound.
        using K = Park::KEvent;
        switch (ev) {
        case Ev::MutexCreate:
        case Ev::CondCreate:
        case Ev::SemaCreate:
        case Ev::EventFlagCreate:
        case Ev::EqueueCreate:
            Park::NoteSlow(K::ObjectCreate);
            break;
        case Ev::MutexDestroy:
        case Ev::CondDestroy:
        case Ev::SemaDestroy:
        case Ev::EventFlagDestroy:
        case Ev::EqueueDestroy:
            Park::NoteSlow(K::ObjectDestroy);
            break;
        case Ev::Map:
            Park::NoteSlow(K::Map);
            break;
        case Ev::Unmap:
            Park::NoteSlow(K::Unmap);
            break;
        case Ev::Protect:
            Park::NoteSlow(K::Protect);
            break;
        case Ev::ThreadCreate:
            Park::NoteSlow(K::ThreadCreate);
            break;
        case Ev::FileRead:
            Park::NoteSlow(K::FileRead);
            break;
        default:
            break;
        }
    }
}

#if defined(__clang__) || defined(__GNUC__)
#define JSTARS_M0_INLINE __attribute__((always_inline)) inline
#define JSTARS_M0_FRAME() reinterpret_cast<u64>(__builtin_frame_address(0))
#else
#define JSTARS_M0_INLINE inline
#define JSTARS_M0_FRAME() u64{0}
#endif

/// Marks the calling thread as blocked in `kind` (on the object named `what`) for its scope.
/// Also tells the netplay load sync (jstars/net/load_hooks.h) when that is on.
/// Synctest parking (jstars/resim/park.h): declare it at the top of the HLE wait function's body,
/// so its destructor runs after every other local is gone and every output is written; with
/// parking on the thread is parked for this scope and the destructor holds it while the frame
/// boundary copies memory. out0/len0, out1/len1: guest memory the function writes after the wait
/// returns (its outputs; a wake-up during the copy only races the copy there).
class ScopedWait {
public:
    JSTARS_M0_INLINE ScopedWait(Wait kind, const char* what, u64 out0 = 0, u64 len0 = 0,
                                u64 out1 = 0, u64 len1 = 0) {
        if (g_probes_on.load(std::memory_order_relaxed)) [[unlikely]] {
            active = true;
            WaitBegin(kind, what, &prev);
        }
        if (Park::g_on.load(std::memory_order_relaxed)) [[unlikely]] {
            // Always inlined: the frame address is the wait function's own frame.
            parked = Park::EnterSlow(static_cast<u8>(kind), what, JSTARS_M0_FRAME(), out0, len0,
                                     out1, len1);
        }
        if (Net::LoadSync::HooksOn()) [[unlikely]] {
            load = true;
            sleep = kind == Wait::Sleep;
            Net::LoadSync::HookWaitBegin(sleep);
        }
    }
    ~ScopedWait() {
        if (parked) {
            Park::LeaveSlow(); // blocks here while the boundary holds the gate closed
        }
        if (load) {
            Net::LoadSync::HookWaitEnd(sleep);
        }
        if (active) {
            WaitEnd(prev);
        }
    }
    ScopedWait(const ScopedWait&) = delete;
    ScopedWait& operator=(const ScopedWait&) = delete;

private:
    bool active = false;
    bool parked = false;
    bool load = false;
    bool sleep = false;
    Wait prev = Wait::None;
};

/// A guest thread started (called on the new thread, before its entry point runs).
void OnThreadStart(const char* name, u64 stack_addr, u64 stack_size);

/// Called from scePadRead on a frame boundary (main thread), after the pad script ran.
void OnBoundary();

/// A pad-script mark fired with extra words ("dump", "window").
void OnScriptMark(const char* name, bool dump, bool window);

} // namespace JStars::M0
