// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Core::Loader {
class SymbolsResolver;
}

// Netplay in resim mode (JSTARS_NETPLAY=host|join:... with JSTARS_NETPLAY_WINDOW=N > 0, and
// JSTARS_FIGHTSTATE naming the fight-state region list): the pad read goes through the boundary
// thunk, and at every frame boundary the resim driver runs the session's requests (save, rewind
// and re-run, checksum) before the game continues. Off by default; the synctest
// (JSTARS_SYNCTEST) takes precedence when both are set.
namespace JStars::Resim::Link {

/// True when netplay is on with a prediction window > 0 and the synctest is off.
bool Enabled();

/// Registers the pad-read import through the boundary thunk with the netplay hook (replaces the
/// plain registration; call instead of LIB_FUNCTION for scePadRead).
void RegisterPadRead(Core::Loader::SymbolsResolver* sym, void* pad_read_fn);

} // namespace JStars::Resim::Link
