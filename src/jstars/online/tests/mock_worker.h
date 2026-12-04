// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// mock_worker.h -- an in-process stand-in for the meeting Worker's rooms and quick-match API v1.3 (research LOBBY_ROOMS_API.md),
// for the lobby host tests: create, list, get, join, join by code, leave, heartbeat, ready (both ready -> starting + session),
// quick / poll / cancel, the error bodies, compatibility checks, slot moves and ready resets. Deterministic (counter-based ids).
// Not the server: the Worker (project tools/jstars-lobby/cloudflare, worker.js and its tests) is the reference. v1.3 parts:
// per-role session keys (each member sees only its own), list slots without ready flags, the name markup set dropped,
// a ready that repeats the member's values changes nothing, ready changes limited (4 at once, then 1 per 3 s: set now_ms),
// busy answers carry retry_after_s 5.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../mini_json.h"

namespace MockWorker {

using JStars::Online::Json::Value;

struct Member {
    std::string token, name, pid;
    bool ready = false;
    std::string save;
    double rt = 4;          // ready-change tokens (worker.js readyLimit: burst 4, one per 3 s)
    int64_t ra = -1;
    int rtt = -1;           // the member's reported round trip ("rtt_ms", room_rtt Workers only)
};
struct Room {
    std::string id, code, name, mode, build, privacy, region;
    Member* slot[2] = {nullptr, nullptr};
    Member m[2];
    bool used[2] = {false, false};
    std::string state = "open";
    std::string nonce, sid;
    std::string keys[2];             // v1.3: the role keys (host, join)
    bool closed = false;
    mutable std::string blob;        // the host's save_blob, handed to the joiner once (then gone)
};
struct Ticket { std::string id, token, pid, name, mode, build; std::string room; bool open = true; };

class Server {
public:
    std::map<std::string, Room> rooms;
    std::vector<std::string> order;
    std::map<std::string, Ticket> tickets;
    int counter = 0;
    int64_t now_ms = 0;           // the tests' clock (ready-change limit)
    int calls = 0;
    bool down = false;          // every call: no answer (status 0)
    bool lax_mode = false;      // a Worker that let other-mode rooms through (list, join, quick): the client's own guard
    bool room_mode_in_errors = false;
    bool rematch_peek = true;   // the requested POST /v1/rematch/peek route (false: an older Worker, not_found)   // "incompatible" answers name the room's mode ("room_mode"), as proposed
    std::vector<std::pair<int, std::string>> inject;   // the next calls get these answers (oldest first)
    struct Stub { std::string pid[2]; std::string room; std::map<std::string, std::pair<int64_t, std::string>> want; };
    bool rematch_want = true;   // the proposed peek "want" / "room" fields (false: the Worker as deployed before them)
    std::map<std::string, Stub> stubs;   // rematch stubs by sid (requested API, LOBBY_REVIEW F11)
    std::map<std::string, int> peeks;   // rematch peeks answered, by pid (the request budget tests)
    std::string region = "FRA";
    bool one_address = false;   // all clients share one internet address (worker.js opQuick: one waiting ticket each)
    bool room_rtt = false;      // the proposed room ping: heartbeat / ready keep "rtt_ms", member views show it per slot

    std::pair<int, std::string> handle(const std::string& method, const std::string& path, const std::string& body)
    {
        calls++;
        if (down) return {0, ""};
        if (!inject.empty()) { auto a = inject.front(); inject.erase(inject.begin()); return a; }
        Value j;
        if (!body.empty() && !JStars::Online::Json::parse(body, j)) return err(400, "bad_request");
        if (method == "GET" && path == "/v1/hello") return {200, "{\"v\":1,\"rooms\":true,\"turn\":false}"};
        if (method == "POST" && path == "/v1/rooms") return create(j);
        if (method == "GET" && path.rfind("/v1/rooms?", 0) == 0) return list(path);
        if (method == "POST" && path == "/v1/rooms/join-code") {
            std::string code = j.get_str("code");
            for (auto& kv : rooms) if (!kv.second.closed && kv.second.code == code) return join(kv.second, j);
            return err(404, "not_found");
        }
        if (method == "POST" && path == "/v1/quick") return quick(j);
        if (method == "POST" && path == "/v1/rematch/peek") {   // requested API (UX review A2); off: an older Worker
            if (!rematch_peek) return err(404, "not_found");
            peeks[j.get_str("pid")]++;
            auto st = stubs.find(j.get_str("sid"));
            if (st == stubs.end()) return err(404, "not_found");
            const std::string pid = j.get_str("pid");
            if (pid != st->second.pid[0] && pid != st->second.pid[1]) return err(403, "bad_token");
            std::string name;
            bool room = false;
            if (!st->second.room.empty()) {
                const Room& r = rooms[st->second.room];
                for (int k = 0; k < 2; k++) if (r.slot[k] && r.slot[k]->pid != pid) name = r.slot[k]->name, room = true;
            }
            if (rematch_want) {
                if (j.get_bool("want")) st->second.want[pid] = {now_ms, j.get_str("name")};
                for (const auto& [wp, w] : st->second.want)   // the other player chose Rematch in the last 10 s
                    if (wp != pid && now_ms - w.first <= 10000 && name.empty()) name = w.second.empty() ? "Player" : w.second;
            }
            Value o = Value::object();
            o.set("offered", Value::boolean(!name.empty()));
            if (!name.empty()) o.set("name", Value::string(name));
            if (rematch_want) o.set("room_ready", Value::boolean(room));
            return {200, JStars::Online::Json::dump(o)};
        }
        if (method == "POST" && path == "/v1/rematch") {
            auto st = stubs.find(j.get_str("sid"));
            if (st == stubs.end()) return err(404, "not_found");
            const std::string pid = j.get_str("pid");
            if (pid != st->second.pid[0] && pid != st->second.pid[1]) return err(404, "not_found");
            if (st->second.room.empty()) {
                Value c = j;
                c.set("room_name", Value::string("Rematch"));
                c.set("privacy", Value::string("code"));
                auto a = create(c);
                Value ans;
                JStars::Online::Json::parse(a.second, ans);
                st->second.room = ans.find("room")->get_str("id");
                return a;
            }
            return join(rooms[st->second.room], j);
        }
        if (path.rfind("/v1/quick/", 0) == 0) {
            const std::string rest = path.substr(10);
            const size_t sl = rest.find('/');
            auto t = tickets.find(rest.substr(0, sl));
            if (t == tickets.end() || !t->second.open) return err(404, "not_found");
            if (t->second.token != j.get_str("token")) return err(403, "bad_token");
            if (rest.substr(sl + 1) == "cancel") { t->second.open = false; return {200, "{}"}; }
            return quick_answer(t->second);
        }
        if (path.rfind("/v1/rooms/", 0) == 0) {
            const std::string rest = path.substr(10);
            const size_t sl = rest.find('/');
            auto it = rooms.find(rest.substr(0, sl));
            if (it == rooms.end() || it->second.closed) return err(404, "not_found");
            Room& r = it->second;
            const std::string verb = sl == std::string::npos ? "" : rest.substr(sl + 1);
            if (verb == "join") return join(r, j);
            int you = -1;
            for (int s = 0; s < 2; s++) if (r.slot[s] && r.slot[s]->token == j.get_str("token")) you = s;
            if (you < 0) return err(403, "bad_token");
            if (room_rtt && (verb == "heartbeat" || verb == "ready")) {
                const Value* t = j.find("rtt_ms");
                if (t && t->is_number() && t->num >= 0 && t->num <= 5000 && t->num == static_cast<int>(t->num))
                    r.slot[you]->rtt = static_cast<int>(t->num);
            }
            if (verb == "leave") { leave(r, you); return {200, "{}"}; }
            if (verb == "heartbeat") return {200, "{\"room\":" + room_json(r, you) + "}"};
            if (verb == "ready") {
                if (r.state == "starting") return err(409, "wrong_state");
                Member& me = *r.slot[you];
                const bool want = j.get_bool("ready");
                const Value* sv = j.find("save");
                // v1.3: a ready that repeats this member's values changes nothing (no write, no limit)
                if (me.ready == want && (!sv || j.get_str("save") == me.save) && !j.find("save_blob") && !j.find("cands"))
                    return {200, "{\"room\":" + room_json(r, you) + "}"};
                if (me.ra < 0) me.ra = now_ms;
                me.rt = std::min(4.0, me.rt + static_cast<double>(now_ms - me.ra) / 3000.0);
                me.ra = now_ms;
                if (me.rt < 1) return err(429, "rate_limited", static_cast<int>((1 - me.rt) * 3) + 1);
                me.rt -= 1;
                r.slot[you]->ready = want;
                if (sv) r.slot[you]->save = j.get_str("save");
                if (j.find("save_blob")) {
                    const std::string b = j.get_str("save_blob");
                    if (you != 0) return err(400, "bad_request");
                    if (b.size() > 4096) { r.slot[you]->ready = false; return err(413, "too_large"); }
                    r.blob = b;
                }
                const int o = you ^ 1;
                if (r.slot[you]->ready && r.slot[o] && !r.slot[o]->save.empty() && !r.slot[you]->save.empty() &&
                    r.slot[o]->save != r.slot[you]->save) {
                    r.slot[you]->ready = false;
                    return err(409, "save_differs");
                }
                if (r.slot[0] && r.slot[1] && r.slot[0]->ready && r.slot[1]->ready) {
                    r.state = "starting";
                    char b[40];
                    std::snprintf(b, sizeof b, "%016llx", 0x0f1e2d3c4b5a6900ull + counter);
                    r.nonce = b;
                    std::snprintf(b, sizeof b, "%032llx", 0xa1b2c3d4ull + counter);
                    r.sid = b;
                    r.keys[0] = next_hex(32);
                    r.keys[1] = next_hex(32);
                    stubs[r.sid] = Stub{{r.slot[0]->pid, r.slot[1]->pid}, {}};
                }
                return {200, "{\"room\":" + room_json(r, you) + "}"};
            }
        }
        return err(404, "not_found");
    }

    static std::pair<int, std::string> err(int status, const char* code, int retry_after_s = -1)
    {
        // v1.3: busy carries retry_after_s 5 (worker.js LIMITS.busyRetryS)
        if (retry_after_s < 0) retry_after_s = std::string(code) == "busy" ? 5 : 0;
        return {status, std::string("{\"error\":\"") + code + "\",\"message\":\"x\",\"retry_after_s\":" +
                            std::to_string(retry_after_s) + "}"};
    }

    // worker.js cleanName, the parts the tests need: the markup set dropped, spaces collapsed, cut, default.
    static std::string clean_name(const std::string& in, size_t max, const char* dflt)
    {
        std::string o;
        for (char c : in) {
            if (std::string("%\\<>{}[]~^|\"`").find(c) != std::string::npos) continue;
            if (c == ' ' && (o.empty() || o.back() == ' ')) continue;
            o += c;
        }
        while (!o.empty() && o.back() == ' ') o.pop_back();
        if (o.size() > max) o.resize(max);
        return o.empty() ? std::string(dflt) : o;
    }

    std::string next_hex(int n)
    {
        char b[40];
        std::snprintf(b, sizeof b, "%0*x", n, ++counter);
        return std::string(b).substr(0, n);
    }

    std::string room_json(const Room& r, int you, bool list = false)
    {
        Value o = Value::object();
        o.set("id", Value::string(r.id));
        o.set("code", Value::string(r.code));
        o.set("name", Value::string(r.name));
        o.set("mode", Value::string(r.mode));
        o.set("build", Value::string(r.build));
        o.set("privacy", Value::string(r.privacy));
        o.set("region", Value::string(r.region));
        o.set("state", Value::string(r.state));
        Value slots = Value::array();
        for (int s = 0; s < 2; s++) {
            if (!r.slot[s]) { slots.push(Value::null()); continue; }
            Value x = Value::object();
            x.set("name", Value::string(r.slot[s]->name));
            if (!list) x.set("ready", Value::boolean(r.slot[s]->ready));   // v1.3: the list has no ready flags
            if (!list && room_rtt && r.slot[s]->rtt >= 0) x.set("rtt_ms", Value::number(r.slot[s]->rtt));
            slots.push(x);
        }
        o.set("slots", slots);
        o.set("age_s", Value::number(1));
        if (you >= 0) {
            o.set("you", Value::number(you));
            if (r.state == "starting") {
                Value se = Value::object();
                se.set("nonce", Value::string(r.nonce));
                se.set("sid", Value::string(r.sid));
                se.set("role", Value::string(you == 0 ? "host" : "join"));
                se.set("key", Value::string(r.keys[you == 0 ? 0 : 1]));   // only its own role's key
                se.set("peer_cands", Value::array());
                if (you == 1 && !r.blob.empty()) {
                    se.set("save_blob", Value::string(r.blob));
                    r.blob.clear();
                }
                o.set("session", se);
            }
        }
        return JStars::Online::Json::dump(o);
    }

    void update_state(Room& r)
    {
        if (r.state == "starting") return;
        r.state = (r.slot[0] && r.slot[1]) ? "full" : "open";
    }

    Member* add_member(Room& r, int s, const Value& j, const std::string& token = {})
    {
        r.m[s] = Member{};
        r.m[s].token = token.empty() ? next_hex(32) : token;
        r.m[s].name = clean_name(j.get_str("name"), 16, "Player");
        r.m[s].pid = j.get_str("pid");
        r.slot[s] = &r.m[s];
        return r.slot[s];
    }

    std::pair<int, std::string> create(const Value& j)
    {
        Room r;
        r.id = next_hex(12);
        static const char* alpha = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
        unsigned v = 0x2A3B5C7u + counter * 7919u;
        for (int i = 0; i < 6; i++) { r.code += alpha[v % 32]; v /= 32; v += 13; }
        r.name = clean_name(j.get_str("room_name"), 24, "Room");
        r.mode = j.get_str("mode");
        r.build = j.get_str("build");
        r.privacy = j.get_str("privacy", "open");
        r.region = region;
        if (r.mode != "base" && r.mode != "enhanced") return err(400, "bad_request");
        const std::string id = r.id;
        rooms[id] = r;
        order.push_back(id);
        Room& rr = rooms[id];
        Member* m = add_member(rr, 0, j);
        update_state(rr);
        return {201, "{\"room\":" + room_json(rr, 0) + ",\"token\":\"" + m->token + "\"}"};
    }

    std::pair<int, std::string> list(const std::string& path)
    {
        auto q = [&](const std::string& k) {
            const size_t p = path.find(k + "=");
            if (p == std::string::npos) return std::string();
            const size_t e = path.find('&', p);
            return path.substr(p + k.size() + 1, e == std::string::npos ? std::string::npos : e - p - k.size() - 1);
        };
        const std::string mode = q("mode"), build = q("build");
        std::string out = "{\"rooms\":[";
        bool first = true;
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            Room& r = rooms[*it];
            if (r.closed || r.privacy != "open" || r.state != "open" || (!lax_mode && r.mode != mode) || r.build != build) continue;
            if (!first) out += ",";
            first = false;
            out += room_json(r, -1, true);
        }
        return {200, out + "]}"};
    }

    std::pair<int, std::string> join(Room& r, const Value& j, const std::string& token = {})
    {
        if ((!lax_mode && r.mode != j.get_str("mode")) || r.build != j.get_str("build")) {
            auto e = err(409, "incompatible");
            if (room_mode_in_errors) e.second.insert(e.second.size() - 1, ",\"room_mode\":\"" + r.mode + "\"");
            return e;
        }
        if (r.slot[0] && r.slot[1]) return err(409, "room_full");
        const int s = r.slot[0] ? 1 : 0;
        if (r.slot[s ^ 1]) r.slot[s ^ 1]->ready = false;   // the other slot changed: its ready resets
        Member* m = add_member(r, s, j, token);
        update_state(r);
        return {200, "{\"room\":" + room_json(r, s) + ",\"token\":\"" + m->token + "\"}"};
    }

    void leave(Room& r, int you)
    {
        r.slot[you] = nullptr;
        if (you == 0 && r.slot[1]) { r.m[0] = r.m[1]; r.slot[0] = &r.m[0]; r.slot[1] = nullptr; }
        if (r.slot[0]) r.slot[0]->ready = false;
        if (!r.slot[0] && !r.slot[1]) r.closed = true;
        if (r.state != "starting") update_state(r);
    }

    std::pair<int, std::string> quick_answer(Ticket& t)
    {
        if (!t.room.empty()) {
            Room& r = rooms[t.room];
            int you = -1;
            for (int s = 0; s < 2; s++) if (r.slot[s] && r.slot[s]->token == t.token) you = s;
            t.open = false;
            return {200, "{\"state\":\"matched\",\"room\":" + room_json(r, you) + ",\"token\":\"" + t.token + "\"}"};
        }
        return {200, "{\"state\":\"waiting\",\"ticket\":\"" + t.id + "\",\"token\":\"" + t.token + "\"}"};
    }

    std::pair<int, std::string> quick(const Value& j)
    {
        Ticket me{next_hex(16), next_hex(32), j.get_str("pid"), j.get_str("name"), j.get_str("mode"), j.get_str("build"), {}, true};
        if (one_address)   // every client behind one address: a waiting ticket from it is never paired, a second refused
            for (const auto& kv : tickets)
                if (kv.second.open && kv.second.room.empty() && kv.second.pid != me.pid) return err(429, "rate_limited", 15);
        for (auto& kv : tickets) {
            Ticket& o = kv.second;
            if (o.open && o.room.empty() && o.pid != me.pid && o.mode == me.mode && o.build == me.build) {
                Room r;
                r.id = next_hex(12);
                r.code = "QM" + next_hex(4);
                for (char& c : r.code) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
                r.name = "Quick Match";
                r.mode = me.mode, r.build = me.build, r.privacy = "code", r.region = region;
                const std::string id = r.id;
                rooms[id] = r;
                order.push_back(id);
                Room& rr = rooms[id];
                Value oj = Value::object();
                oj.set("name", Value::string(o.name));
                oj.set("pid", Value::string(o.pid));
                add_member(rr, 0, oj, o.token);
                add_member(rr, 1, j, me.token);
                update_state(rr);
                o.room = id;
                me.room = id;
                tickets[me.id] = me;
                return quick_answer(tickets[me.id]);
            }
        }
        tickets[me.id] = me;
        return quick_answer(tickets[me.id]);
    }
};

} // namespace MockWorker
