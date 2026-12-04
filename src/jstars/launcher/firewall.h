// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <future>
#include <string>

#include "jstars/launcher/firewall_prime.h"
#include "jstars/launcher/firewall_script.h"

// Windows Firewall for online play: one inbound "allow UDP" rule per exe path ("J-Stars VS+ online (<path hash>)",
// firewall_script.h). The game's hub asks for it when due (always allow, owner 2026-12-04): Windows' own UAC prompt is
// the only question, never silent. Block rules and other programs' rules are never touched. Nothing here runs by itself.
namespace JStars::Launcher::Firewall {

/// The one form of an exe path that is both written into the rule and compared with rules (BRANCH_REVIEW 3):
/// weakly_canonical (junctions, symlinks, subst and mapped drives resolved), else absolute, else as given.
std::filesystem::path NormalPath(const std::filesystem::path& exe);
/// UTF-8 of a path.
std::string Utf8(const std::filesystem::path& p);

/// True when this exe's rule exists by name (netsh, no elevation, no window). For when Query cannot run. False on
/// other systems.
bool RuleExists(const std::filesystem::path& exe);

/// What Windows Firewall says about this program (INetFwPolicy2; no admin rights, nothing changed). Blocking: COM
/// walks every rule of the PC. `rule`: an enabled inbound rule for this exe (UDP or any protocol); disabled, outbound or
/// TCP-only rules do not count.
Status Query(const std::filesystem::path& exe);
/// Query on a thread; a call while one runs shares it (one thread at most).
std::shared_future<Status> QueryAsync(const std::filesystem::path& exe);
/// QueryAsync, waiting at most `ms`; past that the status is unknown (known = false).
Status QueryWithin(const std::filesystem::path& exe, int ms);
/// This process's exe (the launcher and the game are the same shadps4.exe).
std::filesystem::path SelfExe();

/// Adds the rule elevated (one UAC prompt) and waits. For this process's own exe the elevated program is this same exe
/// with kHelperArg; the PowerShell script (firewall_script.h) is the fallback only when that could not start or exited
/// with an error, never after a "No" and never while the first prompt may still be open (a helper over 60 s is a
/// failure). True when the rule is in place. Blocking: call it off the UI thread.
bool AddRule(const std::string& exe_utf8);

/// The elevated helper's only argument: `shadps4.exe --jstars-firewall-rule` adds or replaces the J-Stars rule for
/// that same exe (its own path, never one from the command line), and exits. It removes only this exe's own rule and
/// J-Stars allow rules whose program no longer exists; other programs' rules and block rules are never touched.
inline constexpr const char* kHelperArg = "--jstars-firewall-rule";
/// The helper's whole run (main() calls it first when argv is exactly {exe, kHelperArg}). Exit code: 0 done, 2 the
/// firewall could not be changed (not elevated, no COM), 3 not Windows.
int RunHelper();

} // namespace JStars::Launcher::Firewall
