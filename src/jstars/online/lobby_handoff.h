// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// lobby_handoff.h -- the hand-off between the in-game lobby, the launcher and the linked game (research INGAME_LOBBY_DESIGN.md
// section 1b): the file lobby_handoff.json and the environment the launcher gives the relaunched game. Pure code (no files, no
// processes): the glue reads / writes the text. Host test: tests/lobby_handoff_test.cpp.
//   kind "link":   the lobby's room started a session: relaunch linked (role, nonce, sid from the room's session).
//   kind "return": a linked lobby session ended: relaunch unlinked with the hub open at the lobby.
// The file is used once: the launcher deletes it after reading. It never holds an address.
#ifndef JSTARS_ONLINE_LOBBY_HANDOFF_H
#define JSTARS_ONLINE_LOBBY_HANDOFF_H

#include <string>
#include <utility>
#include <vector>

#include "lobby_wire.h"
#include "mini_json.h"

namespace JStars::Online::Lobby {

inline constexpr const char* kHandoffFile = "lobby_handoff.json";
inline constexpr int kHandoffVersion = 1;
inline constexpr int kHostPort = 31415;   // = launcher Session::kNetplayPort

// Environment names (agreed in INGAME_LOBBY_DESIGN 1b; NONCE / SID / SIGNAL_URL with the traversal lane).
inline constexpr const char* kEnvNonce = "JSTARS_NETPLAY_NONCE";
inline constexpr const char* kEnvSid = "JSTARS_NETPLAY_SID";
inline constexpr const char* kEnvSignal = "JSTARS_SIGNAL_URL";
inline constexpr const char* kEnvAutostart = "JSTARS_NETPLAY_AUTOSTART";
inline constexpr const char* kEnvLobbySession = "JSTARS_LOBBY_SESSION";
inline constexpr const char* kEnvLobbyRoom = "JSTARS_LOBBY_ROOM";
inline constexpr const char* kEnvLobbyPeer = "JSTARS_LOBBY_PEER";
inline constexpr const char* kEnvLobbyOpen = "JSTARS_LOBBY_OPEN";
inline constexpr const char* kEnvLobbyReason = "JSTARS_LOBBY_REASON";

enum class HandoffKind : uint8_t { Link, Return };

struct Handoff {
    HandoffKind kind = HandoffKind::Link;
    bool host = false;
    std::string nonce, sid, room;
    Mode mode = Mode::Base;
    std::string build, signal_url, peer_name, reason;
};

inline bool is_hex(const std::string& s, size_t n)
{
    if (s.size() != n) return false;
    for (char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

inline std::string handoff_json(const Handoff& h)
{
    Json::Value j = Json::Value::object();
    j.set("v", Json::Value::number(kHandoffVersion));
    j.set("kind", Json::Value::string(h.kind == HandoffKind::Link ? "link" : "return"));
    if (h.kind == HandoffKind::Link) {
        j.set("role", Json::Value::string(h.host ? "host" : "join"));
        j.set("nonce", Json::Value::string(h.nonce));
        j.set("sid", Json::Value::string(h.sid));
        j.set("room", Json::Value::string(h.room));
    }
    j.set("mode", Json::Value::string(mode_key(h.mode)));
    j.set("build", Json::Value::string(h.build));
    j.set("signal_url", Json::Value::string(h.signal_url));
    if (h.kind == HandoffKind::Link) j.set("peer_name", Json::Value::string(h.peer_name));
    j.set("reason", Json::Value::string(h.reason));
    return Json::dump(j) + "\n";
}

// "" on success, otherwise why the file was refused (for the log; the player sees a plain notice from the launcher).
inline std::string parse_handoff(const std::string& text, Handoff* out)
{
    Json::Value j;
    if (!Json::parse(text, j) || !j.is_object()) return "not JSON";
    if (static_cast<int>(j.get_num("v")) != kHandoffVersion) return "unknown version";
    Handoff h;
    const std::string kind = j.get_str("kind");
    if (kind == "link") h.kind = HandoffKind::Link;
    else if (kind == "return") h.kind = HandoffKind::Return;
    else return "unknown kind";
    if (!mode_from(j.get_str("mode"), &h.mode)) return "bad mode";
    h.build = j.get_str("build");
    h.signal_url = j.get_str("signal_url");
    h.reason = j.get_str("reason");
    if (h.reason.size() > 200) h.reason.resize(200);
    if (h.kind == HandoffKind::Link) {
        const std::string role = j.get_str("role");
        if (role != "host" && role != "join") return "bad role";
        h.host = role == "host";
        h.nonce = j.get_str("nonce");
        h.sid = j.get_str("sid");
        h.room = j.get_str("room");
        h.peer_name = j.get_str("peer_name");
        if (!is_hex(h.nonce, 16)) return "bad nonce";
        if (!is_hex(h.sid, 32)) return "bad sid";
        if (h.signal_url.rfind("https://", 0) != 0 && h.signal_url.rfind("http://127.0.0.1", 0) != 0) return "bad signal_url";
        if (h.peer_name.size() > 64) h.peer_name.resize(64);
    }
    *out = h;
    return {};
}

// What the launcher does with a handoff, given its own mode and build digest. "" = go ahead; otherwise the player-facing
// reason it refuses (it never switches mode on its own).
inline std::string handoff_refusal(const Handoff& h, Mode launcher_mode, const std::string& launcher_build)
{
    if (h.mode != launcher_mode)
        return std::string("The room was in ") + mode_name(h.mode) + " mode, but the launcher is set to " + mode_name(launcher_mode) + ".";
    if (!h.build.empty() && !launcher_build.empty() && h.build != launcher_build)
        return "The room was made by a different version of the game.";
    return {};
}

// The lobby-specific variables of the relaunched game. The launcher adds its usual netplay settings (NetplayEnv: window,
// det time, load sync, epoch, fight state, online bind) and the tester profile for a Link; for a Return it clears them.
// An empty value means "unset it".
inline std::vector<std::pair<std::string, std::string>> handoff_env(const Handoff& h)
{
    std::vector<std::pair<std::string, std::string>> e;
    const bool link = h.kind == HandoffKind::Link;
    e.emplace_back("JSTARS_NETPLAY", link ? (h.host ? "host:" + std::to_string(kHostPort) : std::string("join:lobby")) : std::string());
    e.emplace_back(kEnvNonce, link ? h.nonce : std::string());
    e.emplace_back(kEnvSid, link ? h.sid : std::string());
    e.emplace_back(kEnvSignal, h.signal_url);
    e.emplace_back(kEnvAutostart, link ? "charsel" : std::string());
    e.emplace_back(kEnvLobbySession, link ? "1" : std::string());
    e.emplace_back(kEnvLobbyRoom, link ? h.room : std::string());
    e.emplace_back(kEnvLobbyPeer, link ? h.peer_name : std::string());
    e.emplace_back(kEnvLobbyOpen, link ? std::string() : "1");
    e.emplace_back(kEnvLobbyReason, link ? std::string() : h.reason);
    e.emplace_back("JSTARS_MODE", mode_key(h.mode));
    e.emplace_back("JSTARS_HUB", "1");
    return e;
}

// The handoff for a room whose session started (the lobby side). False when the room has no usable session.
inline bool handoff_from_room(const Room& r, const std::string& build, const std::string& signal_url, Handoff* out)
{
    if (!r.session.present || r.you < 0 || !is_hex(r.session.sid, 32)) return false;
    Handoff h;
    h.kind = HandoffKind::Link;
    h.host = r.session.host;
    h.nonce = r.session.nonce;
    h.sid = r.session.sid;
    h.room = r.id;
    h.mode = r.mode;
    h.build = build;
    h.signal_url = signal_url;
    const int other = r.you == 0 ? 1 : 0;
    h.peer_name = r.slots[other].present ? r.slots[other].name : std::string();
    *out = h;
    return true;
}

} // namespace JStars::Online::Lobby

#endif
