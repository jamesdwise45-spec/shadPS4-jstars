// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// lobby_wire.h -- the meeting Worker's rooms and quick-match API v1 (research LOBBY_ROOMS_API.md) as pure code: the
// requests the lobby makes (method, path, JSON body) and the answers it reads. No sockets, no clock: the glue sends a
// Request over HTTPS and hands the status and body back to parse(). Host test: tests/lobby_wire_test.cpp.
// Nothing here logs; error text for the player is plain words (error_text) and never repeats names or addresses.
#ifndef JSTARS_ONLINE_LOBBY_WIRE_H
#define JSTARS_ONLINE_LOBBY_WIRE_H

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "mini_json.h"
#include "mode_words.h"

namespace JStars::Online::Lobby {

enum class Mode : uint8_t { Base, Enhanced };
inline const char* mode_key(Mode m) { return m == Mode::Enhanced ? "enhanced" : "base"; }
inline const char* mode_name(Mode m) { return m == Mode::Enhanced ? "Enhanced" : "Base"; }
inline bool mode_from(const std::string& s, Mode* m)
{
    if (s == "base") { *m = Mode::Base; return true; }
    if (s == "enhanced") { *m = Mode::Enhanced; return true; }
    return false;
}

enum class RoomState : uint8_t { Open, Full, Starting, Closed };
enum class Privacy : uint8_t { Open, Code };

struct Slot {
    bool present = false;
    std::string name;
    bool ready = false;
    int rtt_ms = -1;     // this member's round trip to the meeting server as it reported it ("rtt_ms"; -1 = not sent)
};

// A reported round trip to the meeting server: whole ms, 0..kRttMaxMs, else not sent / not shown.
constexpr int kRttMaxMs = 5000;

struct Candidate {
    std::string kind;   // lan vpn ipv6 public router punch relay
    std::string ip;
    int port = 0;
};

struct Session {
    bool present = false;
    std::string nonce;   // 16 hex
    std::string sid;     // 32 hex
    bool host = false;   // role "host" (slot 0) or "join"
    std::vector<Candidate> peer_cands;
    std::string save_blob;   // joiner only, once: the host's netplay save (online/session_save.h; "" = none)
    std::string key;         // 32 hex (API v1.3): this member's own role key, the linked game's proof for signalling
                             // lists, GETs and relay (JSTARS_NETPLAY_KEY); never shown, never logged
};

struct Room {
    std::string id, code, name, build, region;
    Mode mode = Mode::Base;
    Privacy privacy = Privacy::Open;
    RoomState state = RoomState::Open;
    std::array<Slot, 2> slots{};
    int age_s = 0;
    int you = -1;        // 0 / 1 for a member's view, -1 otherwise
    Session session;
    int players() const { return (slots[0].present ? 1 : 0) + (slots[1].present ? 1 : 0); }
};

// The error codes of the API's error table, plus the transport's own failures.
enum class Err : uint8_t {
    None,
    BadRequest, BadToken, NotFound, RoomFull, Incompatible, WrongState, Expired, RateLimited, TurnUnavailable, Busy,
    SaveDiffers, // "save_differs" (requested, LOBBY_REVIEW F3): the two players' game data differ (unlocks, buttons, rules)
    TooLarge,    // "too_large": a save blob over 4096 characters / a body over 8 KB
    Unavailable, // the service is out for a long time: a non-JSON 429 / 5xx / Cloudflare page (daily free quota, LOBBY_REVIEW F2)
    Network,     // no answer: DNS, TCP, TLS or timeout (status 0 from the glue)
    BadAnswer,   // an answer we cannot read
    Unknown,     // an error code this build does not know
};

inline Err err_from(const std::string& code)
{
    static const std::pair<const char*, Err> k[] = {
        {"bad_request", Err::BadRequest}, {"bad_token", Err::BadToken}, {"not_found", Err::NotFound}, {"room_full", Err::RoomFull},
        {"incompatible", Err::Incompatible}, {"wrong_state", Err::WrongState}, {"expired", Err::Expired},
        {"rate_limited", Err::RateLimited}, {"turn_unavailable", Err::TurnUnavailable}, {"busy", Err::Busy},
        {"save_differs", Err::SaveDiffers}, {"too_large", Err::TooLarge},
        {"closed_today", Err::Unavailable}};
    for (const auto& [s, e] : k) if (code == s) return e;
    return Err::Unknown;
}
inline const char* err_key(Err e)
{
    switch (e) {
    case Err::None: return "none";
    case Err::BadRequest: return "bad_request";
    case Err::BadToken: return "bad_token";
    case Err::NotFound: return "not_found";
    case Err::RoomFull: return "room_full";
    case Err::Incompatible: return "incompatible";
    case Err::WrongState: return "wrong_state";
    case Err::Expired: return "expired";
    case Err::RateLimited: return "rate_limited";
    case Err::TurnUnavailable: return "turn_unavailable";
    case Err::Busy: return "busy";
    case Err::SaveDiffers: return "save_differs";
    case Err::Unavailable: return "unavailable";
    case Err::TooLarge: return "too_large";
    case Err::Network: return "network";
    case Err::BadAnswer: return "bad_answer";
    default: return "unknown";
    }
}
// Plain words for the player. Never the server's own message (it could change language or wording under us).
inline const char* err_text(Err e)
{
    switch (e) {
    case Err::None: return "";
    case Err::NotFound: return "That room is gone, or the code is wrong.";
    case Err::RoomFull: return "That room is full.";
    case Err::Incompatible: return "That room is on a different version or mode of the game.";
    case Err::Expired: return "That room has closed.";
    case Err::RateLimited: return "Too many tries in a short time. Wait a moment and try again.";
    case Err::Busy: return "The lobby server is full right now. Try again later.";
    case Err::SaveDiffers: return "Your game data differs from the other player's (unlocks, button settings or battle rules), "
                                  "so the online match can't start.";
    case Err::Unavailable: return "The online lobby is closed for today. It opens again at 00:00 UTC.";
    case Err::Network: return "Can't reach the lobby server. Check your internet connection.";
    case Err::BadToken: return "You are no longer in that room.";
    case Err::WrongState: return "The room changed before your choice arrived. Try again.";
    default: return "The lobby server gave an answer this version does not understand.";
    }
}

// A lobby / meeting server address the game and the launcher accept: https:// with a host, or this PC's own test Worker
// (http://127.0.0.1, then nothing, ':port' or '/'). "http://127.0.0.1.evil.example" is refused (LOBBY_REVIEW F9).
inline bool signal_url_ok(const std::string& u)
{
    static const std::string https = "https://", local = "http://127.0.0.1";
    if (u.size() > 200) return false;
    for (char c : u) if (static_cast<unsigned char>(c) <= 0x20 || static_cast<unsigned char>(c) >= 0x7F) return false;
    if (u.compare(0, https.size(), https) == 0) {
        const char c = u.size() > https.size() ? u[https.size()] : '\0';
        return c != '\0' && c != '/' && c != ':' && c != '@';
    }
    if (u.compare(0, local.size(), local) == 0) {
        const char c = u.size() > local.size() ? u[local.size()] : '\0';
        return c == '\0' || c == ':' || c == '/';
    }
    return false;
}

struct Request {
    std::string method;   // GET / POST
    std::string path;     // starts with /v1/
    std::string body;     // JSON ("" for GET)
};

struct Who {   // the caller's identity and compatibility, sent with joins and creates
    std::string pid;      // 32 hex install id
    std::string name;     // online name
    Mode mode = Mode::Base;
    std::string build;    // compatibility digest
};

namespace detail {
inline Json::Value who_body(const Who& w)
{
    Json::Value b = Json::Value::object();
    b.set("pid", Json::Value::string(w.pid));
    b.set("name", Json::Value::string(w.name));
    b.set("mode", Json::Value::string(mode_key(w.mode)));
    b.set("build", Json::Value::string(w.build));
    return b;
}
inline Json::Value token_body(const std::string& token)
{
    Json::Value b = Json::Value::object();
    b.set("token", Json::Value::string(token));
    return b;
}
inline std::string url_part(const std::string& s)
{
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
        if (plain) o += static_cast<char>(c);
        else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
    }
    return o;
}
// An id or ticket from the server goes into a path: only [0-9a-zA-Z] is accepted (anything else -> empty -> 404 path).
inline std::string safe_id(const std::string& s)
{
    for (char c : s) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return "-";
    return s.empty() ? "-" : s;
}
} // namespace detail

inline Request req_hello() { return {"GET", "/v1/hello", {}}; }
inline Request req_create(const Who& w, const std::string& room_name, Privacy p)
{
    Json::Value b = detail::who_body(w);
    b.set("room_name", Json::Value::string(room_name));
    b.set("privacy", Json::Value::string(p == Privacy::Code ? "code" : "open"));
    return {"POST", "/v1/rooms", Json::dump(b)};
}
inline Request req_list(Mode m, const std::string& build, int limit = 20)
{
    return {"GET", "/v1/rooms?mode=" + std::string(mode_key(m)) + "&build=" + detail::url_part(build) + "&limit=" + std::to_string(limit), {}};
}
inline Request req_join(const std::string& room_id, const Who& w)
{
    return {"POST", "/v1/rooms/" + detail::safe_id(room_id) + "/join", Json::dump(detail::who_body(w))};
}
inline Request req_join_code(const std::string& code, const Who& w)
{
    Json::Value b = detail::who_body(w);
    b.set("code", Json::Value::string(code));
    return {"POST", "/v1/rooms/join-code", Json::dump(b)};
}
inline Request req_leave(const std::string& room_id, const std::string& token)
{
    return {"POST", "/v1/rooms/" + detail::safe_id(room_id) + "/leave", Json::dump(detail::token_body(token))};
}
// rtt_ms: this client's round trip to the meeting server (median of its last room requests; -1 = not sent). A Worker
// without the field ignores it; one with it shows each member's value in the room's slots ("rtt_ms").
inline Request req_heartbeat(const std::string& room_id, const std::string& token, int rtt_ms = -1)
{
    Json::Value b = detail::token_body(token);
    if (rtt_ms >= 0) b.set("rtt_ms", Json::Value::number(static_cast<double>(std::min(rtt_ms, kRttMaxMs))));
    return {"POST", "/v1/rooms/" + detail::safe_id(room_id) + "/heartbeat", Json::dump(b)};
}
// save: the netplay save digest (LOBBY_REVIEW F3; "" = not sent). The Worker refuses a ready whose digest differs from the
// other slot's with save_differs (requested API change).
// save_blob: the host's (slot 0) netplay save for the joiner (LOBBY_ROOMS_API "Save blob"; "" = not sent).
inline Request req_ready(const std::string& room_id, const std::string& token, bool ready, const std::string& save = {},
                         const std::string& save_blob = {}, int rtt_ms = -1)
{
    Json::Value b = detail::token_body(token);
    b.set("ready", Json::Value::boolean(ready));
    if (rtt_ms >= 0) b.set("rtt_ms", Json::Value::number(static_cast<double>(std::min(rtt_ms, kRttMaxMs))));
    if (!save.empty()) b.set("save", Json::Value::string(save));
    if (ready && !save_blob.empty()) b.set("save_blob", Json::Value::string(save_blob));
    return {"POST", "/v1/rooms/" + detail::safe_id(room_id) + "/ready", Json::dump(b)};
}
// Back into a room with the same player after a lost link or a desync (LOBBY_REVIEW F11; requested API change): the first
// caller gets a new code room as slot 0, the second joins it. Answer as a join; 404 / 410 when the stub is gone.
inline Request req_rematch(const std::string& sid, const Who& w)
{
    Json::Value b = detail::who_body(w);
    b.set("sid", Json::Value::string(sid));
    return {"POST", "/v1/rematch", Json::dump(b)};
}
// Has the other player of session `sid` asked for a rematch already? (UX review A2; a Worker without the route answers
// not_found: the lobby then simply offers Rematch.) Answer: {"offered": bool, "name": the other player's name} and, from a
// Worker with the proposed rematch-want field, "room_ready": whether the other player's rematch room exists.
// want: this player chose Rematch and waits for the previous host's room (the previous joiner never makes it); a Worker
// with the field shows the host "<name> wants a rematch" from it. Older Workers ignore it.
inline Request req_rematch_peek(const std::string& sid, const Who& w, bool want = false)
{
    Json::Value b = detail::who_body(w);
    b.set("sid", Json::Value::string(sid));
    if (want) b.set("want", Json::Value::boolean(true));
    return {"POST", "/v1/rematch/peek", Json::dump(b)};
}
inline Request req_quick(const Who& w) { return {"POST", "/v1/quick", Json::dump(detail::who_body(w))}; }
inline Request req_quick_poll(const std::string& ticket, const std::string& token)
{
    return {"POST", "/v1/quick/" + detail::safe_id(ticket) + "/poll", Json::dump(detail::token_body(token))};
}
inline Request req_quick_cancel(const std::string& ticket, const std::string& token)
{
    return {"POST", "/v1/quick/" + detail::safe_id(ticket) + "/cancel", Json::dump(detail::token_body(token))};
}

// ---- answers ----------------------------------------------------------------------------------------------------------
inline constexpr int kMaxListRooms = 200;              // rooms kept from one list answer (the request asks for 20)
inline constexpr size_t kMaxAnswerBytes = 256 * 1024;  // a longer answer is not read (the glue's HTTP thread)

// A server number as an int, clamped first (a double outside int's range, or NaN, is undefined to cast).
inline int clamp_int(double v, int lo, int hi)
{
    if (!(v >= lo)) return lo;   // also NaN
    if (v > hi) return hi;
    return static_cast<int>(v);
}

// A room id as the launcher accepts it in the hand-off (1-32 letters and digits): anything else is not a room.
inline bool room_id_ok(const std::string& id)
{
    if (id.empty() || id.size() > 32) return false;
    for (char c : id)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return false;
    return true;
}

struct Reply {
    Err err = Err::None;
    int retry_after_s = 0;
    bool has_room = false;
    Room room;
    std::vector<Room> rooms;
    std::string token;
    bool quick_waiting = false;   // quick: state "waiting"
    std::string ticket;
    bool closed_today = false;    // the Worker's own "closed_today" (v1.3: from any endpoint, Room ones too), not a guess
    bool rematch_offered = false; // rematch peek: the other player already asked
    std::string rematch_name;     // rematch peek: the other player's name
    bool has_rematch_room = false;   // rematch peek: the answer says whether the other player's room exists ("room_ready")
    bool rematch_room = false;
    bool has_room_mode = false;   // an "incompatible" answer that names the room's mode ("room_mode"; a Worker that sends it)
    Mode room_mode = Mode::Base;
    bool ok() const { return err == Err::None; }
};

inline bool parse_room(const Json::Value& j, Room& r)
{
    if (!j.is_object()) return false;
    r = Room{};
    r.id = j.get_str("id");
    r.code = j.get_str("code");
    r.name = j.get_str("name");
    r.build = j.get_str("build");
    r.region = j.get_str("region");
    if (!room_id_ok(r.id) || !mode_from(j.get_str("mode"), &r.mode)) return false;
    r.privacy = j.get_str("privacy") == "code" ? Privacy::Code : Privacy::Open;
    const std::string st = j.get_str("state");
    r.state = st == "full" ? RoomState::Full : st == "starting" ? RoomState::Starting : st == "closed" ? RoomState::Closed : RoomState::Open;
    if (const Json::Value* s = j.find("slots"); s && s->is_array()) {
        for (size_t i = 0; i < s->arr.size() && i < 2; i++) {
            const Json::Value& x = s->arr[i];
            if (!x.is_object()) continue;
            r.slots[i].present = true;
            r.slots[i].name = x.get_str("name");
            r.slots[i].ready = x.get_bool("ready");
            if (const Json::Value* t = x.find("rtt_ms"); t && t->is_number() && t->num >= 0 && t->num <= kRttMaxMs)
                r.slots[i].rtt_ms = static_cast<int>(t->num + 0.5);
        }
    }
    r.age_s = clamp_int(j.get_num("age_s"), 0, 1 << 30);
    if (const Json::Value* y = j.find("you"); y && y->is_number()) r.you = y->num == 1 ? 1 : 0;
    if (const Json::Value* s = j.find("session"); s && s->is_object()) {
        Session& se = r.session;
        se.nonce = s->get_str("nonce");
        se.sid = s->get_str("sid");
        se.host = s->get_str("role") == "host";
        se.save_blob = s->get_str("save_blob");
        if (se.save_blob.size() > 4096) se.save_blob.clear();   // the server's own limit; never trusted
        se.key = s->get_str("key");
        bool hex32 = se.key.size() == 32;
        for (char c : se.key) hex32 = hex32 && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
        if (!hex32) se.key.clear();   // v1.2 servers send none: the linked game then has no list / relay proof
        bool hex16 = se.nonce.size() == 16;
        for (char c : se.nonce) hex16 = hex16 && ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
        se.present = hex16;
        if (const Json::Value* c = s->find("peer_cands"); c && c->is_array()) {
            for (const auto& x : c->arr) {
                if (!x.is_object()) continue;
                if (se.peer_cands.size() >= 16) break;
                se.peer_cands.push_back(Candidate{x.get_str("k"), x.get_str("ip"), clamp_int(x.get_num("port"), 0, 65535)});
            }
        }
    }
    return true;
}

// status: the HTTP status (0 = no answer). body: the answer's text.
inline Reply parse(int status, const std::string& body)
{
    Reply r;
    if (status == 0) { r.err = Err::Network; return r; }
    Json::Value j;
    const bool json = Json::parse(body, j) && j.is_object();
    if (status < 200 || status > 299) {
        // Our Worker always answers errors in JSON. Anything else in front of it (the platform's own error page when the
        // daily free quota is used up, error 1027; a 5xx page) means the service is out for a long time.
        if (!json) { r.err = (status == 429 || status >= 500) ? Err::Unavailable : Err::BadAnswer; return r; }
        r.err = err_from(j.get_str("error"));
        r.closed_today = j.get_str("error") == "closed_today";
        r.retry_after_s = clamp_int(j.get_num("retry_after_s"), 0, 86400);
        if (r.err == Err::Unknown && status == 429) r.err = Err::RateLimited;
        if (r.err == Err::Incompatible) r.has_room_mode = mode_from(j.get_str("room_mode"), &r.room_mode);
        return r;
    }
    if (!json) { r.err = Err::BadAnswer; return r; }
    r.token = j.get_str("token");
    r.ticket = j.get_str("ticket");
    r.quick_waiting = j.get_str("state") == "waiting";
    r.rematch_offered = j.get_bool("offered");
    r.rematch_name = j.get_str("name");
    if (const Json::Value* rm = j.find("room_ready"); rm && rm->is_bool()) r.has_rematch_room = true, r.rematch_room = rm->b;
    if (const Json::Value* room = j.find("room")) {
        if (!parse_room(*room, r.room)) { r.err = Err::BadAnswer; return r; }
        r.has_room = true;
    }
    if (const Json::Value* rooms = j.find("rooms"); rooms && rooms->is_array()) {
        for (const auto& x : rooms->arr) {
            if (static_cast<int>(r.rooms.size()) >= kMaxListRooms) break;
            Room rm;
            if (parse_room(x, rm)) r.rooms.push_back(std::move(rm));
        }
    }
    return r;
}

// Base and Enhanced never play each other (owner 2026-12-04): the sentence that names both modes.
inline std::string mode_mismatch_text(Mode room, Mode yours)
{
    return ModeMismatchText("This room", mode_name(room), mode_name(yours));
}
// A join refused as "incompatible": both modes named when the answer (or the room we picked) tells the room's mode; a
// same-mode refusal is the release; otherwise (an answer without the room's mode) both causes, with the player's mode.
inline std::string incompatible_text(const Reply& r, Mode yours, bool known = false, Mode known_room = Mode::Base)
{
    const bool has = r.has_room_mode || known;
    const Mode room = r.has_room_mode ? r.room_mode : known_room;
    if (has && room != yours) return mode_mismatch_text(room, yours);
    if (has) return "That room is on a different release of the game. Both players need the same release.";
    return std::string("That room is on a different mode or release of the game. You are on ") + mode_name(yours) +
           ": both players need the same mode (change Mode in the launcher) and the same release.";
}

// The player-facing text for an answer: err_text, with the wait the server asked for when it gave one.
inline std::string reply_text(const Reply& r)
{
    if (r.err == Err::Busy && r.retry_after_s > 0 && r.retry_after_s <= 15) {
        // v1.3: an unexpected server error or a short overload ("busy", retry_after_s 5): not "closed for today"
        return "The lobby server is busy. Try again in a few seconds.";
    }
    if ((r.err == Err::Busy || r.err == Err::RateLimited) && r.retry_after_s > 0) {
        const int m = (r.retry_after_s + 59) / 60;
        return r.err == Err::Busy ? (r.retry_after_s < 60 ? std::string("The lobby server is full right now. Try again in a minute.")
                                                          : "The lobby server is full right now. Try again in " + std::to_string(m) + " minutes.")
                                  : std::string(err_text(r.err));
    }
    return err_text(r.err);
}

// A name from the server, made safe to paint (LOBBY_REVIEW F8): the server is never trusted. Printable ASCII and the Latin-1
// letters (the game's system font has them) are kept; anything else (bidi and other format characters, combining marks,
// private use, emoji, invalid UTF-8) becomes '?'; the server's markup set (API v1.3) is dropped. Runs of spaces collapse, the ends are trimmed, at most max_chars characters;
// empty -> fallback.
inline std::string display_name(const std::string& in, int max_chars, const char* fallback)
{
    std::string out;
    int n = 0;
    bool space = false;
    for (size_t i = 0; i < in.size() && n < max_chars;) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        uint32_t cp = 0;
        int len = 1;
        if (c < 0x80) cp = c;
        else if ((c & 0xE0) == 0xC0) cp = c & 0x1F, len = 2;
        else if ((c & 0xF0) == 0xE0) cp = c & 0x0F, len = 3;
        else if ((c & 0xF8) == 0xF0) cp = c & 0x07, len = 4;
        else cp = 0xFFFD;
        bool ok = cp != 0xFFFD && i + len <= in.size();
        for (int k = 1; ok && k < len; k++) {
            const unsigned char cc = static_cast<unsigned char>(in[i + k]);
            ok = (cc & 0xC0) == 0x80;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (ok && len > 1 && cp < (len == 2 ? 0x80u : len == 3 ? 0x800u : 0x10000u)) ok = false;   // overlong
        i += ok ? len : 1;
        if (ok && (cp == ' ' || cp == 0xA0)) {
            if (!out.empty() && !space) { out += ' '; n++; }
            space = true;
            continue;
        }
        // the server's markup set (API v1.3 "Names"): dropped, as the server drops them
        if (ok && cp < 0x80 && std::string_view("%\\<>{}[]~^|\"`").find(static_cast<char>(cp)) != std::string_view::npos)
            continue;
        space = false;
        const bool ascii = ok && cp > 0x20 && cp < 0x7F;
        const bool latin1 = ok && cp >= 0xC0 && cp <= 0xFF && cp != 0xD7 && cp != 0xF7;
        if (ascii) out += static_cast<char>(cp);
        else if (latin1) { out += static_cast<char>(0xC0 | (cp >> 6)); out += static_cast<char>(0x80 | (cp & 0x3F)); }
        else out += '?';
        n++;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out.empty() ? std::string(fallback) : out;
}

// The room code as typed: upper case, O->0, I/L->1, U dropped is NOT done (U is simply not in the alphabet).
inline bool code_char(char c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z' && c != 'I' && c != 'L' && c != 'O' && c != 'U'); }
inline std::string normalize_code(const std::string& in)
{
    std::string o;
    for (char c : in) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        if (c == ' ' || c == '-') continue;
        o += c;
    }
    return o;
}
inline constexpr int kCodeLen = 6;
inline bool code_valid(const std::string& code)
{
    if (static_cast<int>(code.size()) != kCodeLen) return false;
    for (char c : code) if (!code_char(c)) return false;
    return true;
}

} // namespace JStars::Online::Lobby

#endif
