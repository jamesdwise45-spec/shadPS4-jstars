// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// memory_reserve.h -- the guest memory backing at start-up, when Windows refuses it (pure, header-only; the launcher
// and the emulator both include it).
//
// Why (tester host, session 20261205-002419, research ONLINE_FEEL_TB1_7A7C769.md C7): a relaunch in the same second the
// previous game ended hit ASSERT_MSG(backing_handle) in address_space.cpp: CreateFileMapping2(SEC_COMMIT, several GB)
// failed because the old process still held its commit on a 16 GB PC. A start 4 s later worked. So: try again for a
// few seconds, then end with kExitNoMemory and a plain message instead of an assert (0x80000003).
#pragma once

#include <cstdint>

namespace JStars::MemoryReserve {

/// The game's exit code when the guest memory could not be reserved (the launcher names the cause).
inline constexpr int kExitNoMemory = 0x4A530001; // 'JS' 0001
/// Tries in all and the wait between them: about 5 s.
inline constexpr int kTries = 11;
inline constexpr int kWaitMs = 500;

inline constexpr const char* kTitle = "J-Stars Victory VS+";
/// Plain words for the player (the launcher's crash notice and the game's own message box).
inline constexpr const char* kMessage =
    "The game could not reserve the memory it needs. Another copy of the game may still be closing, or other "
    "programs are using too much memory. Close them and start the game again.";

/// Calls `attempt()` until it succeeds, at most `tries` times, calling `wait(ms)` between tries. Returns the
/// number of tries used on success, 0 when every try failed.
template <typename Attempt, typename Wait>
int Retry(Attempt&& attempt, Wait&& wait, int tries = kTries, int wait_ms = kWaitMs) {
    for (int i = 1; i <= tries; ++i) {
        if (attempt()) {
            return i;
        }
        if (i < tries) {
            wait(wait_ms);
        }
    }
    return 0;
}

} // namespace JStars::MemoryReserve
