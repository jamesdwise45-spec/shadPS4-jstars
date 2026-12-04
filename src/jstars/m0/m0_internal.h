// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

#include "common/types.h"

namespace JStars::M0 {

struct ThreadInfo {
    u32 host_tid;
    std::string name;
    u64 stack_addr;
    u64 stack_size;
};

/// Snapshot of the registered threads (for dump indexes).
std::vector<ThreadInfo> ThreadList();

/// Pages per tracked range, filled by the memory walker.
struct GuestRange {
    VAddr start;
    VAddr end;
    u32 prot;
    bool gpu;
    bool stack = false; // a thread stack mapping (GrowsDown), live or kept for reuse after its thread exited
    std::string type;
    std::string name;
};

/// Every writable guest mapping, in address order.
std::vector<GuestRange> WritableRanges();

/// Copies guest memory without faulting: through the backing alias where there is one,
/// directly for private host memory that is readable, zeros otherwise.
/// Addresses outside the guest address space (stale or garbage pointers) read as zeros.
void ReadGuest(VAddr addr, u8* dst, u64 size);

/// True when all of [addr, addr + size) lies inside one of the regions the emulator reserved for the
/// guest (vm_map's usable regions, not their bounding box) and below the backing page table's 40-bit
/// limit (guest_space.h). Says nothing about whether it is mapped now. Readers of guest pointer
/// chains use it so a stale pointer never reads host memory (which differs between the two netplay
/// copies) or indexes past the backing page table.
bool InGuestSpace(VAddr addr, u64 size);

/// Reads that ReadGuest answered with zeros because the address was outside the guest space (total),
/// and host-view copies that faulted (SafeCopy). Both reported in the resim stats.
u64 OutsideReads();
u64 CopyFaults();
/// Logs the next few outside reads again (called at each fight boundary).
void ResetOutsideLog();

/// The fight's timer/RNG owner object, found and validated by FightRoot::Find (fight_root.h) on the
/// current guest memory; false when no candidate carries the timer and RNG vtables (no fight).
/// Every change is logged ("fight clock owner ...").
bool FightOwner(VAddr* owner);
/// Diagnostic for a fight whose owner is not found (fight_root.h Explore): logs where any valid owner hangs off the
/// scene object, the battle object and the documented path's nodes, or that none does. Logging only.
void LogFightOwnerSearch(u64 boundary);

namespace Dump {

bool Enabled();
/// Writes a full dump named `name` now (main thread, at a boundary).
void Full(const std::string& name, u64 frame, s64 script_frame);
/// Arms a per-frame window that starts at the next boundary.
void WindowArm(const std::string& name);
/// Runs one window step if a window is active. Called at every boundary.
void WindowStep(u64 frame, s64 script_frame);

} // namespace Dump

} // namespace JStars::M0
