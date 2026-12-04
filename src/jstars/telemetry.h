// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

// Per-frame performance telemetry for tests. Off unless JSTARS_PERF_FILE names a CSV file;
// every hook is a single relaxed check when off.
//
// One row per presented game frame:
//   frame, vblank, submit_ms, present_ms, interval_ms, submit_to_present_ms, missed_slots,
//   shader_compiles, pad_reads, pad_to_present_ms, gpu_done_ms, slot_ms, present_cpu_ms, early, hold_ms
// Times are milliseconds since the first frame (steady clock). present_ms is the host present (vkQueuePresent
// returned); slot_ms is when the guest saw the flip complete (the emulated flip slot: == present_ms on the stock path,
// after it with JSTARS_LOWLAT_EARLY); gpu_done_ms is when the frame's GPU work finished (-1 when not measured);
// present_cpu_ms is how long the host Present call took; early is 1 for a frame presented before its slot; hold_ms is
// how long early-present pacing held the frame after its GPU work (-1 for frames that were not early).
// Rows are written in flip order once both the present and the slot happened (jstars/gfx/lowlat.h StageLog).
namespace JStars::Telemetry {

bool Enabled();

/// Game handed flip `seq` (1, 2, ... in driver order) to video out (sceVideoOutSubmitFlip or an EOP flip). Not for
/// resim re-run frames. This and OnFramePresented also feed the latency probe (jstars/latency_probe.h), which has its
/// own switch.
void OnFlipSubmitted(u64 seq);
/// A flip slot came due but the game had no frame ready (the previous frame is shown again).
void OnMissedSlot();
/// The GPU work of flip `seq` finished (measured by the video out present worker; any thread).
void OnGpuDone(u64 seq);
/// Flip `seq` was presented on the host (vkQueuePresent returned; Present took `present_cpu_ms`). vblank is the
/// emulated vblank counter; early: before its flip slot (JSTARS_LOWLAT_EARLY); hold_ms: how long early-present pacing
/// held it (-1: not an early frame). Called in flip order.
void OnFramePresented(u64 seq, u64 vblank, bool early, double present_cpu_ms, double hold_ms = -1);
/// The guest saw flip `seq` complete (its emulated flip slot).
void OnFlipSlot(u64 seq);
/// A shader or pipeline had to be compiled (stall risk).
void OnShaderCompile();
/// The game read the pad.
void OnPadRead();
/// A test marker fired; written as "# mark <name> <next frame>" so reports can split by section.
void OnMark(const char* name);

} // namespace JStars::Telemetry
