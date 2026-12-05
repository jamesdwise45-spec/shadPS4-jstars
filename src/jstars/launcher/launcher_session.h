// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
    std::string netplay; // "" (offline or the game's own online), "host" or "join"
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

/// Deletes all but the newest `keep` (at least 1) game-start folders (by name) and, separately, all but the newest
/// `keep` session recorder folders (<16 hex>-<host|join|local>, by last write time). Returns how many.
int Prune(const std::filesystem::path& sessions_root, int keep);

/// The bundle path from New-SupportBundle.ps1's console output ("" when none).
std::string BundlePathFromOutput(std::string_view text);

/// A crash this soon after the start counts as a start-up crash (CrashCause).
inline constexpr std::chrono::seconds kEarlyCrash{30};
/// The game's log says Vulkan or the graphics card could not start (the renderer's own fatal
/// messages: no instance, no device, Vulkan too old, a required extension or feature missing).
bool VulkanStartFailure(std::string_view log_text);
/// Plain words for the crash notice naming the likely cause, "" when there is none: a crash in the
/// first kEarlyCrash with a Vulkan failure in the log, or with the launcher's own Vulkan check failing.
/// Also the game's own exit code for refused guest memory (memory_reserve.h kExitNoMemory), whenever it comes.
std::string CrashCause(const Info& info, std::string_view log_text, bool vulkan_check_ok);

// ---- online 1v1 (Host / Join pages) -------------------------------------------------------------

/// The UDP port the host listens on (net/udp_transport.h kDefaultPort; the game takes the next free
/// one when it is busy, and the join code then carries that one).
inline constexpr std::uint16_t kNetplayPort = 31415;

/// Everything the game needs to start a linked 1v1. Today these are developer environment
/// variables read by net/game_link.cpp, net/det_time.cpp, net/load_sync.cpp and
/// resim/resim_link.cpp; NetplayEnv is the one place that turns a profile into them.
/// The connection ladder's event lines of an online start, in its session folder (JSTARS_NETPLAY_EVENTS_FILE; the
/// support bundle collects it).
inline constexpr const char* kNetEventsFile = "net_events.jsonl";

struct NetplayProfile {
    enum class Role : std::uint8_t { Off, Host, Join };
    Role role = Role::Off;
    std::uint16_t port = kNetplayPort; // host
    std::string host_ip;               // host: the address written into the join code (IPv4)
    std::string code;                  // join: the host's join code
    std::string code_file;             // host: where the game writes its join code (UTF-8 path)
    std::string status_file;           // both: where the game writes its connection status (traversal/status.h)
    std::string signal_url;            // both: the meeting server ("" = none)
    // The match settings (both PCs must use the same ones; they are part of the handshake).
    int window = 8;                     // JSTARS_NETPLAY_WINDOW: frames of prediction (0 = none)
    bool det_time = true;               // JSTARS_NETPLAY_DET_TIME
    int load_sync = 1;                  // JSTARS_NETPLAY_LOAD_SYNC
    std::uint64_t epoch_s = 1764800000; // JSTARS_NETPLAY_EPOCH: fixed in-game wall clock (UTC s)
    std::string fightstate;             // JSTARS_FIGHTSTATE: the fight-state region list (UTF-8)
};

/// The settings that work in today's two-copy tests (WINDOW 8, DET_TIME 1, LOAD_SYNC 1, fixed
/// EPOCH), without a region list.
/// TODO(lane B): the shipped defaults and the path of the region list that ships in the package
/// belong here. Until then the app passes on a JSTARS_FIGHTSTATE the launcher itself was started
/// with (launcher_app.cpp, NetplayProfileFor).
NetplayProfile TestNetplayDefaults();

/// The resim window for a match: a JSTARS_NETPLAY_WINDOW value the launcher itself was started with
/// (`env`, may be null) wins over `profile_window`, clamped to 0..24 like the game; unset, empty or
/// not a number keeps `profile_window`. 0 = lockstep only (resim off). The window is part of the
/// handshake's match settings, so both PCs must start their launchers with the same value.
int WindowOverride(const char* env, int profile_window);

/// The child environment for the game: (name, value) pairs; an empty value means "unset it", so a
/// profile with Role::Off clears every netplay variable (online stays off unless Host or Join was
/// chosen).
std::vector<std::pair<std::string, std::string>> NetplayEnv(const NetplayProfile& p);

// ---- the host's address -------------------------------------------------------------------------

/// One IPv4 address of a network adapter (GetAdaptersAddresses in the app).
struct AdapterAddress {
    std::string adapter; // the adapter's friendly name and description
    std::string ip;      // dotted IPv4
};

enum class AddressKind : std::uint8_t { Tailscale, ZeroTier, Radmin, Lan, Internet, ThisPc, Typed };

struct AddressChoice {
    AddressKind kind{};
    std::string ip;
    std::string label; // "Tailscale 100.101.102.103"
};

/// True for a dotted IPv4 address (four parts 0-255, nothing else).
bool IsIpv4(std::string_view ip);
/// What an address is, from its adapter name and its range.
AddressKind ClassifyAddress(const AdapterAddress& a);
/// "Tailscale", "ZeroTier", "Radmin VPN", "Home network", "Internet", "This PC only", "Typed".
const char* AddressKindName(AddressKind k);
/// The addresses a host can put in the join code, best first: Tailscale, ZeroTier, Radmin, home
/// network, internet. Link-local (169.254), unspecified and repeated addresses are dropped. This
/// PC (127.x) is never first: it is listed only when nothing else is there.
std::vector<AddressChoice> RankAddresses(const std::vector<AdapterAddress>& in);

// ---- what the game said about the link ----------------------------------------------------------

/// What the game's log says about the online match (its "jstars netplay: ..." lines).
struct NetplayLog {
    bool hosting = false; // the join code was written
    bool waiting = false; // waiting for the other player
    bool linked = false;  // the match frames run
    std::string ended;    // "match ended at frame N: <reason>" -> reason (the last one)
    std::string error;    // the first netplay error line (bad code, port could not open, ...)
};
NetplayLog ScanNetplayLog(std::string_view text);

/// The dialog text for an error or ending that is not one of the game's plain player sentences (the raw line stays in
/// the log and the support bundle).
inline constexpr std::string_view kUnexpectedEnd =
    "The online match ended unexpectedly. Please send a support bundle.";

/// The text for the player after an online session: the reason the game gave when it is a plain player sentence
/// (kUnexpectedEnd otherwise), with a hint when the two PCs' settings differ (most often one is in Base mode and the
/// other in Enhanced mode). "" when the log says nothing went wrong.
std::string NetplayEndText(const NetplayLog& log, std::string_view mode_name);

/// The join code from the file the host's game writes (first line, trimmed; "" when none).
std::string CodeFromFile(std::string_view text);

} // namespace JStars::Launcher::Session
