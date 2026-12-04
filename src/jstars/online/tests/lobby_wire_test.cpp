// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/online/mini_json.h, lobby_wire.h and lobby_handoff.h: JSON round trips and refusals, the Worker
// API v1 request shapes and answer parsing (rooms, sessions, errors, no answer), the code alphabet, and the hand-off file
// and the relaunch environment. No game, no network.
#include "../lobby_handoff.h"
#include "../lobby_wire.h"
#include "../mini_json.h"
#include <cstdio>
#include <string>

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

using namespace JStars::Online;
using namespace JStars::Online::Lobby;

static std::string env_of(const std::vector<std::pair<std::string, std::string>>& e, const std::string& k)
{
    for (const auto& kv : e) if (kv.first == k) return kv.second;
    return "<absent>";
}

int main()
{
    // ---- mini_json ----
    {
        Json::Value v;
        CHECK(Json::parse(R"( {"a":1,"b":[true,false,null],"c":"x\"y\\n\u00e9\ud83d\ude00","d":-2.5e1,"e":{}} )", v));
        CHECK(v.get_num("a") == 1 && v.find("b")->arr.size() == 3 && v.find("b")->arr[2].is_null());
        CHECK(v.get_str("c") == "x\"y\\n\xC3\xA9\xF0\x9F\x98\x80");
        CHECK(v.get_num("d") == -25 && v.find("e")->is_object());
        Json::Value w;
        CHECK(Json::parse(Json::dump(v), w) && Json::dump(w) == Json::dump(v));
        CHECK(!Json::parse("{", w) && !Json::parse("{\"a\":}", w) && !Json::parse("[1,]", w) && !Json::parse("{} x", w));
        CHECK(!Json::parse("\"\\ud83d\"", w) && !Json::parse("\"a\x01\"", w) && !Json::parse("01x", w));
        std::string deep(100, '[');
        CHECK(!Json::parse(deep + std::string(100, ']'), w));   // depth cap
        Json::Value s = Json::Value::string(std::string("a\x01\n"));
        CHECK(Json::dump(s) == "\"a\\u0001\\n\"");
        CHECK(Json::dump(Json::Value::number(42)) == "42");
    }

    // ---- requests ----
    Who who{"0123456789abcdef0123456789abcdef", "Gon", Mode::Enhanced, "tb1-abc:9F00AA11"};
    {
        const Request c = req_create(who, "Gon's room", Privacy::Open);
        Json::Value b;
        CHECK(c.method == "POST" && c.path == "/v1/rooms" && Json::parse(c.body, b));
        CHECK(b.get_str("pid") == who.pid && b.get_str("mode") == "enhanced" && b.get_str("build") == who.build);
        CHECK(b.get_str("room_name") == "Gon's room" && b.get_str("privacy") == "open");
        CHECK(req_create(who, "r", Privacy::Code).body.find("\"privacy\":\"code\"") != std::string::npos);
        CHECK(req_list(Mode::Base, "a b:c").path == "/v1/rooms?mode=base&build=a%20b%3Ac&limit=20");
        CHECK(req_join("3f9a1c0b7d2e", who).path == "/v1/rooms/3f9a1c0b7d2e/join");
        CHECK(req_join("../x", who).path == "/v1/rooms/-/join");   // ids from the server never leave the path
        CHECK(req_heartbeat("ab", "t").body == "{\"token\":\"t\"}");
        CHECK(req_ready("ab", "t", true).body == "{\"token\":\"t\",\"ready\":true}");
        CHECK(req_quick_poll("tk", "t").path == "/v1/quick/tk/poll" && req_quick_cancel("tk", "t").path == "/v1/quick/tk/cancel");
        Json::Value jc;
        CHECK(Json::parse(req_join_code("K7Q2MX", who).body, jc) && jc.get_str("code") == "K7Q2MX");
    }

    // ---- answers ----
    {
        const std::string room =
            R"({"id":"3f9a1c0b7d2e","code":"K7Q2MX","name":"Friday","mode":"base","build":"b1","privacy":"open","region":"FRA",)"
            R"("state":"full","slots":[{"name":"Gon","ready":true},{"name":"Kil","ready":false}],"age_s":42,"you":1})";
        Reply r = parse(200, "{\"room\":" + room + ",\"token\":\"tok\",\"extra\":[1]}");
        CHECK(r.ok() && r.has_room && r.token == "tok");
        CHECK(r.room.id == "3f9a1c0b7d2e" && r.room.mode == Mode::Base && r.room.state == RoomState::Full && r.room.region == "FRA");
        CHECK(r.room.players() == 2 && r.room.slots[0].ready && !r.room.slots[1].ready && r.room.you == 1 && r.room.age_s == 42);
        CHECK(!r.room.session.present);
        Reply l = parse(200, R"({"rooms":[)" + room + R"(,{"id":"x","mode":"weird"},{"id":"b","mode":"enhanced","slots":[{"name":"A","ready":false},null]}]})");
        CHECK(l.ok() && l.rooms.size() == 2 && l.rooms[1].players() == 1 && l.rooms[1].state == RoomState::Open);
        Reply s = parse(200, R"({"room":{"id":"a","mode":"enhanced","state":"starting","slots":[{"name":"A","ready":true},{"name":"B","ready":true}],"you":0,)"
                             R"("session":{"nonce":"0f1e2d3c4b5a6978","sid":"a1b2c3d4a1b2c3d4a1b2c3d4a1b2c3d4","role":"host","peer_cands":[{"k":"lan","ip":"192.168.1.5","port":31415}]}}})");
        CHECK(s.ok() && s.room.session.present && s.room.session.host && s.room.session.peer_cands.size() == 1);
        CHECK(s.room.session.peer_cands[0].port == 31415 && s.room.state == RoomState::Starting);
        Reply bad_nonce = parse(200, R"({"room":{"id":"a","mode":"base","session":{"nonce":"XYZ","sid":"s","role":"join"}}})");
        CHECK(bad_nonce.ok() && !bad_nonce.room.session.present);
        CHECK(parse(409, R"({"error":"room_full","message":"x","retry_after_s":0})").err == Err::RoomFull);
        CHECK(parse(409, R"({"error":"incompatible"})").err == Err::Incompatible);
        Reply rl = parse(429, R"({"error":"rate_limited","retry_after_s":7})");
        CHECK(rl.err == Err::RateLimited && rl.retry_after_s == 7);
        CHECK(parse(429, "<html>").err == Err::BadAnswer);
        CHECK(parse(500, R"({"error":"new_thing"})").err == Err::Unknown);
        CHECK(parse(0, "").err == Err::Network);
        CHECK(parse(200, "not json").err == Err::BadAnswer);
        CHECK(parse(200, R"({"room":{"id":"","mode":"base"}})").err == Err::BadAnswer);
        Reply q = parse(200, R"({"state":"waiting","ticket":"t1","token":"k"})");
        CHECK(q.ok() && q.quick_waiting && q.ticket == "t1" && !q.has_room);
        for (Err e : {Err::NotFound, Err::RoomFull, Err::Incompatible, Err::Network, Err::Busy, Err::Unknown}) {
            const std::string t = err_text(e);
            CHECK(!t.empty() && t.find("ollback") == std::string::npos);
        }
    }

    // ---- codes ----
    CHECK(normalize_code("k7q-2mx") == "K7Q2MX" && normalize_code("oil") == "011");
    CHECK(code_valid("K7Q2MX") && !code_valid("K7Q2M") && !code_valid("K7Q2MU") && !code_valid("K7Q2M!"));

    // ---- hand-off ----
    {
        Room r;
        r.id = "3f9a1c0b7d2e";
        r.mode = Mode::Enhanced;
        r.you = 1;
        r.slots[0] = Slot{true, "Gon", true};
        r.slots[1] = Slot{true, "Kil", true};
        r.session = Session{true, "0f1e2d3c4b5a6978", "a1b2c3d4a1b2c3d4a1b2c3d4a1b2c3d4", false, {}};
        Handoff h;
        CHECK(handoff_from_room(r, "b1", "https://meet.example.workers.dev", &h));
        CHECK(!h.host && h.peer_name == "Gon" && h.mode == Mode::Enhanced && h.room == r.id);
        const std::string text = handoff_json(h);
        CHECK(text.find("192.") == std::string::npos);   // never an address
        Handoff back;
        CHECK(parse_handoff(text, &back).empty());
        CHECK(back.kind == HandoffKind::Link && !back.host && back.nonce == h.nonce && back.sid == h.sid && back.peer_name == "Gon");
        CHECK(handoff_refusal(back, Mode::Enhanced, "b1").empty());
        CHECK(handoff_refusal(back, Mode::Base, "b1").find("Enhanced mode") != std::string::npos);
        CHECK(!handoff_refusal(back, Mode::Enhanced, "b2").empty());
        const auto env = handoff_env(back);
        CHECK(env_of(env, "JSTARS_NETPLAY") == "join:lobby" && env_of(env, kEnvNonce) == h.nonce && env_of(env, kEnvSid) == h.sid);
        CHECK(env_of(env, kEnvAutostart) == "charsel" && env_of(env, kEnvLobbySession) == "1" && env_of(env, kEnvLobbyOpen).empty());
        CHECK(env_of(env, "JSTARS_MODE") == "enhanced" && env_of(env, kEnvSignal) == "https://meet.example.workers.dev");
        h.host = true;
        CHECK(env_of(handoff_env(h), "JSTARS_NETPLAY") == "host:31415");

        Handoff ret;
        ret.kind = HandoffKind::Return;
        ret.mode = Mode::Base;
        ret.reason = "Connection lost.";
        Handoff rb;
        CHECK(parse_handoff(handoff_json(ret), &rb).empty() && rb.kind == HandoffKind::Return && rb.reason == "Connection lost.");
        const auto renv = handoff_env(rb);
        CHECK(env_of(renv, "JSTARS_NETPLAY").empty() && env_of(renv, kEnvNonce).empty() && env_of(renv, kEnvLobbyOpen) == "1");
        CHECK(env_of(renv, kEnvLobbyReason) == "Connection lost." && env_of(renv, kEnvAutostart).empty());

        // refusals
        Handoff x;
        CHECK(!parse_handoff("", &x).empty());
        CHECK(!parse_handoff(R"({"v":2,"kind":"link"})", &x).empty());
        CHECK(!parse_handoff(R"({"v":1,"kind":"link","mode":"base","role":"host","nonce":"zz","sid":"a1b2c3d4a1b2c3d4a1b2c3d4a1b2c3d4","signal_url":"https://a"})", &x).empty());
        CHECK(!parse_handoff(R"({"v":1,"kind":"link","mode":"base","role":"host","nonce":"0f1e2d3c4b5a6978","sid":"a1b2c3d4a1b2c3d4a1b2c3d4a1b2c3d4","signal_url":"http://evil"})", &x).empty());
        CHECK(!parse_handoff(R"({"v":1,"kind":"link","mode":"base","role":"boss","nonce":"0f1e2d3c4b5a6978","sid":"a1b2c3d4a1b2c3d4a1b2c3d4a1b2c3d4","signal_url":"https://a"})", &x).empty());
        CHECK(parse_handoff(R"({"v":1,"kind":"link","mode":"base","role":"host","nonce":"0f1e2d3c4b5a6978","sid":"a1b2c3d4a1b2c3d4a1b2c3d4a1b2c3d4","signal_url":"http://127.0.0.1:8787"})", &x).empty());
        Room no_session = r;
        no_session.session.present = false;
        CHECK(!handoff_from_room(no_session, "b1", "https://a", &h));
    }

    std::printf("lobby_wire_test: %d checks, %d failed\n", checks, fails);
    return fails || checks == 0 ? 1 : 0;
}
