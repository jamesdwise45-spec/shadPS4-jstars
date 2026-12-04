// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "jstars/snapshot/boundary.h"

namespace Core::Loader {
class SymbolsResolver;
}

// In-game synctest: proves that the saved fight state is complete and the game is deterministic.
// Off unless JSTARS_SYNCTEST is set (turns on the frame clock), e.g.
//   JSTARS_SYNCTEST=every=90,depth=8,start=600
//   JSTARS_FIGHTSTATE=<fightstate json or text region list>
// Every `every` frames (from frame `start`) it saves the regions at the frame boundary, lets the
// game play `depth` frames while recording every pad read and each frame's region hashes, then
// rewinds to the saved frame (memory + the main thread's registers at the pad-read call) and lets
// the game play the same frames again with the recorded pad data. Each re-played frame's hashes
// must equal the first pass; the first mismatch is logged with the frame and region names.
//
// The region list is resolved at the first window's save frame, at a frame boundary on the main
// thread (run-time kinds: see synctest_regions.h - eboot_data, chain:<expr>, all_cpu_writable,
// require_nonzero:<expr>...). If a required chain does not resolve yet (the fight has not
// started) the window is skipped and the next one tries again.
// Parking (quiesce=1, the default): at every save and at the rewind the other guest threads are
// parked first (park.h, quiescence.h): the boundary closes the gate, every registered thread must
// be blocked in an HLE wait within parkms=<ms> (default 50), and a thread that wakes is held inside
// its wait function until the copy is done. A thread that does not park in time refuses that
// window and is named with where it runs. At a window start the save waits until the parked threads
// sit still (same sites twice, 1 ms apart). The rewind needs every thread parked at the same call
// site and stack depth as at the window start (their stacks and registers are not rewound; it
// retries every 1 ms within parkms while threads finish their work),
// and no kernel object created or destroyed and no mapping changed during the window.
// stackcheck=0|1|2: compare each parked thread's stack above its wait at the rewind with the
// window start (0 off, 1 log differences, the default, 2 refuse the rewind on a difference,
// 3 save the guest part of each parked stack at the window start and put it back at the rewind).
// dettime=1: the main thread's process time and TSC come from the frame clock (det_time.h), and the
// clock is put back with the memory at the rewind, so the replay reads the same times.
// More options: chunk=<bytes> (engine chunk size), detail=0 (no per-4 KiB first-pass digests;
// with them on, a mismatch also logs the region offset, guest address and both values of the
// first differing 8-byte word of up to four differing blocks).
// gpu=1: also rewind the GPU-mapped CPU-writable memory the region walk leaves out (the game keeps
// fight lists there): copy-on-first-write from each window start through the GPU page manager's
// shared protection arbiter (snapshot/gpu_cow.h); the rewind waits for the GPU queues to drain
// (gpuidle=<ms>, default 200) and puts back the pre-images of the pages written since. Pages the
// GPU command processor wrote first are kept unless gpuw=1. gpumax=<MiB> (default 1024) bounds
// the pre-image store; a window that needs more is not rewound.
namespace JStars::Resim {

bool Enabled();

/// The pad-read imports that go through the boundary thunk (HLE functions, SysV ABI). The game
/// (CUSA01593) imports scePadReadState only; scePadRead and scePadReadStateExt are covered too.
/// A null entry is left to the caller's plain registration.
struct PadReadFns {
    void* read = nullptr;           // scePadRead (q1cHNfGycLI): handle, data, num -> count
    void* read_state = nullptr;     // scePadReadState (YndgXqQVV7c): handle, data -> OK
    void* read_state_ext = nullptr; // scePadReadStateExt (5Wf4q349s+Q): handle, data -> OK
};

/// Links every non-null function of `fns` as its import through its own boundary thunk entry
/// (entry 0 = scePadRead, 1 = scePadReadState, 2 = scePadReadStateExt) and installs `hook`.
/// Used by the synctest and the resim link; returns the number of imports linked.
int RegisterPadImports(Core::Loader::SymbolsResolver* sym, const PadReadFns& fns,
                       Snapshot::BoundaryHook hook, void* user);

/// Registers the pad-read imports through the boundary thunk (replaces the plain registrations).
void RegisterPadRead(Core::Loader::SymbolsResolver* sym, const PadReadFns& fns);
/// Old form: scePadRead only.
void RegisterPadRead(Core::Loader::SymbolsResolver* sym, void* pad_read_fn);

/// Called by scePadRead on a frame-boundary read (main thread, first read after a flip).
void NoteBoundary();

} // namespace JStars::Resim
