// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/online/online_recent.h: the Recent opponents store. Opt-in switch, newest first, one entry per name and server,
// the cap, refused names (the resim client's name form undone only when it is one), no IP literal ever stored, and the salted server tag (no unsalted
// hash, 16 bits only for an IP server, a sweep of nearby addresses finds many candidates), the file round trip (bad lines skipped, a hand edit
// cannot smuggle an address), a safe save (a failed save keeps the old file and leaves no .tmp), the invite key. No game; files in argv[1].
#include "../online_recent.h"
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <set>
#include <string>
#ifdef _WIN32
#  include <direct.h>
#  define make_dir(p) _mkdir(p)
#  define remove_dir(p) _rmdir(p)
#else
#  include <sys/stat.h>
#  define make_dir(p) mkdir(p, 0755)
#  define remove_dir(p) rmdir(p)
#endif
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
using namespace jorc;
using jor::Mode;

static std::string read_all(const std::string& p)
{
    std::FILE* f = std::fopen(p.c_str(), "rb"); if (!f) return "<none>";
    std::string s; char b[4096]; size_t n; while ((n = std::fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
    std::fclose(f); return s;
}
static bool exists(const std::string& p) { std::FILE* f = std::fopen(p.c_str(), "rb"); if (f) std::fclose(f); return f != nullptr; }
static std::string hex32(uint32_t v) { char b[12]; std::snprintf(b, sizeof b, "%08x", (unsigned)v); return b; }
static std::string hex64(uint64_t v) { char b[20]; std::snprintf(b, sizeof b, "%016llx", (unsigned long long)v); return b; }

int main(int argc, char** argv)
{
    const std::string salt = "0123456789abcdef";
    // switches
    CHECK(!enabled(nullptr) && !enabled("") && !enabled("0") && enabled("1") && !enabled("10") && !enabled("yes"));
    CHECK(cap_of(nullptr) == kDefaultCap && cap_of("5") == 5 && cap_of("0") == kDefaultCap && cap_of("21") == kDefaultCap && cap_of("7x") == kDefaultCap && cap_of("20") == 20);
    // names: the resim client's name form is undone only when the caller says it is one
    CHECK(valid_name("Bob") && valid_name("a_b-c9") && !valid_name("") && !valid_name("seventeen_chars_x") && !valid_name("bad name") && !valid_name("x|y"));
    CHECK(player_name("Bob-rb", true) == "Bob" && player_name("Bob-rb", false) == "Bob-rb" && player_name("Bob", true) == "Bob");
    CHECK(player_name("LongNamePla-1a2b", true).empty() && player_name("Some_player-abcd", false) == "Some_player-abcd");   // a real name with '-' at 11 is kept
    CHECK(player_name("Some_player-WXYZ", true) == "Some_player-WXYZ");   // not the hashed form (upper case): kept
    // host names: never an IP literal
    CHECK(host_name_of("Play.Example.org:36100") == "play.example.org" && host_name_of("myserver") == "myserver" && host_name_of("localhost:36200") == "localhost");
    CHECK(host_name_of("203.0.113.7").empty() && host_name_of("203.0.113.7:36100").empty() && host_name_of("[2001:db8::1]:36100").empty() && host_name_of("2001:db8::1").empty());
    CHECK(host_name_of("fe80::abcd").empty() && host_name_of("0x7f.1").empty() && host_name_of("a.0x7f").empty() && host_name_of("bad host").empty());
    // the label kept in clear: only the shipped service's name (a dynamic-DNS home name never)
    const std::string svc = "play.example.org";
    CHECK(server_label("Play.Example.org:36100", svc) == "play.example.org" && server_label("myhouse.duckdns.org", svc).empty() && server_label("other.org", svc).empty());
    CHECK(server_label("play.example.org", "").empty() && server_label("203.0.113.7", "203.0.113.7").empty());   // no service shipped / an IP service: nothing in clear
    // the salted tag: 64 bits for the service, 16 for anything else
    CHECK(server_tag("Play.Example.org", salt, svc) == server_tag("play.example.org:36100", salt, svc) && server_tag("play.example.org", salt, svc) != server_tag("other.org", salt, svc));
    CHECK(server_tag("play.example.org", salt, svc).size() == 16 && server_tag("myhouse.duckdns.org", salt, svc).size() == 4 && server_tag("203.0.113.9", salt, svc).size() == 4);
    CHECK(server_tag("", salt, svc).empty() && server_tag("a.org", "short", svc).empty());
    CHECK(server_tag("play.example.org", salt, svc) != server_tag("play.example.org", "fedcba9876543210", svc));   // another install: other tags
    {   // the hashed forms of the address are not in the tag: no unsalted FNV-1a 32 or 64 of it, with or without the port
        const std::string t = server_tag("203.0.113.9", salt, svc);
        for (const char* form : { "203.0.113.9", "203.0.113.9:36100" }) {
            CHECK(t != hex32(jor::fnv1a(form)) && t != hex64(fnv64(form)) && hex32(jor::fnv1a(form)).find(t) == std::string::npos && hex64(fnv64(form)).find(t) == std::string::npos);
        }
        // even with the salt, a sweep of 2^20 nearby addresses finds about 16 that give the same 16-bit tag: the address cannot be read back
        int same = 0;
        for (uint32_t ip = 0; ip < (1u << 20); ip++) {
            const std::string a = "203." + std::to_string((ip >> 16) & 255) + "." + std::to_string((ip >> 8) & 255) + "." + std::to_string(ip & 255);
            same += server_tag(a, salt, svc) == t ? 1 : 0;
        }
        CHECK(same >= 4);
        std::printf("online_recent_test: %d of 1048576 nearby addresses give the same tag as 203.0.113.9\n", same);
    }
    CHECK(new_salt() != new_salt() && valid_salt(new_salt()) && RecentStore().salt() != RecentStore().salt());
    // invite key: the same on both PCs (each has its own salt), differs per pair and per server
    CHECK(invite_key("Alice", "bob", "s.org") == invite_key("BOB", "alice", "S.org:36100"));
    CHECK(invite_key("Alice", "Bob", "s.org") != invite_key("Alice", "Carol", "s.org") && invite_key("Alice", "Bob", "s.org") != invite_key("Alice", "Bob", "t.org"));
    // when
    CHECK(when_text(1000, 1030) == "just now" && when_text(1000, 1000 + 300) == "5 min ago" && when_text(1000, 1000 + 7200) == "2 h ago");
    CHECK(when_text(1000, 1000 + 90000) == "yesterday" && when_text(1000, 1000 + 4 * 86400) == "4 days ago" && when_text(1000, 1000 + 90 * 86400) == "a while ago" && when_text(2000, 1000) == "just now");

    // the store
    RecentStore st(3, salt, "other.net");   // the package's shipped service: other.net
    CHECK(st.salt() == salt);
    CHECK(st.add("Bob", false, Mode::M1v1, 100, "s.org", 41, "Me"));
    CHECK(st.add("Carol-rb", true, Mode::M2v2, 200, "s.org", 42, "Me"));
    CHECK(!st.add("me", false, Mode::M1v1, 250, "s.org", 42, "Me"));        // this player
    CHECK(!st.add("bad name", false, Mode::M1v1, 250, "s.org", 42, "Me"));
    CHECK(!st.add("Dan", false, Mode::M1v1, 250, "", 42, "Me"));            // no server
    CHECK(!st.add("LongNamePla-1a2b", true, Mode::M1v1, 250, "s.org", 42, "Me"));   // the resim client's hash of a long name: unknown player
    CHECK(st.list().size() == 2 && st.list()[0].name == "Carol" && st.list()[1].name == "Bob");
    CHECK(st.add("bob", false, Mode::M2v2, 300, "S.ORG:36100", 43, "Me"));  // the same player again: moved to the top, refreshed
    CHECK(st.list().size() == 2 && st.list()[0].name == "bob" && st.list()[0].when == 300 && st.list()[0].mode == Mode::M2v2 && st.list()[0].room == 43);
    CHECK(st.add("Bob", false, Mode::M1v1, 310, "other.net", 7, "Me"));     // the same name on another server is another entry
    CHECK(st.add("Eve", false, Mode::M2v2, 400, "203.0.113.9", 8, "Me"));   // a server by address: a 16-bit tag only, no label
    CHECK(st.list().size() == 3 && st.list()[0].name == "Eve" && st.list()[0].server_label.empty() && st.list()[0].server_tag == server_tag("203.0.113.9", salt, "other.net"));
    CHECK(st.list()[1].server_label == "other.net" && st.list()[1].server_tag.size() == 16 && st.list()[2].server_label.empty() && st.list()[2].server_tag.size() == 4);   // s.org: not the service
    CHECK(st.list()[2].name == "bob");                                      // Carol fell off (cap 3)
    CHECK(st.on_server("s.org").size() == 1 && st.on_server("other.net").size() == 1 && st.on_server("203.0.113.9").size() == 1);
    // nothing of an address in the file, plain or hashed
    const std::string text = st.serialize();
    CHECK(text.find("203.0.113.9") == std::string::npos && text.find("v2|Eve|2v2|400|") != std::string::npos && text.find("# salt=" + salt + "\n") != std::string::npos);
    CHECK(text.find(hex32(jor::fnv1a("203.0.113.9"))) == std::string::npos && text.find(hex64(fnv64("203.0.113.9"))) == std::string::npos);
    CHECK(text.find(hex32(jor::fnv1a("s.org"))) == std::string::npos && text.find("s.org") == std::string::npos);   // a name that is not the service: not in clear
    {   // a dynamic-DNS home server: the salted 16-bit tag only
        RecentStore d(3, salt, "other.net");
        CHECK(d.add("Ivy", false, Mode::M1v1, 5, "myhouse.duckdns.org", 1, "Me"));
        CHECK(d.serialize().find("duckdns") == std::string::npos && d.list()[0].server_tag.size() == 4 && d.on_server("myhouse.duckdns.org").size() == 1);
    }
    // file round trip: the salt comes back with the entries
    RecentStore back(3, "", "other.net");
    CHECK(back.parse(text) == 3 && back.salt() == salt && back.list()[0].name == "Eve" && back.list()[1].server_label == "other.net" && back.list()[2].room == 43);
    CHECK(back.on_server("203.0.113.9").size() == 1);
    // a hand-edited file: bad lines skipped, an address label dropped, duplicates once, at most the cap
    const std::string t16 = server_tag("x.org", salt, "x.org");
    const std::string edited =
        "# comment\r\n# salt=" + salt + "\r\n"
        "v2|Ann|1v1|10|abcd|10.0.0.5|1\r\n"          // an IP label: the entry stays, the label goes
        "v2|Gus|1v1|10|abce|home.duckdns.org|1\n"   // a name that is not the service: the entry stays, the label goes
        "v2|Ann|2v2|11|abcd||2\n"                    // a duplicate of Ann on that server
        "v1|Old|1v1|1|0123abcd||1\n"                 // b998174's unsalted format: dropped
        "v2|bad name|1v1|1|abcd||1\n"
        "v2|Bo|1v1|-5|abcd||1\n"                     // a negative time
        "v2|Bo|1v1|5|ABCD||1\n"                      // tag not lower hex
        "v2|Bo|1v1|5|abc||1\n"                       // tag too short
        "v2|Bo|1v1|5|abcd||1|extra\n"
        "v2|Cy|4v4|5|abcd||1\n"                      // unknown mode: kept as Unknown
        "v2|Di|1v1|5|" + t16 + "|x.org|0\n"
        "v2|Ed|1v1|5|abcd||0\n";
    RecentStore ed(4, "", "x.org");
    CHECK(ed.parse(edited) == 4 && ed.salt() == salt);
    CHECK(ed.list()[0].name == "Ann" && ed.list()[0].server_label.empty() && ed.list()[1].name == "Gus" && ed.list()[1].server_label.empty());
    CHECK(ed.list()[2].name == "Cy" && ed.list()[2].mode == Mode::Unknown && ed.list()[3].name == "Di" && ed.list()[3].server_label == "x.org");
    ed.forget("ann", "abcd");
    CHECK(ed.list().size() == 3 && ed.list()[0].name == "Gus");
    ed.clear();
    CHECK(ed.list().empty() && ed.serialize().find("v2|") == std::string::npos);
    // a file without a salt keeps nothing and gets a new salt
    RecentStore ns(3, salt);
    CHECK(ns.parse("v2|Ann|1v1|10|abcd||1\n") == 0 && ns.list().empty() && ns.salt() != salt && valid_salt(ns.salt()));
    // the file on disk: saved, replaced, and a failed save keeps the old file
    if (argc > 1) {
        const std::string dir = argv[1], path = dir + "/" + kFileName;
        CHECK(st.save_file(path) && read_all(path) == text);
        RecentStore two(3, salt);
        CHECK(two.add("Zed", false, Mode::M1v1, 900, "s.org", 1, "Me"));
        CHECK(two.save_file(path) && read_all(path) == two.serialize() && !exists(RecentStore::tmp_path(path)));   // over an existing file
        RecentStore f(kDefaultCap);
        CHECK(f.load_file(path) && f.list().size() == 1 && f.list()[0].name == "Zed" && f.salt() == salt);
        RecentStore none;
        CHECK(!none.load_file(path + ".missing") && none.list().empty());
        // the .tmp cannot be made (a folder of that name): not saved, the old file untouched
        const std::string tmp = RecentStore::tmp_path(path);
        CHECK(make_dir(tmp.c_str()) == 0);
        CHECK(!st.save_file(path) && read_all(path) == two.serialize());
        remove_dir(tmp.c_str());
        // the move fails (the target is a folder): not saved, the .tmp removed
        const std::string sub = dir + "/as_folder";
        CHECK(make_dir(sub.c_str()) == 0);
        CHECK(!st.save_file(sub) && !exists(RecentStore::tmp_path(sub)));
        remove_dir(sub.c_str());
        // no folder at all
        CHECK(!st.save_file(dir + "/no/such/folder/" + kFileName));
        // FIX (test14): the writer after a finished match: the file's salt is kept, newest first, capped, this player refused
        Record rc; rc.due = true; rc.peer = "YuujiDev"; rc.mode = Mode::M1v1; rc.room = 50;
        CHECK(record_opponent(path, 2, rc, "s.org", "Me", 1000));
        RecentStore r1(kDefaultCap); CHECK(r1.load_file(path) && r1.salt() == salt && r1.list().size() == 2 && r1.list()[0].name == "YuujiDev" && r1.list()[0].room == 50);
        rc.peer = "Kirito"; CHECK(record_opponent(path, 2, rc, "s.org", "Me", 1100));
        RecentStore r2(kDefaultCap); CHECK(r2.load_file(path) && r2.list().size() == 2 && r2.list()[0].name == "Kirito" && r2.list()[1].name == "YuujiDev");
        rc.peer = "me"; CHECK(!record_opponent(path, 2, rc, "s.org", "Me", 1200));
        rc.peer = "Kirito"; CHECK(!record_opponent(path, 2, rc, "", "Me", 1200));   // no server: nothing
        std::remove(path.c_str());
        CHECK(record_opponent(path, 3, Record{ true, "Ann", Mode::M2v2, 7 }, "s.org", "Me", 5) && read_all(path).find("v2|Ann|2v2|5|") != std::string::npos);
        std::remove(path.c_str());
    }
    CHECK(RecentStore(0).cap() == 1 && RecentStore(99).cap() == kMaxCap);
    {   // FIX (test14): MatchWatch: a match that ran 30 s and ended gives one record with the last name seen; short, nameless or no match: none
        MatchWatch w;
        CHECK(!w.tick(false, 0, "", 0, Mode::Unknown).due);
        CHECK(!w.tick(true, 1000, "", 0, Mode::Unknown).due && w.running());
        CHECK(!w.tick(true, 2000, "Bob", 50, Mode::M1v1).due);
        CHECK(!w.tick(true, 40000, "", 0, Mode::Unknown).due);   // the view lost the name for a moment: the last one stays
        Record r = w.tick(false, 41000, "", 0, Mode::Unknown);
        CHECK(r.due && r.peer == "Bob" && r.room == 50 && r.mode == Mode::M1v1 && !w.running());
        CHECK(!w.tick(false, 42000, "", 0, Mode::Unknown).due);   // once
        w.tick(true, 50000, "Ann", 51, Mode::M2v2); CHECK(!w.tick(false, 50000 + kMinMatchMs - 1, "", 0, Mode::Unknown).due);   // a failed start
        w.tick(true, 90000, "", 0, Mode::Unknown); CHECK(!w.tick(false, 200000, "", 0, Mode::Unknown).due);   // no name ever seen
        w.tick(true, 300000, "Cy", 0, Mode::M1v1); CHECK(w.tick(false, 340000, "", 0, Mode::Unknown).peer == "Cy");   // a new match forgets the old name
        // FIX (test15 review 7): the room view's first other member may be the teammate in 2 vs 2: only 1 vs 1 matches are recorded
        w.tick(true, 400000, "Mate", 60, Mode::M2v2); CHECK(!w.tick(false, 460000, "", 0, Mode::Unknown).due);
        w.tick(true, 500000, "Who", 61, Mode::Unknown); CHECK(!w.tick(false, 560000, "", 0, Mode::Unknown).due);   // mode never known: none
    }
    {   // FIX (test15 review 7): a save removes old "<file>.tmp<pid>" files a crash left behind; never its own, a young one or another name
        namespace fs = std::filesystem;
        const std::string dir = std::string(argc > 1 ? argv[1] : ".") + "/stale";
        make_dir(dir.c_str());
        const std::string path = dir + "/" + kFileName;
        auto touch = [](const std::string& p) { std::FILE* f = std::fopen(p.c_str(), "wb"); if (f) { std::fputs("x", f); std::fclose(f); } };
        const std::string old1 = path + ".tmp4242", young = path + ".tmp4343", other = path + ".tmpx1", own = RecentStore::tmp_path(path), keep = dir + "/notes.tmp4242";
        for (const std::string& p : { old1, young, other, own, keep }) touch(p);
        const fs::file_time_type past = fs::file_time_type::clock::now() - std::chrono::hours(1);
        for (const std::string& p : { old1, other, own, keep }) fs::last_write_time(p, past);
        CHECK(clean_stale_tmp(path) == 1 && !exists(old1) && exists(young) && exists(other) && exists(own) && exists(keep));
        fs::last_write_time(young, past);
        CHECK(record_opponent(path, 3, Record{ true, "Ann", Mode::M1v1, 7 }, "s.org", "Me", 5) && !exists(young) && exists(path));
        CHECK(!exists(own));   // this process's own .tmp was replaced into the file by the save
        std::error_code ec; fs::remove_all(dir, ec);
    }
    if (fails) { std::printf("%d failure(s)\n", fails); return 1; }
    std::printf("online_recent_test: all passed\n");
    return 0;
}
