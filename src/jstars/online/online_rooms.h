// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported unchanged in logic from the project's earlier port (see THIRD_PARTY_CODE.md). Its comments describe that port's room
// server (re-psn) and glue files; on PS4 the glue feeds it from our lobby server's SearchRoom reply (research ONLINE_MENUS_SPEC, OM2).
// online_rooms.h -- ENHANCEMENT (online menus, layout B data): the room list model of the Rooms page and the hub's "Rooms open" /
// "updated N s ago" / Newest peek, the room tag (toolkit patch 7943) and the ping text. Header only, no OS calls, no game memory, no sockets:
// src/jstars/online/tests/online_rooms_test.cpp runs it on the host. The glue that feeds it is jsp_online_roomdata.cpp.
//
// Source of the data: re-psn's ROOM_LIST (docs/api.md "Rooms", v0.8.0), the answer to SEARCH_ROOMS start u16 | max u16: the rooms of the
// caller's communication id that are not full and not invite-only, oldest first. Per room: room_id u64 | owner online_id[16] | cur u8 | max u8 |
// flags u32 | external blob. For the game's own Friendly Match rooms the external blob is the toolkit's Matching2 attribute pack (sceNpMatching2.c
// attrs_pack: id u16 | kind u8 | int u32, or bin u16 len + bytes). There is no mode, name, version or ping in it.
//
// The room tag (patch 7943; off unless JSTARS_ROOM_ADVERT=1 until the lead's two-copy check on the public server, then the fork turns it on):
// this build appends ONE bin attribute kAdvertAttr (0x4A53), last, to the external data of the rooms it creates:
// "jsr=1;ver=<build>;mode=1v1|2v2;rb=0|1;host=<host's online name>[;name=<room name>]". Only what the Rooms page shows (the host's name is in
// ROOM_LIST anyway): no address, port, user id or round trip. A tag whose host is not the room's owner now (the host left, and an older
// build kept the room data) is taken as no tag.
// A room of an older build (no tag) is listed too: its mode, name and version show as "?", and it is never said to get the best netcode.
//
// What a room's mode means (jsp_net_native.cpp versus notes): every Friendly Match room has 4 places and every fight is 2 vs 2 fighters, empty
// places are COM. "1 vs 1" is the host's choice of 2 humans (each with a COM partner), "2 vs 2" of 3-4 humans. A room without a tag goes in the
// 1 vs 1 tab while it would have 2 humans with this player, else in 2 vs 2 (its mode still shows "?"). 3 vs 3 is coming later (the user's
// decision): its tab is disabled, a 3v3 room never gets the best netcode, and this build never tags a room 3v3.
#ifndef JSTARS_ONLINE_ROOMS_H
#define JSTARS_ONLINE_ROOMS_H

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace jor {

// ---- shared small helpers (also used by online_recent.h and online_code.h) ----
inline uint32_t fnv1a(const std::string& s)
{
    uint32_t h = 2166136261u;
    for (char ch : s) { h ^= (uint8_t)ch; h *= 16777619u; }
    return h;
}
inline std::string lower(std::string s)
{
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}
// The re-psn server as the player typed it (repsn.ini server=host[:port]), normalised so "Host", "host" and "host:36100" are one server.
inline std::string server_norm(const std::string& s)
{
    std::string v = lower(s);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
    size_t a = 0; while (a < v.size() && (v[a] == ' ' || v[a] == '\t')) a++;
    v = v.substr(a);
    if (v.size() > 6 && v.compare(v.size() - 6, 6, ":36100") == 0 && std::count(v.begin(), v.end(), ':') == 1) v.resize(v.size() - 6);
    return v;
}

// ---- modes and tabs ----
enum class Mode { Unknown = 0, M1v1 = 1, M2v2 = 2, M3v3 = 3 };
inline const char* mode_text(Mode m) { return m == Mode::M1v1 ? "1 vs 1" : m == Mode::M2v2 ? "2 vs 2" : m == Mode::M3v3 ? "3 vs 3" : "?"; }
inline const char* mode_key(Mode m) { return m == Mode::M1v1 ? "1v1" : m == Mode::M2v2 ? "2v2" : m == Mode::M3v3 ? "3v3" : "?"; }
inline Mode mode_from_key(const std::string& k) { return k == "1v1" ? Mode::M1v1 : k == "2v2" ? Mode::M2v2 : k == "3v3" ? Mode::M3v3 : Mode::Unknown; }

enum class Tab { All = 0, T1v1 = 1, T2v2 = 2, T3v3 = 3 };
constexpr int kTabs = 4;
inline const char* tab_text(Tab t) { return t == Tab::T1v1 ? "1 vs 1" : t == Tab::T2v2 ? "2 vs 2" : t == Tab::T3v3 ? "3 vs 3" : "All rooms"; }
// the 3 vs 3 tab is shown disabled ("coming later") until 3v3 online is ready
inline bool tab_enabled(Tab t) { return t != Tab::T3v3; }
inline const char* tab_note(Tab t) { return tab_enabled(t) ? "" : "Coming later"; }

// ---- netcode per room (an honest label; nothing here turns anything on) ----
enum class Ver { Unknown = 0, Match = 1, Other = 2 };
enum class Rb { No = 0, Yes = 1, Maybe = 2 };   // Maybe: an untagged room (an older build, version unknown)
struct Netcode { Rb rb = Rb::No; const char* text = ""; };
// mode: the room's tab mode; tagged / host_rb: whether it has a tag and the tag's rb; players: the humans the fight would have with this
// player; max_players_setting: this PC's 3-4 player netcode setting (jsp4::max_players: 2..4). jsp_net_repsn.h refuses the best netcode on any build
// mismatch (no fallback), so only a tag with this build's version can say Best netcode.
inline Netcode netcode_for(Mode mode, Ver ver, bool tagged, bool host_rb, int players, int max_players_setting)
{
    if (mode == Mode::M3v3) return { Rb::No, "3 vs 3: coming later" };
    if (ver == Ver::Other) return { Rb::No, "Other version: game netcode" };
    if (tagged && !host_rb) return { Rb::No, "Game netcode (host's choice)" };
    if (players > 2 && players > max_players_setting) return { Rb::No, "Game netcode: the best netcode for 3-4 players is off on your PC." };
    if (ver == Ver::Unknown) return { Rb::Maybe, "Best netcode if you both run the same version." };
    if (players > 2) return { Rb::Yes, "Best netcode (3-4 players)" };
    return { Rb::Yes, "Best netcode" };
}

// ---- the wire: ROOM_LIST and the Matching2 attribute pack ----
struct WireRoom { uint64_t id = 0; std::string owner; int cur = 0, max = 0; uint32_t flags = 0; std::string external; };
struct WirePage { int total = 0; std::vector<WireRoom> rooms; };
namespace detail {
inline uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
inline uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
inline uint64_t be64(const uint8_t* p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
}  // namespace detail
// The ROOM_LIST payload as psnr_msg.data holds it (without the request id): total u16 | count u16 | count x entry. false = malformed
// (short, an entry past the end, or bytes left over); *out is then cleared.
inline bool parse_room_list(const uint8_t* d, size_t n, WirePage* out)
{
    out->total = 0; out->rooms.clear();
    if (!d || n < 4) return false;
    const int total = detail::be16(d), count = detail::be16(d + 2);
    size_t p = 4;
    std::vector<WireRoom> v;
    for (int i = 0; i < count; i++) {
        if (p + 32 > n) return false;
        WireRoom r;
        r.id = detail::be64(d + p);
        for (size_t k = 0; k < 16 && d[p + 8 + k]; k++) { const char c = (char)d[p + 8 + k]; r.owner += (c >= 0x20 && c < 0x7F) ? c : '?'; }
        r.cur = d[p + 24]; r.max = d[p + 25]; r.flags = detail::be32(d + p + 26);
        const size_t l = detail::be16(d + p + 30);
        if (p + 32 + l > n) return false;
        r.external.assign((const char*)d + p + 32, l);
        p += 32 + l;
        v.push_back(r);
    }
    if (p != n) return false;
    out->total = total; out->rooms.swap(v);
    return true;
}
struct Attr { uint16_t id = 0; uint8_t kind = 0; uint32_t num = 0; std::string bin; };
// The toolkit's attribute pack (every attribute, no cap: the toolkit's own reader stops at 16). A truncated tail is dropped.
inline std::vector<Attr> parse_attrs(const std::string& blob)
{
    std::vector<Attr> v;
    const uint8_t* p = (const uint8_t*)blob.data();
    size_t i = 0;
    while (i + 3 <= blob.size()) {
        Attr a; a.id = detail::be16(p + i); a.kind = p[i + 2]; i += 3;
        if (a.kind == 0) { if (i + 4 > blob.size()) break; a.num = detail::be32(p + i); i += 4; }
        else { if (i + 2 > blob.size()) break; const size_t l = detail::be16(p + i); i += 2; if (i + l > blob.size()) break; a.bin.assign((const char*)p + i, l); i += l; }
        v.push_back(a);
    }
    return v;
}

// ---- the room tag (toolkit patch 7943) ----
constexpr uint16_t kAdvertAttr = 0x4A53;   // 'J' 'S': outside the SDK's external ids 0x004C..0x0056
constexpr size_t kAdvertMax = 200;         // PS3_M2_ADVERT_MAX
constexpr size_t kNameMax = 24;
struct Advert { bool ok = false; uint32_t build = 0; Mode mode = Mode::Unknown; bool resim = false; std::string host, name; };
namespace detail {
inline bool is_digit(char c) { return c >= '0' && c <= '9'; }
inline bool is_alpha(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
inline bool is_hex(char c) { return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
}  // namespace detail
// Four groups of 1-3 digits, each split from the next by ONE character that is not a letter or digit ("1.2.3.4", "192 168 1 5",
// "192-168-1-5", "192,168,1,5"): an IPv4 address in any spelling.
inline bool has_dotted_quad(const std::string& s)
{
    using namespace detail;
    for (size_t i = 0; i < s.size(); i++) {
        if (!is_digit(s[i]) || (i && is_digit(s[i - 1]))) continue;
        size_t j = i; int groups = 0;
        for (;;) {
            const size_t d0 = j; while (j < s.size() && is_digit(s[j])) j++;
            if (j == d0 || j - d0 > 3) break;
            groups++;
            if (groups == 4) return true;
            if (j + 1 < s.size() && !is_digit(s[j]) && !is_alpha(s[j]) && is_digit(s[j + 1])) j++; else break;
        }
    }
    return false;
}
// What could be an address in a room name: a dotted quad in any spelling (above), a run of 8 or more digits ("3232235781"), a run of 8 or
// more hex digits ("c0a80105"), or a host name (two or more dots between letters or digits: "myhouse.duckdns.org").
inline bool looks_like_address(const std::string& s)
{
    using namespace detail;
    if (has_dotted_quad(s)) return true;
    size_t dig = 0, hex = 0;
    for (char c : s) {
        dig = is_digit(c) ? dig + 1 : 0;
        hex = is_hex(c) ? hex + 1 : 0;
        if (dig >= 8 || hex >= 8) return true;
    }
    for (size_t i = 0; i < s.size(); i++) {   // a token like a.b.c
        if (!(is_alpha(s[i]) || is_digit(s[i]))) continue;
        size_t j = i; int dots = 0;
        while (j < s.size() && (is_alpha(s[j]) || is_digit(s[j]) || s[j] == '-' || (s[j] == '.' && j + 1 < s.size() && (is_alpha(s[j + 1]) || is_digit(s[j + 1]))))) { dots += s[j] == '.'; j++; }
        if (dots >= 2) return true;
        i = j;
    }
    return false;
}
// an online name as the server keeps it (np_psnr: 3-16 letters, digits, '-' or '_'; looser here: 1-16)
inline bool valid_host(const std::string& h)
{
    if (h.empty() || h.size() > 16) return false;
    for (char c : h) if (!(detail::is_alpha(c) || detail::is_digit(c) || c == '-' || c == '_')) return false;
    return true;
}
// a room name: printable ASCII without ; = | : , spaces trimmed, at most kNameMax; "" when it could hold an address (looks_like_address)
inline std::string clean_name(const std::string& s)
{
    std::string o;
    for (char c : s) if (c >= 0x20 && c < 0x7F && c != ';' && c != '=' && c != '|' && c != ':') o += c;
    while (!o.empty() && o.back() == ' ') o.pop_back();
    size_t a = 0; while (a < o.size() && o[a] == ' ') a++;
    o = o.substr(a);
    if (o.size() > kNameMax) o.resize(kNameMax);
    return looks_like_address(o) ? std::string() : o;
}
// The tag this build writes: only 1v1 or 2v2 (3v3 is coming later: no tag mode), only shown fields, and the host's online name. "" = no tag.
inline std::string make_advert(const Advert& a)
{
    if ((a.mode != Mode::M1v1 && a.mode != Mode::M2v2) || !valid_host(a.host)) return std::string();
    char b[64];
    std::snprintf(b, sizeof b, "jsr=1;ver=%08x;mode=%s;rb=%d", (unsigned)a.build, mode_key(a.mode), a.resim ? 1 : 0);
    std::string s = b;
    s += ";host=" + a.host;
    const std::string n = clean_name(a.name);
    if (!n.empty()) s += ";name=" + n;
    return s.size() <= kAdvertMax ? s : std::string();
}
// Lenient on order and unknown keys (a later build may add some); strict on "jsr=1" first, a valid ver and a known mode.
inline Advert parse_advert(const std::string& s)
{
    Advert a;
    if (s.size() > kAdvertMax || (s.compare(0, 6, "jsr=1;") != 0 && s != "jsr=1")) return a;
    bool have_ver = false;
    size_t i = 0;
    while (i < s.size()) {
        size_t e = s.find(';', i); if (e == std::string::npos) e = s.size();
        const std::string kv = s.substr(i, e - i); i = e + 1;
        const size_t q = kv.find('='); if (q == std::string::npos) continue;
        const std::string k = kv.substr(0, q), v = kv.substr(q + 1);
        if (k == "ver") {
            if (v.size() != 8 || v.find_first_not_of("0123456789abcdef") != std::string::npos) return Advert();
            a.build = (uint32_t)std::strtoul(v.c_str(), nullptr, 16); have_ver = true;
        }
        else if (k == "mode") a.mode = mode_from_key(v);
        else if (k == "rb") a.resim = v == "1";
        else if (k == "name") a.name = clean_name(v);
        else if (k == "host") a.host = valid_host(v) ? v : std::string();
    }
    a.ok = have_ver && a.mode != Mode::Unknown && !a.host.empty();
    return a;
}
// The external pack of a room owned by `owner` (ROOM_LIST): its tag, if any, and only when the tag's host is that owner (case-insensitive,
// as re-psn compares names): a former owner's tag says nothing about the room now.
inline Advert advert_of(const std::string& external, const std::string& owner)
{
    for (const Attr& x : parse_attrs(external)) {
        if (x.id != kAdvertAttr || x.kind != 1) continue;
        const Advert a = parse_advert(x.bin);
        return a.ok && lower(a.host) == lower(owner) ? a : Advert();
    }
    return Advert();
}
// A port resim rendezvous room (jsp_net_repsn.h: flag bit 30 and "rb=1;ver=..."): not a room a player joins from the list.
inline bool is_rendezvous(const WireRoom& r) { return (r.flags & 0x40000000u) && r.external.compare(0, 9, "rb=1;ver=") == 0; }

// ---- one room as the page shows it ----
struct Context { uint32_t own_build = 0; int max_players_setting = 2; };
struct RoomEntry {
    uint64_t id = 0;
    std::string host;          // the owner's online name (ROOM_LIST)
    std::string name;          // the tag's room name ("" = none: shown "?")
    int members = 0, max = 0;
    uint32_t flags = 0;
    Mode mode = Mode::Unknown; // the tag's mode (Unknown = no tag: shown "?")
    Mode tab_mode = Mode::Unknown;   // the tab it is listed in: the tag's mode, else by the humans it would have with this player
    bool tagged = false;
    Ver ver = Ver::Unknown; uint32_t build = 0;
    Rb rb = Rb::No; bool resim = false; const char* netcode = "";   // for the fight this PC would join (members + 1 humans)
    std::string display_name() const { return name.empty() ? std::string("?") : name; }
    std::string mode_label() const { return mode_text(mode); }
    const char* version_text() const { return ver == Ver::Match ? "Same version" : ver == Ver::Other ? "Another version" : "Not shown"; }
    std::string players_text() const { return std::to_string(members) + "/" + std::to_string(max); }
    // FIX (test15 review 5, open item): a free place for one more player. A tagged 1 vs 1 room is full with 2 even when the server shows
    // 4 places (the game makes every room with 4: a third human would land in a 1 vs 1 fight). Quick Play and its fallback both use this.
    bool has_place() const { return members < (mode == Mode::M1v1 && max > 2 ? 2 : max); }
};
inline RoomEntry make_entry(const WireRoom& w, const Context& c)
{
    RoomEntry e;
    e.id = w.id; e.host = w.owner; e.members = w.cur; e.max = w.max; e.flags = w.flags;
    const Advert a = advert_of(w.external, w.owner);
    const int humans = (std::min)(e.members + 1, e.max > 0 ? e.max : e.members + 1);
    if (a.ok) {
        e.tagged = true; e.mode = a.mode; e.tab_mode = a.mode; e.name = a.name;
        e.build = a.build; e.ver = a.build == c.own_build ? Ver::Match : Ver::Other;
    }
    else e.tab_mode = humans <= 2 ? Mode::M1v1 : Mode::M2v2;
    const Netcode n = netcode_for(e.tab_mode, e.ver, e.tagged, a.resim, humans, c.max_players_setting);
    e.rb = n.rb; e.resim = n.rb == Rb::Yes; e.netcode = n.text;
    return e;
}
inline bool in_tab(const RoomEntry& e, Tab t) { return tab_enabled(t) && (t == Tab::All || (int)e.tab_mode == (int)t); }

// ---- ping: this game's own round trip to the server (the room list request's send-to-reply time), shown with "~" ----
// It is not the round trip to the host (nothing can measure that before joining without the host's address), only a floor of it.
// round 1's 5 steps: < 40, < 80, < 120, < 180, more; 0 = unknown
inline int signal_bars(int ms) { return ms < 0 ? 0 : ms < 40 ? 5 : ms < 80 ? 4 : ms < 120 ? 3 : ms < 180 ? 2 : 1; }
inline const char* ping_verdict(int ms)
{
    // FIX (text review): this is the ping to the server, the same for every room: no verdict about the fight
    return ms < 0 ? "Ping shows after you join" : ms < 150 ? "Server close" : "Server far";
}
inline std::string ping_text(int ms, bool estimate) { return ms < 0 ? std::string("-- ms") : (estimate ? "~" : "") + std::to_string(ms) + " ms"; }
// the smallest of the last 8 round trips (one slow reply does not move the figure)
class RttWindow {
public:
    void add(int ms) { if (ms < 0) return; v_[n_++ % 8] = ms; }
    int best() const { int b = -1; for (int i = 0; i < (n_ < 8 ? n_ : 8); i++) if (b < 0 || v_[i] < b) b = v_[i]; return b; }
private:
    int v_[8] = {}; int n_ = 0;
};

// ---- the list: query pacing, pages, sort, tabs, staleness ----
class RoomList {
public:
    static constexpr uint64_t kMinQueryMs = 2000;    // never more often (the toolkit refuses closer refreshes too, PS3_M2_LIST_MIN_MS)
    static constexpr uint64_t kAutoRefreshMs = 5000; // while the page is open (re-psn's status page refreshes every 5 s)
    static constexpr uint64_t kStaleMs = 15000;      // older than this: the page says so
    static constexpr uint64_t kLostMs = 10000;       // an answer that has not come by then is given up (PS3_M2_LIST_LOST_MS)
    static constexpr int kMaxRooms = 300;            // pages of at most kPageMax, while count < total
    static constexpr int kPageMax = 100;             // the max of one SEARCH_ROOMS

    explicit RoomList(const Context& c = Context()) : c_(c) {}
    void set_context(const Context& c) { c_ = c; }
    // Send a SEARCH_ROOMS now? (none in flight, the last one at least kMinQueryMs ago, the list older than kAutoRefreshMs or forced).
    // A refresh that is still paging asks for its next page at once. A request with no answer for kLostMs is given up here.
    bool query_due(uint64_t now, bool force = false)
    {
        if (in_flight_) {
            if (now - asked_at_ < kLostMs) return false;
            failed("no answer from the server");
        }
        if (partial_) return true;
        if (asked_ && now - asked_at_ < kMinQueryMs) return false;
        return force || !updated_ || now - updated_at_ >= kAutoRefreshMs;
    }
    // The start of the next SEARCH_ROOMS: 0 for a new refresh, the rooms seen so far for the next page of a refresh whose list was cut (count < total)
    int next_start() const { return partial_ ? seen_ : 0; }
    bool in_flight() const { return in_flight_; }
    void requested(uint64_t now) { in_flight_ = true; asked_ = true; asked_at_ = now; }
    // One ROOM_LIST answer for SEARCH_ROOMS(start): start 0 replaces the list, a later start adds its rooms (by id, once).
    void apply(const WirePage& p, int start, uint64_t now)
    {
        in_flight_ = false; error_.clear();
        if (start == 0) { pending_.clear(); seen_ = 0; skipped_ = 0; }
        total_ = p.total;
        for (const WireRoom& w : p.rooms) {
            seen_++;
            if (is_rendezvous(w)) { skipped_++; continue; }
            if (w.cur >= w.max) continue;   // the server lists open rooms only; a racing join may fill one
            if (std::any_of(pending_.begin(), pending_.end(), [&](const RoomEntry& e) { return e.id == w.id; })) continue;
            if ((int)pending_.size() < kMaxRooms) pending_.push_back(make_entry(w, c_));
        }
        partial_ = (int)p.rooms.size() > 0 && seen_ < total_ && seen_ < kMaxRooms;
        if (!partial_) {   // the refresh is complete: publish it, newest first (re-psn room ids count up)
            rooms_ = pending_;
            std::sort(rooms_.begin(), rooms_.end(), [](const RoomEntry& a, const RoomEntry& b) { return a.id > b.id; });
            updated_ = true; updated_at_ = now; open_ = (std::max)(0, total_ - skipped_);
        }
    }
    // The request failed (no answer, an ERROR, a malformed list): the last list stays, with its age.
    void failed(const std::string& why) { in_flight_ = false; partial_ = false; error_ = why; }

    std::vector<RoomEntry> rooms(Tab t = Tab::All) const
    {
        std::vector<RoomEntry> v;
        for (const RoomEntry& e : rooms_) if (in_tab(e, t)) v.push_back(e);
        return v;
    }
    int count(Tab t) const { int n = 0; for (const RoomEntry& e : rooms_) n += in_tab(e, t) ? 1 : 0; return n; }
    // Quick Play (port side): a room of the tab that gets the best netcode for sure (a tag with this build's version), with a free place (has_place:
    // never a tagged 1 vs 1 room that holds 2); the fullest first
    // (it starts soonest), then the newest. false = none (the page offers Create a Room).
    bool quick_pick(Tab t, RoomEntry* out) const
    {
        const RoomEntry* best = nullptr;
        for (const RoomEntry& e : rooms_) {   // newest first already
            if (!in_tab(e, t) || e.rb != Rb::Yes || e.ver != Ver::Match || !e.has_place()) continue;
            if (!best || e.members > best->members) best = &e;
        }
        if (best && out) *out = *best;
        return best != nullptr;
    }
    // the hub's "Newest" peek
    std::vector<RoomEntry> newest(size_t n) const { std::vector<RoomEntry> v(rooms_.begin(), rooms_.begin() + (std::min)(n, rooms_.size())); return v; }
    // "Rooms open": the server's count of open rooms of this game (rendezvous rooms taken out), -1 before the first answer
    int rooms_open() const { return updated_ ? open_ : -1; }
    bool has_data() const { return updated_; }
    bool stale(uint64_t now) const { return !updated_ || now - updated_at_ > kStaleMs; }
    const std::string& error() const { return error_; }
    uint64_t age_ms(uint64_t now) const { return updated_ && now >= updated_at_ ? now - updated_at_ : 0; }
    std::string updated_text(uint64_t now) const
    {
        if (!updated_) return in_flight_ ? "Searching..." : "Not updated yet";
        const uint64_t s = age_ms(now) / 1000;
        if (s < 2) return "updated just now";
        if (s < 60) return "updated " + std::to_string(s) + " s ago";
        if (s < 3600) return "updated " + std::to_string(s / 60) + " min ago";
        return "updated over an hour ago";
    }
private:
    Context c_;
    std::vector<RoomEntry> rooms_, pending_;
    int total_ = 0, seen_ = 0, skipped_ = 0, open_ = 0;
    bool in_flight_ = false, partial_ = false, asked_ = false, updated_ = false;
    uint64_t asked_at_ = 0, updated_at_ = 0;
    std::string error_;
};

}  // namespace jor

#endif
