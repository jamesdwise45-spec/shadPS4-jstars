// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/online/online_rooms.h: the ROOM_LIST parse (a reply captured from re-psn's own server code, and a fuzz loop),
// the Matching2 attribute pack, the room tag (toolkit patch 7943: only shown fields, never an address), old-build rooms listed with "?",
// the netcode labels (the best netcode only for a tag of this build; 3 vs 3 coming later, its tab disabled), the list model (newest first, tabs,
// pages, pacing, a lost answer given up, staleness), Quick Play and the ping text. No game, no server, no sockets.
#include "../online_rooms.h"
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
using namespace jor;

static void put16(std::string& s, unsigned v) { s += (char)(v >> 8); s += (char)v; }
static void put32(std::string& s, uint32_t v) { put16(s, v >> 16); put16(s, v & 0xFFFF); }
static void put64(std::string& s, uint64_t v) { put32(s, (uint32_t)(v >> 32)); put32(s, (uint32_t)v); }
static std::string attr_int(uint16_t id, uint32_t v) { std::string s; put16(s, id); s += (char)0; put32(s, v); return s; }
static std::string attr_bin(uint16_t id, const std::string& b) { std::string s; put16(s, id); s += (char)1; put16(s, (unsigned)b.size()); s += b; return s; }
struct R { uint64_t id; const char* owner; int cur, max; uint32_t flags; std::string ext; };
static std::string room_list(int total, const std::vector<R>& rs)
{
    std::string s; put16(s, total); put16(s, (unsigned)rs.size());
    for (const R& r : rs) {
        put64(s, r.id);
        char o[16] = {}; std::strncpy(o, r.owner, 16); s.append(o, 16);
        s += (char)r.cur; s += (char)r.max; put32(s, r.flags); put16(s, (unsigned)r.ext.size()); s += r.ext;
    }
    return s;
}
static WirePage parse(const std::string& s) { WirePage p; CHECK(parse_room_list((const uint8_t*)s.data(), s.size(), &p)); return p; }
static std::string unhex(const char* h) { std::string s; for (; h[0] && h[1]; h += 2) { unsigned v; std::sscanf(h, "%2x", &v); s += (char)v; } return s; }
static std::string tag(uint32_t build, Mode m, bool rb, const char* host, const char* name = "") { Advert a; a.build = build; a.mode = m; a.resim = rb; a.host = host; a.name = name; return attr_bin(kAdvertAttr, make_advert(a)); }

// A ROOM_LIST payload from re-psn 0.8.0's own server code (server/rooms.go searchRooms over loopback, a Go test in a scratch copy, 2026-11-28):
// rooms 1 alice (2/4, the game-like pack 0x4C=7, 0x55="abc"), 2 carol (1/4, the same pack and the tag "jsr=1;ver=1234abcd;mode=1v1;rb=1;
// host=carol;name=Friday"), 3 gina (1/4, a tag whose host is hank: a former owner's), 4 dave (1/4, no external data); erin's full 2-place
// room and another title's room are not listed.
static const char* kCaptured =
    "000400040000000000000001616c6963650000000000000000000000020400000000000f004c0000000007005501000361626300000000000000026361726f6c"
    "0000000000000000000000010400000000004b004c000000000700550100036162634a530100376a73723d313b7665723d31323334616263643b6d6f64653d31"
    "76313b72623d313b686f73743d6361726f6c3b6e616d653d467269646179000000000000000367696e610000000000000000000000000104000000000048004c"
    "000000000700550100036162634a530100346a73723d313b7665723d31323334616263643b6d6f64653d3276323b72623d313b686f73743d68616e6b3b6e616d"
    "653d476f6e650000000000000004646176650000000000000000000000000104000000000000";

int main()
{
    // ---- the captured server reply ----
    {
        const std::string s = unhex(kCaptured);
        WirePage p = parse(s);
        CHECK(p.total == 4 && p.rooms.size() == 4);
        CHECK(p.rooms[0].id == 1 && p.rooms[0].owner == "alice" && p.rooms[0].cur == 2 && p.rooms[0].max == 4 && p.rooms[0].external == attr_int(0x4C, 7) + attr_bin(0x55, "abc"));
        CHECK(p.rooms[3].id == 4 && p.rooms[3].owner == "dave" && p.rooms[3].external.empty());
        Context c; c.own_build = 0x1234abcdu;
        RoomList L(c);
        L.requested(0);
        L.apply(p, 0, 100);
        const std::vector<RoomEntry> v = L.rooms();
        CHECK(v.size() == 4 && v[0].id == 4 && v[1].id == 3 && v[2].id == 2 && v[3].id == 1);   // newest first
        const RoomEntry& carol = v[2];
        CHECK(carol.tagged && carol.mode == Mode::M1v1 && carol.display_name() == "Friday" && carol.ver == Ver::Match && carol.rb == Rb::Yes && carol.resim);
        CHECK(std::string(carol.version_text()) == "Same version" && carol.mode_label() == "1 vs 1");
        // old builds' rooms, and gina's room whose tag names a host who left: listed, mode / name / version "?", the best netcode never claimed
        for (const RoomEntry* e : { &v[0], &v[1], &v[3] }) {
            CHECK(!e->tagged && e->mode_label() == "?" && e->display_name() == "?" && std::string(e->version_text()) == "Not shown");
            CHECK(e->rb != Rb::Yes && !e->resim);
        }
        CHECK(v[0].rb == Rb::Maybe && std::string(v[0].netcode) == "Best netcode if you both run the same version.");   // dave: 2 humans with me
        CHECK(v[1].rb == Rb::Maybe && v[1].host == "gina");                                                  // hank's tag is ignored
        CHECK(v[3].rb == Rb::No && std::string(v[3].netcode).rfind("Game netcode", 0) == 0);      // alice: 3 humans at setting 2
        CHECK(v[0].tab_mode == Mode::M1v1 && v[3].tab_mode == Mode::M2v2);
        CHECK(L.count(Tab::T1v1) == 3 && L.count(Tab::T2v2) == 1 && L.count(Tab::T3v3) == 0 && L.rooms_open() == 4);
        RoomEntry q;
        CHECK(L.quick_pick(Tab::All, &q) && q.id == 2);                   // only the tagged room of this build
        Context other = c; other.own_build = 1; L.set_context(other);
        L.apply(p, 0, 200);
        CHECK(L.rooms()[2].ver == Ver::Other && !L.rooms()[2].resim && !L.quick_pick(Tab::All, &q));
    }
    // ---- fuzz: truncations, flipped bytes and random lengths never crash, never read past the end ----
    {
        const std::string base = unhex(kCaptured);
        std::mt19937 rng(12345);
        int ok = 0, bad = 0;
        for (size_t cut = 0; cut <= base.size(); cut++) {   // every truncation: only the full reply parses
            std::vector<uint8_t> b(base.begin(), base.begin() + cut);
            WirePage p; const bool r = parse_room_list(b.empty() ? nullptr : b.data(), b.size(), &p);
            CHECK(r == (cut == base.size()));
            if (!r) CHECK(p.rooms.empty() && p.total == 0);
        }
        for (int i = 0; i < 20000; i++) {
            std::vector<uint8_t> b(base.begin(), base.end());
            const int flips = 1 + (int)(rng() % 6);
            for (int k = 0; k < flips; k++) b[rng() % b.size()] = (uint8_t)rng();
            if (rng() % 3 == 0) b.resize(rng() % (b.size() + 1));
            if (rng() % 5 == 0) for (int k = 0; k < 40; k++) b.push_back((uint8_t)rng());
            WirePage p;
            if (parse_room_list(b.empty() ? nullptr : b.data(), b.size(), &p)) {
                ok++;
                size_t sum = 4; for (const WireRoom& w : p.rooms) { sum += 32 + w.external.size(); CHECK(w.owner.size() <= 16); (void)parse_attrs(w.external); (void)advert_of(w.external, w.owner); }
                CHECK(sum == b.size());
                RoomList L; L.apply(p, 0, 1); (void)L.rooms(Tab::T1v1);
            } else bad++;
            std::string blob((const char*)b.data(), b.size());
            for (const Attr& a : parse_attrs(blob)) CHECK(a.kind == 0 || a.bin.size() <= blob.size());
            (void)parse_advert(blob);
        }
        CHECK(ok > 0 && bad > 0);
        std::printf("online_rooms_test: fuzz %d parsed, %d refused\n", ok, bad);
    }
    // ---- wire details ----
    {
        const std::string s = room_list(3, { { 41, "Alice", 1, 4, 0, attr_int(0x4C, 7) }, { 42, "Bob_the_sixteen!", 2, 4, 0x80000000u, "" } });
        WirePage p = parse(s);
        CHECK(p.rooms[1].owner == "Bob_the_sixteen!" && p.rooms[1].flags == 0x80000000u);   // a full 16-byte name without a NUL
        CHECK(parse_attrs(attr_int(1, 2).substr(0, 5)).empty());
        WirePage q;
        CHECK(parse_room_list((const uint8_t*)"\0\0\0\0", 4, &q) && q.total == 0 && q.rooms.empty());
    }
    // ---- the tag: only shown fields, never an address, never 3v3 ----
    {
        Advert a; a.build = 0x1234abcdu; a.mode = Mode::M2v2; a.resim = true; a.host = "carol"; a.name = "  Friday;night=fights|:  ";
        const std::string t = make_advert(a);
        CHECK(t == "jsr=1;ver=1234abcd;mode=2v2;rb=1;host=carol;name=Fridaynightfights");
        const Advert b = parse_advert(t);
        CHECK(b.ok && b.build == 0x1234abcdu && b.mode == Mode::M2v2 && b.resim && b.host == "carol" && b.name == "Fridaynightfights");
        Advert nh = a; nh.host = ""; CHECK(make_advert(nh).empty());                       // no host name: no tag
        nh.host = "bad name"; CHECK(make_advert(nh).empty());
        CHECK(!parse_advert("jsr=1;ver=00000001;mode=2v2;rb=1").ok);                      // a tag without host= counts as none
        // only for its own host (case does not matter, as on the server)
        const std::string ext1 = attr_bin(kAdvertAttr, t);
        CHECK(advert_of(ext1, "Carol").ok && !advert_of(ext1, "bob").ok);
        Advert ip = a; ip.name = "join 192.168.1.20 now";
        CHECK(make_advert(ip) == "jsr=1;ver=1234abcd;mode=2v2;rb=1;host=carol");          // a name holding an address is dropped whole
        for (const char* bad : { "v10.0.0.1", "192 168 1 5", "192-168-1-5", "at 192,168,1,5", "3232235781", "c0a80105", "C0A80105 room",
                                 "myhouse.duckdns.org", "go to a.b.c", "1.2.3" }) {
            ip.name = bad; CHECK(make_advert(ip).find("name") == std::string::npos);
        }
        for (const char* good : { "Friday fights", "Round 1.2", "Mr.Smith", "Team 2 vs 3", "1v1 only", "Best of 5", "beef" }) {
            ip.name = good; CHECK(make_advert(ip).find(std::string("name=") + good) != std::string::npos);
        }
        ip.name = "host:36100"; CHECK(make_advert(ip).find(':') == std::string::npos);    // no ':' (no host:port)
        CHECK(has_dotted_quad("a1.2.3.4") && has_dotted_quad("10.0.0.255") && has_dotted_quad("1 2 3 4") && !has_dotted_quad("1.2.3") && !has_dotted_quad("1..2.3.4") && !has_dotted_quad("1234.1.1.1") && !has_dotted_quad(""));
        Advert six = a; six.mode = Mode::M3v3;
        CHECK(make_advert(six).empty());                                                    // 3v3: coming later, never tagged
        Advert none = a; none.mode = Mode::Unknown; CHECK(make_advert(none).empty());
        Advert l = a; l.name = std::string(40, 'x');
        CHECK(parse_advert(make_advert(l)).name.size() == kNameMax && make_advert(l).size() <= kAdvertMax);
        // a later build's keys are ignored; malformed ones are refused
        CHECK(parse_advert("jsr=1;mode=2v2;ver=00000001;host=x;new=x").ok);
        CHECK(parse_advert("jsr=1;ver=00000001;mode=1v1;host=x;rtt=45;lock=1").ok);   // the dropped design fields of b998174 are simply ignored
        CHECK(!parse_advert("jsr=2;ver=00000001;mode=2v2").ok && !parse_advert("jsr=1;ver=0000001;mode=2v2").ok && !parse_advert("jsr=1;ver=00000001;mode=4v4").ok);
        CHECK(!parse_advert("jsr=1;ver=00000001;mode=2v2;name=" + std::string(300, 'x')).ok);   // over the toolkit's 200 bytes
        const std::string ext = attr_int(0x4C, 1) + attr_bin(0x55, "zz") + attr_bin(kAdvertAttr, t);
        CHECK(advert_of(ext, "carol").ok && !advert_of(attr_int(0x4C, 1), "carol").ok && !advert_of(attr_int(kAdvertAttr, 1), "carol").ok);
    }
    // ---- netcode labels ----
    {
        for (int p = 1; p <= 6; p++) for (int mp = 2; mp <= 4; mp++) for (int v = 0; v < 3; v++) CHECK(netcode_for(Mode::M3v3, (Ver)v, true, true, p, mp).rb == Rb::No);
        CHECK(netcode_for(Mode::M2v2, Ver::Match, true, true, 2, 2).rb == Rb::Yes);
        CHECK(netcode_for(Mode::M2v2, Ver::Match, true, true, 3, 2).rb == Rb::No && netcode_for(Mode::M2v2, Ver::Match, true, true, 4, 4).rb == Rb::Yes);
        CHECK(netcode_for(Mode::M1v1, Ver::Unknown, false, false, 2, 2).rb == Rb::Maybe);
        CHECK(netcode_for(Mode::M2v2, Ver::Unknown, false, false, 3, 2).rb == Rb::No);   // over the setting: the game's own netcode whatever the build
        CHECK(netcode_for(Mode::M1v1, Ver::Other, true, true, 2, 2).rb == Rb::No);
        CHECK(netcode_for(Mode::M1v1, Ver::Match, true, false, 2, 2).rb == Rb::No);       // the host turned the best netcode off
        CHECK(!tab_enabled(Tab::T3v3) && tab_enabled(Tab::T1v1) && std::string(tab_note(Tab::T3v3)) == "Coming later" && std::string(tab_text(Tab::T3v3)) == "3 vs 3");
    }
    // ---- entries and tabs (a future 3v3 tag is listed under All only, never the best netcode, never Quick Play) ----
    {
        Context c; c.own_build = 0xaaaa0001u; c.max_players_setting = 2;
        const std::string tag3 = attr_bin(kAdvertAttr, "jsr=1;ver=aaaa0001;mode=3v3;rb=1;host=Mid;name=Six");   // only a later build could write it
        RoomList L(c);
        L.requested(1000);
        L.apply(parse(room_list(6, {
            { 5, "Old", 1, 4, 0, "" },
            { 7, "Rv", 1, 2, 0x40000000u, "rb=1;ver=00000001" },          // a resim rendezvous room: never listed
            { 9, "New", 1, 4, 0, tag(c.own_build, Mode::M1v1, true, "New", "Duel") },
            { 8, "Mid", 2, 6, 0, tag3 },
            { 10, "Big", 2, 4, 0, tag(c.own_build, Mode::M2v2, true, "Big") },
            { 6, "Full", 4, 4, 0, "" } })), 0, 2000);                    // raced full: dropped
        const std::vector<RoomEntry> all = L.rooms();
        CHECK(all.size() == 4 && all[0].id == 10 && all[1].id == 9 && all[2].id == 8 && all[3].id == 5);
        CHECK(L.count(Tab::T1v1) == 2 && L.count(Tab::T2v2) == 1 && L.count(Tab::T3v3) == 0 && L.rooms(Tab::T3v3).empty());   // 9 (tag) and 5 (2 humans)
        CHECK(all[2].mode == Mode::M3v3 && !all[2].resim && std::string(all[2].netcode) == "3 vs 3: coming later" && all[2].players_text() == "2/6");
        CHECK(!all[0].resim && all[1].resim);   // 10: I would be the 3rd human at setting 2
        CHECK(L.rooms_open() == 5);                   // the server's 6, less the rendezvous room
        RoomEntry q;
        CHECK(L.quick_pick(Tab::All, &q) && q.id == 9 && !L.quick_pick(Tab::T3v3, &q) && !L.quick_pick(Tab::T2v2, &q));
        c.max_players_setting = 4; L.set_context(c);
        L.apply(parse(room_list(1, { { 10, "Big", 2, 4, 0, tag(c.own_build, Mode::M2v2, true, "Big") } })), 0, 2100);
        CHECK(L.quick_pick(Tab::All, &q) && q.id == 10);
        CHECK(L.newest(10).size() == 1);
        // FIX (test15 review 5, open item): a tagged 1 vs 1 room of this build that holds 2 is full, even though the server shows 4 places and
        // (3-4 player best netcode on) its netcode reads Best netcode: Quick Play never picks it, and the fullest-first rule falls to the room with a place
        L.apply(parse(room_list(3, { { 20, "Duo", 2, 4, 0, tag(c.own_build, Mode::M1v1, true, "Duo") },
                                     { 21, "Solo", 1, 4, 0, tag(c.own_build, Mode::M1v1, true, "Solo") },
                                     { 22, "Two", 2, 4, 0, tag(c.own_build, Mode::M2v2, true, "Two") } })), 0, 2200);
        CHECK(L.rooms().size() == 3 && L.rooms()[2].id == 20 && L.rooms()[2].rb == Rb::Yes && !L.rooms()[2].has_place());
        CHECK(L.rooms()[1].has_place() && L.rooms()[0].has_place());
        CHECK(L.quick_pick(Tab::All, &q) && q.id == 22);                 // 2v2 with 2: the fullest with a place
        CHECK(L.quick_pick(Tab::T1v1, &q) && q.id == 21);                // never 20 (2 of 2)
        L.apply(parse(room_list(1, { { 20, "Duo", 2, 4, 0, tag(c.own_build, Mode::M1v1, true, "Duo") } })), 0, 2300);
        CHECK(!L.quick_pick(Tab::All, &q) && !L.quick_pick(Tab::T1v1, &q));   // only the full 1 vs 1 room: none
        RoomEntry u; u.members = 2; u.max = 4; CHECK(u.has_place());          // no tag: the server's places
        u.members = 4; CHECK(!u.has_place());
        u.mode = Mode::M1v1; u.members = 1; u.max = 2; CHECK(u.has_place()); u.members = 2; CHECK(!u.has_place());
    }
    // ---- the list: pacing, lost answers, pages, staleness ----
    {
        RoomList L;
        CHECK(L.query_due(0) && L.next_start() == 0 && !L.has_data() && L.rooms_open() == -1 && L.updated_text(0) == "Not updated yet" && L.stale(0));
        L.requested(1000);
        CHECK(!L.query_due(1500, true) && L.updated_text(1200) == "Searching...");
        L.apply(parse(room_list(1, { { 1, "A", 1, 4, 0, "" } })), 0, 2000);
        CHECK(L.updated_text(2500) == "updated just now" && L.updated_text(2000 + 12000) == "updated 12 s ago");
        CHECK(L.updated_text(2000 + 125000) == "updated 2 min ago" && L.updated_text(2000 + 4000000) == "updated over an hour ago");
        CHECK(!L.stale(2000 + 15000) && L.stale(2000 + 15001));
        CHECK(!L.query_due(2000 + 4000) && L.query_due(2000 + 4000, true) && L.query_due(1000 + 5000 + 1000));
        // a lost answer: given up after kLostMs, the old list stays, and the next request may go
        L.requested(10000);
        CHECK(!L.query_due(19999, true) && L.in_flight());
        CHECK(L.query_due(20000, true) && !L.in_flight() && L.error() == "no answer from the server" && L.rooms().size() == 1);
        L.requested(20000);
        L.failed("bad list");
        CHECK(!L.query_due(21000, true) && L.query_due(22000, true) && L.error() == "bad list");
        // pages: count < total asks for the next page at once, published when complete, a lost page restarts the refresh
        RoomList P;
        std::vector<R> first, second;
        for (int i = 1; i <= 3; i++) first.push_back({ (uint64_t)i, "A", 1, 4, 0, "" });
        for (int i = 4; i <= 5; i++) second.push_back({ (uint64_t)i, "B", 1, 4, 0, "" });
        second.push_back({ 2, "A", 1, 4, 0, "" });   // shifted by a room that closed: kept once
        P.requested(0);
        P.apply(parse(room_list(6, first)), 0, 100);
        CHECK(!P.has_data() && P.next_start() == 3 && P.query_due(100));
        P.requested(100);
        P.apply(parse(room_list(6, second)), 3, 200);
        CHECK(P.has_data() && P.rooms().size() == 5 && P.rooms()[0].id == 5 && P.next_start() == 0 && P.rooms_open() == 6);
        P.requested(9000);
        P.apply(parse(room_list(9, first)), 0, 9100);
        CHECK(P.next_start() == 3);
        P.requested(9100);
        CHECK(P.query_due(9100 + RoomList::kLostMs) && P.next_start() == 0 && P.rooms().size() == 5);   // the cut refresh is dropped, the last full list stays
        P.requested(30000);
        P.apply(parse(room_list(0, {})), 0, 30100);
        CHECK(P.has_data() && P.rooms().empty() && P.rooms_open() == 0);
        // more than 100 rooms: pages up to kMaxRooms
        RoomList M;
        uint64_t t = 50000;
        for (int page = 0; page < 5 && (page == 0 || M.next_start()); page++) {
            const int start = M.next_start();
            std::vector<R> rs; for (int i = 0; i < 100; i++) rs.push_back({ (uint64_t)(start + i + 1), "X", 1, 4, 0, "" });
            M.requested(t); M.apply(parse(room_list(450, rs)), start, t); t += 10;
        }
        CHECK(M.has_data() && (int)M.rooms().size() == RoomList::kMaxRooms && M.rooms_open() == 450);
    }
    // ---- ping: our own round trip only ----
    {
        CHECK(signal_bars(-1) == 0 && signal_bars(0) == 5 && signal_bars(39) == 5 && signal_bars(40) == 4 && signal_bars(119) == 3 && signal_bars(179) == 2 && signal_bars(180) == 1);
        CHECK(std::string(ping_verdict(60)) == "Server close" && std::string(ping_verdict(200)) == "Server far" && std::string(ping_verdict(-1)) == "Ping shows after you join");
        CHECK(ping_text(70, true) == "~70 ms" && ping_text(-1, true) == "-- ms");
        RttWindow w;
        CHECK(w.best() == -1);
        w.add(80); w.add(-1); w.add(45); w.add(300);
        CHECK(w.best() == 45);
        for (int i = 0; i < 8; i++) w.add(60);
        CHECK(w.best() == 60);   // the 45 has left the last 8
    }
    CHECK(server_norm(" Play.Example.org:36100 ") == "play.example.org" && server_norm("a:36200") == "a:36200" && server_norm("") == "");
    if (fails) { std::printf("%d failure(s)\n", fails); return 1; }
    std::printf("online_rooms_test: all passed\n");
    return 0;
}
