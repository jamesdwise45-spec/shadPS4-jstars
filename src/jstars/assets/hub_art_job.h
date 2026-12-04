// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>

// Prepares the online hub's art folder from the player's game copy on a worker thread, so the
// game never waits for it. Runs at most once per session: when the hub first needs its art and
// the folder is missing or was written by an older reader (manifest.json "extractor" /
// "layout_hash"). A folder named by JSTARS_ART_DIR is only filled when it has no manifest; it is
// never overwritten. The game folder is JSTARS_GAME_DIR if set, else the running game's /app0.
namespace JStars::Assets::HubArtJob {

/// Call before reading the art folder. Starts the build if needed (first call only) and returns
/// true while it runs; the caller should show its fallback and not read the folder meanwhile.
bool StartIfNeeded(const std::filesystem::path& art_dir, bool dir_from_env);
/// True once after a started build finished (successfully or not): reload the folder.
bool TakeFinished();

} // namespace JStars::Assets::HubArtJob
