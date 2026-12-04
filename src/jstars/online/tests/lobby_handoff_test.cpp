// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/online/lobby_handoff.h: the hand-off file between the in-game lobby and the launcher (LOBBY_REVIEW
// F9): bound to one launch, fresh for kMaxAgeMs, no names, no address, no signal URL; the launcher's refusals; the relaunch
// environment for a link, a return and a rematch. No game, no files, no processes.
#include "../lobby_handoff.h"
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

static const char* kLaunch = "00112233aabbccdd";
static const char* kSid = "a1b2c3d4a1b2c3d4a1b2c3d4a1b2c3d4";
static const char* kNonce = "0f1e2d3c4b5a6978";
static const int64_t kNow = 1796000000000LL;

static std::string link_text(const std::string& extra_role = "host", const std::string& nonce = kNonce, int64_t made = kNow)
{
    return std::string(R"({"v":1,"kind":"link","launch_id":")") + kLaunch + R"(","made_ms":)" + std::to_string(made) +
           R"(,"mode":"base","build":"b1","role":")" + extra_role + R"(","nonce":")" + nonce + R"(","sid":")" + kSid +
           R"(","room":"3f9a1c0b7d2e"})";
}

int main()
{
    // ---- a room's session -> link file -> launcher ----
    {
        Room r;
        r.id = "3f9a1c0b7d2e";
        r.mode = Mode::Enhanced;
        r.you = 1;
        r.slots[0] = Slot{true, "Gon", true};
        r.slots[1] = Slot{true, "Kil", true};
        r.session = Session{true, kNonce, kSid, false, {}};
        Handoff h;
        CHECK(handoff_from_room(r, "b1", &h));
        CHECK(!h.host && h.mode == Mode::Enhanced && h.room == r.id && h.nonce == kNonce && h.sid == kSid);
        h.launch_id = kLaunch;
        h.made_ms = kNow;
        const std::string text = handoff_json(h);
        CHECK(text.find("Gon") == std::string::npos && text.find("Kil") == std::string::npos);   // no names
        CHECK(text.find("signal") == std::string::npos && text.find("http") == std::string::npos); // no URL
        CHECK(text.find("192.") == std::string::npos && text.find("cands") == std::string::npos);  // no address
        Handoff back;
        CHECK(parse_handoff(text, kLaunch, kNow + 2000, &back).empty());
        CHECK(back.kind == HandoffKind::Link && !back.host && back.nonce == kNonce && back.sid == kSid && back.room == r.id);
        CHECK(back.launch_id == kLaunch && back.made_ms == kNow && back.build == "b1");
        CHECK(handoff_refusal(back, Mode::Enhanced).empty());
        CHECK(handoff_refusal(back, Mode::Base).find("Enhanced mode") != std::string::npos);
        const auto env = handoff_env(back);
        CHECK(env_of(env, "JSTARS_NETPLAY") == "join:lobby" && env_of(env, kEnvNonce) == kNonce && env_of(env, kEnvSid) == kSid);
        CHECK(env_of(env, kEnvAutostart) == "charsel" && env_of(env, kEnvLobbySession) == "1" && env_of(env, kEnvLobbyOpen).empty());
        CHECK(env_of(env, "JSTARS_MODE") == "enhanced" && env_of(env, kEnvLobbyRoom) == r.id);
        CHECK(env_of(env, kEnvSignal) == "<absent>");               // the launcher adds its own
        CHECK(env_of(env, "JSTARS_LOBBY_PEER") == "<absent>");      // no names in the environment
        CHECK(env_of(env, kEnvLobbyRematch).empty());
        back.host = true;
        CHECK(env_of(handoff_env(back), "JSTARS_NETPLAY") == "host:31415");

        Room no_session = r;
        no_session.session.present = false;
        CHECK(!handoff_from_room(no_session, "b1", &h));
        Room not_member = r;
        not_member.you = -1;
        CHECK(!handoff_from_room(not_member, "b1", &h));
        Room bad_sid = r;
        bad_sid.session.sid = "xyz";
        CHECK(!handoff_from_room(bad_sid, "b1", &h));
    }

    // ---- launch binding and age (F9) ----
    {
        Handoff x;
        CHECK(parse_handoff(link_text(), kLaunch, kNow, &x).empty() && x.host);
        CHECK(parse_handoff(link_text(), "ffffffffffffffff", kNow, &x) == "another launch's file");
        CHECK(parse_handoff(link_text(), "", kNow, &x) == "another launch's file");   // the launcher always sets one
        CHECK(parse_handoff(link_text(), kLaunch, kNow + kMaxAgeMs, &x).empty());     // at the limit
        CHECK(parse_handoff(link_text(), kLaunch, kNow + kMaxAgeMs + 1, &x) == "stale");
        CHECK(parse_handoff(link_text(), kLaunch, kNow - 6000, &x) == "stale");       // from the future
        CHECK(parse_handoff(link_text(), kLaunch, kNow - 4000, &x).empty());          // small clock step tolerated
        // a refused file leaves the output alone
        Handoff keep;
        keep.room = "keep";
        CHECK(!parse_handoff(link_text(), kLaunch, kNow + 99999, &keep).empty() && keep.room == "keep");
    }

    // ---- bad fields ----
    {
        Handoff x;
        CHECK(!parse_handoff("", kLaunch, kNow, &x).empty());
        CHECK(!parse_handoff("[]", kLaunch, kNow, &x).empty());
        CHECK(!parse_handoff(R"({"v":2,"kind":"link"})", kLaunch, kNow, &x).empty());
        CHECK(!parse_handoff(R"({"v":1,"kind":"other"})", kLaunch, kNow, &x).empty());
        CHECK(parse_handoff(link_text("boss"), kLaunch, kNow, &x) == "bad role");
        CHECK(parse_handoff(link_text("host", "zz"), kLaunch, kNow, &x) == "bad nonce");
        CHECK(parse_handoff(link_text("host", "0F1E2D3C4B5A6978"), kLaunch, kNow, &x) == "bad nonce");   // lower-case hex only
        std::string bad_mode = link_text();
        bad_mode.replace(bad_mode.find("\"base\""), 6, "\"turbo\"");
        CHECK(parse_handoff(bad_mode, kLaunch, kNow, &x) == "bad mode");
        std::string long_room = link_text();
        long_room.replace(long_room.find("3f9a1c0b7d2e"), 12, std::string(40, 'a'));
        CHECK(parse_handoff(long_room, kLaunch, kNow, &x) == "bad room");
    }

    // ---- return and rematch ----
    {
        Handoff ret;
        ret.kind = HandoffKind::Return;
        ret.launch_id = kLaunch;
        ret.made_ms = kNow;
        ret.mode = Mode::Base;
        ret.reason = "Connection lost.";
        ret.nonce = kNonce;   // never written for a return
        Handoff rb;
        const std::string text = handoff_json(ret);
        CHECK(text.find(kNonce) == std::string::npos && text.find("rematch") == std::string::npos);
        CHECK(parse_handoff(text, kLaunch, kNow, &rb).empty() && rb.kind == HandoffKind::Return && rb.reason == "Connection lost.");
        CHECK(!rb.rematch && rb.nonce.empty());
        auto renv = handoff_env(rb);
        CHECK(env_of(renv, "JSTARS_NETPLAY").empty() && env_of(renv, kEnvNonce).empty() && env_of(renv, kEnvSid).empty());
        CHECK(env_of(renv, kEnvLobbyOpen) == "1" && env_of(renv, kEnvLobbyReason) == "Connection lost.");
        CHECK(env_of(renv, kEnvAutostart).empty() && env_of(renv, kEnvLobbySession).empty() && env_of(renv, kEnvLobbyRematch).empty());

        ret.rematch = true;
        ret.sid = kSid;
        CHECK(parse_handoff(handoff_json(ret), kLaunch, kNow, &rb).empty() && rb.rematch && rb.sid == kSid);
        renv = handoff_env(rb);
        CHECK(env_of(renv, kEnvLobbyRematch) == kSid && env_of(renv, kEnvSid).empty());
        CHECK(env_of(renv, kEnvLobbyRematchHost).empty());   // the joiner's side
        ret.host = true;   // the previous host makes the rematch room
        CHECK(parse_handoff(handoff_json(ret), kLaunch, kNow, &rb).empty() && rb.rematch && rb.host);
        CHECK(env_of(handoff_env(rb), kEnvLobbyRematchHost) == "1");
        ret.host = false;
        // BRANCH_REVIEW 5: Rematch only after the post-match menu; a mid-fight leave is "the other player left"
        CHECK(normal_match_end(false, true, true, false, false));    // this side saw the post-match menu
        CHECK(normal_match_end(false, true, false, true, true));     // the other's goodbye while on that menu
        CHECK(!normal_match_end(false, true, false, true, false));   // the other left mid-fight
        CHECK(!normal_match_end(false, false, false, true, true));   // no fight played
        CHECK(!normal_match_end(true, true, true, false, true));     // this side left
        // B2 / B8: a lobby player never gets join-code, port, input-delay or relay advice
        {
            const std::string fw = lobby_words("Could not reach the other player. Check the join code. Over the internet the host must "
                                               "forward the UDP port in the code on their router.");
            // the handshake timed out after a path was found: the connection type, not the firewall
            CHECK(fw == kNoRouteText && fw.find("Windows Firewall") == std::string::npos && fw.find("join code") == std::string::npos &&
                  fw.find("UDP") == std::string::npos);
            CHECK(lobby_words("No route to the other player, not even through the relay server.") == fw);
            CHECK(lobby_words("Ask for the newest code.") == fw);
            // the lobby ladder's own words pass as is (the firewall named only when nothing reached this PC)
            const std::string lad = "Could not reach the other player. Check that Windows Firewall allows J-Stars on both PCs. "
                                    "Some mobile and shared internet connections can't connect yet.";
            CHECK(lobby_words(lad) == lad);
            CHECK(lobby_words(kNoRouteText) == kNoRouteText);
            CHECK(lobby_words("Input delay setting differs (theirs 2, yours 3). Set the same input delay on both PCs.") ==
                  "The two games use different settings. Both players need the same build.");
            CHECK(lobby_words("The other player is set to Enhanced mode and you are on Base. Both players need the same mode: "
                              "change Mode in the launcher.").find("Enhanced mode") != std::string::npos);   // as is
            CHECK(lobby_words("").empty());
        }
        ret.sid = "nope";   // a rematch needs a real session id
        CHECK(parse_handoff(handoff_json(ret), kLaunch, kNow, &rb).empty() && !rb.rematch);

        // a long reason is cut at a character boundary
        ret.reason = std::string(199, 'a') + "\xC3\xA9";
        CHECK(parse_handoff(handoff_json(ret), kLaunch, kNow, &rb).empty() && rb.reason == std::string(199, 'a'));
    }

    // ---- Back from the launcher's firewall dialog: bye for the other player, then the lobby ----
    {
        Handoff link;
        link.kind = HandoffKind::Link;
        link.launch_id = kLaunch;
        link.made_ms = kNow;
        link.host = false;
        link.nonce = kNonce;
        link.sid = kSid;
        link.room = "3f9a1c0b7d2e";
        link.mode = Mode::Enhanced;
        Request rq;
        CHECK(req_bye(link, &rq) && rq.method == "POST" && rq.path == std::string("/v1/s/") + kSid + "/join/bye");
        Json::Value b;
        CHECK(Json::parse(rq.body, b) && b.get_str("nonce") == kNonce && b.find("token") == nullptr);
        link.host = true;
        CHECK(req_bye(link, &rq) && rq.path == std::string("/v1/s/") + kSid + "/host/bye");
        CHECK(Json::parse(rq.body, b) && b.find("reason") == nullptr);   // no reason unless given
        CHECK(req_bye(link, &rq, "host_save_unusable") && Json::parse(rq.body, b) &&
              b.get_str("reason") == "host_save_unusable" && b.get_str("nonce") == kNonce);
        CHECK(req_bye(link, &rq, std::string(40, 'x')) && Json::parse(rq.body, b) && b.find("reason") == nullptr);
        Handoff bad = link;
        bad.sid = "../rooms";
        CHECK(!req_bye(bad, &rq));                      // never a path from a bad id
        bad = link;
        bad.kind = HandoffKind::Return;
        CHECK(!req_bye(bad, &rq));
        const Handoff back = back_to_lobby(link, "Windows Firewall is blocking J-Stars.");
        CHECK(back.kind == HandoffKind::Return && back.mode == Mode::Enhanced && !back.rematch && back.nonce.empty());
        const auto env = handoff_env(back);
        CHECK(env_of(env, "JSTARS_HUB") == "1" && env_of(env, kEnvLobbyOpen) == "1" &&
              env_of(env, kEnvLobbyReason) == "Windows Firewall is blocking J-Stars.");
        CHECK(env_of(env, "JSTARS_NETPLAY").empty() && env_of(env, kEnvNonce).empty() && env_of(env, kEnvLobbyRematch).empty());
        CHECK(back_to_lobby(link, std::string(300, 'x')).reason.size() == 200);
    }

    // ---- utf8_cut ----
    CHECK(utf8_cut("abc", 5) == "abc" && utf8_cut("abc", 2) == "ab");
    CHECK(utf8_cut("a\xC3\xA9", 2) == "a" && utf8_cut("a\xC3\xA9", 3) == "a\xC3\xA9");
    CHECK(utf8_cut("\xF0\x9F\x98\x80" "b", 3).empty());

    // ---- API v1.3: the role key travels in the hand-off and reaches the relaunch as JSTARS_NETPLAY_KEY ----
    {
        Handoff h;
        h.kind = HandoffKind::Link;
        h.launch_id = "0123456789abcdef";
        h.made_ms = 5000;
        h.host = false;
        h.nonce = "0102030405060708";
        h.sid = "8792504b34d1becad4ebf22abc3babc3";
        h.key = "ffeeddccbbaa99887766554433221100";
        h.room = "r1";
        Handoff back;
        CHECK(parse_handoff(handoff_json(h), "0123456789abcdef", 5000, &back).empty() && back.key == h.key);
        std::string text = handoff_json(h);
        text.replace(text.find(h.key), 32, "not-a-key-not-a-key-not-a-key-00");
        CHECK(parse_handoff(text, "0123456789abcdef", 5000, &back) == "bad key");
        Handoff old = h;
        old.key.clear();   // a v1.2 server: no key; the file is still fine, the relaunch gets none
        CHECK(handoff_json(old).find("\"key\"") == std::string::npos && parse_handoff(handoff_json(old), "0123456789abcdef", 5000, &back).empty());
        std::string key_env = "<absent>";
        for (const auto& kv : handoff_env(h)) if (kv.first == kEnvKey) key_env = kv.second;
        CHECK(key_env == h.key);
        Handoff ret;
        ret.kind = HandoffKind::Return;
        for (const auto& kv : handoff_env(ret)) if (kv.first == kEnvKey) key_env = kv.second;
        CHECK(key_env.empty());   // a return clears it
    }
    // a session's rematch is offered once per launcher run; a played rematch (a new sid) may be offered once in turn
    {
        std::vector<std::string> offered;
        Handoff r1;
        r1.kind = HandoffKind::Return, r1.rematch = true, r1.sid = kSid;
        CHECK(!rematch_once(r1, offered) && r1.rematch && env_of(handoff_env(r1), kEnvLobbyRematch) == kSid);
        Handoff again = r1;
        CHECK(rematch_once(again, offered) && !again.rematch && env_of(handoff_env(again), kEnvLobbyRematch).empty());
        Handoff r2 = r1;
        r2.sid = "0f0f0f0f0f0f0f0f0f0f0f0f0f0f0f0f";
        CHECK(!rematch_once(r2, offered) && r2.rematch);
        Handoff none;
        none.kind = HandoffKind::Return;
        CHECK(!rematch_once(none, offered) && offered.size() == 2);
    }
    std::printf("lobby_handoff_test: %d checks, %d failed\n", checks, fails);
    return fails || checks == 0 ? 1 : 0;
}
