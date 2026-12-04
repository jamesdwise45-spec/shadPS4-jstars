// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported unchanged in logic from the project's earlier port (see THIRD_PARTY_CODE.md). Its comments describe that port's room
// server (re-psn) and glue files; on PS4 the glue feeds it from our lobby server's SearchRoom reply (research ONLINE_MENUS_SPEC, OM2).
// online_code.h -- ENHANCEMENT (online menus, Join with Code; not wired to a menu yet): a short code for a public Friendly Match room.
// Header only, pure functions: src/jstars/online/tests/online_code_test.cpp runs it on the host.
//
// A port room code is 9 symbols of re-psn's own code alphabet (docs/api.md "Invite-only rooms": 0-9 and A-Z without I L O U), shown as
// "ABC-DEF-GHJ". It holds 45 bits, most significant first:
//   1 bit  format (0; a 1 is a later format: "update the game")
//   25 bits the room id (re-psn room ids count up from 1 per server run, so 1..33,554,431; a larger id has no code)
//   5 bits  server hint: the low bits of FNV-1a of the normalised server (jor::server_norm), so a code of another server says so
//   4 bits  host hint: the low bits of FNV-1a of the host's online name, lower case, checked against the room list's owner before joining
//           (re-psn reuses room ids after a restart: a stale code then names someone else's room, and this catches 15 of 16 of them)
//   10 bits CRC-10 (x^10+x^9+x^5+x^4+x+1) of the 35 bits above: every burst of up to 10 bits is caught, so every single wrong symbol
//           and every swap of two neighbouring symbols is refused as a typo.
// No address of a player is in it. Reading is lenient as re-psn's is: case does not matter, '-' and spaces are ignored, O reads as 0, I and L as 1.
// An 8-symbol code is re-psn's own invite-only room code (SET_ROOM_ACCESS / JOIN_BY_CODE): Kind::ServerInvite, handed on as it is (the toolkit's
// Matching2 has no JOIN_BY_CODE path yet), but only when typed plain or as 4-4 (the server's form). 8 symbols in any other grouping (3-3-2,
// 3-2-3, 2-3-3: one of ours with a character dropped) is Kind::MissingChar, so a typo never reaches the server's miss limits (re-psn closes a
// connection after 5 wrong codes in 60 s). Joining a port code reuses the Discord Join path: the runtime's join target (patch 7924) and the
// menu drive (jsp_net_native.cpp), exactly as jsp_discord_state.h decode_join's JoinReq.
#ifndef JSTARS_ONLINE_CODE_H
#define JSTARS_ONLINE_CODE_H

#include "online_rooms.h"
#include <cstdint>
#include <string>
#include <vector>

namespace jocode {

constexpr const char* kAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
constexpr int kSymbols = 9;
constexpr int kInviteSymbols = 8;   // re-psn's own invite code
constexpr uint64_t kRoomMax = (1ull << 25) - 1;

inline uint32_t crc10(uint64_t v, int nbits)
{
    uint32_t r = 0;
    for (int i = nbits - 1; i >= 0; i--) {
        const uint32_t fb = ((r >> 9) ^ (uint32_t)(v >> i)) & 1u;
        r = (r << 1) & 0x3FFu;
        if (fb) r ^= 0x233u;
    }
    return r;
}
inline uint32_t server_hint(const std::string& server) { return jor::fnv1a(jor::server_norm(server)) & 0x1Fu; }
inline uint32_t host_hint(const std::string& host) { return jor::fnv1a(jor::lower(host)) & 0x0Fu; }

// "" when there is no code: no server, room 0 or above kRoomMax, no host name
inline std::string encode(const std::string& server, uint64_t room, const std::string& host)
{
    if (jor::server_norm(server).empty() || room == 0 || room > kRoomMax || host.empty()) return {};
    const uint64_t payload = (room << 9) | (uint64_t)server_hint(server) << 4 | host_hint(host);   // format bit 0 on top
    const uint64_t word = payload << 10 | crc10(payload, 35);
    std::string s;
    for (int i = kSymbols - 1; i >= 0; i--) s += kAlphabet[(word >> (5 * i)) & 31u];
    return s;
}
// "ABC-DEF-GHJ" for showing (any 9-symbol code); other lengths come back as they are
inline std::string pretty(const std::string& code)
{
    if (code.size() != (size_t)kSymbols) return code;
    return code.substr(0, 3) + "-" + code.substr(3, 3) + "-" + code.substr(6, 3);
}
// upper case, '-' and spaces dropped, O -> 0, I / L -> 1; false on any other character (U included)
inline bool normalise(const std::string& in, std::string* out)
{
    std::string s;
    for (char c : in) {
        if (c == '-' || c == ' ' || c == '\t') continue;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        bool ok = false; for (const char* a = kAlphabet; *a; a++) ok = ok || *a == c;
        if (!ok) return false;
        s += c;
    }
    *out = s; return true;
}

enum class Kind { Room, ServerInvite, Empty, BadChar, BadLength, Typo, NewerFormat, BadRoom, WrongServer, MissingChar };
inline const char* kind_text(Kind k)
{
    switch (k) {
    case Kind::Room: return "a room code";
    case Kind::ServerInvite: return "a server invite code";
    case Kind::Empty: return "type the code";
    case Kind::BadChar: return "Codes use letters and digits only.";
    case Kind::BadLength: return "a room code has 9 characters";
    case Kind::Typo: return "that code has a typo: check it with the host";
    case Kind::NewerFormat: return "that code is from a newer version of the game";
    case Kind::BadRoom: return "that code names no room";
    case Kind::WrongServer: return "that room is on another server (Online Settings)";
    case Kind::MissingChar: return "a character is missing: a room code has 9 (ABC-DEF-GHJ)";
    }
    return "?";
}
struct Decoded { Kind kind = Kind::Empty; uint64_t room = 0; uint32_t host_hint = 0; std::string code; /* normalised */ };
// A typed code checked against this game's server ("" = none set: the server hint is then not checked, the caller asks for a server first).
inline Decoded decode(const std::string& typed, const std::string& my_server)
{
    Decoded d;
    std::string s;
    if (!normalise(typed, &s)) { d.kind = Kind::BadChar; return d; }
    d.code = s;
    if (s.empty()) { d.kind = Kind::Empty; return d; }
    if (s.size() == (size_t)kInviteSymbols) {
        std::vector<size_t> g; size_t run = 0;   // the typed grouping: runs of symbols between '-' and spaces
        for (char c : typed) { if (c == '-' || c == ' ' || c == '	') { if (run) g.push_back(run); run = 0; } else run++; }
        if (run) g.push_back(run);
        d.kind = (g.size() == 1 || (g.size() == 2 && g[0] == 4 && g[1] == 4)) ? Kind::ServerInvite : Kind::MissingChar;
        return d;
    }
    if (s.size() != (size_t)kSymbols) { d.kind = Kind::BadLength; return d; }
    uint64_t w = 0;
    for (char c : s) { uint64_t v = 0; for (; kAlphabet[v] != c; v++) {} w = w << 5 | v; }
    const uint64_t payload = w >> 10;
    if (crc10(payload, 35) != (uint32_t)(w & 0x3FFu)) { d.kind = Kind::Typo; return d; }
    if (payload >> 34) { d.kind = Kind::NewerFormat; return d; }
    d.room = (payload >> 9) & kRoomMax;
    d.host_hint = (uint32_t)(payload & 0x0Fu);
    if (!d.room) { d.kind = Kind::BadRoom; return d; }
    if (!jor::server_norm(my_server).empty() && ((payload >> 4) & 0x1Fu) != server_hint(my_server)) { d.kind = Kind::WrongServer; return d; }
    d.kind = Kind::Room;
    return d;
}
// Before joining: the listed room's owner must fit the code's host hint (else the room id was reused, or the code is for another server)
inline bool host_matches(const Decoded& d, const std::string& owner) { return d.kind == Kind::Room && host_hint(owner) == d.host_hint; }

}  // namespace jocode

#endif
