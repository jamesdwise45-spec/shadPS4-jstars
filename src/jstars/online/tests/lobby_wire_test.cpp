// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/online/mini_json.h and lobby_wire.h: JSON round trips and refusals, the Worker API v1.1 request
// shapes and answer parsing (rooms, sessions, errors, no answer, the platform's own error pages), the code alphabet and
// render-safe names. No game, no network. The hand-off file is in lobby_handoff_test.cpp.
#include "../lobby_wire.h"
#include "../mini_json.h"
#include <cstdio>
#include <string>

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

using namespace JStars::Online;
using namespace JStars::Online::Lobby;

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
        // rematch peek: the joiner's "want", and the "room_ready" answer (proposed Worker fields; old answers still read)
        {
            const Who w{"aaaa0000aaaa0000aaaa0000aaaa0000", "A", Mode::Enhanced, "b1"};
            CHECK(req_rematch_peek("0123456789abcdef0123456789abcdef", w).body.find("want") == std::string::npos);
            CHECK(req_rematch_peek("0123456789abcdef0123456789abcdef", w, true).body.find(R"("want":true)") != std::string::npos);
            Reply a = parse(200, R"({"offered":true,"name":"Sabo","room_ready":false})");
            CHECK(a.ok() && a.rematch_offered && a.has_rematch_room && !a.rematch_room && !a.has_room);
            Reply b = parse(200, R"({"offered":true,"name":"Ace"})");
            CHECK(b.ok() && b.rematch_offered && !b.has_rematch_room);
        }
        // the room ping: this client's round trip to the meeting server, only when measured, capped
        CHECK(req_heartbeat("ab", "t", 42).body == "{\"token\":\"t\",\"rtt_ms\":42}");
        CHECK(req_heartbeat("ab", "t", -1).body == "{\"token\":\"t\"}");
        CHECK(req_heartbeat("ab", "t", 99999).body == "{\"token\":\"t\",\"rtt_ms\":5000}");
        CHECK(req_ready("ab", "t", true, "", "", 17).body == "{\"token\":\"t\",\"ready\":true,\"rtt_ms\":17}");
        {
            Reply pr = parse(200, R"({"room":{"id":"a","mode":"enhanced","slots":[{"name":"A","ready":false,"rtt_ms":31.6},{"name":"B","ready":false}],"you":0}})");
            CHECK(pr.ok() && pr.room.slots[0].rtt_ms == 32 && pr.room.slots[1].rtt_ms == -1);
            Reply bad = parse(200, R"({"room":{"id":"a","mode":"enhanced","slots":[{"name":"A","rtt_ms":-4},{"name":"B","rtt_ms":"40"}],"you":0}})");
            CHECK(bad.ok() && bad.room.slots[0].rtt_ms == -1 && bad.room.slots[1].rtt_ms == -1);
            Reply big = parse(200, R"({"room":{"id":"a","mode":"enhanced","slots":[{"name":"A","rtt_ms":9000},null],"you":0}})");
            CHECK(big.ok() && big.room.slots[0].rtt_ms == -1);
        }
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
        CHECK(!parse(409, R"({"error":"incompatible"})").has_room_mode);
        {
            const Reply im = parse(409, R"({"error":"incompatible","room_mode":"enhanced"})");
            CHECK(im.has_room_mode && im.room_mode == Mode::Enhanced);
            CHECK(incompatible_text(im, Mode::Base) == "This room is set to Enhanced mode and you are on Base. Both players need the "
                                                       "same mode: change Mode in the launcher.");
            CHECK(incompatible_text(im, Mode::Enhanced).find("same release") != std::string::npos);   // same mode: the release
            CHECK(!parse(409, R"({"error":"incompatible","room_mode":"turbo"})").has_room_mode);
        }
        Reply rl = parse(429, R"({"error":"rate_limited","retry_after_s":7})");
        CHECK(rl.err == Err::RateLimited && rl.retry_after_s == 7);
        CHECK(parse(429, "<html>").err == Err::Unavailable);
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

    // ---- review additions (LOBBY_REVIEW F2, F3, F7, F8, F11) ----
    {
        // F9: server addresses
        CHECK(signal_url_ok("https://meet.example.workers.dev") && signal_url_ok("http://127.0.0.1:8787") && signal_url_ok("http://127.0.0.1"));
        CHECK(!signal_url_ok("http://127.0.0.1.evil.example") && !signal_url_ok("http://example.com") && !signal_url_ok("https://"));
        CHECK(!signal_url_ok("https://a b") && !signal_url_ok("https://@evil") && !signal_url_ok("ftp://x") && !signal_url_ok(""));
        // F2: a non-JSON 429 / 5xx is the platform's own page (daily quota): "closed for today", not "busy".
        CHECK(parse(429, "<html>error code: 1027</html>").err == Err::Unavailable);
        CHECK(parse(503, "Service Unavailable").err == Err::Unavailable);
        CHECK(parse(400, "nope").err == Err::BadAnswer);
        CHECK(reply_text(parse(429, "x")).find("closed for today") != std::string::npos);
        // A3: no dead end: when it opens again, and nothing about the launcher or join codes
        CHECK(std::string(err_text(Err::Unavailable)).find("00:00 UTC") != std::string::npos &&
              std::string(err_text(Err::Unavailable)).find("launcher") == std::string::npos &&
              std::string(err_text(Err::Unavailable)).find("code") == std::string::npos);
        // ZIP_REVIEW S1: every way to play goes through the lobby now; no same-network promise
        CHECK(std::string(err_text(Err::Unavailable)) == "The online lobby is closed for today. It opens again at 00:00 UTC.");
        // F7: our own 429 keeps its wait.
        const Reply busy = parse(429, R"({"error":"busy","message":"x","retry_after_s":150})");
        CHECK(busy.err == Err::Busy && busy.retry_after_s == 150 && reply_text(busy).find("3 minutes") != std::string::npos);
        CHECK(parse(429, R"({"error":"what","message":"x"})").err == Err::RateLimited);
        // F3: the ready carries the save digest; save_differs has its own words.
        const Request rd = req_ready("abc", "t", true, "d1");
        Json::Value b;
        CHECK(Json::parse(rd.body, b) && b.get_str("save") == "d1" && b.get_bool("ready"));
        CHECK(req_ready("abc", "t", true).body.find("save") == std::string::npos);
        CHECK(parse(409, R"({"error":"save_differs","message":"x"})").err == Err::SaveDiffers);
        CHECK(std::string(err_text(Err::SaveDiffers)).find("game data") != std::string::npos);
        // F11: rematch request.
        Who w{"0123456789abcdef0123456789abcdef", "Gon", Mode::Enhanced, "b1"};
        const Request rm = req_rematch("a1b2c3d4a1b2c3d4a1b2c3d4a1b2c3d4", w);
        CHECK(rm.method == "POST" && rm.path == "/v1/rematch" && Json::parse(rm.body, b) &&
              b.get_str("sid") == "a1b2c3d4a1b2c3d4a1b2c3d4a1b2c3d4" && b.get_str("pid") == w.pid);
        // F8: names are made safe to paint.
        CHECK(display_name("Gon", 16, "Player") == "Gon");
        CHECK(display_name("  Gon   Freecss ", 16, "Player") == "Gon Freecss");
        CHECK(display_name("", 16, "Player") == "Player" && display_name("   ", 16, "Player") == "Player");
        CHECK(display_name("Jos\xC3\xA9", 16, "P") == "Jos\xC3\xA9");                 // Latin-1 letter kept
        CHECK(display_name("a\xE2\x80\xAE" "b", 16, "P") == "a?b");                  // RLO (bidi override) -> ?
        CHECK(display_name("\xF0\x9F\x98\x80", 16, "P") == "?");                     // emoji -> ?
        CHECK(display_name("a\xC0\xAF", 16, "P").find('/') == std::string::npos);    // overlong '/' is not '/'
        CHECK(display_name("\xFF\xFE", 16, "P") == "??");                            // invalid UTF-8
        CHECK(display_name("abcdefghijklmnopqrstuvwxyz", 16, "P") == "abcdefghijklmnop");
        CHECK(display_name("a\tb\nc", 16, "P") == "a?b?c");                          // control characters
    }

    // ---- API v1.3: the member's own role key in the session; a bad key is dropped, never used ----
    {
        const std::string room = "{\"room\":{\"id\":\"r1\",\"mode\":\"enhanced\",\"state\":\"starting\",\"you\":1,\"slots\":[{\"name\":\"A\"},{\"name\":\"B\"}],"
                                 "\"session\":{\"nonce\":\"0102030405060708\",\"sid\":\"8792504b34d1becad4ebf22abc3babc3\",\"role\":\"join\","
                                 "\"key\":\"00112233445566778899aabbccddeeff\",\"peer_cands\":[]}}}";
        const Reply r = parse(200, room);
        CHECK(r.ok() && r.room.session.present && r.room.session.key == "00112233445566778899aabbccddeeff");
        std::string bad = room;
        bad.replace(bad.find("00112233445566778899aabbccddeeff"), 32, "00112233445566778899AABBCCDDEEFF");
        CHECK(parse(200, bad).room.session.key.empty());
        // the list's slots carry no ready flags any more (v1.3): read as not ready
        const Reply l = parse(200, "{\"rooms\":[{\"id\":\"r2\",\"mode\":\"enhanced\",\"state\":\"open\",\"slots\":[{\"name\":\"A\"},null]}]}");
        CHECK(l.ok() && l.rooms.size() == 1 && l.rooms[0].slots[0].present && !l.rooms[0].slots[0].ready);
    }
    std::printf("lobby_wire_test: %d checks, %d failed\n", checks, fails);
    return fails || checks == 0 ? 1 : 0;
}
