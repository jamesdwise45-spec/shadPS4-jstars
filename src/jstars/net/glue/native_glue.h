// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_glue.h -- the game side of the native Online Battle path (native_online.h; JSTARS_NETPLAY_NATIVE_ONLINE=1):
// guest reads / writes, the online battle scene, the input sink, the takeover (share pad arm words + guarded patches)
// and the per-PC ranges. Off (the default): PadRead behaves as today's two local pads and nothing else runs.
// Main thread only (the pad read boundary and the resim boundary hook).
#pragma once

#include "common/types.h"
#include "jstars/netcore/types.h"

namespace JStars::Net::NativeGlue {

bool On();

/// A linked match's first-run boundary (not a re-run): the online battle scene in or out, and on entry the slot map,
/// the sink, the per-PC ranges, the takeover and the ownership line. `local_player` = this PC's session player.
void OnBoundary(u64 frame, int local_player, int num_players);

/// Every run frame (first runs and re-runs), right after the frame's inputs are known: the sink writes the records.
void OnFrame(Netcore::Frame frame, const Netcore::InputFrame& in);

/// What pad read `read_player` returns this frame (off: session player read_player's input for reads 0 and 1).
/// False: leave the read as it is.
bool PadRead(int read_player, const Netcore::InputFrame& in, Netcore::Input8* out);

/// This PC's pad 1 input as it is sent (game_link OnPadRead, before anything reads it): rx / ry inverted per this PC's
/// camera options while the takeover is on (the game's online sender does the same); unchanged otherwise.
Netcore::Input8 SenderInput(const Netcore::Input8& in);

/// Resim saves / loads (resim_link's parked hook, other threads parked): this PC's own SaveLocal bytes.
/// CanRestore before any write of a load (false refuses the load); Save / Restore around the engine's copy.
bool SaveLocal(s32 frame);
bool CanRestoreLocal(s32 frame);
bool RestoreLocal(s32 frame);
void DiscardLocalBefore(s32 frame);
/// Bumped whenever the per-PC range set changes (a snapshot configured before it must be configured again).
u64 LocalGeneration();

/// The match ended / the game closes: takeover reverted, ranges cleared, the last ownership line.
void OnEnd();

} // namespace JStars::Net::NativeGlue
