// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>
#include "common/types.h"
#include "jstars/snapshot/gpu_cow.h"

// Diagnostics for the mid-match hang (Game:Main spinning in the attachment walk at eboot+0x6efa0 on
// a list a rewind left cyclic). Two checks, both on unless JSTARS_HANG_DIAG=0:
//  1. Page hashes of a watch window of GPU-mapped memory (JSTARS_HANG_WATCH=lo-hi, default the
//     fight heap 0x20e000000-0x214000000), taken through the backing alias (no faults):
//     - at every save, a page that changed since the last save (or rewind) although the journal
//       has no pre-image of it and no backing write was noted is memory the rewind cannot put
//       back ("unjournaled change");
//     - right after every rewind, a page that differs from its hash at the saved frame is memory
//       the rewind did not put back ("not restored"), split by why: a GPU-thread page the restore
//       skips on purpose, a noted backing write, a page that was restored from a pre-image but
//       still differs, or nothing known.
//  2. Describe(addr) for the stall watch: which saved set covers an address (CPU region, journal,
//     neither) and what the checks above saw of its page.
namespace JStars::Resim::HangDiag {

bool Enabled();

/// The resim session was configured: CPU regions (name, start, size) and the journaled ranges.
struct CpuRegion {
    std::string name;
    u64 start;
    u64 size;
};
void Configure(std::vector<CpuRegion> cpu, const std::vector<Snapshot::CowJournal::Range>& gpu,
               Snapshot::CowJournal* journal);

/// Frame `frame` is being saved (threads parked), BEFORE the journal starts its epoch. `oldest`:
/// the oldest frame still kept (kNoFrame-like ~0 when none).
void OnSave(u64 frame, u64 oldest);
/// A rewind to `frame`: before the journal restores (captures what it will put back) ...
void BeforeRestore(u64 frame);
/// ... and after it (memory back at `frame`, threads still parked).
void AfterRestore(u64 frame);

/// The memory manager wrote guest memory through the backing alias (no fault). Cheap when off.
void NoteBacking(const void* addr, size_t size);

/// Write watch over the window while the boundary holds the threads (save and rewind): every
/// write by a thread other than the boundary thread and the engine helpers is recorded (thread,
/// rip, address) and logged at disarm. Arm on the boundary thread.
void WatchArm(const char* what, u64 frame);
void WatchDisarm();
/// Fault entry (page manager, write faults first). True: handled, retry the write.
bool WatchFault(uintptr_t addr, void* context, bool gpu_thread);
/// Marks the calling thread as a snapshot engine helper (exempt from the watch).
void MarkEngineHelper();

/// One line about `addr` for the stall dump.
std::string Describe(u64 addr);

/// Counters for the stats line.
std::string Stats();

} // namespace JStars::Resim::HangDiag
