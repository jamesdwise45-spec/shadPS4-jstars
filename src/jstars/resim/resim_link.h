// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "jstars/resim/synctest_glue.h"

namespace Core::Loader {
class SymbolsResolver;
}

// Netplay in resim mode (JSTARS_NETPLAY=host|join:... with JSTARS_NETPLAY_WINDOW=N > 0, and
// JSTARS_FIGHTSTATE naming the fight-state region list): the pad read goes through the boundary
// thunk, and at every frame boundary the resim driver runs the session's requests (save, rewind
// and re-run, checksum) before the game continues. Off by default; the synctest
// (JSTARS_SYNCTEST) takes precedence when both are set.
namespace JStars::Resim::Link {

/// True when netplay is on with a prediction window > 0 and the synctest is off, or run-ahead is on.
bool Enabled();

/// Offline run-ahead (JSTARS_RUNAHEAD=N > 0, Enhanced mode, no netplay, no synctest; run_ahead.h): the pad read goes
/// through the boundary thunk and, during fights, every displayed frame is computed N frames ahead. Read once.
/// Also turns on the guest arbiter (page_manager.cpp) for the GPU-mapped journal and the dirty-page hint.
bool RunAheadEnabled();

/// Run-ahead is on and RunAhead::WantRedZone (JSTARS_RUNAHEAD_REDZONE=1, or unset with the dirty-page hint on): the
/// emulator turns on Windows guest red-zone patching before the eboot loads (RunAhead::RedZoneWhy()). Base and
/// run-ahead off: false (stock).
bool RunAheadWantsRedZonePatching();

/// JSTARS_NETPLAY_RESIM_DIRTY=1 (the dirty-page hint, netplay resim and run-ahead). Read once.
bool DirtyHintRequested();

/// The dirty-page hint is requested (and JSTARS_RUNAHEAD_REDZONE is not 0 with run-ahead on): the emulator turns on
/// Windows guest red-zone patching before the eboot loads. The hint write-protects CPU pages, so any guest thread
/// takes write faults, and a Windows exception frame lands in the red zone of the leaf function that faulted. Without
/// the patching the hint stays off (resim_link Configure).
bool DirtyHintWantsRedZonePatching();

/// Registers the pad-read imports through the boundary thunk with the netplay hook (replaces the
/// plain registrations; call instead of LIB_FUNCTION for scePadRead / ReadState / ReadStateExt).
void RegisterPadRead(Core::Loader::SymbolsResolver* sym, const PadReadFns& fns);
/// Old form: scePadRead only.
void RegisterPadRead(Core::Loader::SymbolsResolver* sym, void* pad_read_fn);

} // namespace JStars::Resim::Link
