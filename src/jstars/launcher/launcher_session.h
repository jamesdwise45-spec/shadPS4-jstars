// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

// Play sessions, as Start-GameSession in tools/launcher/Start-JStars.ps1 keeps them: every game
// start gets <user>/jstars/sessions/<yyyyMMdd-HHmmss>/ with the emulator log, the frame timing CSV
// and session.json; the support bundle tool packs them up. Only files, no processes (host tests).
namespace JStars::Launcher::Session {

using Clock = std::chrono::system_clock;

/// "yyyyMMdd-HHmmss" in local time (the session folder name).
std::string Stamp(Clock::time_point t);
/// "yyyy-MM-dd HH:mm:ss" in local time.
std::string WhenText(Clock::time_point t);

struct Info {
    std::string id;      // 16 hex characters
    Clock::time_point started, ended;
    std::optional<int> exit_code; // nullopt = unknown
    bool online = false;
    bool record_perf = true;
    std::string mode;    // "base" / "enhanced"
    bool Crashed() const {
        return exit_code.has_value() && *exit_code != 0;
    }
};

/// "0x%08X" of the exit code ("" when unknown).
std::string ExitHex(const std::optional<int>& code);
/// session.json text (same keys as the console launcher, plus "mode").
std::string InfoJson(const Info& info);

/// Copies the emulator logs written since `since` (minus 5 s) from log_dir into the session
/// folder; shad_log.txt and <title id>.log arrive as shad_log.txt. Returns the number copied.
int CollectLogs(const std::filesystem::path& log_dir, const std::filesystem::path& session_dir,
                std::filesystem::file_time_type since);

/// Deletes all but the newest `keep` (at least 1) session folders (by name). Returns how many.
int Prune(const std::filesystem::path& sessions_root, int keep);

/// The bundle path from New-SupportBundle.ps1's console output ("" when none).
std::string BundlePathFromOutput(std::string_view text);

} // namespace JStars::Launcher::Session
