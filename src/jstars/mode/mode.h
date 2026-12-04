// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

// Game modes, picked in the launcher (placeholder names):
//   Base      the stock game plus netplay. Nothing else changes how the game looks or plays.
//   Enhanced  Base plus every other change (HD textures, the new fighter, hub and profile extras).
//
// Every JStars feature is tagged with the lowest mode that allows it (the table in mode.cpp). A
// feature's own setting still decides whether it is on; the mode only takes Enhanced features away
// in Base. The mode is read once at startup: JSTARS_MODE (base | enhanced) if set, else "mode" in
// <user>/jstars/launcher.json, else Base. Both players of a netplay match run the same mode:
// FoldConfigDigest() goes into the handshake's config digest.
//
// mode.cpp is pure (host tests); mode_runtime.cpp reads the running game's mode.
namespace JStars::Mode {

enum class Mode : std::uint8_t { Base = 0, Enhanced = 1 };

enum class Feature : std::uint8_t {
    // ---- Base ----
    EmulatorFixes,  // fixes that make the game run as it does on a PS4
    Netplay,        // link layer: join codes, handshake, host loop, delay-based sessions
    NetplayScreens, // hub Host / Join / Connecting / Ended screens and the in-match status line
    NetplayPicks,   // character and stage select driven by the host during netplay
    Resim,          // snapshot engine and re-simulation
    Synctest,       // save, replay and compare check
    FrameClock,     // gameplay frame boundary clock and frame log
    Telemetry,      // per-frame timing CSV for bug reports
    AmdMathFix,     // guest reciprocal estimates computed with AMD tables on every CPU
    OfflineSafety,  // with online off the game's sockets bind to 127.0.0.1 only
    SupportBundle,  // sessions, match reports, support bundles
    Launcher,       // the launcher itself
    TestTools,      // pad scripts, input log and replay, M0 probes, memory dumps, texture dump
    // ---- Enhanced ----
    HubProfiles,    // profiles, Who's playing, XP levels, feats, match records
    HubRanked,      // ratings and ranked rooms
    HubRooms,       // lobby server rooms and recent players
    GhostCpu,       // ghost opponents learned from players
    HdTextures,     // replacement texture packs
    NewFighter,     // the added fighter
    VisualUpgrades, // any other presentation change (each its own toggle)
    GameplayChanges, // any other gameplay change
    RunAhead,       // run-ahead: frames computed ahead with the current input hide the game's own reaction lag
    Count
};

inline constexpr int kFeatureCount = static_cast<int>(Feature::Count);

struct FeatureInfo {
    Feature feature;
    const char* key;  // stable lower_snake name (logs, tests, digest)
    Mode tier;        // the lowest mode that allows it
    const char* what; // one line
};

/// Every feature in enum order.
std::span<const FeatureInfo> Table();
const FeatureInfo& Info(Feature f);

/// "base" / "enhanced" (settings files, environment, logs).
const char* Key(Mode m);
/// "Base" / "Enhanced" (player facing; placeholder names).
const char* Name(Mode m);
/// "base" / "enhanced" in any case, spaces around ignored.
std::optional<Mode> Parse(std::string_view text);

/// True when `f` may run in mode `m`.
bool Allows(Mode m, Feature f);

enum class Source : std::uint8_t { Default, LauncherFile, Env };
const char* SourceName(Source s);

struct Resolved {
    Mode mode = Mode::Base;
    Source source = Source::Default;
    std::string note; // why a value was not used ("" = nothing to say)
};

/// "mode" from launcher.json text. nullopt when the file has none or cannot be read (`note` says
/// why when it is not just missing).
std::optional<Mode> FromLauncherJson(std::string_view json_text, std::string* note = nullptr);

/// The startup rule: env_value (nullptr = unset) wins, then launcher.json (nullopt = no file),
/// then Base. A value that cannot be read falls through to the next one.
Resolved Resolve(const char* env_value, const std::optional<std::string>& launcher_json);

/// Bump when a feature changes tier: builds with different tables then refuse to pair.
inline constexpr std::uint32_t kTableVersion = 1;

/// The mode's word for the netplay handshake: FNV-1a 64 over the mode, kTableVersion and every
/// feature's allowed flag.
std::uint64_t HandshakeDigest(Mode m);
/// config_digest with the mode folded in (FNV-1a 64 over both words). Two PCs agree only when
/// both the other settings and the mode match.
std::uint64_t FoldConfigDigest(std::uint64_t config_digest, Mode m);

// ---- the running game (mode_runtime.cpp) ------------------------------------------------------

/// The mode, read once (thread safe) and logged once.
Mode Current();
/// Where Current() came from.
Source CurrentSource();
/// Allows(Current(), f).
bool Allows(Feature f);

} // namespace JStars::Mode
