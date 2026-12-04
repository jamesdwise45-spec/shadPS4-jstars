// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cctype>

#include <nlohmann/json.hpp>

#include "jstars/mode/mode.h"

namespace JStars::Mode {

namespace {

constexpr Mode B = Mode::Base;
constexpr Mode E = Mode::Enhanced;

// Rule: Base is the stock game plus netplay. A change that makes the game behave as it does on a
// PS4, or that only measures, tests or carries netplay, is Base. Anything that makes the game look
// or play differently from a PS4 is Enhanced.
constexpr std::array<FeatureInfo, kFeatureCount> kTable{{
    {Feature::EmulatorFixes, "emulator_fixes", B,
     "fixes that make the game run as it does on a PS4 (libc and trophy fallbacks, pipeline cache, "
     "GPU command fixes, colour fixes)"},
    {Feature::Netplay, "netplay", B,
     "netplay link: join codes, handshake, host loop, delay-based sessions"},
    {Feature::NetplayScreens, "netplay_screens", B,
     "hub Host, Join, Connecting and Ended screens; in-match status line"},
    {Feature::NetplayPicks, "netplay_picks", B,
     "character and stage select driven by the host during netplay"},
    {Feature::Resim, "resim", B, "snapshot engine and re-simulation"},
    {Feature::Synctest, "synctest", B, "save, replay and compare check"},
    {Feature::FrameClock, "frame_clock", B, "gameplay frame clock and frame log"},
    {Feature::Telemetry, "telemetry", B, "per-frame timing CSV for bug reports"},
    {Feature::AmdMathFix, "amd_math_fix", B,
     "guest reciprocal estimates computed with AMD tables on every CPU"},
    {Feature::OfflineSafety, "offline_safety", B,
     "with online off the game's sockets bind to 127.0.0.1 only"},
    {Feature::SupportBundle, "support_bundle", B, "sessions, match reports, support bundles"},
    {Feature::Launcher, "launcher", B, "the launcher"},
    {Feature::TestTools, "test_tools", B,
     "pad scripts, input log and replay, M0 probes, memory dumps, texture dump"},
    {Feature::HubProfiles, "hub_profiles", E,
     "profiles, Who's playing, XP levels, feats, match records"},
    {Feature::HubRanked, "hub_ranked", E, "ratings and ranked rooms"},
    {Feature::HubRooms, "hub_rooms", E, "lobby server rooms and recent players"},
    {Feature::GhostCpu, "ghost_cpu", E, "ghost opponents learned from players"},
    {Feature::HdTextures, "hd_textures", E, "replacement texture packs"},
    {Feature::NewFighter, "new_fighter", E, "the added fighter"},
    {Feature::VisualUpgrades, "visual_upgrades", E, "any other presentation change"},
    {Feature::GameplayChanges, "gameplay_changes", E, "any other gameplay change"},
    {Feature::RunAhead, "run_ahead", E, "run-ahead (lower input latency offline)"},
}};

constexpr bool TableInOrder() {
    for (int i = 0; i < kFeatureCount; ++i) {
        if (static_cast<int>(kTable[static_cast<size_t>(i)].feature) != i) {
            return false;
        }
    }
    return true;
}
static_assert(TableInOrder(), "the feature table must list every feature in enum order");

constexpr std::uint64_t kFnvOffset = 0xcbf29ce484222325ULL;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ULL;

std::uint64_t Fnv(std::uint64_t h, std::string_view s) {
    for (const char c : s) {
        h ^= static_cast<unsigned char>(c);
        h *= kFnvPrime;
    }
    return h;
}

std::uint64_t FnvWord(std::uint64_t h, std::uint64_t w) {
    for (int i = 0; i < 8; ++i) {
        h ^= static_cast<std::uint8_t>(w >> (8 * i));
        h *= kFnvPrime;
    }
    return h;
}

std::string_view Trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

bool EqualsNoCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

} // namespace

std::span<const FeatureInfo> Table() {
    return kTable;
}

const FeatureInfo& Info(Feature f) {
    const auto i = static_cast<size_t>(f);
    return kTable[i < kTable.size() ? i : 0];
}

const char* Key(Mode m) {
    return m == Mode::Enhanced ? "enhanced" : "base";
}

const char* Name(Mode m) {
    return m == Mode::Enhanced ? "Enhanced" : "Base";
}

std::optional<Mode> Parse(std::string_view text) {
    text = Trim(text);
    if (EqualsNoCase(text, "base")) {
        return Mode::Base;
    }
    if (EqualsNoCase(text, "enhanced")) {
        return Mode::Enhanced;
    }
    return std::nullopt;
}

bool Allows(Mode m, Feature f) {
    if (static_cast<int>(f) < 0 || static_cast<int>(f) >= kFeatureCount) {
        return false;
    }
    return m == Mode::Enhanced || Info(f).tier == Mode::Base;
}

const char* SourceName(Source s) {
    switch (s) {
    case Source::Env:
        return "JSTARS_MODE";
    case Source::LauncherFile:
        return "launcher.json";
    default:
        return "default";
    }
}

std::optional<Mode> FromLauncherJson(std::string_view text, std::string* note) {
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }
    const auto j = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        if (note != nullptr) {
            *note = "launcher.json could not be read";
        }
        return std::nullopt;
    }
    const auto it = j.find("mode");
    if (it == j.end() || it->is_null()) {
        return std::nullopt;
    }
    if (it->is_string()) {
        if (const auto m = Parse(it->get<std::string>())) {
            return m;
        }
    }
    if (note != nullptr) {
        *note = "launcher.json has an unknown mode " + it->dump();
    }
    return std::nullopt;
}

Resolved Resolve(const char* env_value, const std::optional<std::string>& launcher_json) {
    Resolved r;
    if (env_value != nullptr && *env_value != '\0') {
        if (const auto m = Parse(env_value)) {
            r.mode = *m;
            r.source = Source::Env;
            return r;
        }
        r.note = std::string("JSTARS_MODE=") + env_value + " is not base or enhanced";
    }
    if (launcher_json) {
        std::string why;
        if (const auto m = FromLauncherJson(*launcher_json, &why)) {
            r.mode = *m;
            r.source = Source::LauncherFile;
            return r;
        }
        if (!why.empty()) {
            r.note += (r.note.empty() ? "" : "; ") + why;
        }
    }
    r.mode = Mode::Base;
    r.source = Source::Default;
    return r;
}

std::uint64_t HandshakeDigest(Mode m) {
    std::uint64_t h = Fnv(kFnvOffset, "jstars.mode/");
    h = FnvWord(h, kTableVersion);
    h = Fnv(h, Key(m));
    for (const auto& f : kTable) {
        h = Fnv(h, "|");
        h = Fnv(h, f.key);
        h = Fnv(h, Allows(m, f.feature) ? "=1" : "=0");
    }
    return h;
}

std::uint64_t FoldConfigDigest(std::uint64_t config_digest, Mode m) {
    return FnvWord(FnvWord(kFnvOffset, config_digest), HandshakeDigest(m));
}

} // namespace JStars::Mode
