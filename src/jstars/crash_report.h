// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>

// Crash report for the support bundle. Off unless JSTARS_CRASH_REPORT=1 and JSTARS_SESSION_DIR names the session
// folder (the tester launcher sets both: netplay_profile.h TesterSessionEnv). Then an exception nothing else handled
// writes <session>\crash_report.txt before the process ends:
//   exception code and flags, the faulting address as module + offset, the access address for access violations,
//   the thread id and name, and up to kMaxFrames stack frames as module + offset (raw address outside any module).
// Only module file names (never folders), numbers and the thread name. Never memory, never a minidump. The handler
// returns "continue search", so Windows ends the process as before and the exit code is unchanged.
namespace JStars::CrashReport {

inline constexpr int kMaxFrames = 48;

/// Process start (main): installs the handler when asked to. Returns true when installed.
bool InstallIfRequested();

/// "name+0x1234" for an address inside module `name` loaded at `base` (pure formatter, host-testable).
/// Writes at most `cap` bytes including the terminator; returns the length written.
size_t FormatModuleOffset(char* out, size_t cap, const char* module_name, uint64_t base, uint64_t addr);

} // namespace JStars::CrashReport
