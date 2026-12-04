// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <future>
#include <string>

#include "jstars/launcher/firewall_prime.h"

// Windows Firewall for online play: one inbound "allow UDP" rule for the game's own exe. The game's hub asks for it
// when due (always allow, owner 2026-12-04): Windows' own UAC prompt, naming this program, is the only question, never
// silent. Block rules are never touched. Nothing here runs by itself.
namespace JStars::Launcher::Firewall {

inline constexpr const char* kRuleName = "J-Stars VS+ online";

/// The PowerShell the elevated helper runs: removes the inbound block rules Windows may have made for this exe (a
/// "Cancel" on Windows' own firewall popup), replaces the J-Stars rule, then adds it (UDP in, private and public
/// networks, this exe only). The path is quoted for PowerShell.
std::string RuleScript(const std::string& exe_utf8);

/// -EncodedCommand form: base64 of the UTF-16LE text (so no quoting can break the command line).
std::string EncodeCommand(const std::string& script_utf8);

/// True when the J-Stars rule exists (netsh, no elevation, no window). False on other systems.
bool RuleExists();

/// What Windows Firewall says about this program (INetFwPolicy2; no admin rights, nothing changed). Blocking: COM
/// walks every rule of the PC.
Status Query(const std::filesystem::path& exe);
/// Query on a thread; a call while one runs shares it (one thread at most).
std::shared_future<Status> QueryAsync(const std::filesystem::path& exe);
/// QueryAsync, waiting at most `ms`; past that the status is unknown (known = false).
Status QueryWithin(const std::filesystem::path& exe, int ms);
/// This process's exe (the launcher and the game are the same shadps4.exe).
std::filesystem::path SelfExe();

/// Adds the rule elevated (one UAC prompt) and waits. For this process's own exe the elevated program is this same exe
/// with kHelperArg (so UAC names J-Stars, not Windows PowerShell); the PowerShell script is the fallback when that
/// cannot run (never after a "No"). True when the rule is in place; false when the player said no or it failed.
/// Blocking: call it off the UI thread.
bool AddRule(const std::string& exe_utf8);

/// The elevated helper's only argument: `shadps4.exe --jstars-firewall-rule` adds or replaces the J-Stars rule for
/// that same exe (its own path, never one from the command line), touches nothing else, and exits.
inline constexpr const char* kHelperArg = "--jstars-firewall-rule";
/// The helper's whole run (main() calls it first when argv is exactly {exe, kHelperArg}). Exit code: 0 done, 2 the
/// firewall could not be changed (not elevated, no COM), 3 not Windows.
int RunHelper();

} // namespace JStars::Launcher::Firewall
