// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// netplay_profile.h -- the one place that defines the shipped (tester) netplay settings, the built-in fight-state list,
// and the readable config text both PCs compare in the handshake. Standard library only (host-testable).
//
// The netplay code reads its switches from environment variables (game_link.cpp, det_time.cpp, load_sync.cpp,
// media_gate.cpp, resim_link.cpp, gpu_cow.cpp; each reads once, at first use). ApplyDefaults() runs at process start,
// before any of them, and fills in the variables that are NOT set, so:
//   * JSTARS_NETPLAY_PROFILE=tester (the launcher sets it, TesterEnv()) gives the tested match settings: prediction
//     window 8, frame clock on, load sync 1, a fixed in-game date, the built-in fight-state list, resim with settle
//     and GPU-mapped memory rewound, and the game closing itself a few seconds after a match ends;
//   * any variable set explicitly (tests, A/B runs) still wins;
//   * under JSTARS_NETPLAY without a profile only the fight-state list is defaulted (builtin:v102);
//   * JSTARS_NETPLAY_NATIVE_SCREEN (solo screen, on) and JSTARS_NETPLAY_NATIVE_ME (from the role) come from
//     Defaults() only too (Settings::native_screen);
//   * JSTARS_NETPLAY_NO_PAUSE=1 (no pause menu in online fights) comes from Defaults() only, never from TesterEnv(), so
//     a value in the launcher's own environment reaches the game (=0 for tests that need the pause menu);
//   * without JSTARS_NETPLAY nothing is set: offline play is untouched.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace JStars::Net::Profile {

inline constexpr const char* kProfileVar = "JSTARS_NETPLAY_PROFILE";
inline constexpr const char* kTesterName = "tester";
/// JSTARS_FIGHTSTATE value of the list built into the exe (fightstate_v102.h).
inline constexpr const char* kBuiltinFightState = "builtin:v102";
/// The tester profile's in-game date (UTC seconds; 2025-12-03 23:46:40). Both PCs must use the same one.
inline constexpr uint64_t kTesterEpochS = 1764800000;

/// The tester match settings (what TesterEnv() turns into variables).
struct Settings {
    int window = 8;                        // JSTARS_NETPLAY_WINDOW: frames of prediction (resim on when > 0)
    bool det_time = true;                  // JSTARS_NETPLAY_DET_TIME
    int load_sync = 1;                     // JSTARS_NETPLAY_LOAD_SYNC
    uint64_t epoch_s = kTesterEpochS;      // JSTARS_NETPLAY_EPOCH
    bool settle = true;                    // JSTARS_NETPLAY_RESIM_SETTLE
    bool gpu_journal = true;               // JSTARS_NETPLAY_RESIM_GPU: GPU-mapped memory rewound too
    bool det_voice = true;                 // JSTARS_NETPLAY_DET_VOICE: voice-line ends agreed by both PCs
    bool det_audio = false;                // JSTARS_NETPLAY_DET_AUDIO: frame-paced guest audio (off until proven)
    bool cpu_math_det = true;              // JSTARS_CPU_MATH_DET: guest reciprocal estimates give the AMD (PS4) bits
                                           // on every CPU, checked at start (core/cpu_math_det.h); the handshake's
                                           // CPU maths digest then matches between AMD and Intel PCs
    int end_exit_s = 8;                    // JSTARS_NETPLAY_END_EXIT_S: the game closes this long after a match
                                           // ended (the end line stays on screen meanwhile); 0 = keeps running
    std::string fightstate = kBuiltinFightState; // JSTARS_FIGHTSTATE
    int desync_items = 180;                // JSTARS_NETPLAY_DESYNC_ITEMS: per-item fight-state hashes of the newest N
                                           // run frames kept in memory, written (fight_items.csv) on a desync only;
                                           // 0 = off. Not a simulation setting (not in ConfigText).
    bool record_replay = true;             // JSTARS_REPLAY_RECORD: session replay + event log (game_link.h)
    bool no_pause = true;                  // JSTARS_NETPLAY_NO_PAUSE: no pause menu in online fights (no_pause.h).
                                           // Defaults() only, not TesterEnv(): the launcher passes its own
                                           // environment through, so JSTARS_NETPLAY_NO_PAUSE=0 there (tests that
                                           // use Pause -> Re-select) reaches the game on every start path.
    bool native_screen = true;             // JSTARS_NETPLAY_NATIVE_SCREEN: the solo screen, each PC draws only its
                                           // own player (solo_screen.h; per-PC ranges + ownership, native_online.h).
                                           // THE one source of the default: Defaults() sets the variable (unless
                                           // already set) and JSTARS_NETPLAY_NATIVE_ME from the role (host 0, join
                                           // 1); the screen hooks, the glue and the handshake text read the
                                           // variables. Same pass-through as no_pause. The screen is in ConfigText
                                           // (both PCs must agree), ME is not (it differs by design).
};
Settings Tester();

using EnvList = std::vector<std::pair<std::string, std::string>>;
using GetEnvFn = std::function<const char*(const char*)>;

/// The support-bundle diagnostics the tester launcher turns on for every game start, online or not (launcher_app.cpp
/// StartGame). Cheap, and off unless the launcher sets them: test runs and plain shadps4.exe starts are unchanged.
struct SessionSettings {
    int perf_threads_s = 10;  // JSTARS_PERF_THREADS_S: per-thread CPU time every N s into threads.csv next to
                              // JSTARS_PERF_FILE (telemetry.cpp); only when a perf file is written
    bool crash_report = true; // JSTARS_CRASH_REPORT: a crash writes crash_report.txt into JSTARS_SESSION_DIR
                              // (exception, module + offset, the stack as module + offset; never memory)
};
SessionSettings TesterSession();
/// TesterSession() as (name, value) pairs; `record_perf` false leaves JSTARS_PERF_THREADS_S out.
EnvList TesterSessionEnv(bool record_perf);

/// For the launcher: the variables of the tester profile, JSTARS_NETPLAY_PROFILE=tester first. Put them into the
/// game's environment together with JSTARS_NETPLAY (host / join:<code>), JSTARS_NETPLAY_ONLINE=1,
/// JSTARS_NETPLAY_HOST_IP (host) and JSTARS_NETPLAY_CODE_FILE. Setting only JSTARS_NETPLAY_PROFILE=tester is enough:
/// the game fills in the rest itself (ApplyDefaults).
EnvList TesterEnv();

/// True for a JSTARS_NETPLAY value GameLink accepts (host, host:<port>, join:<code>).
bool NetplayRole(const char* value);

/// Pure: how many pad users the game logs in at start (input/controller.cpp). Users 2..N get no physical pad.
///   * a netplay role (host, host:<port>, join:<code>, join:lobby): at least 2, whatever physical pads are present --
///     player 2 is the other PC, the link feeds its input; the local physical pad stays player 1's source;
///   * the session replay player (JSTARS_NETPLAY=replay) and the local test switch: JSTARS_PAD_USERS (1..4);
///   * otherwise 1: offline play is stock.
/// with_pads: whether the extra users are logged in even when physical pads are connected (netplay roles and replay;
/// the stock test switch applies only with no pad).
int PadUsers(const char* netplay, const char* pad_users, bool* with_pads);

/// Pure: the (name, value) pairs ApplyDefaults() would set for this environment.
EnvList Defaults(const GetEnvFn& get);

/// Process start (main(), before the emulator runs): sets every default from Defaults() whose variable is unset.
/// Returns what it set (for the log). No-op without JSTARS_NETPLAY.
EnvList ApplyDefaults();

/// True when JSTARS_NETPLAY_PROFILE names the tester profile.
bool TesterActive(const GetEnvFn& get);

// ---- solo screen (solo_screen.h): the accessors its hooks and the per-PC ranges use ----

/// The solo screen is on for this process: a linked session (JSTARS_NETPLAY = host / host:<port> / join:<code>, or the
/// session replay player "replay") and
/// JSTARS_NETPLAY_NATIVE_SCREEN == "1" (the tester profile defaults it on; in the handshake text, so both PCs agree).
/// Offline (no netplay role) always false.
bool SoloScreen(const GetEnvFn& get);
bool SoloScreen(); // the process environment
/// A JSTARS_NETPLAY value the solo screen counts as a session: a linked role or the replay player. The solo screen's
/// single-PC "offline-test" value is honoured only when this is false (in a session it would skip the per-PC ranges
/// and the handshake word).
bool SoloSession(const char* netplay);
/// This PC's player (team) for the solo screen: JSTARS_NETPLAY_NATIVE_ME "0" / "1" when set (tests), else the role
/// (host 0, joiner 1, replay 0); -1 when not a linked session.
int SoloScreenPlayer(const GetEnvFn& get);
int SoloScreenPlayer(); // the process environment

// ---- the fight-state list ----

/// The text of the list a JSTARS_FIGHTSTATE value names: "builtin:v102" (or "builtin") = the list in the exe, else a
/// file path (UTF-8). `label` = "builtin-v102-xxxxxxxx" or "file-xxxxxxxx" (FNV of the text, CR ignored): what the
/// handshake compares. A file's `text` comes back with CR removed (line endings normalised), so a CRLF copy and an LF
/// copy give the same text and digests. False with a plain `err` when the value is empty or the file can't be read.
bool LoadFightStateList(const std::string& value, std::string& text, std::string& label, std::string& err);

// ---- what both PCs compare ----

/// The determinism-relevant settings as "key=value" words (handshake config text): mode (base /
/// enhanced), build label, fight-state list label, and the effective values of every netplay switch that changes the
/// simulation (unset = its default). Equal on two PCs exactly when their matches run the same way.
std::string ConfigText(const GetEnvFn& get, const std::string& mode, const std::string& build_label,
                       const std::string& fightstate_label);

/// 64-bit FNV-1a of a text.
uint64_t Fnv64(const std::string& text);

/// The build label shown to players ("tb1-1a2b3c4"): "build_id" from the release's BUILD.json text, else
/// "dev-" + the first 7 characters of the source revision.
std::string BuildLabel(const std::string& build_json, const std::string& scm_rev);

/// BuildLabel of the BUILD.json in `exe_dir` (UTF-8; the folder of the running exe, not the working directory, so a
/// shortcut with another "Start in" gets the same label). Missing or unreadable file: the "dev-" fallback.
std::string BuildLabelInDir(const std::string& exe_dir, const std::string& scm_rev);

} // namespace JStars::Net::Profile
