// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

// Shared types of the game-state snapshot engine (rewind-and-resimulate netplay).
// Self-contained: no fork headers, so the host tests and benches compile with nothing but this
// folder on the include path.
namespace JStars::Snapshot {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s64 = std::int64_t;

/// Frame numbers are the netcore's gameplay frame counter. kNoFrame = "none".
using Frame = s64;
constexpr Frame kNoFrame = INT64_MIN;

/// Result of every engine call. Ok == 0; everything else is a refusal with a reason the netcore
/// can log and act on (usually: skip this rewind / desync-report, never half-restore).
enum class Status : u32 {
    Ok = 0,
    NotConfigured,      // Configure() was not called or failed
    BadConfig,          // chunk size / depth / thread count out of range
    BadRegion,          // empty, overlapping or zero-sized region; exclusion outside its region
    FrameNotNewer,      // Save(F) with F <= newest saved frame (Load first to rewind)
    FrameNotSaved,      // Load(F) of a frame that is not (or no longer) in the ring
    WorkerNotParked,    // quiescence: a gameplay worker did not reach its idle wait in time
    WorkerSiteMismatch, // quiescence: a worker is parked at a different call site / rsp than at F
    WorkerRaced,        // quiescence: a worker un-parked while the copy was running
    StackMismatch,      // boundary: resume rsp differs from the current boundary rsp
    NoContext,          // boundary: no CPU context stored for that frame
    FpControlMismatch,  // boundary: MXCSR or x87 control word differs from the session's value
    SyncStateMismatch,  // host sync object (event flag, semaphore, mutex...) differs at restore
    WorkerNotSettled,   // quiescence: Save asked for settled threads (RefuseUnsettledNextSave) and they were not
};

const char* StatusName(Status s);

} // namespace JStars::Snapshot
