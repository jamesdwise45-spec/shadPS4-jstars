// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

// Gameplay frame clock for netplay. On when JSTARS_FRAME_LOG names a CSV file, or when netplay,
// the synctest, the latency probe (JSTARS_LATENCY_PROBE) or JSTARS_FRAME_CLOCK=1 needs frame boundaries (no CSV
// then).
//
// A frame boundary is the first pad read on the game's main thread (the first thread that reads
// the pad) after a flip was submitted. Netplay will inject inputs, hash and snapshot state there.
// Under JSTARS_NETPLAY every main-thread pad read is a boundary instead (the flip comes from a
// render thread, so the flip rule depends on thread timing); JSTARS_NETPLAY_BOUNDARY=flip keeps
// the flip rule.
// One CSV row per boundary:
//   frame, wall_ms, flips, pad_reads, other_thread_reads, main_cpu_ms, flip_thread
// flips and pad_reads count events since the previous boundary; a healthy fight shows flips == 1
// on every row. main_cpu_ms is the main thread's CPU time since the previous boundary (time spent
// waiting is not CPU time, so this is the simulation cost of one frame).
namespace JStars::FrameClock {

bool Enabled();

/// A flip was submitted (any thread).
void OnFlipSubmit();
/// The game read pad `handle`. Returns true if this read is a frame boundary.
bool OnPadRead(s32 handle);
/// Boundaries seen so far (the current frame number). 0 before the first boundary.
u64 Frame();
/// Flips submitted so far (game frames shown; under netplay a frame spans more than one boundary). 0 while the clock
/// is off.
u64 Flips();
/// Writes "# mark <name> <frame>" into the frame log.
void OnMark(const char* name);

} // namespace JStars::FrameClock
