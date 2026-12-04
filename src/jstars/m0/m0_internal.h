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
    std::string type;
    std::string name;
};

/// Every writable guest mapping, in address order.
std::vector<GuestRange> WritableRanges();

/// Copies guest memory without faulting: through the backing alias where there is one,
/// directly for private host memory that is readable, zeros otherwise.
void ReadGuest(VAddr addr, u8* dst, u64 size);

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
