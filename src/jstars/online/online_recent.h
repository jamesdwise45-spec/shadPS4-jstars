// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported unchanged in logic from the project's earlier port (see THIRD_PARTY_CODE.md). Its comments describe that port's room
// server (re-psn) and glue files; on PS4 the glue feeds it from our lobby server's SearchRoom reply (research ONLINE_MENUS_SPEC, OM2).
// online_recent.h -- ENHANCEMENT (online menus, Recent opponents; written after each finished rollback match since test14, MatchWatch): the last opponents of this PC, kept in a small local file.
// Header only: src/jstars/online/tests/online_recent_test.cpp runs it on the host.
//
// Privacy: OPT-IN (JSTARS_ONLINE_RECENT=1; unset or anything else = nothing is recorded, and the menu should offer the switch). Each entry holds
// only the online name (as the room showed it), the mode, the time, a server TAG, the server's host NAME only when it is the package's
// shipped service (online-service.ini; any other name, a dynamic-DNS home name like myhouse.duckdns.org included, and every IP literal get
// the salted tag only: a home server's name or address points at a person), and the native room id (re-psn counts room ids up; it says
// nothing about a player). Never an address, a port, a user id or a Discord id. Capped (kDefaultCap, at most kMaxCap).
// The server TAG is FNV-1a 64 of a random per-install salt (the file's "# salt=" line) and the normalised server, so two files never share
// tags and no table of tags can be made ahead. For any server but the shipped service the tag keeps only 16 bits: even with the salt from
// the file, each tag fits about 65,000 IPv4 addresses (or a huge set of names), so the server cannot be read back (two servers share a
// tag 1 time in 65,536). The shipped service keeps 64 bits (its name is in the file anyway). The file is never put in a support bundle (support_bundle.py DENIED_NAMES).
// File: recent_opponents.txt in the per-game folder (jsp_online.cpp resolve_dirs "game": the exe folder when portable, else %APPDATA%\JSP Fan
// Revival), beside play_settings.txt. The caller picks the path; this file only reads and writes the path it is given. A save goes through a
// per-process .tmp file, every write checked, its data flushed to the disk (_commit / fsync) and the close checked, then one replace
// (MoveFileExA REPLACE_EXISTING | WRITE_THROUGH; rename on POSIX): a failed save keeps the old file and removes the .tmp.
//
// "Invite back": re-psn has no direct messages, so an invite is a meeting place both players pick: invite_key(a, b, server) is the same on both PCs
// (order of the names does not matter; it uses the live server string, never the salted tag) and can key a private rendezvous room, as the
// native-room pair key does for rollback (jsp_net_repsn.h).
#ifndef JSTARS_ONLINE_RECENT_H
#define JSTARS_ONLINE_RECENT_H

#include "online_rooms.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <random>
#include <system_error>
#include <sstream>
#include <string>
#include <vector>
#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <io.h>
#else
#  include <unistd.h>
#endif

namespace jorc {

constexpr const char* kKeyRecent = "JSTARS_ONLINE_RECENT";        // "1" = keep recent opponents (opt-in)
constexpr const char* kKeyRecentMax = "JSTARS_ONLINE_RECENT_MAX";  // 1..kMaxCap, default kDefaultCap
constexpr int kDefaultCap = 10, kMaxCap = 20;
constexpr const char* kFileName = "recent_opponents.txt";
constexpr size_t kLabelMax = 64;
inline bool enabled(const char* v) { return v && v[0] == '1' && !v[1]; }
inline int cap_of(const char* v)
{
    if (!v || !*v) return kDefaultCap;
    char* e = nullptr; const long n = std::strtol(v, &e, 10);
    return (*e || n < 1 || n > kMaxCap) ? kDefaultCap : (int)n;
}

// An online name: 1..16 of letters, digits, '-' and '_' (np_psnr's names are 3..16 starting with a letter; the store is a little looser).
inline bool valid_name(const std::string& n)
{
    if (n.empty() || n.size() > 16) return false;
    for (char c : n) if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    return true;
}
// from_rollback: the name came from the rollback client (jsp_net_repsn.h rollback_name): "Bob-rb" is given back as "Bob", and the hashed form
// of a long name (11 characters, '-', 4 lower hex digits) is refused (the real name is not known). Any other name is kept exactly as it is.
inline std::string player_name(const std::string& n, bool from_rollback)
{
    if (!from_rollback) return n;
    if (n.size() > 3 && n.compare(n.size() - 3, 3, "-rb") == 0) return n.substr(0, n.size() - 3);
    if (n.size() == 16 && n[11] == '-' && n.find_first_not_of("0123456789abcdef", 12) == std::string::npos) return std::string();
    return n;
}
inline uint64_t fnv64(const std::string& s)
{
    uint64_t h = 1469598103934665603ull;
    for (char ch : s) { h ^= (uint8_t)ch; h *= 1099511628211ull; }
    return h;
}
inline bool valid_salt(const std::string& s) { return s.size() == 16 && s.find_first_not_of("0123456789abcdef") == std::string::npos; }
inline std::string new_salt()
{
    std::random_device rd;
    const uint64_t t = (uint64_t)std::chrono::high_resolution_clock::now().time_since_epoch().count();
    const uint64_t v = ((uint64_t)rd() << 32 | rd()) ^ (t * 0x9E3779B97F4A7C15ull);
    char b[20]; std::snprintf(b, sizeof b, "%016llx", (unsigned long long)v); return b;
}
// The host part of a server when it is a NAME (has a letter, no IPv6 colons, no brackets); "" for an IP literal or anything odd.
inline std::string host_name_of(const std::string& server)
{
    std::string s = jor::server_norm(server);
    if (s.empty() || s[0] == '[' || std::count(s.begin(), s.end(), ':') > 1) return std::string();
    const size_t c = s.find(':'); if (c != std::string::npos) s.resize(c);
    bool letter = false;
    for (char ch : s) {
        if (ch >= 'a' && ch <= 'z') letter = true;
        else if (!((ch >= '0' && ch <= '9') || ch == '.' || ch == '-' || ch == '_')) return std::string();
    }
    if (!letter || s.size() > kLabelMax) return std::string();
    for (size_t i = 0; i < s.size(); i = s.find('.', i) == std::string::npos ? s.size() : s.find('.', i) + 1)   // "0x7f.1" is an IPv4 literal to some resolvers
        if (s.compare(i, 2, "0x") == 0) return std::string();
    return s;
}
// The name the file may keep in clear: the server's host name, only when it is the shipped service's (service = its server as
// online-service.ini gives it, "" when the package ships none); "" for everything else.
inline std::string server_label(const std::string& server, const std::string& service)
{
    const std::string h = host_name_of(server), sv = host_name_of(service);
    return !h.empty() && h == sv ? h : std::string();
}
// the salted tag: 16 hex digits for the shipped service, 4 for any other server; "" without a server or a salt
inline std::string server_tag(const std::string& server, const std::string& salt, const std::string& service)
{
    const std::string s = jor::server_norm(server);
    if (s.empty() || !valid_salt(salt)) return std::string();
    const uint64_t h = fnv64(salt + "|" + s);
    char b[20];
    if (server_label(server, service).empty()) std::snprintf(b, sizeof b, "%04x", (unsigned)(h & 0xFFFFu));
    else std::snprintf(b, sizeof b, "%016llx", (unsigned long long)h);
    return b;
}
inline bool valid_tag(const std::string& t)
{
    return (t.size() == 4 || t.size() == 16) && t.find_first_not_of("0123456789abcdef") == std::string::npos;
}
// the same on both PCs: the two names in lower case, sorted, and the normalised server; 0 never
inline uint64_t invite_key(const std::string& a, const std::string& b, const std::string& server)
{
    std::string x = jor::lower(a), y = jor::lower(b);
    if (y < x) std::swap(x, y);
    const uint64_t h = fnv64(x + "|" + y + "|" + jor::server_norm(server));
    return h ? h : 1;
}

struct Opponent {
    std::string name;          // online name
    jor::Mode mode = jor::Mode::Unknown;
    int64_t when = 0;          // unix seconds (the caller's clock)
    std::string server_tag;    // server_tag(server, salt, service)
    std::string server_label;  // server_label(server, service): "" unless it is the shipped service
    uint64_t room = 0;         // the native room id (0 = not known)
};
// "just now", "5 min ago", "3 h ago", "yesterday", "4 days ago", "a while ago"
inline std::string when_text(int64_t when, int64_t now)
{
    if (when <= 0 || now < when) return "just now";
    const int64_t s = now - when;
    if (s < 60) return "just now";
    if (s < 3600) return std::to_string(s / 60) + " min ago";
    if (s < 86400) return std::to_string(s / 3600) + " h ago";
    if (s < 2 * 86400) return "yesterday";
    if (s < 60 * 86400) return std::to_string(s / 86400) + " days ago";
    return "a while ago";
}

class RecentStore {
public:
    // salt: "" = a new random one (a fresh install); a loaded file brings its own. service: the package's shipped service server
    // (online-service.ini), "" for none: only its name is kept in clear.
    explicit RecentStore(int cap = kDefaultCap, const std::string& salt = std::string(), const std::string& service = std::string())
        : cap_(cap < 1 ? 1 : cap > kMaxCap ? kMaxCap : cap), salt_(valid_salt(salt) ? salt : new_salt()), service_(service) {}
    const std::string& salt() const { return salt_; }
    std::string tag_of(const std::string& server) const { return server_tag(server, salt_, service_); }
    // Add (or refresh) one opponent met on `server`: newest first, one entry per name and server. false = refused (bad name, this player,
    // no server). from_rollback: the name is the rollback client's (player_name).
    bool add(const std::string& name_in, bool from_rollback, jor::Mode mode, int64_t when, const std::string& server, uint64_t room, const std::string& self)
    {
        const std::string name = player_name(name_in, from_rollback), tag = tag_of(server);
        if (!valid_name(name) || tag.empty() || jor::lower(name) == jor::lower(self)) return false;
        Opponent o; o.name = name; o.mode = mode; o.when = when; o.server_tag = tag; o.server_label = server_label(server, service_); o.room = room;
        put(o);
        return true;
    }
    const std::vector<Opponent>& list() const { return v_; }
    // the entries of one server (the menu shows those it can invite on)
    std::vector<Opponent> on_server(const std::string& server) const
    {
        std::vector<Opponent> r; const std::string tag = tag_of(server);
        for (const Opponent& o : v_) if (o.server_tag == tag) r.push_back(o);
        return r;
    }
    void forget(const std::string& name, const std::string& tag)
    {
        for (size_t i = 0; i < v_.size(); i++) if (same(v_[i], name, tag)) { v_.erase(v_.begin() + i); return; }
    }
    void clear() { v_.clear(); }
    int cap() const { return cap_; }

    // the salt line, then one line per entry: v2|name|mode|when|tag|label|room (no '|' can be in a valid field)
    std::string serialize() const
    {
        std::string s = "# J-Stars recent opponents (local only: online names, mode, time, server name; no addresses)\n# salt=" + salt_ + "\n";
        for (const Opponent& o : v_)
            s += "v2|" + o.name + "|" + jor::mode_key(o.mode) + "|" + std::to_string((long long)o.when) + "|" + o.server_tag + "|" + o.server_label + "|" + std::to_string((unsigned long long)o.room) + "\n";
        return s;
    }
    // Replaces the list with the file's valid lines (bad ones are skipped, the newest first order of the file is kept, at most cap) and takes the
    // file's salt. A file without a salt line keeps no entries (their tags cannot be matched) and gets a new salt. Returns the count.
    int parse(const std::string& text)
    {
        v_.clear();
        std::istringstream in(text);
        std::string line, salt;
        std::vector<Opponent> got;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.compare(0, 7, "# salt=") == 0) { if (salt.empty() && valid_salt(line.substr(7))) salt = line.substr(7); continue; }
            if (line.empty() || line[0] == '#') continue;
            std::vector<std::string> f; size_t i = 0;
            for (;;) { const size_t e = line.find('|', i); f.push_back(line.substr(i, e == std::string::npos ? std::string::npos : e - i)); if (e == std::string::npos) break; i = e + 1; }
            if (f.size() != 7 || f[0] != "v2") continue;
            Opponent o;
            o.name = f[1]; o.mode = jor::mode_from_key(f[2]);
            if (!valid_name(o.name) || !digits(f[3], 19) || !valid_tag(f[4]) || !digits(f[6], 20)) continue;
            o.when = std::strtoll(f[3].c_str(), nullptr, 10); o.server_tag = f[4];
            o.server_label = !f[5].empty() && server_label(f[5], service_) == f[5] ? f[5] : std::string();   // only the shipped service's name is kept
            o.room = std::strtoull(f[6].c_str(), nullptr, 10);
            bool dup = false; for (const Opponent& x : got) dup = dup || same(x, o.name, o.server_tag);
            if (!dup && (int)got.size() < cap_) got.push_back(o);
        }
        if (salt.empty()) { salt_ = new_salt(); return 0; }
        salt_ = salt; v_.swap(got);
        return (int)v_.size();
    }
    // false = no file (the list is then empty and the salt kept)
    bool load_file(const std::string& path)
    {
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) { v_.clear(); return false; }
        std::string text; char b[4096]; size_t n;
        while ((n = std::fread(b, 1, sizeof b, f)) > 0 && text.size() < (1u << 20)) text.append(b, n);
        std::fclose(f);
        parse(text); return true;
    }
    static std::string tmp_path(const std::string& path)
    {
#ifdef _WIN32
        return path + ".tmp" + std::to_string((unsigned long)GetCurrentProcessId());
#else
        return path + ".tmp" + std::to_string((long)getpid());
#endif
    }
    // false = not saved; the old file is then untouched and the .tmp gone
    bool save_file(const std::string& path) const
    {
        const std::string tmp = tmp_path(path), text = serialize();
        std::FILE* f = std::fopen(tmp.c_str(), "wb");
        if (!f) return false;
        bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size() && std::fflush(f) == 0;
#ifdef _WIN32
        ok = ok && _commit(_fileno(f)) == 0;   // the data on the disk before the replace (WRITE_THROUGH covers only the move)
#else
        ok = ok && fsync(fileno(f)) == 0;
#endif
        ok = (std::fclose(f) == 0) && ok;
#ifdef _WIN32
        ok = ok && MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
#else
        ok = ok && std::rename(tmp.c_str(), path.c_str()) == 0;
#endif
        if (!ok) std::remove(tmp.c_str());
        return ok;
    }
private:
    static bool digits(const std::string& s, size_t max) { return !s.empty() && s.size() <= max && s.find_first_not_of("0123456789") == std::string::npos; }
    static bool same(const Opponent& o, const std::string& name, const std::string& tag) { return o.server_tag == tag && jor::lower(o.name) == jor::lower(name); }
    void put(const Opponent& o)
    {
        forget(o.name, o.server_tag);
        v_.insert(v_.begin(), o);
        if ((int)v_.size() > cap_) v_.resize(cap_);
    }
    int cap_;
    std::string salt_, service_;
    std::vector<Opponent> v_;
};

// FIX (test14 tester logs: Recent opponents stayed empty, nothing wrote the file): when to record an opponent. The glue (jsp_online_menu.cpp)
// feeds the rollback phase (jsp_net_lobby_phase: 3 = a match runs) and, while a match runs, the game's room view (ps3_np_matching2_room: the
// first other member's online name, the room id) and the mode the link plays. A match that ran at least kMinMatchMs and then left the running
// phase (it ended: the match was over, or the link closed) gives one Record with the last name seen; a match without a name, or shorter (a
// start that failed), gives none. Pure: src/jstars/online/tests/online_recent_test.cpp drives it.
constexpr uint64_t kMinMatchMs = 30000;
struct Record { bool due = false; std::string peer; jor::Mode mode = jor::Mode::Unknown; uint64_t room = 0; };
class MatchWatch {
public:
    static constexpr int kRunning = 3;   // JSTARS_LOBBY_RUNNING
    // every poll: running = the phase is RUNNING now; peer / room / mode: the room view now (read only while running; "" / 0 when unknown)
    Record tick(bool running, uint64_t now, const std::string& peer, uint64_t room, jor::Mode mode)
    {
        Record r;
        if (running) {
            if (!run_) { run_ = true; since_ = now; peer_.clear(); room_ = 0; mode_ = jor::Mode::Unknown; }
            if (!peer.empty()) peer_ = peer;
            if (room) room_ = room;
            if (mode != jor::Mode::Unknown) mode_ = mode;
            return r;
        }
        if (!run_) return r;
        run_ = false;
        if (now - since_ < kMinMatchMs || peer_.empty()) return r;
        // FIX (test15 review 7): the room view names the FIRST other member: in 2 vs 2 that may be the player's teammate, and no team of a member
        // is known here. Only a 1 vs 1 match (one other human: the opponent) is recorded.
        if (mode_ != jor::Mode::M1v1) return r;
        r.due = true; r.peer = peer_; r.mode = mode_; r.room = room_;
        return r;
    }
    bool running() const { return run_; }
private:
    bool run_ = false; uint64_t since_ = 0, room_ = 0; std::string peer_; jor::Mode mode_ = jor::Mode::Unknown;
};
// One finished match into the file at `path`: load (keeps the file's salt), add, save. false = not recorded (bad name, this player, no server)
// or not saved (the old file stays).
// FIX (test15 review 7): a save cut off by a crash leaves "<file>.tmp<pid>" behind for good. Each save first removes such files older than
// kStaleTmpS (never this process's own, never a young one: a second game instance on this PC may be saving right now). Returns how many.
constexpr int kStaleTmpS = 120;
inline int clean_stale_tmp(const std::string& path)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path p(path);
    const fs::path dir = p.has_parent_path() ? p.parent_path() : fs::path(".");
    const std::string pre = p.filename().string() + ".tmp", own = fs::path(RecentStore::tmp_path(path)).filename().string();
    int n = 0;
    fs::directory_iterator it(dir, ec);
    if (ec) return 0;
    for (const fs::directory_entry& e : it) {
        const std::string name = e.path().filename().string();
        if (name.size() <= pre.size() || name.compare(0, pre.size(), pre) != 0 || name == own) continue;
        if (name.find_first_not_of("0123456789", pre.size()) != std::string::npos) continue;
        std::error_code e2;
        const fs::file_time_type t = e.last_write_time(e2);
        if (e2 || fs::file_time_type::clock::now() - t < std::chrono::seconds(kStaleTmpS)) continue;
        if (fs::remove(e.path(), e2)) n++;
    }
    return n;
}
inline bool record_opponent(const std::string& path, int cap, const Record& r, const std::string& server, const std::string& self, int64_t when)
{
    clean_stale_tmp(path);
    RecentStore st(cap);
    st.load_file(path);
    if (!st.add(r.peer, false, r.mode, when, server, r.room, self)) return false;
    return st.save_file(path);
}

}  // namespace jorc

#endif
