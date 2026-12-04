// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

// Per-frame performance telemetry for tests. Off unless JSTARS_PERF_FILE names a CSV file;
// every hook is a single relaxed check when off.
//
// One row per presented game frame:
//   frame, vblank, submit_ms, present_ms, interval_ms, submit_to_present_ms, missed_slots,
//   shader_compiles, pad_reads, pad_to_present_ms
// Times are milliseconds since the first frame (steady clock).
namespace JStars::Telemetry {

bool Enabled();

/// Game handed a frame to video out (sceVideoOutSubmitFlip or an EOP flip). Not for resim re-run frames.
/// This and OnFramePresented also feed the latency probe (jstars/latency_probe.h), which has its own switch.
void OnFlipSubmitted();
/// A flip slot came due but the game had no frame ready (the previous frame is shown again).
void OnMissedSlot();
/// A game frame was presented. vblank is the emulated vblank counter.
void OnFramePresented(u64 vblank);
/// A shader or pipeline had to be compiled (stall risk).
void OnShaderCompile();
/// The game read the pad.
void OnPadRead();
/// A test marker fired; written as "# mark <name> <next frame>" so reports can split by section.
void OnMark(const char* name);

} // namespace JStars::Telemetry
