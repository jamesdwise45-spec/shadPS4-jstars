// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>

// Windows Firewall for online play: one inbound "allow UDP" rule for the game's own exe, added only after the player
// picked Allow in the launcher's "Allow J-Stars through Windows Firewall?" dialog; Windows then shows its own UAC
// prompt once. Nothing here runs by itself.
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

/// Runs the script elevated (UAC prompt) and waits for it. True when it finished with exit code 0; false when the
/// player said no at the prompt or it failed. Blocking: call it off the UI thread.
bool AddRule(const std::string& exe_utf8);

} // namespace JStars::Launcher::Firewall
