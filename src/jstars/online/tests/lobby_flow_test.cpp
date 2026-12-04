// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/online/lobby_flow.h against a mock meeting Worker (tests/mock_worker.h) with two (or three) lobby
// clients: create (open and code-only) -> list -> join -> ready -> both get the hand-off with opposite roles and the same
// nonce; join by code (typed on the code keyboard, forgiving letters); Quick Match pairing; leave and slot moves; room full,
// wrong mode / version, wrong code, server down, lost heartbeats, the room closing under a member; Base mode gating; the
// log lines carry no names. No game, no network.
#include "../lobby_flow.h"
#include "mock_worker.h"
#include <cctype>
#include <cstdio>
#include <string>

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

using namespace JStars::Online::Lobby;

struct Client {
    Flow flow;
    std::vector<Handoff> handoffs;
    std::vector<std::string> blobs;   // the shared save each hand-off carried
    int closes = 0;
    int cancels = 0;   // HandoffCancel outs
    std::vector<std::string> logs;
    explicit Client(FlowConfig c) : flow(std::move(c)) {}
};

static MockWorker::Server g_srv;
static int64_t g_now = 0;

// Runs every queued request of the client against the mock (answers at once), until nothing is queued.
static void pump(Client& c)
{
    for (int guard = 0; guard < 50; guard++) {
        auto outs = c.flow.take();
        if (outs.empty()) return;
        for (auto& o : outs) {
            switch (o.kind) {
            case OutKind::Http: {
                g_srv.now_ms = g_now;
                const auto a = g_srv.handle(o.req.method, o.req.path, o.req.body);
                c.flow.reply(o.id, a.first, a.second);
                break;
            }
            case OutKind::Handoff: c.handoffs.push_back(o.handoff); c.blobs.push_back(o.save_blob); break;
            case OutKind::Close: c.closes++; break;
            case OutKind::Log: c.logs.push_back(o.log); break;
            case OutKind::HandoffCancel: c.cancels++; break;
            }
        }
    }
}
static void advance(std::initializer_list<Client*> cs, int64_t ms)
{
    const int64_t end = g_now + ms;
    while (g_now < end) {
        g_now += 500;
        for (Client* c : cs) { c->flow.tick(g_now); pump(*c); }
    }
}
static void press(Client& c, In in) { c.flow.input(in); pump(c); }

static FlowConfig cfg(const char* pid, const char* name, Mode m = Mode::Enhanced, const char* build = "b1")
{
    FlowConfig f;
    f.who = Who{pid, name, m, build};
    f.signal_url = "https://meet.example.workers.dev";
    return f;
}

static void type_code(Client& c, const std::string& code)
{
    const auto& k = code_keys();
    for (char ch : code) {
        // walk to the key: Up/Down to the row, Left/Right to the column (as a player would)
        int tr = -1, tc = -1;
        for (int r = 0; r < static_cast<int>(k.size()) - 1; r++)
            for (int col = 0; col < static_cast<int>(k[r].size()); col++) if (k[r][col] == std::string(1, ch)) tr = r, tc = col;
        if (tr < 0) { std::printf("no key %c\n", ch); fails++; return; }
        for (int g = 0; g < 10 && c.flow.view().key_row != tr; g++) press(c, In::Down);
        for (int g = 0; g < 10 && c.flow.view().key_col != tc; g++) press(c, In::Right);
        press(c, In::Cross);
    }
}

int main()
{
    // ---- availability (Base / Enhanced, server) ----
    CHECK(available(Entry::RoomList, Mode::Enhanced, true).ok && available(Entry::QuickMatch, Mode::Enhanced, true).ok);
    CHECK(!available(Entry::RoomList, Mode::Base, true).ok && !available(Entry::QuickMatch, Mode::Base, true).ok);
    CHECK(available(Entry::QuickMatch, Mode::Base, true, true).ok);
    CHECK(available(Entry::CreateRoom, Mode::Base, true).ok && available(Entry::JoinCode, Mode::Base, true).ok);
    CHECK(!available(Entry::CreateRoom, Mode::Enhanced, false).ok && available(Entry::Recent, Mode::Base, false).ok);
    // without the launcher nobody can carry out the relaunch: online items are off (LOBBY_REVIEW F9)
    CHECK(!available(Entry::CreateRoom, Mode::Enhanced, true, false, false).ok &&
          !available(Entry::JoinCode, Mode::Base, true, false, false).ok);
    CHECK(std::string(available(Entry::JoinCode, Mode::Base, true, false, false).why).find("launcher") != std::string::npos);

    // ---- 1. Enhanced: A creates an open room, B finds it in the list, joins, both ready -> hand-off ----
    {
        Client a(cfg("aaaa0000aaaa0000aaaa0000aaaa0000", "Gon")), b(cfg("bbbb0000bbbb0000bbbb0000bbbb0000", "Killua"));
        a.flow.open(Entry::CreateRoom);
        pump(a);
        CHECK(a.flow.view().dialog && a.flow.view().dialog_title == "Who can join?");
        press(a, In::Cross);   // Anyone can join
        CHECK(a.flow.screen() == Screen::Room && a.flow.in_room() && a.flow.room().you == 0);
        CHECK(a.flow.view().title == "Gon's room" && a.flow.view().status.find("Code ") == 0);
        CHECK(a.flow.view().rows.size() == 4 && a.flow.view().rows[1].label == "Waiting for a player...");

        b.flow.open(Entry::RoomList);
        pump(b);
        FlowView bv = b.flow.view();
        CHECK(b.flow.screen() == Screen::RoomList && bv.rows.size() == 1 && bv.rows[0].label == "Gon's room");
        CHECK(bv.rows[0].value.find("FRA") != std::string::npos && bv.rows[0].value.find("1/2") != std::string::npos && bv.rows[0].focused);
        press(b, In::Cross);
        CHECK(b.flow.screen() == Screen::Room && b.flow.room().you == 1 && b.flow.room().players() == 2);
        CHECK(b.flow.view().rows[0].label == "Gon" && b.flow.view().rows[1].label == "Killua");
        CHECK(b.flow.view().rows[1].value == "You, Not ready" && b.flow.view().rows[0].value == "Not ready");   // F8

        // A learns of B through its heartbeat
        CHECK(a.flow.room().players() == 1);
        advance({&a, &b}, 10000);
        CHECK(a.flow.room().players() == 2 && a.flow.view().body.find("Both players") == 0);

        press(a, In::Cross);   // A ready
        CHECK(a.flow.room().slots[0].ready && a.handoffs.empty());
        advance({&a, &b}, 5000);
        CHECK(b.flow.room().slots[0].ready);
        press(b, In::Cross);   // B ready -> room starting; B gets its session at once
        CHECK(b.handoffs.size() == 1 && b.flow.screen() == Screen::Connecting);
        advance({&a, &b}, 5000);
        CHECK(a.handoffs.size() == 1 && a.flow.screen() == Screen::Connecting);
        if (a.handoffs.size() == 1 && b.handoffs.size() == 1) {
            const Handoff& ha = a.handoffs[0];
            const Handoff& hb = b.handoffs[0];
            CHECK(ha.host && !hb.host && ha.nonce == hb.nonce && ha.sid == hb.sid && ha.room == hb.room);
            CHECK(ha.mode == Mode::Enhanced && ha.build == "b1" && ha.kind == HandoffKind::Link);
        }
        CHECK(b.flow.view().connecting.find("Gon") == std::string::npos);   // F8: no name glued to status text
        // Connecting, once the glue wrote the hand-off file: inputs do nothing, heartbeats stop, no second hand-off
        a.flow.handoff_done();
        const int calls = g_srv.calls;
        press(a, In::Circle);
        advance({&a, &b}, 20000);
        CHECK(g_srv.calls == calls && a.handoffs.size() == 1 && a.closes == 0);
        // log lines never carry names
        for (const auto& l : a.logs) CHECK(l.find("Gon") == std::string::npos && l.find("Killua") == std::string::npos);
        bool saw_start = false;
        for (const auto& l : b.logs) saw_start = saw_start || l.find("\"session_start\"") != std::string::npos;
        CHECK(saw_start);
    }

    // ---- 2. Base: code-only room, join by code typed on the keyboard (lower-case letters, O for 0) ----
    {
        Client a(cfg("cccc0000cccc0000cccc0000cccc0000", "Luffy", Mode::Base)), b(cfg("dddd0000dddd0000dddd0000dddd0000", "Zoro", Mode::Base));
        Client e(cfg("eeee0000eeee0000eeee0000eeee0000", "Nami", Mode::Base));
        a.flow.open(Entry::CreateRoom);
        pump(a);
        CHECK(!a.flow.view().dialog && a.flow.in_room());   // Base: no privacy question, code only
        const std::string code = a.flow.room().code;
        CHECK(code_valid(code) && a.flow.view().body.find(code) != std::string::npos);
        // Base cannot open the room list or quick match
        e.flow.open(Entry::RoomList);
        pump(e);
        CHECK(e.flow.screen() == Screen::Closed && e.closes == 1);
        // the code room is never listed, even in Enhanced with the same build
        Client en(cfg("ffff0000ffff0000ffff0000ffff0000", "Sanji"));
        en.flow.open(Entry::RoomList);
        pump(en);
        CHECK(en.flow.view().rows.empty());

        b.flow.open(Entry::JoinCode);
        pump(b);
        CHECK(b.flow.screen() == Screen::JoinCode && b.flow.view().keys.size() == 5);
        type_code(b, code.substr(0, 5));
        press(b, In::Options);   // 5 characters: refused with a message
        CHECK(b.flow.screen() == Screen::JoinCode && b.flow.view().notice);
        type_code(b, code.substr(5));
        CHECK(b.flow.view().key_row == 4 && b.flow.view().key_col == 1);   // jumped to Done
        press(b, In::Cross);
        CHECK(b.flow.screen() == Screen::Room && b.flow.room().id == a.flow.room().id && b.flow.room().you == 1);

        // a third player with the same code: room full
        e.flow.open(Entry::JoinCode);
        pump(e);
        type_code(e, code);
        press(e, In::Cross);
        CHECK(e.flow.view().dialog && e.flow.view().dialog_text[0] == err_text(Err::RoomFull) && e.flow.screen() == Screen::JoinCode);
        press(e, In::Cross);   // OK: stays on the code page
        CHECK(!e.flow.view().dialog && e.flow.screen() == Screen::JoinCode);
        // a wrong code
        for (int i = 0; i < 6; i++) press(e, In::Square);
        type_code(e, "ZZZZZZ");
        press(e, In::Cross);
        CHECK(e.flow.view().dialog && e.flow.view().dialog_text[0] == err_text(Err::NotFound));
        press(e, In::Circle);
        press(e, In::Circle);
        CHECK(e.flow.screen() == Screen::Closed);

        // an Enhanced player with the Base room's code: incompatible
        en.flow.open(Entry::JoinCode);
        pump(en);
        type_code(en, code);
        press(en, In::Cross);
        // (today's Worker does not say which: both causes, with the player's own mode)
        CHECK(en.flow.view().dialog && en.flow.view().dialog_text[0] ==
                                           "That room is on a different mode or release of the game. You are on Enhanced: both "
                                           "players need the same mode (change Mode in the launcher) and the same release.");
        CHECK(en.flow.screen() == Screen::JoinCode && !en.flow.in_room() && en.handoffs.empty());
        press(en, In::Cross);
        // a Worker that names the room's mode: both modes in one sentence
        g_srv.room_mode_in_errors = true;
        press(en, In::Options);
        CHECK(en.flow.view().dialog && en.flow.view().dialog_text[0] ==
                                           "This room is set to Base mode and you are on Enhanced. Both players need the same "
                                           "mode: change Mode in the launcher.");
        g_srv.room_mode_in_errors = false;

        // B leaves (confirm), A stays alone, its ready resets
        press(a, In::Cross);   // A ready
        advance({&a, &b}, 5000);
        press(b, In::Circle);
        CHECK(b.flow.view().dialog && b.flow.view().buttons[1].focused);   // default: Stay
        press(b, In::Cross);   // Stay
        CHECK(b.flow.screen() == Screen::Room);
        press(b, In::Circle);
        press(b, In::Left);
        press(b, In::Cross);   // Leave
        CHECK(b.flow.screen() == Screen::Closed && b.closes == 1);
        advance({&a}, 10000);
        CHECK(a.flow.room().players() == 1 && !a.flow.room().slots[0].ready && a.handoffs.empty());
    }

    // ---- 3. Quick Match pairs two seekers; a third waits; cancel ----
    {
        Client a(cfg("1111000011110000111100001111aaaa", "Naruto")), b(cfg("2222000022220000222200002222bbbb", "Sasuke"));
        Client c(cfg("3333000033330000333300003333cccc", "Sakura", Mode::Enhanced, "other-build"));
        a.flow.open(Entry::QuickMatch);
        pump(a);
        CHECK(a.flow.screen() == Screen::Quick && !a.flow.view().busy.empty());
        advance({&a}, 6000);
        CHECK(a.flow.screen() == Screen::Quick);
        c.flow.open(Entry::QuickMatch);   // different build: never paired with A
        pump(c);
        b.flow.open(Entry::QuickMatch);
        pump(b);
        CHECK(b.flow.screen() == Screen::Room && b.flow.room().players() == 2);
        advance({&a, &c}, 3500);
        CHECK(a.flow.screen() == Screen::Room && a.flow.room().id == b.flow.room().id && a.flow.room().privacy == Privacy::Code);
        CHECK(c.flow.screen() == Screen::Quick);
        press(c, In::Circle);
        CHECK(c.flow.screen() == Screen::Closed && c.closes == 1);
        press(a, In::Cross);
        press(b, In::Cross);
        advance({&a, &b}, 5000);
        CHECK(a.handoffs.size() == 1 && b.handoffs.size() == 1);
        if (a.handoffs.size() == 1 && b.handoffs.size() == 1) CHECK(a.handoffs[0].host != b.handoffs[0].host && a.handoffs[0].nonce == b.handoffs[0].nonce);
        // Base: quick match only when the owner switch says so
        FlowConfig bc = cfg("4444000044440000444400004444dddd", "Ichigo", Mode::Base);
        Client off(bc);
        off.flow.open(Entry::QuickMatch);
        pump(off);
        CHECK(off.flow.screen() == Screen::Closed);
        bc.quick_in_base = true;
        Client on(bc);
        on.flow.open(Entry::QuickMatch);
        pump(on);
        CHECK(on.flow.screen() == Screen::Quick);
        on.flow.shutdown();   // the hub closes: the ticket is given back
        pump(on);
        CHECK(on.flow.screen() == Screen::Closed);
    }
    // Quick Match from two players on one internet connection: the Worker refuses the second (rate_limited, retry 15);
    // the player is told why and what to do, not "Too many tries". A short wait asked for while polling still just waits.
    {
        for (auto& kv : g_srv.tickets) kv.second.open = false;   // leftovers of the tests above
        g_srv.one_address = true;
        Client x(cfg("5151000051510000515100005151aaaa", "Luffy")), y(cfg("5252000052520000525200005252bbbb", "Zoro"));
        x.flow.open(Entry::QuickMatch);
        pump(x);
        advance({&x}, 1000);
        y.flow.open(Entry::QuickMatch);
        pump(y);
        FlowView yv = y.flow.view();
        CHECK(yv.dialog && yv.dialog_title == "Quick Match" && yv.dialog_text.size() == 1 &&
              yv.dialog_text[0] == "Quick Match can't pair two players on the same internet connection, and only one of you "
                                   "can search at a time. To play someone on your connection, use Create Room and Join by Code.");
        bool logged = false;
        for (const auto& l : y.logs) logged = logged || l.find("quick_refused") != std::string::npos;
        CHECK(logged);
        press(y, In::Cross);
        CHECK(y.flow.screen() == Screen::Closed);
        g_srv.inject.push_back(MockWorker::Server::err(429, "rate_limited", 5));
        advance({&x}, 4000);
        CHECK(g_srv.inject.empty() && x.flow.screen() == Screen::Quick && !x.flow.view().dialog);
        advance({&x}, 6000);
        CHECK(x.flow.screen() == Screen::Quick && !x.flow.view().dialog);
        press(x, In::Circle);
        g_srv.one_address = false;
    }

    // ---- 4. the host leaves: the joiner moves to slot 0 and becomes the host of the next session ----
    {
        Client a(cfg("5555000055550000555500005555aaaa", "Yugi")), b(cfg("6666000066660000666600006666bbbb", "Jaden"));
        Client d(cfg("7777000077770000777700007777dddd", "Kaiba"));
        a.flow.open(Entry::CreateRoom);
        pump(a);
        press(a, In::Down);
        press(a, In::Cross);   // only with the code
        const std::string code = a.flow.room().code;
        b.flow.open(Entry::JoinCode);
        pump(b);
        type_code(b, code);
        press(b, In::Cross);
        CHECK(b.flow.room().you == 1);
        a.flow.shutdown();   // A's hub closes: it leaves the room
        pump(a);
        advance({&b}, 5000);
        CHECK(b.flow.room().you == 0 && b.flow.room().players() == 1);
        d.flow.open(Entry::JoinCode);
        pump(d);
        type_code(d, code);
        press(d, In::Cross);
        press(b, In::Cross);
        press(d, In::Cross);
        advance({&b, &d}, 10000);
        CHECK(b.handoffs.size() == 1 && d.handoffs.size() == 1);
        if (b.handoffs.size() == 1) CHECK(b.handoffs[0].host);
    }

    // ---- 5. failures: server down on open, lost heartbeats, the room closing ----
    {
        Client a(cfg("8888000088880000888800008888aaaa", "Goku"));
        g_srv.down = true;
        a.flow.open(Entry::RoomList);
        pump(a);
        CHECK(a.flow.view().dialog && a.flow.view().dialog_text[0] == err_text(Err::Network));
        press(a, In::Cross);
        g_srv.down = false;
        press(a, In::Triangle);   // refresh works again
        CHECK(!a.flow.view().dialog && a.flow.screen() == Screen::RoomList);
        press(a, In::Circle);

        a.flow.open(Entry::CreateRoom);
        pump(a);
        press(a, In::Cross);
        CHECK(a.flow.in_room());
        g_srv.down = true;
        advance({&a}, 20000);   // two misses: still in the room
        CHECK(!a.flow.view().dialog);
        advance({&a}, 12000);   // third miss
        CHECK(a.flow.view().dialog && a.flow.view().dialog_title == "Connection lost");
        g_srv.down = false;
        press(a, In::Cross);
        CHECK(a.flow.screen() == Screen::Closed);

        Client b(cfg("9999000099990000999900009999bbbb", "Vegeta"));
        b.flow.open(Entry::CreateRoom);
        pump(b);
        press(b, In::Cross);
        for (auto& kv : g_srv.rooms) if (kv.second.id == b.flow.room().id) kv.second.closed = true;   // the server closed it (2 h cap)
        advance({&b}, 11000);
        CHECK(b.flow.view().dialog && b.flow.view().dialog_title == "Room closed");
        press(b, In::Cross);
        CHECK(b.flow.screen() == Screen::Closed);

        // backing out of the privacy question makes no room
        const int calls = g_srv.calls;
        Client c(cfg("aaaa1111aaaa1111aaaa1111aaaa1111", "Gohan"));
        c.flow.open(Entry::CreateRoom);
        pump(c);
        press(c, In::Circle);
        CHECK(c.flow.screen() == Screen::Closed && g_srv.calls == calls);

        // no server set: nothing opens and nothing is sent
        FlowConfig nc = cfg("bbbb1111bbbb1111bbbb1111bbbb1111", "Trunks");
        nc.signal_url.clear();
        Client n(nc);
        n.flow.open(Entry::CreateRoom);
        pump(n);
        CHECK(n.flow.screen() == Screen::Closed && g_srv.calls == calls);
    }

    // ---- 6. Recent Players (opt-in) ----
    {
        FlowConfig rc = cfg("cccc1111cccc1111cccc1111cccc1111", "Tanjiro");
        Client r(rc);
        r.flow.open(Entry::Recent);
        pump(r);
        CHECK(r.flow.screen() == Screen::Recent && r.flow.view().body.find("not kept in this build") != std::string::npos && r.flow.view().body.find("Settings") == std::string::npos);
        rc.recent_on = true;
        rc.recent = {RecentRow{"Zenitsu", "2 h ago", "Enhanced"}};
        Client r2(rc);
        r2.flow.open(Entry::Recent);
        pump(r2);
        CHECK(r2.flow.view().rows.size() == 1 && r2.flow.view().rows[0].label == "Zenitsu");
        press(r2, In::Circle);
        CHECK(r2.flow.screen() == Screen::Closed);
    }

    // ---- 7. pushed room updates (a WebSocket transport): heartbeats become keep-alives, pushes bring changes ----
    {
        FlowConfig pc = cfg("dddd1111dddd1111dddd1111dddd1111", "Light");
        pc.pushed_updates = true;
        Client a(pc), b(cfg("eeee1111eeee1111eeee1111eeee1111", "L"));
        a.flow.tick(g_now);   // as the glue does: the clock first
        a.flow.open(Entry::CreateRoom);
        pump(a);
        press(a, In::Cross);
        b.flow.open(Entry::RoomList);
        pump(b);
        press(b, In::Cross);
        const int calls = g_srv.calls;
        advance({&a}, 15000);
        CHECK(g_srv.calls == calls && a.flow.room().players() == 1);   // no heartbeat within 20 s
        // the server pushes A's member view
        auto& r = g_srv.rooms[a.flow.room().id];
        a.flow.push_room("{\"room\":" + g_srv.room_json(r, 0) + "}");
        CHECK(a.flow.room().players() == 2);
        a.flow.push_room("{\"room\":" + g_srv.room_json(r, -1) + "}");   // a public view (no "you"): ignored
        CHECK(a.flow.room().you == 0);
        a.flow.push_room("garbage");
        CHECK(a.flow.room().players() == 2 && a.flow.screen() == Screen::Room);
        advance({&a}, 6000);
        CHECK(g_srv.calls == calls + 1);   // the keep-alive at 20 s
        press(b, In::Cross);
        press(a, In::Cross);   // A ready -> starting: A's own answer carries the session
        CHECK(a.handoffs.size() == 1 && a.handoffs[0].host);
    }

    // ---- 8. review items: 429 heartbeats, ready races, save digests, the closed service, rematch, no launcher ----
    {
        FlowConfig ca = cfg("9999000099990000999900009999aaaa", "Ryu"), cb = cfg("aaaa0000aaaa0000aaaa0000aaaabbbb", "Ken");
        ca.save_digest = "s1";
        cb.save_digest = "s2";
        Client a(ca), b(cb);
        a.flow.open(Entry::CreateRoom);
        pump(a);
        press(a, In::Down);
        press(a, In::Cross);
        const std::string code = a.flow.room().code;
        b.flow.open(Entry::JoinCode);
        pump(b);
        type_code(b, code);
        press(b, In::Cross);
        CHECK(b.flow.room().you == 1);
        advance({&a, &b}, 7000);
        CHECK(a.flow.room().players() == 2);

        // F7: a 429 heartbeat is not a miss; the next one waits retry_after
        int calls = g_srv.calls;
        for (int i = 0; i < 4; i++) g_srv.inject.push_back({429, R"({"error":"rate_limited","message":"x","retry_after_s":20})"});
        advance({&a}, 6500);
        CHECK(g_srv.calls == calls + 1 && a.flow.in_room() && !a.flow.view().dialog);
        advance({&a}, 15000);
        CHECK(g_srv.calls == calls + 1);   // still waiting the 20 s
        advance({&a}, 6000);
        CHECK(g_srv.calls == calls + 2 && a.flow.in_room() && !a.flow.view().dialog);
        g_srv.inject.clear();

        // the save digest is only logged (PRERELEASE S4): the joiner plays the host's save, so no Ready carries one and
        // nothing is compared
        press(a, In::Cross);   // A ready (s1)
        bool digest_logged = false;
        for (const auto& l : a.logs) digest_logged = digest_logged || l.find("\"host_save\"") != std::string::npos;
        CHECK(digest_logged);
        CHECK(g_srv.rooms[a.flow.room().id].slot[0]->save.empty());   // no "save" in the Ready

        // F16: a ready that loses a race with the start (wrong_state) reads the room at once, no dialog
        calls = g_srv.calls;
        g_srv.inject.push_back({409, R"({"error":"wrong_state","message":"x"})"});
        press(b, In::Cross);
        CHECK(g_srv.calls == calls + 2 && !b.flow.view().dialog && b.flow.in_room());

        // F2: the platform's own 429 page: the lobby is closed for today
        Client c(cfg("bbbb0000bbbb0000bbbb0000bbbbcccc", "Chun"));
        g_srv.inject.push_back({429, "<html>error code: 1027</html>"});
        c.flow.open(Entry::RoomList);
        pump(c);
        CHECK(c.flow.unavailable() && c.flow.view().dialog && c.flow.view().dialog_text[0].find("closed for today") != std::string::npos);
        press(c, In::Cross);
        g_srv.inject.clear();
        FlowConfig cc = cfg("bbbb0000bbbb0000bbbb0000bbbbdddd", "Chun");
        cc.service_closed = true;   // the glue's back-off: no request, the same words
        Client c2(cc);
        calls = g_srv.calls;
        c2.flow.open(Entry::JoinCode);
        pump(c2);
        CHECK(g_srv.calls == calls && c2.flow.view().dialog && c2.flow.view().dialog_text[0].find("closed for today") != std::string::npos);
        press(c2, In::Cross);
        CHECK(c2.flow.screen() == Screen::Closed && c2.closes == 1);

        // F11: rematch: both come back to the same stub room; a stranger cannot
        FlowConfig cx = cfg("cccc0000cccc0000cccc0000ccccaaaa", "Sol"), cy = cfg("dddd0000dddd0000dddd0000ddddbbbb", "Ky");
        Client x(cx), y(cy);
        x.flow.open(Entry::CreateRoom);
        pump(x);
        press(x, In::Down);
        press(x, In::Cross);
        y.flow.open(Entry::JoinCode);
        pump(y);
        type_code(y, x.flow.room().code);
        press(y, In::Cross);
        press(x, In::Cross);
        press(y, In::Cross);
        advance({&x, &y}, 7000);
        CHECK(x.handoffs.size() == 1 && y.handoffs.size() == 1);
        if (x.handoffs.size() == 1) {
            const std::string sid = x.handoffs[0].sid;
            Client x2(cx), y2(cy), z(cfg("eeee0000eeee0000eeee0000eeeeffff", "May"));
            z.flow.open_rematch(sid);
            pump(z);
            CHECK(z.flow.view().dialog && !z.flow.in_room());
            y2.flow.open_rematch(sid);
            pump(y2);
            CHECK(y2.flow.in_room() && y2.flow.room().you == 0);
            x2.flow.open_rematch(sid);
            pump(x2);
            CHECK(x2.flow.in_room() && x2.flow.room().you == 1 && x2.flow.room().id == y2.flow.room().id);
            Client w(cx);
            w.flow.open_rematch("not-a-sid");
            pump(w);
            CHECK(w.closes == 1 && !w.flow.in_room());
        }

        // F9: without the launcher the lobby does not open
        FlowConfig nl = cfg("ffff0000ffff0000ffff0000ffffaaaa", "Zangief");
        nl.launcher = false;
        Client n(nl);
        calls = g_srv.calls;
        n.flow.open(Entry::CreateRoom);
        pump(n);
        CHECK(g_srv.calls == calls && !n.flow.in_room());
    }

    // ---- 10. the shared save: the host's blob rides on its Ready, both hand-offs carry the same text ----
    {
        const auto play = [](FlowConfig ca, FlowConfig cb, Client*& pa, Client*& pb) {
            pa = new Client(ca);
            pb = new Client(cb);
            pa->flow.open(Entry::CreateRoom);
            pump(*pa);
            press(*pa, In::Down);
            press(*pa, In::Cross);   // code room
            pb->flow.open(Entry::JoinCode);
            pump(*pb);
            type_code(*pb, pa->flow.room().code);
            press(*pb, In::Cross);
            press(*pb, In::Cross);   // B ready first
            press(*pa, In::Cross);   // A ready -> starting
            advance({pa, pb}, 7000);
        };
        FlowConfig ca = cfg("1212000012120000121200001212aaaa", "Ann"), cb = cfg("3434000034340000343400003434bbbb", "Bo");
        ca.save_blob = "QUJDREVGR0g=";   // the host's save
        ca.save_digest = "d-host";
        cb.save_blob = "WFlaWlla";       // the joiner's own save: never sent, never used
        cb.save_digest = "d-join";       // a different save: no "game data differs" (the joiner plays the host's)
        Client *a = nullptr, *b = nullptr;
        play(ca, cb, a, b);
        CHECK(a->handoffs.size() == 1 && b->handoffs.size() == 1);
        if (a->blobs.size() == 1 && b->blobs.size() == 1) {
            CHECK(a->handoffs[0].host && a->blobs[0] == ca.save_blob);
            CHECK(!b->handoffs[0].host && b->blobs[0] == ca.save_blob);   // the copy the server handed over
        }
        delete a;
        delete b;

        // the joiner's Ready carries neither blob nor digest; the host's carries both
        const Request rj = req_ready("r", "t", true, "", "");
        CHECK(rj.body.find("save") == std::string::npos);
        const Request rh = req_ready("r", "t", true, "d-host", "QUJD");
        JStars::Online::Json::Value jb;
        CHECK(JStars::Online::Json::parse(rh.body, jb) && jb.get_str("save") == "d-host" && jb.get_str("save_blob") == "QUJD");
        CHECK(req_ready("r", "t", false, "d", "QUJD").body.find("save_blob") == std::string::npos);   // un-ready: no blob

        // a blob the server refuses (too_large): Ready again without it; both start from their own saves
        ca.who.pid = "5656000056560000565600005656aaaa";
        cb.who.pid = "7878000078780000787800007878bbbb";
        ca.save_blob = std::string(5000, 'A');
        play(ca, cb, a, b);
        CHECK(a->handoffs.size() == 1 && b->handoffs.size() == 1);
        if (a->blobs.size() == 1 && b->blobs.size() == 1) CHECK(a->blobs[0].empty() && b->blobs[0].empty());
        CHECK(!a->flow.view().dialog);
        delete a;
        delete b;

        // no host save: nothing sent, nothing stashed
        ca.who.pid = "9a9a00009a9a00009a9a00009a9aaaaa";
        cb.who.pid = "bcbc0000bcbc0000bcbc0000bcbcbbbb";
        ca.save_blob.clear();
        play(ca, cb, a, b);
        if (a->blobs.size() == 1 && b->blobs.size() == 1) CHECK(a->blobs[0].empty() && b->blobs[0].empty());
        delete a;
        delete b;
    }

    // ---- 12. pre-release review: request ids across flows, Connecting can be left before the hand-off, room ids ----
    {
        // S1: List -> back -> Quick. Every flow takes its ids from one counter: the old List answer never lands on the
        // new flow's Quick request, and the Quick answer still starts the polls.
        Client a(cfg("4141000041410000414100004141aaaa", "Ivy"));
        a.flow.open(Entry::RoomList);
        auto la = a.flow.take();   // the List request, not answered yet
        int list_id = 0;
        for (const auto& o : la) if (o.kind == OutKind::Http) list_id = o.id;
        a.flow.input(In::Circle);   // back
        Client b(cfg("4141000041410000414100004141aaaa", "Ivy"));
        b.flow.open(Entry::QuickMatch);
        auto qb = b.flow.take();
        int quick_id = 0;
        Request quick_req;
        for (auto& o : qb) if (o.kind == OutKind::Http) quick_id = o.id, quick_req = o.req;
        CHECK(list_id != 0 && quick_id != 0 && list_id != quick_id && !b.flow.owns(list_id) && b.flow.owns(quick_id));
        const auto list_answer = g_srv.handle("GET", "/v1/rooms?mode=enhanced&build=b1&limit=20", "");
        b.flow.reply(list_id, list_answer.first, list_answer.second);   // the glue never does this; and it is ignored
        CHECK(b.flow.pending() == 1 && b.flow.screen() == Screen::Quick);
        const auto qa = g_srv.handle(quick_req.method, quick_req.path, quick_req.body);
        b.flow.reply(quick_id, qa.first, qa.second);
        const int before_polls = g_srv.calls;
        advance({&b}, 3500);
        CHECK(b.flow.screen() == Screen::Quick && b.flow.pending() == 0 && g_srv.calls > before_polls);   // it polls
        press(b, In::Circle);   // stop looking: the ticket is cancelled
        // Quick -> back -> another flow: the old flow still gets its own answer and gives the ticket back
        Client c(cfg("5151000051510000515100005151aaaa", "Jo"));
        c.flow.open(Entry::QuickMatch);
        auto qc = c.flow.take();
        Request qreq;
        int qid = 0;
        for (auto& o : qc) if (o.kind == OutKind::Http) qid = o.id, qreq = o.req;
        c.flow.input(In::Circle);   // backs out before the answer
        const auto qans = g_srv.handle(qreq.method, qreq.path, qreq.body);
        c.flow.reply(qid, qans.first, qans.second);
        bool cancel_sent = false;
        for (const auto& o : c.flow.take())
            cancel_sent = cancel_sent || (o.kind == OutKind::Http && o.req.path.find("/cancel") != std::string::npos);
        CHECK(cancel_sent);
    }
    {
        // S2: Circle on Connecting before the hand-off is written: the hand-off is dropped, the other PC is told (bye),
        // the lobby closes
        const auto start = [](Client& a, Client& b) {
            a.flow.open(Entry::CreateRoom);
            pump(a);
            press(a, In::Down);
            press(a, In::Cross);
            b.flow.open(Entry::JoinCode);
            pump(b);
            type_code(b, a.flow.room().code);
            press(b, In::Cross);
            press(b, In::Cross);
            press(a, In::Cross);
        };
        Client a(cfg("6161000061610000616100006161aaaa", "Kai")), b(cfg("7171000071710000717100007171bbbb", "Leo"));
        start(a, b);
        CHECK(a.flow.screen() == Screen::Connecting && a.handoffs.size() == 1);
        CHECK(a.flow.view().help.find("Circle") != std::string::npos);
        CHECK(a.flow.handoff_wanted());   // the glue may write the hand-off file now
        int calls = g_srv.calls;
        // Circle in the same frame as the save write finishing: the input is handled first, and after it the glue
        // must not write the file any more (FIX_REVIEW 2: TryHandoff asks handoff_wanted())
        a.flow.input(In::Circle);
        CHECK(!a.flow.handoff_wanted());
        pump(a);
        CHECK(a.cancels == 1 && a.flow.screen() == Screen::Closed && a.closes == 1 && g_srv.calls >= calls + 1);
        bool bye = false;
        for (const auto& l : a.logs) bye = bye || l.find("\"session_bye\"") != std::string::npos;
        CHECK(bye);
        // the hand-off file could not be written: a dialog (not a stuck Connecting), bye, OK closes
        Client c(cfg("8181000081810000818100008181aaaa", "Max")), d(cfg("9191000091910000919100009191bbbb", "Ned"));
        start(c, d);
        calls = g_srv.calls;
        c.flow.handoff_failed();
        pump(c);
        CHECK(c.flow.view().dialog && c.flow.view().dialog_title == "Can't start the match" && g_srv.calls >= calls + 1);
        press(c, In::Cross);
        CHECK(c.flow.screen() == Screen::Closed && c.closes == 1);
        // the host's save could not be stashed here: its own words, and the bye names the reason
        Client g(cfg("c1c10000c1c10000c1c10000c1c1aaaa", "Quin")), hh(cfg("d1d10000d1d10000d1d10000d1d1bbbb", "Rae"));
        start(g, hh);
        g.flow.handoff_failed("Couldn't use the host's save, so the match can't start.", "host_save_unusable");
        pump(g);
        CHECK(g.flow.view().dialog && g.flow.view().dialog_text.size() == 1 &&
              g.flow.view().dialog_text[0] == "Couldn't use the host's save, so the match can't start.");
        bool reason_logged = false;
        for (const auto& l : g.logs) reason_logged = reason_logged || l.find("host_save_unusable") != std::string::npos;
        CHECK(reason_logged);
        // once written, neither applies
        Client e(cfg("a1a10000a1a10000a1a10000a1a1aaaa", "Oli")), f(cfg("b1b10000b1b10000b1b10000b1b1bbbb", "Pat"));
        start(e, f);
        e.flow.handoff_done();
        CHECK(!e.flow.handoff_wanted());   // written once: never again
        e.flow.handoff_failed();
        press(e, In::Circle);
        CHECK(e.flow.screen() == Screen::Connecting && !e.flow.view().dialog && e.cancels == 0);
        CHECK(e.flow.view().help.empty());
    }
    {
        // N2 / N3: a room id the launcher would refuse is not a room; codes and regions are checked before drawing
        Reply r = parse(200, "{\"room\":{\"id\":\"" + std::string(33, 'a') + "\",\"mode\":\"enhanced\",\"state\":\"open\"}}");
        CHECK(r.err == Err::BadAnswer);
        r = parse(200, R"({"room":{"id":"ab/cd","mode":"enhanced","state":"open"}})");
        CHECK(r.err == Err::BadAnswer);
        r = parse(200, R"({"rooms":[{"id":"r1","mode":"enhanced","state":"open","region":"<b>FRA</b>","age_s":1e400}]})");
        CHECK(r.ok() && r.rooms.size() == 1 && r.rooms[0].age_s >= 0);
        r = parse(503, R"({"error":"busy","message":"x","retry_after_s":-1e300})");
        CHECK(r.retry_after_s == 0);
        r = parse(429, R"({"error":"rate_limited","message":"x","retry_after_s":1e300})");
        CHECK(r.retry_after_s == 86400);
        // the list keeps at most kMaxListRooms rooms
        std::string many = "{\"rooms\":[";
        for (int i = 0; i < kMaxListRooms + 20; i++) many += (i ? "," : "") + std::string("{\"id\":\"r") + std::to_string(i) + "\",\"mode\":\"base\",\"state\":\"open\"}";
        many += "]}";
        CHECK(parse(200, many).rooms.size() == static_cast<size_t>(kMaxListRooms));
    }

    // ---- 11. API v1.3: role keys, closed_today from room calls, busy and ready limits wait, names, idle rooms ----
    {
        const auto meet = [](Client& a, Client& b) {
            a.flow.open(Entry::CreateRoom);
            pump(a);
            press(a, In::Down);
            press(a, In::Cross);   // code room
            b.flow.open(Entry::JoinCode);
            pump(b);
            type_code(b, a.flow.room().code);
            press(b, In::Cross);
        };
        // each member gets its own role key in the session; the hand-off carries it, the relaunch passes it on
        {
            Client a(cfg("5656000056560000565600005656aaaa", "Kai")), b(cfg("7878000078780000787800007878bbbb", "Lu"));
            meet(a, b);
            press(b, In::Cross);
            press(a, In::Cross);
            advance({&a, &b}, 7000);
            CHECK(a.handoffs.size() == 1 && b.handoffs.size() == 1);
            if (a.handoffs.size() == 1 && b.handoffs.size() == 1) {
                const Handoff& ha = a.handoffs[0];
                const Handoff& hb = b.handoffs[0];
                CHECK(is_hex(ha.key, 32) && is_hex(hb.key, 32) && ha.key != hb.key);   // per role, never shared
                CHECK(ha.sid == hb.sid && ha.nonce == hb.nonce);
                bool key_set = false;
                for (const auto& kv : handoff_env(hb))
                    if (kv.first == kEnvKey) key_set = kv.second == hb.key;
                CHECK(key_set);
                Handoff back;
                const Handoff withid = [&] { Handoff h = hb; h.launch_id = "0123456789abcdef"; h.made_ms = 1000; return h; }();
                CHECK(parse_handoff(handoff_json(withid), "0123456789abcdef", 1000, &back).empty() && back.key == hb.key);
                for (const auto& l : a.logs) CHECK(l.find(ha.key) == std::string::npos);   // never logged
            }
        }
        // closed_today from a Room endpoint (heartbeat): the room closes at once with the closed words, the glue backs off
        {
            Client a(cfg("9a9a00009a9a00009a9a00009a9aaaaa", "Mo"));
            a.flow.open(Entry::CreateRoom);
            pump(a);
            press(a, In::Down);
            press(a, In::Cross);
            CHECK(a.flow.in_room());
            g_srv.inject.push_back({503, "{\"error\":\"closed_today\",\"message\":\"x\",\"retry_after_s\":3600}"});
            advance({&a}, 11000);
            CHECK(a.flow.view().dialog && a.flow.view().dialog_text[0].find("closed for today") != std::string::npos);
            CHECK(a.flow.unavailable() && !a.flow.in_room());
        }
        // busy (503, retry_after_s 5) on a heartbeat: not a miss, not "closed for today"
        {
            Client a(cfg("abab0000abab0000abab0000ababaaaa", "No"));
            a.flow.open(Entry::CreateRoom);
            pump(a);
            press(a, In::Down);
            press(a, In::Cross);
            for (int i = 0; i < 4; i++) g_srv.inject.push_back(MockWorker::Server::err(503, "busy"));
            advance({&a}, 60000);
            CHECK(a.flow.in_room() && !a.flow.view().dialog && !a.flow.unavailable());
            Reply busy = parse(503, MockWorker::Server::err(503, "busy").second);
            CHECK(busy.err == Err::Busy && busy.retry_after_s == 5 && !busy.closed_today);
            CHECK(reply_text(busy).find("few seconds") != std::string::npos && reply_text(busy).find("today") == std::string::npos);
            Reply closed = parse(503, "{\"error\":\"closed_today\",\"message\":\"x\",\"retry_after_s\":100}");
            CHECK(closed.err == Err::Unavailable && closed.closed_today);
            CHECK(!parse(502, "<html>bad gateway</html>").closed_today);   // a platform page: a guess, not the Worker's word
        }
        // busy on Ready: no dialog; the ready goes again after the wait and counts
        {
            Client a(cfg("cdcd0000cdcd0000cdcd0000cdcdaaaa", "Oz")), b(cfg("efef0000efef0000efef0000efefbbbb", "Pi"));
            meet(a, b);
            advance({&a, &b}, 500);   // the clients' clocks run (the glue ticks every frame)
            g_srv.inject.push_back(MockWorker::Server::err(503, "busy"));
            press(b, In::Cross);   // answered busy
            CHECK(!b.flow.view().dialog);
            advance({&a, &b}, 3000);
            CHECK(!g_srv.rooms[b.flow.room().id].slot[1]->ready);   // not yet: waits 5 s
            advance({&a, &b}, 4000);
            CHECK(g_srv.rooms[b.flow.room().id].slot[1]->ready);
            bool retry_logged = false;
            for (const auto& l : b.logs) retry_logged = retry_logged || l.find("room_ready_retry") != std::string::npos;
            CHECK(retry_logged);
        }
        // ready changes are limited (4 at once, then 1 per 3 s): a fast toggler is slowed down, never shown an error, and
        // its last choice wins
        {
            Client a(cfg("1313000013130000131300001313aaaa", "Qi")), b(cfg("2424000024240000242400002424bbbb", "Ra"));
            meet(a, b);
            for (int i = 0; i < 7; i++) press(b, In::Cross);   // ready, not, ready, ... ends on ready
            CHECK(!b.flow.view().dialog);
            advance({&a, &b}, 12000);
            CHECK(g_srv.rooms[b.flow.room().id].slot[1]->ready && b.flow.room().slots[1].ready);
        }
        // a repeated ready with the same values changes nothing on the server (v1.3) and is still answered with the room
        {
            MockWorker::Server s2;
            auto c = s2.handle("POST", "/v1/rooms", "{\"pid\":\"aa\",\"name\":\"A\",\"room_name\":\"R\",\"mode\":\"enhanced\",\"build\":\"b1\",\"privacy\":\"code\"}");
            Reply rc = parse(c.first, c.second);
            const std::string id = rc.room.id, tok = rc.token;
            for (int i = 0; i < 10; i++) {
                auto a = s2.handle("POST", "/v1/rooms/" + id + "/ready", "{\"token\":\"" + tok + "\",\"ready\":false}");
                CHECK(a.first == 200);
            }
        }
        // names: the server's markup set is dropped by the client cleaner too
        CHECK(display_name("<b>Gon</b>", 16, "Player") == "bGon/b");
        CHECK(display_name("%{x}~^|\"`\\[y]", 16, "Player") == "xy");
        CHECK(display_name("<>{}", 16, "Player") == "Player");
        CHECK(display_name("Zoe [JP]", 16, "Player") == "Zoe JP");
        // a waiting host keeps its room open: a real room call (the HTTP heartbeat) well inside 5 minutes; the client has no
        // WebSocket, so the {"t":"hb"} message has no sender (the heartbeat is the real message, v1.3 "Room idle")
        {
            Client a(cfg("3535000035350000353500003535aaaa", "Su"));
            a.flow.open(Entry::CreateRoom);
            pump(a);
            press(a, In::Down);
            press(a, In::Cross);
            const int calls = g_srv.calls;
            advance({&a}, 5 * 60 * 1000);
            CHECK(g_srv.calls - calls >= 25 && a.flow.in_room());   // every 10 s alone
        }
    }

    // ---- 9. no text names the netcode technique (the "resim" word stays out of the UI too) ----
    for (Entry e : {Entry::QuickMatch, Entry::CreateRoom, Entry::RoomList, Entry::JoinCode, Entry::Recent}) {
        CHECK(std::string(entry_desc(e)).find("ollback") == std::string::npos);
    }

    // ---- a PC keyboard on Join by Code (UX review A9): typed and pasted codes, the host's code copied ----
    {
        Client h(cfg("9a9a00009a9a00009a9a00009a9aaaaa", "Yamato", Mode::Base)), j(cfg("9b9b00009b9b00009b9b00009b9bbbbb", "Carrot", Mode::Base));
        h.flow.open(Entry::CreateRoom);
        pump(h);
        const std::string code = h.flow.room_code();
        CHECK(code_valid(code) && h.flow.view().status.find("(copied)") == std::string::npos);
        h.flow.code_copied();
        CHECK(h.flow.view().status == "Code " + code + " (copied)   Base");
        h.flow.type_code("ABC");   // not on the code page: ignored
        j.flow.type_code("ABC");
        CHECK(j.flow.screen() == Screen::Closed && j.flow.room_code().empty());
        j.flow.open(Entry::JoinCode);
        pump(j);
        std::string lower = code;
        for (auto& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        j.flow.type_code(" " + lower.substr(0, 3) + "-");   // as pasted: spaces, dash, lower case
        CHECK(j.flow.view().code == code.substr(0, 3));
        j.flow.type_code("u/");   // not code characters: dropped
        CHECK(j.flow.view().code == code.substr(0, 3));
        j.flow.code_backspace();
        CHECK(j.flow.view().code == code.substr(0, 2));
        j.flow.type_code(code.substr(2) + "ZZ");   // too long: the first 6 only, a note
        CHECK(j.flow.view().code == code && j.flow.view().key_row == 4 && j.flow.view().key_col == 1);
        CHECK(j.flow.view().help == "A code has 6 characters.");
        press(j, In::Options);   // Enter
        CHECK(j.flow.in_room() && j.flow.room().id == h.flow.room().id && j.flow.room_code() == code);
        j.flow.type_code("1");   // in the room now: ignored
        CHECK(j.flow.room().id == h.flow.room().id);
    }

    // ---- Rematch after a normal end (UX review A2 + the 2026-12-04 regression: each side made its own room) ----
    {
        // one finished session: P hosts, Q joins
        const auto session = [](FlowConfig cp, FlowConfig cq, std::string& sid) {
            Client p(cp), q(cq);
            p.flow.open(Entry::CreateRoom);
            pump(p);
            press(p, In::Down);
            press(p, In::Cross);   // code only
            q.flow.open(Entry::JoinCode);
            pump(q);
            type_code(q, p.flow.room().code);
            press(q, In::Cross);
            press(p, In::Cross);
            press(q, In::Cross);
            advance({&p, &q}, 7000);
            const bool ok = p.handoffs.size() == 1 && q.handoffs.size() == 1 && p.handoffs[0].host && !q.handoffs[0].host;
            sid = ok ? p.handoffs[0].sid : std::string();
            return ok;
        };
        FlowConfig cp = cfg("5656000056560000565600005656aaaa", "Ace"), cq = cfg("7878000078780000787800007878bbbb", "Sabo");
        std::string sid;
        CHECK(session(cp, cq, sid));
        // both come back at once and both press Rematch in the same moment: one room, the previous host's
        {
            Client p(cp), q(cq);
            p.flow.open_rematch_offer(sid, true);
            q.flow.open_rematch_offer(sid, false);
            pump(p), pump(q);
            FlowView pv = p.flow.view(), qv = q.flow.view();
            CHECK(p.flow.screen() == Screen::Rematch && pv.dialog && pv.dialog_title == "The online match ended");
            CHECK(pv.buttons.size() == 2 && pv.buttons[0].label == "Rematch" && pv.buttons[0].focused && pv.buttons[1].label == "Back to the lobby");
            press(q, In::Cross);   // the joiner first, by a hair
            press(p, In::Cross);
            CHECK(p.flow.in_room() && p.flow.room().you == 0);   // the host's room
            advance({&p, &q}, 2500);
            CHECK(q.flow.in_room() && q.flow.room().id == p.flow.room().id && q.flow.room().you == 1);
            advance({&p, &q}, 12000);
            CHECK(p.flow.room().players() == 2 && q.flow.room().players() == 2);
            for (const auto& l : q.logs) CHECK(l.find("left") == std::string::npos || l.find("\"rematch") != std::string::npos);
        }
        // the host asks first: the joiner's offer turns into "<host> wants a rematch" with Accept, which joins at once
        CHECK(session(cp, cq, sid));
        {
            Client p(cp), q(cq);
            p.flow.open_rematch_offer(sid, true);
            q.flow.open_rematch_offer(sid, false);
            pump(p), pump(q);
            press(p, In::Cross);
            CHECK(p.flow.in_room());
            advance({&q}, 3500);
            FlowView qv = q.flow.view();
            CHECK(qv.dialog_title == "Ace wants a rematch" && qv.buttons[0].label == "Accept" && qv.buttons[0].focused);
            const int calls = g_srv.calls;
            press(q, In::Cross);   // Accept: no wait
            CHECK(g_srv.calls > calls && q.flow.in_room() && q.flow.room().id == p.flow.room().id);
        }
        // the joiner chooses Rematch first: it waits for the host's room (it never makes one), and the host sees
        // "<joiner> wants a rematch" with Accept (guide step 5, both directions); Accept makes the room, the joiner joins
        // as slot 1 (lobby pair 20261204-163914: the joiner made the room and the old host became player 2)
        CHECK(session(cp, cq, sid));
        {
            Client p(cp), q(cq);
            p.flow.open_rematch_offer(sid, true);
            q.flow.open_rematch_offer(sid, false);
            pump(p), pump(q);
            press(q, In::Cross);
            CHECK(!q.flow.in_room() && q.flow.view().busy == "Waiting for the other player to accept the rematch...");
            advance({&p, &q}, 20000);
            CHECK(!q.flow.in_room());                                   // never makes the room itself
            FlowView pv = p.flow.view();
            CHECK(pv.dialog_title == "Sabo wants a rematch" && pv.buttons[0].label == "Accept" && pv.buttons[0].focused);
            press(p, In::Cross);   // Accept
            CHECK(p.flow.in_room() && p.flow.room().you == 0);
            advance({&p, &q}, 2500);
            CHECK(q.flow.in_room() && q.flow.room().id == p.flow.room().id && q.flow.room().you == 1);
            bool asked = false;
            for (const auto& l : q.logs) asked = asked || (l.find("rematch_ask") != std::string::npos && l.find("host_room") != std::string::npos);
            CHECK(asked);
            press(q, In::Cross);
            press(p, In::Cross);
            advance({&p, &q}, 7000);
            CHECK(p.handoffs.size() == 1 && q.handoffs.size() == 1 && p.handoffs[0].host && !q.handoffs[0].host);
        }
        // the same before the Worker has the "want" field: the joiner still never makes the room (roles hold); the
        // host just sees no offer until it chooses Rematch itself
        CHECK(session(cp, cq, sid));
        {
            g_srv.rematch_want = false;
            Client p(cp), q(cq);
            p.flow.open_rematch_offer(sid, true);
            q.flow.open_rematch_offer(sid, false);
            pump(p), pump(q);
            press(q, In::Cross);
            advance({&p, &q}, 10000);
            CHECK(!q.flow.in_room() && p.flow.view().dialog_title == "The online match ended");
            press(p, In::Cross);
            advance({&p, &q}, 2500);
            CHECK(p.flow.room().you == 0 && q.flow.in_room() && q.flow.room().you == 1 && q.flow.room().id == p.flow.room().id);
            g_srv.rematch_want = true;
        }
        // the race of the pair run: the joiner's return game boots seconds before the host's (autopilot step 2 calls
        // open_rematch straight away): roles still hold
        CHECK(session(cp, cq, sid));
        {
            Client p(cp), q(cq);
            q.flow.open_rematch(sid, false);
            pump(q);
            advance({&q}, 3000);                                        // the host is still booting
            CHECK(!q.flow.in_room());
            p.flow.open_rematch(sid, true);
            pump(p);
            CHECK(p.flow.in_room() && p.flow.room().you == 0);
            // the rematch room: no code instruction, Ready is the players' own (tester walkthrough item 9)
            CHECK(p.flow.view().body == kRematchRoomAloneText && p.flow.view().status.find("Code") == std::string::npos);
            advance({&p, &q}, 2500);
            CHECK(q.flow.in_room() && q.flow.room().you == 1 && q.flow.room().id == p.flow.room().id);
            advance({&p, &q}, 10000);   // the host hears of the joiner with its next heartbeat
            CHECK(p.flow.view().body == kRematchRoomTwoText && q.flow.view().body == kRematchRoomTwoText &&
                  q.flow.view().status.find("Code") == std::string::npos);
            CHECK(!p.flow.room().slots[0].ready && !q.flow.room().slots[1].ready);   // nobody is Ready by itself
            press(q, In::Cross);
            press(p, In::Cross);
            advance({&p, &q}, 7000);
            CHECK(p.handoffs.size() == 1 && q.handoffs.size() == 1 && p.handoffs[0].host && !q.handoffs[0].host);   // same sides
        }
        // the waiting screen is no empty room page: title Rematch, the wait in the busy line, Circle stops waiting; then
        // nothing was asked (no room); after kRematchWaitMs it gives up in plain words
        CHECK(session(cp, cq, sid));
        {
            Client q(cq);
            q.flow.open_rematch(sid, false);
            pump(q);
            advance({&q}, 4000);
            FlowView qv = q.flow.view();
            CHECK(qv.title == "Rematch" && qv.rows.empty() && qv.help == "Circle: stop waiting." &&
                  qv.busy == "Waiting for the other player to accept the rematch...");
            press(q, In::Circle);
            CHECK(q.flow.screen() == Screen::Closed && !q.flow.in_room() && g_srv.stubs[sid].room.empty());
            Client q2(cq);
            q2.flow.open_rematch(sid, false);
            pump(q2);
            advance({&q2}, kRematchWaitMs - 2000);
            CHECK(!q2.flow.view().dialog);
            advance({&q2}, 3000);
            CHECK(!q2.flow.in_room() && q2.flow.view().dialog && q2.flow.view().dialog_title == "Rematch" &&
                  q2.flow.view().dialog_text.size() == 1 &&
                  q2.flow.view().dialog_text[0] == "The other player did not accept the rematch. You are back in the lobby.");
            CHECK(g_srv.stubs[sid].room.empty());
        }
        // the host declines ("Back to the lobby") while the joiner waits: the host stops asking at once, the joiner
        // never makes a room and ends with the plain words when its wait runs out
        CHECK(session(cp, cq, sid));
        {
            Client p(cp), q(cq);
            p.flow.open_rematch_offer(sid, true);
            q.flow.open_rematch_offer(sid, false);
            pump(p), pump(q);
            press(q, In::Cross);
            advance({&p, &q}, 5000);
            CHECK(p.flow.view().dialog_title == "Sabo wants a rematch");
            press(p, In::Right);
            press(p, In::Cross);
            CHECK(p.flow.screen() == Screen::Closed && p.closes == 1);
            const int hp = g_srv.peeks[cp.who.pid];
            advance({&p, &q}, kRematchWaitMs);
            CHECK(g_srv.peeks[cp.who.pid] == hp);   // the host asks nothing more
            CHECK(!q.flow.in_room() && g_srv.stubs[sid].room.empty() && q.flow.view().dialog &&
                  q.flow.view().dialog_text[0].find("did not accept the rematch") != std::string::npos);
        }
        // the host's "<joiner> wants a rematch" never flickers for the whole wait (the joiner's want is refreshed within
        // its 10 s lifetime, and one missed answer never hides it); once the joiner gives up, it goes away
        CHECK(session(cp, cq, sid));
        {
            Client p(cp), q(cq);
            p.flow.open_rematch_offer(sid, true);
            q.flow.open_rematch_offer(sid, false);
            pump(p), pump(q);
            press(q, In::Cross);
            advance({&p, &q}, 5000);
            int hidden = 0, steps = 0;
            while (!q.flow.view().dialog && steps < 1000) {
                advance({&p, &q}, 500);
                steps++;
                if (!q.flow.view().dialog && p.flow.view().dialog_title != "Sabo wants a rematch") hidden++;
                if (steps == 60) {   // one host peek that misses the offer: the hold keeps it up
                    g_srv.inject.push_back({200, "{\"offered\":false,\"name\":\"\",\"room_ready\":false}"});
                    for (int k = 0; k < 20 && !g_srv.inject.empty(); k++) {
                        advance({&p}, 500);
                        if (p.flow.view().dialog_title != "Sabo wants a rematch") hidden++;
                    }
                    CHECK(g_srv.inject.empty());
                }
            }
            CHECK(steps > 200 && hidden == 0);   // the whole wait (about 115 s of it)
            advance({&p}, 40000);
            CHECK(p.flow.view().dialog_title == "The online match ended" && p.flow.view().buttons[0].label == "Rematch");
            CHECK(!p.flow.in_room() && g_srv.stubs[sid].room.empty());
        }
        // the network goes away for a moment: the joiner keeps waiting; for longer: "Lost contact", honestly, and no room
        CHECK(session(cp, cq, sid));
        {
            Client q(cq);
            q.flow.open_rematch(sid, false);
            pump(q);
            advance({&q}, 3000);
            g_srv.down = true;
            advance({&q}, 2500);
            g_srv.down = false;
            advance({&q}, 4000);
            CHECK(!q.flow.view().dialog && q.flow.view().busy == "Waiting for the other player to accept the rematch...");
            g_srv.down = true;
            advance({&q}, 10000);
            g_srv.down = false;
            CHECK(!q.flow.in_room() && q.flow.view().dialog && q.flow.view().dialog_title == "Connection lost" &&
                  q.flow.view().dialog_text[0] == "Lost contact with the lobby server. You are in the lobby.");
            CHECK(g_srv.stubs[sid].room.empty());
        }
        // 429 with retry_after_s 10: no peek before the 10 s are up; then peeking goes on
        CHECK(session(cp, cq, sid));
        {
            Client q(cq);
            q.flow.open_rematch(sid, false);
            pump(q);
            advance({&q}, 1000);
            g_srv.inject.push_back(MockWorker::Server::err(429, "rate_limited", 10));
            for (int k = 0; k < 20 && !g_srv.inject.empty(); k++) advance({&q}, 500);
            CHECK(g_srv.inject.empty());
            const int calls = g_srv.calls;
            advance({&q}, 9000);
            CHECK(g_srv.calls == calls && !q.flow.view().dialog);
            advance({&q}, 1500);
            CHECK(g_srv.calls > calls && !q.flow.in_room());
        }
        // an answer it cannot read (a proxy's page) never makes the joiner ask: it peeks again and joins the host's room
        CHECK(session(cp, cq, sid));
        {
            Client p(cp), q(cq);
            q.flow.open_rematch(sid, false);
            pump(q);
            advance({&q}, 1000);
            g_srv.inject.push_back({200, "<html>Please wait</html>"});
            for (int k = 0; k < 20 && !g_srv.inject.empty(); k++) advance({&q}, 500);
            advance({&q}, 2000);
            CHECK(!q.flow.in_room() && !q.flow.view().dialog && g_srv.stubs[sid].room.empty());
            p.flow.open_rematch(sid, true);
            pump(p);
            advance({&p, &q}, 2500);
            CHECK(p.flow.room().you == 0 && q.flow.in_room() && q.flow.room().you == 1);
        }
        // the session's rematch time ran out (410): said at once, no ask
        CHECK(session(cp, cq, sid));
        {
            Client q(cq);
            q.flow.open_rematch(sid, false);
            pump(q);
            advance({&q}, 1000);
            g_srv.inject.push_back(MockWorker::Server::err(410, "expired"));
            for (int k = 0; k < 20 && !g_srv.inject.empty(); k++) advance({&q}, 500);
            CHECK(!q.flow.in_room() && q.flow.view().dialog &&
                  q.flow.view().dialog_text[0].find("not coming back") != std::string::npos && g_srv.stubs[sid].room.empty());
        }
        // the request budget: a whole wait peeks about 25 times (2 s, then 5 s, then 10 s), and the match-ended dialog
        // stops asking after kRematchOfferPeekMaxMs (the dialog stays)
        CHECK(session(cp, cq, sid));
        {
            Client p(cp), q(cq);
            const int q0 = g_srv.peeks[cq.who.pid];
            q.flow.open_rematch(sid, false);
            pump(q);
            advance({&q}, kRematchWaitMs + 1000);
            const int qn = g_srv.peeks[cq.who.pid] - q0;
            CHECK(qn >= 20 && qn <= 30);
            const int p0 = g_srv.peeks[cp.who.pid];
            p.flow.open_rematch_offer(sid, true);
            pump(p);
            advance({&p}, kRematchOfferPeekMaxMs);
            const int pn = g_srv.peeks[cp.who.pid] - p0;
            CHECK(pn >= 30 && pn <= 45);
            advance({&p}, 300000);
            CHECK(g_srv.peeks[cp.who.pid] - p0 == pn && p.flow.screen() == Screen::Rematch &&
                  p.flow.view().dialog_title == "The online match ended");
        }
        // an older Worker without the peek route: the joiner asks after the old 1.5 s head start for the host; a
        // joiner that ends up making the room says so in the log
        CHECK(session(cp, cq, sid));
        {
            g_srv.rematch_peek = false;
            Client q(cq);
            q.flow.open_rematch(sid, false);
            pump(q);
            advance({&q}, 1000);
            CHECK(!q.flow.in_room());
            advance({&q}, 1500);
            CHECK(q.flow.in_room() && q.flow.room().you == 0);
            bool flipped = false;
            for (const auto& l : q.logs) flipped = flipped || l.find("rematch_role_flipped") != std::string::npos;
            CHECK(flipped);
            g_srv.rematch_peek = true;
        }
        // Back to the lobby closes; an older Worker (no peek route) still offers Rematch, quietly
        CHECK(session(cp, cq, sid));
        {
            g_srv.rematch_peek = false;
            Client p(cp);
            p.flow.open_rematch_offer(sid, true);
            pump(p);
            advance({&p}, 10000);
            CHECK(p.flow.screen() == Screen::Rematch && p.flow.view().dialog_title == "The online match ended");
            press(p, In::Right);
            press(p, In::Cross);
            CHECK(p.flow.screen() == Screen::Closed && p.closes == 1);
            g_srv.rematch_peek = true;
        }
    }

    // ---- mode mismatch (owner 2026-12-04: Base and Enhanced never play each other): caught in the lobby, before any relaunch
    {
        Client h(cfg("abab0000abab0000abab0000abab0000", "Robin")), j(cfg("cdcd0000cdcd0000cdcd0000cdcd0000", "Usopp", Mode::Base));
        h.flow.open(Entry::CreateRoom);
        pump(h);
        press(h, In::Cross);   // Enhanced host: anyone can join
        CHECK(h.flow.in_room() && h.flow.room().mode == Mode::Enhanced);
        const std::string code = h.flow.room().code;
        // Base joiner + Enhanced host, by code: refused right there, both modes named
        g_srv.room_mode_in_errors = true;
        j.flow.open(Entry::JoinCode);
        pump(j);
        type_code(j, code);
        press(j, In::Cross);
        CHECK(j.flow.view().dialog && j.flow.view().dialog_title == "Can't join" &&
              j.flow.view().dialog_text[0] == "This room is set to Enhanced mode and you are on Base. Both players need the same "
                                              "mode: change Mode in the launcher.");
        CHECK(!j.flow.in_room() && j.handoffs.empty() && j.flow.screen() == Screen::JoinCode);
        bool logged = false;
        for (const auto& l : j.logs) logged = logged || (l.find("incompatible") != std::string::npos && l.find("Usopp") == std::string::npos);
        CHECK(logged);
        g_srv.room_mode_in_errors = false;
        press(j, In::Cross);
        // a Worker that lets it through anyway: the joiner leaves at once, no hand-off, the host stays alone
        g_srv.lax_mode = true;
        press(j, In::Options);
        CHECK(j.flow.view().dialog && j.flow.view().dialog_text[0].find("set to Enhanced mode and you are on Base") != std::string::npos);
        CHECK(!j.flow.in_room() && j.handoffs.empty() && j.flow.screen() == Screen::JoinCode);
        advance({&h, &j}, 10000);
        CHECK(h.flow.room().players() == 1 && h.handoffs.empty());
        // Quick Match / the room list: Base cannot open them; an Enhanced list never shows another mode's room
        Client k(cfg("efef0000efef0000efef0000efef0000", "Brook", Mode::Base));
        k.flow.open(Entry::RoomList);
        pump(k);
        CHECK(k.flow.screen() == Screen::Closed);
        Client l(cfg("3434000034340000343400003434bbbb", "Jinbe"));
        l.flow.open(Entry::RoomList);
        pump(l);
        for (const auto& row : l.flow.view().rows) CHECK(row.value.find("Base") == std::string::npos);
        g_srv.lax_mode = false;
        // BRANCH_REVIEW 7: a room without "build" is kept (mode alone); another build or mode is dropped
        Client nb(cfg("5a5a00005a5a00005a5a00005a5acccc", "Shanks"));
        g_srv.inject.push_back({200, R"({"rooms":[)"
                                     R"({"id":"r1","name":"NoBuild","mode":"enhanced","privacy":"open","state":"open","slots":[{"name":"X"},null]},)"
                                     R"({"id":"r2","name":"OtherBuild","mode":"enhanced","build":"b9","privacy":"open","state":"open","slots":[{"name":"Y"},null]},)"
                                     R"({"id":"r3","name":"BaseRoom","mode":"base","build":"b1","privacy":"open","state":"open","slots":[{"name":"Z"},null]},)"
                                     R"({"id":"r4","name":"SameBuild","mode":"enhanced","build":"b1","privacy":"open","state":"open","slots":[{"name":"W"},null]}]})"});
        nb.flow.open(Entry::RoomList);
        pump(nb);
        const FlowView nv = nb.flow.view();
        CHECK(nv.rows.size() == 2 && nv.rows[0].label == "NoBuild" && nv.rows[1].label == "SameBuild");
        g_srv.inject.clear();
    }

    // ---- room ping: each member's round trip to the meeting server, summed, "about" (client half; the Worker field) ----
    {
        CHECK(rtt_median({}) == -1);
        CHECK(rtt_median({40}) == 40);
        CHECK(rtt_median({50, 10, 30}) == 30);
        CHECK(rtt_median({10, 31}) == 21);
        CHECK(rtt_median({30, 900, 32}) == 32);   // one slow answer does not move it
        Room r;
        r.slots[0].present = r.slots[1].present = true;
        CHECK(room_ping_about(r) == -1);          // nobody reported
        r.slots[0].rtt_ms = 30;
        CHECK(room_ping_about(r) == -1);          // one value only: nothing shown
        r.slots[1].rtt_ms = 50;
        CHECK(room_ping_about(r) == 80);
        r.slots[1].present = false;
        CHECK(room_ping_about(r) == -1);          // alone in the room
        CHECK(room_ping_text(80) == "Ping about 80 ms.");
        CHECK(room_ping_text(4000) == "Ping about 999 ms.");

        // Requests answered later than sent: the flow measures the wait (the glue ticks before it hands answers in).
        const auto delayed_round = [](Client& c, int64_t delay, std::vector<std::string>* bodies) {
            std::vector<Out> held;
            for (int guard = 0; guard < 100 && held.empty(); guard++) {
                g_now += 500;
                c.flow.tick(g_now);
                for (auto& o : c.flow.take()) if (o.kind == OutKind::Http) held.push_back(o);
            }
            for (int64_t w = 0; w < delay; w += 500) {
                g_now += 500;
                c.flow.tick(g_now);
                for (auto& o : c.flow.take()) if (o.kind == OutKind::Http) held.push_back(o);
            }
            for (auto& o : held) {
                if (bodies) bodies->push_back(o.req.body);
                g_srv.now_ms = g_now;
                const auto a = g_srv.handle(o.req.method, o.req.path, o.req.body);
                c.flow.reply(o.id, a.first, a.second);
            }
            pump(c);
        };

        // joins the listed room named `name` (earlier tests' rooms may still be listed)
        const auto join_named = [](Client& c, const std::string& name) {
            c.flow.open(Entry::RoomList);
            pump(c);
            for (int guard = 0; guard < 20; guard++) {
                const FlowView v = c.flow.view();
                bool on = false, any = false;
                for (const auto& row : v.rows) if (row.label == name) { any = true; on = row.focused; }
                if (!any || on) break;
                press(c, In::Down);
            }
            press(c, In::Cross);
        };

        // a Worker with the field
        g_srv.room_rtt = true;
        Client a(cfg("aaaa7777aaaa7777aaaa7777aaaa7777", "Luffy")), b(cfg("bbbb7777bbbb7777bbbb7777bbbb7777", "Naruto"));
        g_now += 500;
        a.flow.tick(g_now);
        b.flow.tick(g_now);
        a.flow.open(Entry::CreateRoom);
        pump(a);
        press(a, In::Cross);
        CHECK(a.flow.screen() == Screen::Room && a.flow.own_rtt() == 0);   // the mock answers at once
        join_named(b, "Luffy's room");
        CHECK(b.flow.room().players() == 2);
        CHECK(b.flow.view().body.find("Ping about") == std::string::npos);   // nobody has reported yet
        advance({&a, &b}, 25000);
        CHECK(a.flow.room().slots[0].rtt_ms == 0 && a.flow.room().slots[1].rtt_ms == 0);
        CHECK(a.flow.view().body.find("Ping about 0 ms.") != std::string::npos);
        CHECK(b.flow.view().body.find("Ping about 0 ms.") != std::string::npos);
        CHECK(a.flow.view().body.find("Both players") == 0);

        // A's answers now take 1.5 s: after two of them the median is 1500 and A reports it; B sees the sum
        delayed_round(a, 1500, nullptr);
        delayed_round(a, 1500, nullptr);
        CHECK(a.flow.own_rtt() == 1500);
        std::vector<std::string> sent;
        delayed_round(a, 1500, &sent);
        bool carried = false;
        for (const auto& s : sent) carried = carried || s.find("\"rtt_ms\":1500") != std::string::npos;
        CHECK(carried);
        advance({&b}, 25000);
        CHECK(b.flow.room().slots[0].rtt_ms == 1500);
        CHECK(b.flow.view().body.find("Ping about 999 ms.") != std::string::npos);   // 1500 + 0, shown capped
        // ready carries it too
        press(b, In::Cross);
        CHECK(b.flow.room().slots[1].ready);

        // an older Worker (no field): rtt_ms is still sent (ignored there) and no ping is shown
        g_srv.room_rtt = false;
        Client c(cfg("cccc7777cccc7777cccc7777cccc7777", "Goku")), d(cfg("dddd7777dddd7777dddd7777dddd7777", "Ichigo"));
        c.flow.tick(g_now);
        d.flow.tick(g_now);
        c.flow.open(Entry::CreateRoom);
        pump(c);
        press(c, In::Cross);
        CHECK(c.flow.own_rtt() == 0);
        join_named(d, "Goku's room");
        CHECK(d.flow.room().players() == 2);
        std::vector<std::string> sent2;
        delayed_round(c, 0, &sent2);
        bool has_field = false;
        for (const auto& s : sent2) has_field = has_field || s.find("\"rtt_ms\":") != std::string::npos;
        CHECK(has_field);
        advance({&c, &d}, 25000);
        CHECK(c.flow.room().slots[0].rtt_ms == -1 && c.flow.room().slots[1].rtt_ms == -1);
        CHECK(c.flow.view().body.find("Ping") == std::string::npos);
        CHECK(d.flow.view().body.find("Ping") == std::string::npos);
        press(a, In::Circle);
        press(c, In::Circle);
    }

    std::printf("lobby_flow_test: %d checks, %d failed\n", checks, fails);
    return fails || checks == 0 ? 1 : 0;
}
