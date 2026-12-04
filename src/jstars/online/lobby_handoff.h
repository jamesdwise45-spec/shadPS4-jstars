// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// lobby_handoff.h -- the hand-off between the in-game lobby, the launcher and the linked game (research INGAME_LOBBY_DESIGN.md
// section 1b): the file lobby_handoff.json and the environment the launcher gives the relaunched game. Pure code (no files, no
// processes): the glue reads / writes the text. Host test: tests/lobby_handoff_test.cpp.
//   kind "link":   the lobby's room started a session: relaunch linked (role, nonce, sid from the room's session).
//   kind "return": a linked lobby session ended: relaunch unlinked with the hub open at the lobby (and, when the reason allows,
//                  back into a room with the same player: rematch).
// Rules (LOBBY_REVIEW F9): the file lives only in the launcher's session folder (JSTARS_SESSION_DIR; no fallback path: without
// the launcher the lobby is off); it is bound to the launch that wrote it (launch_id = JSTARS_LAUNCH_ID) and is fresh for
// kMaxAgeMs; it holds no names and no address; the launcher uses its own signal_url, never one from the file; the launcher
// deletes it after reading. The nonce is in the file for the few seconds of the relaunch; the launcher deletes the file before
// any bundle can pick it up.
#ifndef JSTARS_ONLINE_LOBBY_HANDOFF_H
#define JSTARS_ONLINE_LOBBY_HANDOFF_H

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "lobby_wire.h"
#include "mini_json.h"

namespace JStars::Online::Lobby {

inline constexpr const char* kHandoffFile = "lobby_handoff.json";
inline constexpr int kHandoffVersion = 1;
inline constexpr int kHostPort = 31415;      // = launcher Session::kNetplayPort
inline constexpr int64_t kMaxAgeMs = 30000;  // older files are refused (a launcher that died between write and read)
inline constexpr int64_t kQuitGraceMs = 15000; // the launcher ends the game by PID this long after a hand-off file appeared (covers the close delay, the router mapping removal and the bye)

// Environment names (INGAME_LOBBY_DESIGN 1b; LOBBY_ROOMS_API "The linked relaunch").
inline constexpr const char* kEnvNonce = "JSTARS_NETPLAY_NONCE";
inline constexpr const char* kEnvSid = "JSTARS_NETPLAY_SID";
inline constexpr const char* kEnvKey = "JSTARS_NETPLAY_KEY";   // API v1.3: this side's role key (lists, GETs, relay)
inline constexpr const char* kEnvSignal = "JSTARS_SIGNAL_URL";
inline constexpr const char* kEnvAutostart = "JSTARS_NETPLAY_AUTOSTART";
inline constexpr const char* kEnvLobbySession = "JSTARS_LOBBY_SESSION";
inline constexpr const char* kEnvLobbyRoom = "JSTARS_LOBBY_ROOM";
inline constexpr const char* kEnvLobbyOpen = "JSTARS_LOBBY_OPEN";
inline constexpr const char* kEnvLobbyReason = "JSTARS_LOBBY_REASON";
inline constexpr const char* kEnvLobbyRematch = "JSTARS_LOBBY_REMATCH";   // the sid of the session to rematch
inline constexpr const char* kEnvLobbyRematchHost = "JSTARS_LOBBY_REMATCH_HOST";   // "1": this side hosted it (makes the room)
inline constexpr const char* kEnvLaunchId = "JSTARS_LAUNCH_ID";
inline constexpr const char* kEnvSessionDir = "JSTARS_SESSION_DIR";

enum class HandoffKind : uint8_t { Link, Return };

struct Handoff {
    HandoffKind kind = HandoffKind::Link;
    std::string launch_id;   // the JSTARS_LAUNCH_ID of the game that wrote it (16 hex)
    int64_t made_ms = 0;     // the PC's steady clock (ms) when written; the reader is on the same PC
    bool host = false;
    std::string nonce, sid, room;
    std::string key;         // link: this side's role key (32 hex, API v1.3; "" from a v1.2 server)
    Mode mode = Mode::Base;
    std::string build;
    std::string reason;      // return: plain words ("" = the player left)
    bool rematch = false;    // return: offer the same opponent again (sid names the session; host: this side hosted it)
};

inline bool is_hex(const std::string& s, size_t n)
{
    if (s.size() != n) return false;
    for (char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

// Cuts at a character boundary.
inline std::string utf8_cut(const std::string& s, size_t max_bytes)
{
    if (s.size() <= max_bytes) return s;
    size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) n--;
    return s.substr(0, n);
}

inline std::string handoff_json(const Handoff& h)
{
    Json::Value j = Json::Value::object();
    j.set("v", Json::Value::number(kHandoffVersion));
    j.set("kind", Json::Value::string(h.kind == HandoffKind::Link ? "link" : "return"));
    j.set("launch_id", Json::Value::string(h.launch_id));
    j.set("made_ms", Json::Value::number(static_cast<double>(h.made_ms)));
    j.set("mode", Json::Value::string(mode_key(h.mode)));
    j.set("build", Json::Value::string(h.build));
    if (h.kind == HandoffKind::Link) {
        j.set("role", Json::Value::string(h.host ? "host" : "join"));
        j.set("nonce", Json::Value::string(h.nonce));
        j.set("sid", Json::Value::string(h.sid));
        j.set("room", Json::Value::string(h.room));
        if (is_hex(h.key, 32)) j.set("key", Json::Value::string(h.key));
    } else {
        j.set("reason", Json::Value::string(utf8_cut(h.reason, 200)));
        if (h.rematch && is_hex(h.sid, 32)) {
            j.set("rematch", Json::Value::boolean(true));
            j.set("sid", Json::Value::string(h.sid));
            j.set("role", Json::Value::string(h.host ? "host" : "join"));
        }
    }
    return Json::dump(j) + "\n";
}

// "" on success, otherwise why the file was refused (for the log). expect_launch: the launch id the launcher gave the game
// that ended; now_ms: the reader's steady clock (ms, same clock as made_ms).
inline std::string parse_handoff(const std::string& text, const std::string& expect_launch, int64_t now_ms, Handoff* out)
{
    Json::Value j;
    if (!Json::parse(text, j) || !j.is_object()) return "not JSON";
    if (j.get_num("v") != static_cast<double>(kHandoffVersion)) return "unknown version";
    Handoff h;
    const std::string kind = j.get_str("kind");
    if (kind == "link") h.kind = HandoffKind::Link;
    else if (kind == "return") h.kind = HandoffKind::Return;
    else return "unknown kind";
    h.launch_id = j.get_str("launch_id");
    if (expect_launch.empty() || h.launch_id != expect_launch) return "another launch's file";
    {
        // clamped before the cast (a double out of int64 range, or NaN, is undefined to cast); 2^53 covers any clock
        const double m = j.get_num("made_ms");
        if (!(m >= 0.0) || m > 9.0e15) return "stale";
        h.made_ms = static_cast<int64_t>(m);
    }
    if (now_ms - h.made_ms > kMaxAgeMs || h.made_ms - now_ms > 5000) return "stale";
    if (!mode_from(j.get_str("mode"), &h.mode)) return "bad mode";
    h.build = j.get_str("build");
    if (h.kind == HandoffKind::Link) {
        const std::string role = j.get_str("role");
        if (role != "host" && role != "join") return "bad role";
        h.host = role == "host";
        h.nonce = j.get_str("nonce");
        h.sid = j.get_str("sid");
        h.room = j.get_str("room");
        if (!is_hex(h.nonce, 16)) return "bad nonce";
        if (!is_hex(h.sid, 32)) return "bad sid";
        if (h.room.size() > 32 || (!h.room.empty() && !room_id_ok(h.room))) return "bad room";
        h.key = j.get_str("key");
        if (!h.key.empty() && !is_hex(h.key, 32)) return "bad key";
    } else {
        h.reason = utf8_cut(j.get_str("reason"), 200);
        h.rematch = j.get_bool("rematch") && is_hex(j.get_str("sid"), 32);
        if (h.rematch) h.sid = j.get_str("sid"), h.host = j.get_str("role") == "host";
    }
    *out = h;
    return {};
}

// What the launcher does with a handoff, given its own mode. "" = go ahead; otherwise the player-facing reason it refuses (it
// never switches mode on its own). The build is not compared: the game is the launcher's own exe.
inline std::string handoff_refusal(const Handoff& h, Mode launcher_mode)
{
    if (h.mode != launcher_mode)
        return std::string("The room was in ") + mode_name(h.mode) + " mode, but the launcher is set to " + mode_name(launcher_mode) + ".";
    return {};
}

// The lobby-specific variables of the relaunched game. The launcher adds its usual netplay settings (NetplayEnv: window,
// det time, load sync, epoch, fight state, JSTARS_NETPLAY_ONLINE=1) and the tester profile for a Link, its own signal_url
// (JSTARS_SIGNAL_URL) and a new JSTARS_LAUNCH_ID; for a Return it clears the netplay ones. An empty value means "unset it".
// JSTARS_NETPLAY_AUTOSTART=charsel asks link-autostart for the route to character select; whether it runs a route or lands
// both players on the title is that lane's switch (owner decision D1, LOBBY_REVIEW F5).
inline std::vector<std::pair<std::string, std::string>> handoff_env(const Handoff& h)
{
    std::vector<std::pair<std::string, std::string>> e;
    const bool link = h.kind == HandoffKind::Link;
    e.emplace_back("JSTARS_NETPLAY", link ? (h.host ? "host:" + std::to_string(kHostPort) : std::string("join:lobby")) : std::string());
    e.emplace_back(kEnvNonce, link ? h.nonce : std::string());
    e.emplace_back(kEnvSid, link ? h.sid : std::string());
    e.emplace_back(kEnvKey, link ? h.key : std::string());
    e.emplace_back(kEnvAutostart, link ? "charsel" : std::string());
    e.emplace_back(kEnvLobbySession, link ? "1" : std::string());
    e.emplace_back(kEnvLobbyRoom, link ? h.room : std::string());
    e.emplace_back(kEnvLobbyOpen, link ? std::string() : "1");
    e.emplace_back(kEnvLobbyReason, link ? std::string() : h.reason);
    e.emplace_back(kEnvLobbyRematch, (!link && h.rematch) ? h.sid : std::string());
    e.emplace_back(kEnvLobbyRematchHost, (!link && h.rematch && h.host) ? "1" : std::string());
    e.emplace_back("JSTARS_MODE", mode_key(h.mode));
    e.emplace_back("JSTARS_HUB", "1");
    return e;
}

// A session's rematch is offered once per launcher run: a return hand-off naming a session whose rematch was offered
// before offers none (that rematch was used or declined; a played rematch is a new session with its own sid, which may
// be offered once in turn). `offered` is the launcher's memory (the last 16 sids). True when it dropped the offer.
inline bool rematch_once(Handoff& h, std::vector<std::string>& offered)
{
    if (!h.rematch) return false;
    if (std::find(offered.begin(), offered.end(), h.sid) != offered.end()) {
        h.rematch = false;
        return true;
    }
    offered.push_back(h.sid);
    if (offered.size() > 16) offered.erase(offered.begin());
    return false;
}

// The handoff for a room whose session started (the lobby side). False when the room has no usable session.
inline bool handoff_from_room(const Room& r, const std::string& build, Handoff* out)
{
    if (!r.session.present || r.you < 0 || !is_hex(r.session.sid, 32) || !room_id_ok(r.id)) return false;
    Handoff h;
    h.kind = HandoffKind::Link;
    h.host = r.session.host;
    h.nonce = r.session.nonce;
    h.sid = r.session.sid;
    h.key = is_hex(r.session.key, 32) ? r.session.key : std::string();
    h.room = r.id;
    h.mode = r.mode;
    h.build = build;
    *out = h;
    return true;
}

// The launcher will not start this side of a linked session (the player went back): tell the Worker at once, so the
// other PC's ladder sees `bye` and its player is told the other player left (LOBBY_ROOMS_API "Signalling":
// POST /v1/s/<sid>/<role>/bye {nonce}). Proof is the session nonce from the hand-off. False when the link is unusable.
// reason: a short key for the other PC ("" = none; e.g. session_save.h kByeReasonSave). Today's Worker ignores it (the
// other PC says "left before the match started"); a Worker that relays it lets the other PC say the same thing.
inline bool req_bye(const Handoff& link, Request* out, const std::string& reason = {})
{
    if (link.kind != HandoffKind::Link || !is_hex(link.sid, 32) || !is_hex(link.nonce, 16)) return false;
    Json::Value b = Json::Value::object();
    b.set("nonce", Json::Value::string(link.nonce));
    if (!reason.empty() && reason.size() <= 32) b.set("reason", Json::Value::string(reason));
    *out = Request{"POST", "/v1/s/" + link.sid + "/" + (link.host ? "host" : "join") + "/bye", Json::dump(b)};
    return true;
}

// A linked match's normal end, from the post-match state only (BRANCH_REVIEW 5): a fight was played and this side saw the
// post-match main menu, or the other side's goodbye came while this side is on that menu (both PCs reach it on the same
// frame; one says goodbye first). This side leaving, or the other side leaving in the middle of a fight, is not one:
// then the lobby says "The other player left the match." and offers no Rematch.
inline bool normal_match_end(bool leaving, bool fight_seen, bool post_match_left, bool peer_left, bool on_menu)
{
    return !leaving && fight_seen && (post_match_left || (peer_left && on_menu));
}

// The words a lobby player sees after a linked match ended or failed (UX review B2, B8): no join-code, port-forwarding,
// input-delay or relay advice (none of it is a lobby player's to act on); anything else as is. A lobby ladder's own
// "Could not reach the other player. ..." (traversal/ladder.cpp, already in lobby words, naming the firewall only when
// nothing reached this PC) passes as is. Other no-route texts come after a path was found (the handshake timed out),
// or from join-code games, so the firewall is not the likely cause: the connection type is.
inline constexpr const char* kNoRouteText =
    "Could not reach the other player. Some mobile and shared internet connections can't connect yet.";
inline std::string lobby_words(const std::string& why)
{
    const auto has = [&why](const char* w) { return why.find(w) != std::string::npos; };
    if (has("join code") || has("newest code") || has("forward") || has("UDP port") || has("shadps4.exe") || has("relay") ||
        has("VPN") || (has("Could not reach the other player") && why.rfind("Could not reach the other player. ", 0) != 0))
        return kNoRouteText;
    if (has("nput delay"))
        return "The two games use different settings. Both players need the same build.";
    return why;
}

// Back to the in-game lobby instead of a linked session (the launcher's own decision, e.g. the firewall dialog's Back):
// the same as a "return" hand-off from the linked game, with the reason shown once in the lobby. No rematch: the other
// player was told this side left.
inline Handoff back_to_lobby(const Handoff& link, const std::string& reason)
{
    Handoff h;
    h.kind = HandoffKind::Return;
    h.launch_id = link.launch_id;
    h.made_ms = link.made_ms;
    h.mode = link.mode;
    h.build = link.build;
    h.reason = utf8_cut(reason, 200);
    return h;
}

} // namespace JStars::Online::Lobby

#endif
