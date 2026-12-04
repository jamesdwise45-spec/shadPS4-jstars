// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The player-facing launcher: a window in the game's own art, shown before the game starts (no
// emulator, no game memory yet). Off unless shadps4.exe gets --launcher, or JSTARS_LAUNCHER=1 is
// set and no game is named. Play starts the game as a second shadps4.exe process with the chosen
// settings and waits for it, so the launcher can keep the session files and offer a support bundle
// when the game closes unexpectedly.
namespace JStars::Launcher {

/// True when JSTARS_LAUNCHER=1.
bool EnvRequested();

/// Shows the launcher until the player quits. `argv0` is main()'s argv[0]. `lobby` (--lobby): no pages, the game
/// starts unlinked into the in-game lobby (online must be on in launcher.json). Returns main()'s exit code.
int Run(const char* argv0, bool lobby = false);

} // namespace JStars::Launcher
