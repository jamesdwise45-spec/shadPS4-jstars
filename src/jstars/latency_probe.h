// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

// Input-latency probe: press -> the first presented frame where the pressing player's fighter reacts -> present.
// Detector logic and the CSV columns: jstars/latency_probe_core.h. Test/telemetry only, off by default:
//   JSTARS_LATENCY_PROBE=<file.csv>  on, writing that file
//   JSTARS_LATENCY_PROBE=1           on, writing latency.csv next to JSTARS_FRAME_LOG (else in the working folder)
//   JSTARS_LATENCY_PROBE=0           off
//   unset                            on only when JSTARS_FRAME_LOG is set AND the pad script has "probe" steps
//                                    (Run-Test runs then get <run>\latency.csv)
//   JSTARS_LATENCY_FIGHTERS=0,3      fighter index (fight-state items tf<i>/st<i>) of player 1, player 2, ...;
//                                    default / -1: auto (first idle fighter to react, then the learned owner)
//   JSTARS_LATENCY_SIGNALS=state,jump,move   reaction triggers (anim also possible)
//   Frames are game frames (under netplay's per-read boundaries the reads of one frame count once; the
//   reads_per_frame column says how many there were); ms columns come from the clock alone.
//   JSTARS_LATENCY_BUTTONS=CROSS+SQUARE      buttons whose rising edge in the game's input starts a "seen" watch
//                                    (the other PC's presses, real pad presses); default: the script's probe buttons
// Turns on the frame clock (frame boundaries).
namespace JStars::LatencyProbe {

bool Enabled();

/// Pad script loaded (`probe_steps` steps marked "probe", their buttons OR-ed).
void OnScriptLoaded(int probe_steps, u32 probe_buttons);
/// A probe step's first active read: script pad `pad` (1-4) presses `buttons`.
void OnScriptPress(int pad, u32 buttons);
/// A frame boundary (main thread, scePadRead, before the pad script and netplay touch the data). `pad`: controller
/// index of the read (0 = pad 1, -1 unknown). Under netplay's per-read boundaries the 2P game reads pad 1 then pad 2
/// each frame; the probe counts one game frame per such run of reads.
void OnBoundary(int pad);
/// What a pad read of controller `player` (0 = pad 1) returned to the game, after netplay rewrote it.
void OnGameInput(int player, u32 buttons);
/// A game frame went to video out / reached the screen (Telemetry hooks; presented frames only).
void OnFlipSubmitted();
void OnFramePresented();

} // namespace JStars::LatencyProbe
