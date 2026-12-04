// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Core::Loader {
class SymbolsResolver;
}

// In-game synctest: proves that the saved fight state is complete and the game is deterministic.
// Off unless JSTARS_SYNCTEST is set (turns on the frame clock), e.g.
//   JSTARS_SYNCTEST=every=90,depth=8,start=600
//   JSTARS_FIGHTSTATE=<fightstate json or text region list>
// Every `every` frames (from frame `start`) it saves the regions at the frame boundary, lets the
// game play `depth` frames while recording every pad read and each frame's region hashes, then
// rewinds to the saved frame (memory + the main thread's registers at the pad-read call) and lets
// the game play the same frames again with the recorded pad data. Each re-played frame's hashes
// must equal the first pass; the first mismatch is logged with the frame and region names.
namespace JStars::Resim {

bool Enabled();

/// Registers the pad-read import through the boundary thunk (replaces the plain registration).
void RegisterPadRead(Core::Loader::SymbolsResolver* sym, void* pad_read_fn);

/// Called by scePadRead on a frame-boundary read (main thread, first read after a flip).
void NoteBoundary();

} // namespace JStars::Resim
