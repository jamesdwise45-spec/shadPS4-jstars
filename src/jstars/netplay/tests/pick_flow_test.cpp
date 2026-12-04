// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// pick_flow_test.cpp -- host test of src/jstars/netplay/pick_flow.h, the after-match flow around Select character: the switch handshake,
// the freeze owner, the group choice (random loss / reordering / duplication), the 2-player path, routing and spoofed senders, the host's
// start vs a late lock, the member map and team bytes (own pad -> own fighter in every room-teams layout), picker texts, leave / silence /
// idle / lost, and 2..4 player runs of several post-games through the 3-4 player glue (menu4.h). No game, no GPU.
#include "../pick_flow.h"
#include "../ownership.h"     // the fighter map of the coming session (own pad -> own fighter in every team layout)
#include "../menu4.h"    // the 3-4 player glue (menu_seats, the leave rule)
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <random>
#include <string>
#include <vector>

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
using namespace JStars::Netplay;
using namespace JStars::Netplay::PickFlow;

// ---- 1. the group message ----
static void test_group_wire()
{
    for (int pk = 0; pk < 4; pk++)
        for (int pl = 0; pl < 4; pl++) {
            GroupMsg m; m.session = 0xA1B2C3D4u; m.seq = 0x1234; m.rev = 0xBEEF; m.pick = (PostgameRule::Choice)pk; m.player = (uint8_t)pl; m.saw = (uint8_t)(0xF >> pl);
            uint8_t b[kGroupMsgLen]; group_encode(m, b);
            GroupMsg d; CHECK(group_decode(b, kGroupMsgLen, &d));
            CHECK(d.seq == m.seq && d.rev == m.rev && d.pick == m.pick && d.player == m.player && d.saw == m.saw);
            for (size_t n = 0; n < kGroupMsgLen; n++) CHECK(!group_decode(b, n, &d));
            for (size_t i = 0; i < kGroupMsgLen; i++)
                for (int bit = 0; bit < 8; bit++) { uint8_t c[kGroupMsgLen]; std::memcpy(c, b, kGroupMsgLen); c[i] ^= (uint8_t)(1 << bit); CHECK(!group_decode(c, kGroupMsgLen, &d)); }
        }
    std::mt19937 r(9); int passed = 0; GroupMsg d;
    for (int i = 0; i < 20000; i++) { uint8_t g[kGroupMsgLen]; for (auto& x : g) x = (uint8_t)r(); if (group_decode(g, kGroupMsgLen, &d)) passed++; }
    CHECK(passed == 0);
    // the 2-player message never decodes as a group one and the other way round (lengths differ)
    PostgameRule::Msg two; uint8_t t[PostgameRule::kMsgLen]; PostgameRule::encode(two, t);
    CHECK(!group_decode(t, PostgameRule::kMsgLen, &d));
    GroupMsg g; g.session = 9; uint8_t gb[kGroupMsgLen]; group_encode(g, gb); PostgameRule::Msg tm; CHECK(!PostgameRule::decode(gb, kGroupMsgLen, &tm));
    GroupMsg z; uint8_t zb[kGroupMsgLen]; group_encode(z, zb); CHECK(!group_decode(zb, kGroupMsgLen, &d));   // session tag 0
}

// ---- 2. group states (3 players) ----
static const uint32_t kS = 0x5151u;   // the link's session tag
static void deliver(GroupAgreement& from, GroupAgreement& to, uint64_t now) { GroupMsg m; if (from.take(now, &m)) to.receive(m, now); }
static void test_group_states()
{
    GroupAgreement a, b, c;
    CHECK(!a.start(kS, 1, 0, 5, 0) && !a.start(kS, 1, 3, 3, 0));
    CHECK(a.start(kS, 4, 0, 3, 0) && b.start(kS, 4, 1, 3, 0) && c.start(kS, 4, 2, 3, 0));
    CHECK(a.pick(PostgameRule::REMATCH, 10) && !a.pick(PostgameRule::CHARSELECT, 11) && a.pick(PostgameRule::REMATCH, 12));   // final at once
    CHECK(b.pick(PostgameRule::REMATCH, 10) && c.pick(PostgameRule::CHARSELECT, 10));
    for (uint64_t t = 20; t < 3000; t += 50) {
        GroupAgreement* p[3] = { &a, &b, &c };
        for (int i = 0; i < 3; i++) for (int j = 0; j < 3; j++) if (i != j) { GroupMsg m = p[i]->current(); p[j]->receive(m, t); }
    }
    CHECK(a.outcome() == PostgameRule::O_CHARSELECT && b.outcome() == PostgameRule::O_CHARSELECT && c.outcome() == PostgameRule::O_CHARSELECT);
    // a LEAVE decides at once for whoever hears it
    CHECK(a.start(kS, 5, 0, 3, 0) && b.start(kS, 5, 1, 3, 0) && c.start(kS, 5, 2, 3, 0));
    CHECK(b.pick(PostgameRule::LEAVE, 5) && b.outcome() == PostgameRule::O_LEAVE && b.reason() == PostgameRule::R_SELF);
    deliver(b, a, 6); CHECK(a.outcome() == PostgameRule::O_LEAVE && a.reason() == PostgameRule::R_PEER_LEFT);
    CHECK(std::strcmp(GroupAgreement::outcome_text(a.outcome(), a.reason()), "A player left: back to the room") == 0);
    // silence of one player
    PostgameRule::Config cf; cf.idle_ms = 60000;
    CHECK(a.start(kS, 6, 0, 3, 0, cf) && c.start(kS, 6, 2, 3, 0, cf));
    for (uint64_t t = 0; t < 7900; t += 100) { a.receive(c.current(), t); a.tick(t); }
    CHECK(a.outcome() == PostgameRule::PENDING);
    a.tick(8000); CHECK(a.outcome() == PostgameRule::O_LEAVE && a.reason() == PostgameRule::R_LINK_LOST);
    // idle: no choice in time
    cf.idle_ms = 10000;
    CHECK(a.start(kS, 7, 0, 3, 0, cf) && b.start(kS, 7, 1, 3, 0, cf) && c.start(kS, 7, 2, 3, 0, cf));
    for (uint64_t t = 0; t < 10000; t += 100) { a.receive(b.current(), t); a.receive(c.current(), t); a.tick(t); }
    CHECK(a.outcome() == PostgameRule::PENDING && a.view(0, 9000).seconds_left == 1);
    a.receive(b.current(), 10000); a.receive(c.current(), 10000); a.tick(10000);
    CHECK(a.outcome() == PostgameRule::O_LEAVE && a.reason() == PostgameRule::R_IDLE && a.mine() == PostgameRule::LEAVE);
    // a message of the next post-game is kept aside and taken at its start
    GroupAgreement x, y;
    CHECK(x.start(kS, 8, 0, 3, 0) && y.start(kS, 9, 1, 3, 0) && y.pick(PostgameRule::REMATCH, 1));
    GroupMsg early = y.current(); CHECK(!x.receive(early, 2));
    CHECK(x.start(kS, 9, 0, 3, 3) && x.choice_of(1) == PostgameRule::REMATCH);
    CHECK(x.view(0, 3).peer_line == "1 of 2 other players have chosen");
    // a message of another link (session tag) never counts, kept aside or not
    GroupAgreement o; CHECK(o.start(kS + 1, 9, 2, 3, 0) && o.pick(PostgameRule::CHARSELECT, 1));
    CHECK(!x.receive(o.current(), 4) && x.choice_of(2) == PostgameRule::NONE);
    CHECK(x.start(kS, 10, 0, 3, 5) && x.choice_of(2) == PostgameRule::NONE);
}

// random reordered / lost / duplicated traffic between n group agreements: everyone who decides decides the same
static bool group_random(uint32_t seed, int n)
{
    std::mt19937 r(seed);
    GroupAgreement g[4];
    PostgameRule::Config cf; cf.idle_ms = 3600000;
    for (int i = 0; i < n; i++) g[i].start(kS, 3, i, n, 0, cf);
    PostgameRule::Choice want[4]; uint64_t at[4];
    for (int i = 0; i < n; i++) { want[i] = r() % 3 == 0 ? PostgameRule::CHARSELECT : PostgameRule::REMATCH; at[i] = r() % 2000; }
    struct Pkt { uint64_t t; int to; GroupMsg m; };
    std::vector<Pkt> q;
    for (uint64_t t = 0; t < 30000; t += 10) {
        for (int i = 0; i < n; i++) if (t >= at[i] && g[i].mine() == PostgameRule::NONE) g[i].pick(want[i], t);
        for (int i = 0; i < n; i++) { g[i].tick(t); GroupMsg m; if (g[i].take(t, &m)) for (int j = 0; j < n; j++) if (j != i) { if (r() % 4 == 0) continue; q.push_back({ t + r() % 300, j, m }); if (r() % 6 == 0) q.push_back({ t + r() % 600, j, m }); } }
        std::vector<Pkt> rest;
        for (const Pkt& p : q) { if (p.t <= t) g[p.to].receive(p.m, t); else rest.push_back(p); }
        q.swap(rest);
        bool all = true; for (int i = 0; i < n; i++) if (g[i].outcome() == PostgameRule::PENDING) all = false;
        if (all) break;
    }
    PostgameRule::Outcome exp = PostgameRule::O_REMATCH; for (int i = 0; i < n; i++) if (want[i] == PostgameRule::CHARSELECT) exp = PostgameRule::O_CHARSELECT;
    for (int i = 0; i < n; i++) if (g[i].outcome() != exp) return false;
    return true;
}

// ---- 3. Postgame with 2 players is PostgameRule::Agreement ----
static void test_postgame_two()
{
    Postgame a, b; a.configure(0, 2); b.configure(1, 2);
    CHECK(a.start(2, 0) && b.start(2, 0));
    CHECK(a.pick(PostgameRule::REMATCH, 1) && b.pick(PostgameRule::REMATCH, 1));
    uint8_t buf[Postgame::kMaxMsg];
    for (uint64_t t = 2; t < 2000; t += 100) {
        size_t n = a.take(t, buf); if (n) { CHECK(n == PostgameRule::kMsgLen); b.receive_bytes(buf, n, t); }
        n = b.take(t, buf); if (n) a.receive_bytes(buf, n, t);
    }
    CHECK(a.outcome() == PostgameRule::O_REMATCH && b.outcome() == PostgameRule::O_REMATCH);
    CHECK(std::string(a.outcome_text()) == "Rematch: same characters and stage");
}

// ---- 4. the flow of N PCs ----
struct Net {
    struct Pkt { uint64_t t; int to, from; std::vector<uint8_t> d; };
    std::vector<Pkt> q; std::mt19937 r; int loss = 5, dup = 8; uint32_t maxd = 200;
    explicit Net(uint32_t s) : r(s) {}
    void send(int from, int n, const uint8_t* b, size_t len, uint64_t t)
    {
        for (int j = 0; j < n; j++) {
            if (j == from || (loss && r() % (uint32_t)loss == 0)) continue;
            q.push_back({ t + r() % maxd, j, from, std::vector<uint8_t>(b, b + len) });
            if (dup && r() % (uint32_t)dup == 0) q.push_back({ t + r() % (2 * maxd), j, from, std::vector<uint8_t>(b, b + len) });
        }
    }
    template <class F> void deliver(uint64_t t, F&& f)
    {
        std::vector<Pkt> rest, now;
        for (Pkt& p : q) (p.t <= t ? now : rest).push_back(std::move(p));
        q.swap(rest);
        std::shuffle(now.begin(), now.end(), r);
        for (const Pkt& p : now) f(p.to, p.from, p.d.data(), p.d.size());
    }
};

// A room image as the host's broadcast leaves it on every PC: players' records at their battle slots (member ids), COMs elsewhere.
// teams: record r's team byte (nullptr = 0, 0, 1, 1).
static void make_room(uint8_t img[PickRule::kRoomSize], int n, const uint8_t* slots, const uint16_t* members, uint32_t seed, const uint8_t* teams = nullptr)
{
    std::mt19937 r(seed);
    for (uint32_t i = 0; i < PickRule::kRoomSize; i++) img[i] = (uint8_t)r();
    PickRule::put_be32(img + PickRule::kOffTeamSupport0, 0xC9); PickRule::put_be32(img + PickRule::kOffTeamSupport1, 0xCA);
    for (int i = 0; i < 4; i++) img[PickRule::kOffSlotTeam + i] = 2;
    int t[4] = { 0, 0, 1, 1 };
    if (teams) for (int i = 0; i < 4; i++) t[i] = teams[i];
    for (int rcd = 0; rcd < 4; rcd++) {
        uint8_t* p = img + PickRule::kOffRecords + PickRule::kRecSize * rcd;
        PickRule::put_be16(p + PickRule::kRecMember, 0); p[PickRule::kRecCom] = 1; p[PickRule::kRecTeam] = (uint8_t)t[rcd];
        PickRule::put_be16(p + PickRule::kRecFighter, (uint16_t)(0x10 + rcd)); PickRule::put_be16(p + PickRule::kRecSupport, (uint16_t)(t[rcd] == 1 ? 0xCA : 0xC9));
    }
    for (int i = 0; i < n; i++) {
        uint8_t* p = img + PickRule::kOffRecords + PickRule::kRecSize * slots[i];
        PickRule::put_be16(p + PickRule::kRecMember, members[i]); p[PickRule::kRecCom] = 0;
    }
}

struct Pc { Flow f; bool chose = false, over = false; uint64_t over_at = 0, choose_at = 0, pick_at = 0, room_at = 0; PostgameRule::Choice want = PostgameRule::NONE; PickRule::Pick pick; Act last = Act::None; bool ready = false; };

// One post-game on N PCs. force: every PC's choice (NONE = random). Returns false on a failed check (printed by the caller).
static bool flow_round(std::mt19937& r, Net& net, Pc* pc, int n, uint16_t seq, PostgameRule::Choice force, const uint8_t* slots, const uint16_t* members, uint64_t* clock, bool* had_pair, bool verbose)
{
    uint64_t t = *clock;
    for (int i = 0; i < n; i++) {
        Pc& p = pc[i]; p.chose = false; p.over = false; p.over_at = t + r() % 500; p.ready = false; p.last = Act::None;
        p.want = force != PostgameRule::NONE ? force : (r() % 3 == 0 ? PostgameRule::CHARSELECT : PostgameRule::REMATCH);
        p.choose_at = p.over_at + 100 + r() % 3000; p.pick_at = 0; p.room_at = 0;
        p.pick.fighter = (uint16_t)(r() % 3 == 0 ? PickRule::kRandom : 0x20 + r() % 40); p.pick.support = (uint16_t)(r() % 2 ? PickRule::kRandom : 0xC8 + r() % 14);
        p.pick.mode = r() % 2 ? PickRule::TOGETHER : PickRule::VERSUS;
    }
    bool any_cs = false; for (int i = 0; i < n; i++) any_cs |= pc[i].want == PostgameRule::CHARSELECT;
    const Act expect = any_cs ? Act::CharSelect : Act::Rematch;
    bool started = false; PairOut at_start[4]; bool have[4] = {};
    for (int step = 0; step < 6000 && !started; step++, t += 10) {
        net.deliver(t, [&](int to, int from, const uint8_t* d, size_t len) { if (!pc[to].f.route(from, d, len, t)) { std::printf("FAIL: a tagged message was not routed\n"); fails++; } });
        if (t % 100 == 0) for (int i = 0; i < n; i++) pc[i].f.pump(t, [&](const uint8_t* b, size_t len) { net.send(i, n, b, len, t); });
        for (int i = 0; i < n; i++) {
            Pc& p = pc[i];
            if (!p.over) {   // the PCs end the match at different times; the switch handshake agreed before the first match (flow_random)
                if (t < p.over_at) continue;
                p.over = true;
                if (!p.f.match_end(seq, t)) { std::printf("FAIL: PC %d declined match %u (why %d)\n", i, seq, p.f.decline_why()); return false; }
            }
            if (!p.chose && t >= p.choose_at) { p.chose = true; if (!p.f.choose(p.want, t)) { std::printf("FAIL: choose refused\n"); return false; } }
            if (!p.f.hold() && p.last == Act::None && p.f.postgame().outcome() == PostgameRule::PENDING) { std::printf("FAIL: no hold while the prompt is open\n"); return false; }
            const Act a = p.f.poll(t);
            if (a == Act::Rematch || a == Act::CharSelect) {
                if (a != expect) { std::printf("FAIL: PC %d act %s, expected %s\n", i, act_name(a), act_name(expect)); return false; }
                p.last = a; p.room_at = t + 200 + r() % 4000; if (a == Act::CharSelect) p.pick_at = t + 300 + r() % 5000;
                if (!p.f.hold()) { std::printf("FAIL: no hold during the pick round\n"); return false; }
            } else if (a == Act::Ready) p.ready = true;
            else if (a != Act::None) { std::printf("FAIL: PC %d act %s\n", i, act_name(a)); return false; }
            if (p.room_at && t >= p.room_at) { p.f.in_room(true); p.room_at = 0; }
            if (p.pick_at && t >= p.pick_at) { if (!p.f.submit(p.pick, true)) { std::printf("FAIL: submit refused\n"); return false; } p.pick_at = 0; }
        }
        if (pc[0].f.start_ok()) {   // the host presses "Go to battle": from here every PC must already have committed the round
            started = true;
            for (int i = 0; i < n; i++) if (pc[i].f.round().state() != PickRule::READY) { std::printf("FAIL: the host may start while PC %d is not READY\n", i); return false; }
            for (int i = 0; i < n; i++) have[i] = pc[i].f.pair(&at_start[i]);
        }
    }
    *clock = t;
    if (!started) { std::printf("FAIL: the host never got to start (n=%d)\n", n); return false; }
    const bool want_pair = expect == Act::CharSelect || *had_pair;
    for (int i = 0; i < n; i++) if (have[i] != want_pair) { std::printf("FAIL: PC %d pair %d, expected %d\n", i, (int)have[i], (int)want_pair); return false; }
    if (want_pair) {
        // the room's teams as the players chose them: a random 2 + 2 (3 in 4), else random bytes 0..2 (not valid)
        uint8_t teams[4] = { 0, 0, 1, 1 };
        if (r() % 4) std::shuffle(teams, teams + 4, r); else for (uint8_t& x : teams) x = (uint8_t)(r() % 3);
        uint8_t base[PickRule::kRoomSize]; make_room(base, n, slots, members, (uint32_t)r(), teams);
        const bool valid = PickRule::room_teams_valid(PickRule::roster_read(base));
        uint8_t out[4][PickRule::kRoomSize];
        for (int i = 0; i < n; i++) {
            std::memcpy(out[i], base, sizeof base);
            MemberMap how; const PickRule::Result res = apply_pair(out[i], at_start[i], nullptr, &how);
            if (res != PickRule::Result::Ok || how != MemberMap::Slot) { std::printf("FAIL: apply %s %s\n", PickRule::result_text(res), member_map_text(how)); return false; }
        }
        for (int i = 1; i < n; i++) {   // every byte is the same everywhere (the own pick block R+0x08 / +0x0C is not written)
            for (uint32_t b = 0; b < PickRule::kRoomSize; b++) {
                if (out[i][b] != out[0][b]) { std::printf("FAIL: PC %d roster byte %03X differs\n", i, b); return false; }
            }
        }
        for (int i = 0; i < n; i++) {   // each PC's own record carries its own pick (unless Random)
            const PickRule::Pick pk = at_start[i].pick[i];
            const uint8_t* rec = out[i] + PickRule::kOffRecords + PickRule::kRecSize * slots[i];
            if (pk.fighter != PickRule::kRandom && PickRule::be16(rec + PickRule::kRecFighter) != pk.fighter) { std::printf("FAIL: PC %d fighter\n", i); return false; }
            if (std::memcmp(out[i] + PickRule::kOffSelfFighter, base + PickRule::kOffSelfFighter, 8)) { std::printf("FAIL: PC %d own pick block written\n", i); return false; }
            // the host's pick decides: Together, else ROOM when the host's room-teams bit is on, else Versus (the joiners' bits never count)
            const PickRule::TeamMode want = pc[0].pick.mode == PickRule::TOGETHER ? PickRule::TOGETHER : pc[0].f.room_teams() ? PickRule::ROOM : PickRule::VERSUS;
            if (at_start[i].mode() != want && expect == Act::CharSelect) { std::printf("FAIL: mode is not the host's\n"); return false; }
            if (at_start[i].mode() != at_start[0].mode()) { std::printf("FAIL: PC %d mode differs\n", i); return false; }
        }
        // the layout: a valid 2 + 2 of the room stands as it is in ROOM; the fight is always 2 + 2; own pad -> own fighter on every PC
        int c[2] = { 0, 0 };
        for (int k = 0; k < 4; k++) { const uint8_t tk = out[0][PickRule::kOffRecords + PickRule::kRecSize * k + PickRule::kRecTeam]; if (tk > 1) { std::printf("FAIL: team byte %u\n", tk); return false; } c[tk]++; }
        if (c[0] != 2 || c[1] != 2) { std::printf("FAIL: not 2 + 2 after the write\n"); return false; }
        if (at_start[0].mode() == PickRule::ROOM && valid)
            for (int k = 0; k < 4; k++) if (out[0][PickRule::kOffRecords + PickRule::kRecSize * k + PickRule::kRecTeam] != teams[k]) { std::printf("FAIL: the room's teams were changed\n"); return false; }
        const uint32_t seats = Ownership::slot_seats(slots, n);
        for (int i = 0; i < n; i++) {
            const Ownership::Map m = Ownership::predict_map(out[i], seats);
            if (!Ownership::own_ok(m, slots[i])) { std::printf("FAIL: PC %d pad does not drive its own fighter (%s)\n", i, FighterMap::map_err_text(m.err)); return false; }
        }
        *had_pair = true;
    }
    // the fight runs everywhere: the round stops, the pair stays for the next Fight again
    for (int i = 0; i < n; i++) { pc[i].f.fight_running(); PairOut p; if (pc[i].f.pair(&p) != *had_pair || pc[i].f.hold()) { std::printf("FAIL: after the fight starts\n"); return false; } }
    if (verbose) std::printf("  n=%d seq %u %s\n", n, seq, act_name(expect));
    return true;
}

static bool flow_random(uint32_t seed, int n)
{
    std::mt19937 r(seed);
    Net net(seed * 31u + 7u);
    Pc pc[4];
    uint8_t slots[4] = { 0, 1, 2, 3 };
    std::shuffle(slots, slots + 4, r);
    if (n == 2 && seed % 2) { slots[0] = 0; slots[1] = 1; }   // the 2-player plan: host slot 0, joiner slot 1
    uint16_t members[4]; for (int i = 0; i < 4; i++) members[i] = (uint16_t)(1 + i + (r() % 3) * 4);
    const uint64_t sid = ((uint64_t)r() << 32) | r();
    PostgameRule::Config pcf; pcf.idle_ms = 3600000; PickRule::Config kcf; kcf.idle_ms = 600000;
    for (int i = 0; i < n; i++) { if (!pc[i].f.open(sid, i, n, slots)) return false; pc[i].f.set_config(pcf, kcf); pc[i].f.set_room_teams(r() % 4 != 0); }   // mixed bits
    uint64_t t = 1000; bool had_pair = false;
    {   // the first match runs (here 30 s) while the switch handshake agrees over the same lossy link
        uint64_t t0 = 0;
        for (; t0 < 30000; t0 += 10) {
            net.deliver(t0, [&](int to, int from, const uint8_t* d, size_t len) { pc[to].f.route(from, d, len, t0); });
            if (t0 % 100 == 0) for (int i = 0; i < n; i++) pc[i].f.pump(t0, [&](const uint8_t* b, size_t len) { net.send(i, n, b, len, t0); });
        }
        for (int i = 0; i < n; i++) if (!pc[i].f.agreed()) { std::printf("FAIL: PC %d of %d not agreed after 30 s\n", i, n); return false; }
        t = t0;
    }
    // match 1 ends: Fight again without an earlier pick (the native roster stands), then random rounds, then a forced Select character and two Fight agains
    if (!flow_round(r, net, pc, n, 1, PostgameRule::REMATCH, slots, members, &t, &had_pair, false)) return false;
    for (uint16_t s = 2; s < 5; s++) if (!flow_round(r, net, pc, n, s, PostgameRule::NONE, slots, members, &t, &had_pair, false)) return false;
    if (!flow_round(r, net, pc, n, 5, PostgameRule::CHARSELECT, slots, members, &t, &had_pair, false)) return false;
    PairOut before; pc[0].f.pair(&before);
    for (uint16_t s = 6; s < 8; s++) if (!flow_round(r, net, pc, n, s, PostgameRule::REMATCH, slots, members, &t, &had_pair, false)) return false;
    PairOut after; pc[0].f.pair(&after);
    for (int i = 0; i < n; i++) if (before.pick[i].fighter != after.pick[i].fighter || before.pick[i].support != after.pick[i].support) { std::printf("FAIL: Fight again changed a pick\n"); return false; }
    // a Fight again never carries an explicit Versus / Together on: the room's teams (Versus without room teams)
    if (after.mode() != (pc[0].f.room_teams() ? PickRule::ROOM : PickRule::VERSUS)) { std::printf("FAIL: Fight again kept a team choice\n"); return false; }
    return true;
}

static void test_flow_leave()
{
    for (int n = 2; n <= 4; n++) {
        Flow f[4]; uint8_t slots[4] = { 0, 1, 2, 3 };
        for (int i = 0; i < n; i++) CHECK(f[i].open(77, i, n, slots));
        for (int i = 0; i < n; i++) f[i].match_over(3, 0);
        CHECK(f[1].choose(PostgameRule::LEAVE, 10));
        Act seen[4] = {};
        for (uint64_t t = 10; t < 3000; t += 10) {
            for (int i = 0; i < n; i++) {
                f[i].pump(t, [&](const uint8_t* b, size_t len) { for (int j = 0; j < n; j++) if (j != i) f[j].route(i, b, len, t); });
                const Act a = f[i].poll(t); if (a != Act::None) seen[i] = a;
            }
        }
        CHECK(seen[1] == Act::LeaveGiveUp);
        for (int i = 0; i < n; i++) if (i != 1) { CHECK(seen[i] == Act::LeaveClose); CHECK(!f[i].hold()); }
    }
    // the link goes silent during the prompt: LeaveClose (no give-up); idle: LeaveGiveUp
    Flow a, b; uint8_t slots[2] = { 0, 1 };
    PostgameRule::Config pc; pc.idle_ms = 20000; PickRule::Config kc;
    CHECK(a.open(5, 0, 2, slots) && b.open(5, 1, 2, slots)); a.set_config(pc, kc); b.set_config(pc, kc);
    a.match_over(1, 0);
    Act got = Act::None;
    for (uint64_t t = 0; t <= 9000 && got == Act::None; t += 100) { a.pump(t, [](const uint8_t*, size_t) {}); got = a.poll(t); }
    CHECK(got == Act::LeaveClose);
    a.match_over(2, 10000); b.match_over(2, 10000);
    got = Act::None;
    for (uint64_t t = 10000; t <= 31000 && got == Act::None; t += 100) {
        a.pump(t, [&](const uint8_t* d, size_t n) { b.route(0, d, n, t); }); b.pump(t, [&](const uint8_t* d, size_t n) { a.route(1, d, n, t); });
        got = a.poll(t); b.poll(t);
    }
    CHECK(got == Act::LeaveGiveUp);
    // the pick round loses a player (nothing heard for 8 s while picking): Lost
    Flow c, d;
    CHECK(c.open(6, 0, 2, slots) && d.open(6, 1, 2, slots)); c.set_config(pc, kc); d.set_config(pc, kc);
    c.match_over(1, 0); d.match_over(1, 0);
    CHECK(c.choose(PostgameRule::CHARSELECT, 1) && d.choose(PostgameRule::CHARSELECT, 1));
    Act lc = Act::None;
    for (uint64_t t = 0; t < 30000 && lc != Act::Lost; t += 100) {
        c.pump(t, [&](const uint8_t* x, size_t n) { d.route(0, x, n, t); });
        if (t < 2000) d.pump(t, [&](const uint8_t* x, size_t n) { c.route(1, x, n, t); });   // d dies after 2 s
        const Act a1 = c.poll(t); if (a1 != Act::None) lc = a1; d.poll(t);
    }
    CHECK(lc == Act::Lost && !c.hold());
}

static void test_routing()
{
    Flow f; uint8_t slots[2] = { 0, 1 };
    const uint8_t hs[] = { 'J', 'S', 'H', '1', 0 };
    const uint8_t pmsg[1 + PostgameRule::kMsgLen] = { 'P' }, cmsg[1 + PickRule::kMsgLen] = { 'C' };
    CHECK(!f.route(1, hs, sizeof hs, 0));   // a handshake message is not ours
    CHECK(f.route(1, pmsg, sizeof pmsg, 0) && f.route(1, cmsg, sizeof cmsg, 0));   // consumed (dropped) even with no link open
    CHECK(!f.route(1, nullptr, 0, 0));
    PairOut p; CHECK(!f.pair(&p) && !f.active() && !f.hold());
    CHECK(!f.open(1, 0, 1, slots) && !f.open(1, 2, 2, slots));
    const uint8_t dupl[2] = { 1, 1 }; CHECK(!f.open(1, 0, 2, dupl));
    // a pick message of an older link (another session tag) never changes this link's round
    Flow h, j, old;
    CHECK(h.open(1000, 0, 2, slots) && j.open(1000, 1, 2, slots) && old.open(999, 1, 2, slots));
    h.match_over(1, 0); j.match_over(1, 0); old.match_over(1, 0);
    CHECK(h.choose(PostgameRule::CHARSELECT, 1) && j.choose(PostgameRule::CHARSELECT, 1) && old.choose(PostgameRule::CHARSELECT, 1));
    for (uint64_t t = 0; t < 1500; t += 100) {
        h.pump(t, [&](const uint8_t* d, size_t n) { j.route(0, d, n, t); old.route(0, d, n, t); });
        j.pump(t, [&](const uint8_t* d, size_t n) { h.route(1, d, n, t); });
        h.poll(t); j.poll(t);
    }
    PickRule::Pick stale; stale.fighter = 0x77; old.poll(1500);
    for (uint64_t t = 1500; t < 3000; t += 100) {   // old locks 0x77 and keeps sending: h never takes it
        if (t == 1500) old.submit(stale, true);
        old.pump(t, [&](const uint8_t* d, size_t n) { h.route(1, d, n, t); });
        h.pump(t, [](const uint8_t*, size_t) {});
    }
    CHECK(h.round().state() == PickRule::PICKING && !h.round().locked_of(1) && h.round().pick_of(1).fighter != 0x77);
    CHECK(h.routed() > 0 && h.sent() > 0);
}

static void test_members()
{
    // the record at a player's slot is a COM: the fallback gives the human records in record order to the players in slot order
    PairOut p; p.n = 2; p.slot[0] = 0; p.slot[1] = 1; p.self_slot = 1; p.pick[0].fighter = 0x21; p.pick[1].fighter = 0x22;
    uint8_t slots_room[2] = { 1, 3 }; uint16_t mem[2] = { 1, 2 };
    uint8_t img[PickRule::kRoomSize]; make_room(img, 2, slots_room, mem, 3);
    PickRule::HumanPick hp[4];
    CHECK(members_of(img, p, hp) == MemberMap::Order && hp[0].member == 1 && hp[1].member == 2);
    MemberMap how; CHECK(apply_pair(img, p, nullptr, &how) == PickRule::Result::Ok && how == MemberMap::Order);
    CHECK(PickRule::be16(img + PickRule::kOffRecords + PickRule::kRecSize * 3 + PickRule::kRecFighter) == 0x22);
    // only one human record for two players: refused, the image is untouched
    uint8_t one_slot[1] = { 2 }; uint16_t one_mem[1] = { 1 };
    make_room(img, 1, one_slot, one_mem, 4);
    uint8_t keep[PickRule::kRoomSize]; std::memcpy(keep, img, sizeof keep);
    CHECK(apply_pair(img, p, nullptr, &how) == PickRule::Result::HumansMismatch && how == MemberMap::None && !std::memcmp(keep, img, sizeof keep));
    CHECK(key_on("1") && !key_on("0") && !key_on(nullptr) && !key_on("") && !key_on("10") && !key_on("yes"));
}

// ---- 5. the picker's texts ----
static void test_texts()
{
    // every name is printable ASCII (the menu font's range)
    for (int id = 0; id < 300; id++)
        for (const char* n : { UnitNames::fighter_name(id), UnitNames::support_name(id) })
            if (n) for (const char* c = n; *c; c++) CHECK(*c >= 0x20 && *c <= 0x7E);
    // fighters: Random, then the stock list's named ids in its order, once each; unnamed ids dropped
    const uint32_t stock[] = { 7, 4, 99, 7, 0, 41, 42, 0x133, 0xFFFFFFFEu };
    uint16_t out[64];
    size_t n = picker_fighters(stock, sizeof stock / sizeof stock[0], out, 64);
    CHECK(n == 5 && out[0] == PickRule::kRandom && out[1] == 7 && out[2] == 4 && out[3] == 0 && out[4] == 41);
    CHECK(picker_fighters(stock, 9, out, 3) == 3);
    // no named id in the list: every named fighter alphabetically
    const uint32_t none[] = { 99, 100 };
    n = picker_fighters(none, 2, out, 64);
    CHECK(n == 43 && out[0] == PickRule::kRandom && fighter_text(out[1]) == "Ace" && fighter_text(out[42]) == "Zebra");
    for (size_t i = 2; i < n; i++) CHECK(fighter_text(out[i - 1]) < fighter_text(out[i]));
    // supports: Random, then the 13 offered ones alphabetically (not the stub 208)
    n = picker_supports(out, 64);
    CHECK(n == 14 && out[0] == PickRule::kRandom && support_text(out[1]) == "Allen" && support_text(out[13]) == "SKET Dance");
    for (size_t i = 1; i < n; i++) CHECK(out[i] != UnitNames::kSupportStub);
    CHECK(fighter_text(PickRule::kRandom) == "Random" && fighter_text(7) == "Goku" && fighter_text(77) == "No. 77" && support_text(202) == "Rukia");
    // cut to a width (10 px a character here): whole when it fits, else cut with "..." and no trailing space; a 0 width keeps it whole
    auto w10 = [](const std::string& s) { return 10.0f * (float)s.size(); };
    CHECK(fit_text("Gintoki Sakata", 140, w10) == "Gintoki Sakata");
    CHECK(fit_text("Gintoki Sakata", 100, w10) == "Gintoki...");
    CHECK(fit_text("Kagura & Sadaharu", 95, w10) == "Kagura...");
    CHECK(fit_text("ab", 5, w10) == "...");
    CHECK(fit_text("caf\xC3\xA9", 1000, w10) == "caf??");
    CHECK(fit_text("Gintoki Sakata", 10, [](const std::string&) { return 0.0f; }) == "Gintoki Sakata");
    // the longest picker row and pick line at the widest plausible glyph (22 px, the cap height at scale 1) stay readable when cut
    PickRule::Pick p; p.fighter = 31; p.support = 206;
    CHECK(pick_line(1, 0, p, true) == "P2: Arale & Gatchan + Kagura & Sadaharu, locked");
    CHECK(pick_line(0, 0, PickRule::Pick(), false) == "P1 (you): Random + Room setting, choosing");
    const std::string cut = fit_text(pick_line(1, 0, p, true), 560, [](const std::string& s) { return 22.0f * 0.7f * (float)s.size(); });
    CHECK(cut.size() >= 20 && cut.compare(cut.size() - 3, 3, "...") == 0);
}

// ---- the host's start vs a late lock; spoofed player indexes ----
static void test_late_lock()
{
    // two PCs; the joiner locks late and the host's answer to it is held back: the host cannot start, nothing is committed early, and the
    // joiner's early "in the room" goes out only once its round is READY
    Flow h, j; uint8_t slots[2] = { 0, 1 };
    PostgameRule::Config pc; pc.idle_ms = 600000; PickRule::Config kc; kc.idle_ms = 600000;
    CHECK(h.open(42, 0, 2, slots) && j.open(42, 1, 2, slots)); h.set_config(pc, kc); j.set_config(pc, kc);
    uint64_t t = 0;
    auto both = [&](bool h_to_j, bool j_to_h) {
        h.pump(t, [&](const uint8_t* d, size_t n) { if (h_to_j) j.route(0, d, n, t); });
        j.pump(t, [&](const uint8_t* d, size_t n) { if (j_to_h) h.route(1, d, n, t); });
        h.poll(t); j.poll(t); t += 100;
    };
    h.match_over(1, 0); j.match_over(1, 0);
    CHECK(h.choose(PostgameRule::CHARSELECT, 1) && j.choose(PostgameRule::CHARSELECT, 1));
    for (int k = 0; k < 20; k++) both(true, true);
    CHECK(h.pick_on() && j.pick_on() && h.block_start() && !j.block_start());   // only the host's start is held
    PickRule::Pick hp; hp.fighter = 7; PickRule::Pick jp; jp.fighter = 4;
    CHECK(h.submit(hp, true));
    h.in_room(true); j.in_room(true);   // both in the room early
    for (int k = 0; k < 10; k++) both(false, true);   // from here the host's messages do not reach the joiner
    CHECK(!h.start_ok() && h.block_start() && !h.round().in_room_of(1) && !h.round().in_room_of(0));   // nobody READY: no flag out
    CHECK(j.submit(jp, true));
    both(false, true);   // the joiner's lock reaches the host, the host's answer does not reach the joiner
    PairOut p;
    for (int k = 0; k < 10; k++) {
        both(false, true);
        CHECK(h.round().state() != PickRule::READY && !h.start_ok() && h.block_start());   // host holds all locked picks, but the joiner has not seen them
        CHECK(!h.pair(&p) && !j.pair(&p) && h.round().locked_count() == 2);       // nothing committed on either PC
    }
    for (int k = 0; k < 10 && !h.start_ok(); k++) both(true, true);
    CHECK(h.start_ok() && !h.block_start() && j.round().state() == PickRule::READY && h.round().in_room_of(1));
    PairOut ph, pj; CHECK(h.pair(&ph) && j.pair(&pj));
    CHECK(ph.n == 2 && pj.n == 2 && ph.pick[0] == pj.pick[0] && ph.pick[1] == pj.pick[1] && ph.pick[0].fighter == 7 && ph.pick[1].fighter == 4);
    // a round that never became READY here (the fight started by hand anyway) leaves the previous pair
    h.fight_running(); j.fight_running();
    h.match_over(2, t); j.match_over(2, t);
    CHECK(h.choose(PostgameRule::CHARSELECT, t) && j.choose(PostgameRule::CHARSELECT, t));
    for (int k = 0; k < 20; k++) both(true, true);
    PickRule::Pick other; other.fighter = 9; CHECK(h.submit(other, true));
    h.fight_running();
    CHECK(h.pair(&p) && p.pick[0].fighter == 7);   // still the committed pick of match 1
    CHECK(h.active());
}
static void test_spoofed()
{
    // three PCs: PC 2 sends a pick that claims to be player 1's, and a group choice that claims to be player 1's
    Flow f[3]; uint8_t slots[3] = { 0, 1, 2 };
    for (int i = 0; i < 3; i++) CHECK(f[i].open(77, i, 3, slots));
    for (int i = 0; i < 3; i++) f[i].match_over(1, 0);
    GroupMsg g; g.session = PickRule::session_tag(77); g.seq = 1; g.rev = 5; g.pick = PostgameRule::LEAVE; g.player = 1;
    uint8_t gb[1 + kGroupMsgLen]; gb[0] = kTagPostgame; group_encode(g, gb + 1);
    CHECK(f[0].route(2, gb, sizeof gb, 10));
    CHECK(f[0].spoofed() == 1 && f[0].postgame().outcome() == PostgameRule::PENDING);   // a forged LEAVE does not end the round
    CHECK(f[0].route(1, gb, sizeof gb, 10) && f[0].postgame().outcome() == PostgameRule::O_LEAVE);   // the real player 1's does
    CHECK(f[0].route(0, gb, sizeof gb, 10) && f[0].spoofed() == 2);   // from this PC's own peer id
    CHECK(f[0].route(5, gb, sizeof gb, 10) && f[0].spoofed() == 3);   // from no player of the link
    // picks: CharSelect on all three, then a forged lock for player 1 from peer 2
    for (int i = 0; i < 3; i++) { f[i].match_over(2, 100); CHECK(f[i].choose(PostgameRule::CHARSELECT, 100)); }
    for (uint64_t t = 100; t < 2000; t += 100)
        for (int i = 0; i < 3; i++) { f[i].pump(t, [&](const uint8_t* d, size_t n) { for (int k = 0; k < 3; k++) if (k != i) f[k].route(i, d, n, t); }); f[i].poll(t); }
    CHECK(f[0].round().state() == PickRule::PICKING);
    PickRule::Msg m; m.session = PickRule::session_tag(77); m.seq = 2; m.rev = 500; m.pick.fighter = 0x13; m.locked = true; m.player = 1; m.saw = 7;
    uint8_t cb[1 + PickRule::kMsgLen]; cb[0] = kTagPick; PickRule::encode(m, cb + 1);
    const uint64_t before = f[0].spoofed();
    CHECK(f[0].route(2, cb, sizeof cb, 2000));
    CHECK(f[0].spoofed() == before + 1 && !f[0].round().locked_of(1) && f[0].round().pick_of(1).fighter != 0x13);
    CHECK(f[0].route(1, cb, sizeof cb, 2000) && f[0].round().locked_of(1) && f[0].round().pick_of(1).fighter == 0x13);   // from its real sender
    // 2 players: the 'P' message has no player field; only the one other peer may send it
    Flow a; uint8_t s2[2] = { 0, 1 }; CHECK(a.open(5, 0, 2, s2)); a.match_over(1, 0);
    PostgameRule::Msg pm; pm.seq = 1; pm.rev = 3; pm.pick = PostgameRule::LEAVE; uint8_t pb[1 + PostgameRule::kMsgLen]; pb[0] = kTagPostgame; PostgameRule::encode(pm, pb + 1);
    CHECK(a.route(0, pb, sizeof pb, 1) && a.spoofed() == 1 && a.postgame().outcome() == PostgameRule::PENDING);
    CHECK(a.route(1, pb, sizeof pb, 1) && a.postgame().outcome() == PostgameRule::O_LEAVE);
}
// VERSUS / TOGETHER (the host's JSTARS_PICK_ROOM_TEAMS=0, or the versus safeguard on): the roster write ignores the record team bytes (a PC whose
// versus_apply swapped them writes the same roster) and leaves R+0x08 / +0x0C
static void test_apply_teams()
{
    uint8_t slots[2] = { 0, 1 }; uint16_t mem[2] = { 1, 2 };
    uint8_t a[PickRule::kRoomSize], b2[PickRule::kRoomSize]; make_room(a, 2, slots, mem, 11); std::memcpy(b2, a, sizeof a);
    // b2: as if this PC's versus_apply swapped the second human with a COM of the other team
    std::swap(b2[PickRule::kOffRecords + PickRule::kRecSize * 1 + PickRule::kRecTeam], b2[PickRule::kOffRecords + PickRule::kRecSize * 2 + PickRule::kRecTeam]);
    b2[PickRule::kOffSelfFighter + 3] ^= 0x5A;   // and its own pick block differs (it is per PC)
    const uint8_t self_a = a[PickRule::kOffSelfFighter + 3], self_b = b2[PickRule::kOffSelfFighter + 3];
    for (int mode = 0; mode < 2; mode++) {
        uint8_t x[PickRule::kRoomSize], y[PickRule::kRoomSize]; std::memcpy(x, a, sizeof a); std::memcpy(y, b2, sizeof b2);
        PairOut p; p.n = 2; p.slot[0] = 0; p.slot[1] = 1; p.pick[0].fighter = 3; p.pick[1].fighter = 5; p.pick[0].mode = mode ? PickRule::TOGETHER : PickRule::VERSUS;
        p.pick[0].room = false;   // the host's room-teams bit off
        CHECK(p.mode() == (mode ? PickRule::TOGETHER : PickRule::VERSUS));
        p.self_slot = 0; CHECK(apply_pair(x, p) == PickRule::Result::Ok);
        p.self_slot = 1; CHECK(apply_pair(y, p) == PickRule::Result::Ok);
        for (uint32_t i = 0; i < PickRule::kRoomSize; i++) if (i != PickRule::kOffSelfFighter + 3) CHECK(x[i] == y[i]);
        CHECK(x[PickRule::kOffSelfFighter + 3] == self_a && y[PickRule::kOffSelfFighter + 3] == self_b);   // not written
        const uint8_t t0 = x[PickRule::kOffRecords + PickRule::kRecTeam], t1 = x[PickRule::kOffRecords + PickRule::kRecSize + PickRule::kRecTeam];
        CHECK(t0 == 0 && (mode ? t1 == 0 : t1 == 1));
    }
}

// ---- the players choose their teams in the room; the roster write after a pick keeps them ----
static uint8_t team_at(const uint8_t* img, int r) { return img[PickRule::kOffRecords + PickRule::kRecSize * r + PickRule::kRecTeam]; }
static uint16_t fighter_at(const uint8_t* img, int r) { return PickRule::be16(img + PickRule::kOffRecords + PickRule::kRecSize * r + PickRule::kRecFighter); }
// Every PC writes the pair into its own copy of the same room (the host's broadcast) and builds the fight from it: the same roster bytes on
// every PC, the expected teams, each player's pick on its own record, and the fighter map the session start builds gives every PC's pad its
// own fighter (net slots follow the team placement, the map pairs them by member id). want = nullptr: the room's own teams.
static bool check_layout(int n, const uint8_t* slots, const uint16_t* members, const uint8_t* teams, const PairOut* pairs, const uint8_t* want, int line)
{
    uint8_t base[PickRule::kRoomSize]; make_room(base, n, slots, members, 900u + (uint32_t)line, teams);
    uint8_t out[4][PickRule::kRoomSize];
    bool ok = true;
    for (int i = 0; i < n; i++) {
        std::memcpy(out[i], base, sizeof base);
        MemberMap how;
        if (apply_pair(out[i], pairs[i], nullptr, &how) != PickRule::Result::Ok || how != MemberMap::Slot) { std::printf("FAIL line %d: PC %d apply\n", line, i); return false; }
        if (std::memcmp(out[i], out[0], sizeof base)) { std::printf("FAIL line %d: PC %d roster differs\n", line, i); ok = false; }
    }
    const uint8_t* w = want ? want : teams;
    for (int r = 0; r < 4; r++) if (team_at(out[0], r) != w[r]) { std::printf("FAIL line %d: record %d team %u, want %u\n", line, r, team_at(out[0], r), w[r]); ok = false; }
    for (int i = 0; i < n; i++) {
        const PickRule::Pick& pk = pairs[0].pick[i];
        if (pk.fighter != PickRule::kRandom && fighter_at(out[0], slots[i]) != pk.fighter) { std::printf("FAIL line %d: player %d fighter\n", line, i); ok = false; }
        const Ownership::Map m = Ownership::predict_map(out[i], Ownership::slot_seats(slots, n));
        if (m.err != FighterMap::MAP_OK || !Ownership::own_ok(m, slots[i])) { std::printf("FAIL line %d: PC %d own pad -> own fighter: %s\n", line, i, FighterMap::map_err_text(m.err)); ok = false; }
        // and the fighter on this PC's slot is this player's own record: its net slot maps back to the same record
        const int net = m.net_of_rec[slots[i]];
        if (net < 0 || m.port[net] != slots[i]) { std::printf("FAIL line %d: PC %d net slot %d\n", line, i, net); ok = false; }
    }
    return ok;
}
// The real flow on n PCs (perfect delivery): the switch handshake, a match end, the prompt (Select character on the host), the pick round to
// READY on every PC. room[i] = PC i's room-teams bit. Returns every PC's committed pair.
static bool select_round(int n, const uint8_t* slots, const PickRule::Pick* picks, const bool* room, PairOut* pairs, uint64_t sid)
{
    Flow f[4];
    for (int i = 0; i < n; i++) { if (!f[i].open(sid, i, n, slots)) return false; f[i].set_room_teams(room[i]); }
    uint64_t t = 0;
    auto step = [&] {
        for (int i = 0; i < n; i++) f[i].pump(t, [&](const uint8_t* d, size_t len) { for (int k = 0; k < n; k++) if (k != i) f[k].route(i, d, len, t); });
        for (int i = 0; i < n; i++) f[i].poll(t);
        t += 100;
    };
    for (int k = 0; k < 30; k++) step();
    for (int i = 0; i < n; i++) if (!f[i].agreed() || !f[i].match_end(1, t)) return false;
    for (int i = 0; i < n; i++) if (!f[i].choose(i == 0 ? PostgameRule::CHARSELECT : PostgameRule::REMATCH, t)) return false;
    for (int k = 0; k < 20; k++) step();
    for (int i = 0; i < n; i++) if (!f[i].picking() || !f[i].submit(picks[i], true)) return false;
    for (int k = 0; k < 40; k++) step();
    for (int i = 0; i < n; i++) if (f[i].round().state() != PickRule::READY || !f[i].pair(&pairs[i])) return false;
    return true;
}
// the team choice is per round. Every round starts from the room's teams; the host's explicit Versus / Together
// counts for that round only; a Fight again plays the room's teams; with room teams off the start is Versus and the room bit never goes out.
struct Two {
    Flow f[2]; uint64_t t = 0; uint16_t seq = 0;
    bool open(bool host_room, bool join_room)
    {
        const uint8_t slots[2] = { 0, 1 };
        if (!f[0].open(0x8800u, 0, 2, slots) || !f[1].open(0x8800u, 1, 2, slots)) return false;
        f[0].set_room_teams(host_room); f[1].set_room_teams(join_room);
        for (int k = 0; k < 30; k++) step();
        return f[0].agreed() && f[1].agreed();
    }
    void step()
    {
        for (int i = 0; i < 2; i++) f[i].pump(t, [&](const uint8_t* d, size_t len) { f[i ^ 1].route(i, d, len, t); });
        for (int i = 0; i < 2; i++) f[i].poll(t);
        t += 100;
    }
    // one post-game: choice for both; host_choice = the host's Teams row for a Select character (the joiner keeps its start pick); the pair
    bool round(PostgameRule::Choice c, int host_choice, PickRule::TeamChoice* start, PairOut* out)
    {
        for (int i = 0; i < 2; i++) f[i].fight_running();
        seq++;
        for (int i = 0; i < 2; i++) if (!f[i].match_end(seq, t) || !f[i].choose(c, t)) return false;
        for (int k = 0; k < 10; k++) step();
        *start = PickRule::choice_of(f[0].round().mine());   // what the picker shows when the round opens (the glue's team byte)
        if (c == PostgameRule::CHARSELECT) {
            for (int i = 0; i < 2; i++) {
                PickRule::Pick p = f[i].round().mine(); p.fighter = (uint16_t)(0x30 + i);
                if (i == 0 && host_choice >= 0) PickRule::set_choice(p, (PickRule::TeamChoice)host_choice);
                if (!f[i].submit(p, true)) return false;
            }
        }
        for (int k = 0; k < 30 && !(f[0].round().state() == PickRule::READY && f[1].round().state() == PickRule::READY); k++) step();
        PairOut q;
        if (!f[0].pair(out) || !f[1].pair(&q) || out->mode() != q.mode()) return false;
        return true;
    }
};
static void test_team_choice_per_round()
{
    using PickRule::CHOICE_ROOM; using PickRule::CHOICE_VERSUS; using PickRule::CHOICE_TOGETHER;
    {
        Two w; CHECK(w.open(true, false));
        PickRule::TeamChoice st; PairOut p;
        CHECK(w.round(PostgameRule::CHARSELECT, CHOICE_TOGETHER, &st, &p) && st == CHOICE_ROOM && p.mode() == PickRule::TOGETHER);   // explicit Together: this round
        CHECK(w.round(PostgameRule::CHARSELECT, -1, &st, &p) && st == CHOICE_ROOM && p.mode() == PickRule::ROOM);                   // next round: back to the room's
        CHECK(w.round(PostgameRule::CHARSELECT, CHOICE_VERSUS, &st, &p) && st == CHOICE_ROOM && p.mode() == PickRule::VERSUS);      // explicit Versus: this round
        CHECK(w.round(PostgameRule::REMATCH, -1, &st, &p) && st == CHOICE_ROOM && p.mode() == PickRule::ROOM && p.pick[0].fighter == 0x30);   // Fight again: room teams
        CHECK(w.round(PostgameRule::CHARSELECT, CHOICE_TOGETHER, &st, &p) && p.mode() == PickRule::TOGETHER);
        CHECK(w.round(PostgameRule::REMATCH, -1, &st, &p) && st == CHOICE_ROOM && p.mode() == PickRule::ROOM);                     // not Together again
        CHECK(w.round(PostgameRule::CHARSELECT, CHOICE_ROOM, &st, &p) && p.mode() == PickRule::ROOM);
    }
    {   // the host has room teams off: Versus is the start, the room bit never goes out (even if a caller sets it); the joiner's on-switch never counts
        Two w; CHECK(w.open(false, true));
        PickRule::TeamChoice st; PairOut p;
        CHECK(w.round(PostgameRule::CHARSELECT, CHOICE_ROOM, &st, &p) && st == CHOICE_VERSUS && p.mode() == PickRule::VERSUS && !p.pick[0].room);
        CHECK(w.round(PostgameRule::CHARSELECT, CHOICE_TOGETHER, &st, &p) && p.mode() == PickRule::TOGETHER);
        CHECK(w.round(PostgameRule::REMATCH, -1, &st, &p) && st == CHOICE_VERSUS && p.mode() == PickRule::VERSUS);
    }
}

// Flow::open reads JSTARS_PICK_ROOM_TEAMS (and JSTARS_ONLINE_VERSUS_DEFAULT) from the environment
static void set_env(const char* k, const char* v)
{
#ifdef _WIN32
    _putenv_s(k, v ? v : "");
#else
    if (v) setenv(k, v, 1); else unsetenv(k);
#endif
}
static void test_open_env()
{
    const uint8_t slots[2] = { 0, 1 };
    struct Case { const char* room; const char* versus; bool want; };
    const Case cases[] = {
        { nullptr, nullptr, true }, { "0", nullptr, false }, { "1", nullptr, true }, { nullptr, "1", false }, { "1", "1", true },
        { nullptr, "0", true }, { "junk", nullptr, true }, { "0", "1", false },
    };
    for (const Case& c : cases) {
        set_env(PickRule::kRoomTeamsKey, c.room); set_env(PickRule::kVersusKey, c.versus);
        Flow f; CHECK(f.open(0x9900u, 0, 2, slots) && f.room_teams() == c.want);
        f.set_room_teams(!c.want); CHECK(f.open(0x9901u, 0, 2, slots) && f.room_teams() == c.want);   // open() reads it again (a new link)
    }
    set_env(PickRule::kRoomTeamsKey, nullptr); set_env(PickRule::kVersusKey, nullptr);
}

static void test_room_teams()
{
    static const uint8_t kSplits[6][4] = { { 0, 0, 1, 1 }, { 0, 1, 0, 1 }, { 0, 1, 1, 0 }, { 1, 0, 0, 1 }, { 1, 0, 1, 0 }, { 1, 1, 0, 0 } };
    const uint16_t members[4] = { 1, 2, 3, 4 };
    PickRule::Pick picks[4];
    for (int i = 0; i < 4; i++) { picks[i].fighter = (uint16_t)(0x21 + i); picks[i].support = PickRule::kRandom; }
    int layouts = 0;
    for (int n = 2; n <= 4; n++) {
        const uint8_t slots[4] = { 0, 1, 2, 3 };   // the plan's seats: player i on record i (host record 0); the COMs on the records after them
        const bool on[4] = { true, false, true, false };   // the host's bit decides; the joiners' never count
        PairOut pairs[4];
        CHECK(select_round(n, slots, picks, on, pairs, 0x7000u + (uint64_t)n));
        for (int i = 0; i < n; i++) CHECK(pairs[i].mode() == PickRule::ROOM && pairs[i].self_slot == slots[i]);
        // n = 2: both humans on one team against two COMs (the tester case), and on opposite teams; n = 3: the 2 + 1 the room has;
        // n = 4: every 2 + 2 pairing, either side first
        for (const auto& tm : kSplits) { CHECK(check_layout(n, slots, members, tm, pairs, nullptr, __LINE__ + 100 * n)); layouts++; }
        // not a valid 2 + 2 (all on team 0): the nearest valid layout, the humans keep their team while it has room (member-id order)
        const uint8_t all0[4] = { 0, 0, 0, 0 };
        const uint8_t fix[3][4] = { { 0, 0, 1, 1 }, { 0, 0, 1, 1 }, { 0, 0, 1, 1 } };
        CHECK(check_layout(n, slots, members, all0, pairs, fix[n - 2], __LINE__ + 100 * n));
        // the host's bit off: the old Versus rebuild (humans split by member id, anchor = member 1's team)
        const bool off[4] = { false, true, true, true };
        PairOut vs[4];
        CHECK(select_round(n, slots, picks, off, vs, 0x7100u + (uint64_t)n));
        for (int i = 0; i < n; i++) CHECK(vs[i].mode() == PickRule::VERSUS);
        const uint8_t together[4] = { 0, 0, 1, 1 };
        const uint8_t want_vs[3][4] = { { 0, 1, 0, 1 }, { 0, 1, 0, 1 }, { 0, 1, 0, 1 } };   // A, B, A, B by member id, the COMs fill
        CHECK(check_layout(n, slots, members, together, vs, want_vs[n - 2], __LINE__ + 100 * n));
    }
    CHECK(layouts == 18);
    // the player order is not the record order: 4 players on shuffled seats, member ids not in seat order, every 2 + 2
    {
        const uint8_t slots[4] = { 2, 0, 3, 1 }; const uint16_t mem[4] = { 7, 3, 9, 4 };
        const bool on[4] = { true, true, true, true };
        PairOut pairs[4];
        CHECK(select_round(4, slots, picks, on, pairs, 0x7200u));
        for (const auto& tm : kSplits) CHECK(check_layout(4, slots, mem, tm, pairs, nullptr, __LINE__));
        // 3 players + a COM on record 3 ... here the COM is on the seat no player has (record 3 for slots 2, 0, 1)
        const uint8_t s3[3] = { 2, 0, 1 }; const uint16_t m3[3] = { 5, 2, 8 };
        PairOut p3[4];
        CHECK(select_round(3, s3, picks, on, p3, 0x7300u));
        for (const auto& tm : kSplits) CHECK(check_layout(3, s3, m3, tm, p3, nullptr, __LINE__));
    }
    // Fight again after a Select character: the same pair, the room's teams again (a colour changed in the room between matches is taken)
    {
        const uint8_t slots[2] = { 0, 1 };
        const bool on[2] = { true, true };
        PairOut pairs[2];
        CHECK(select_round(2, slots, picks, on, pairs, 0x7400u));
        const uint8_t first[4] = { 1, 1, 0, 0 }, then[4] = { 0, 1, 1, 0 };
        CHECK(check_layout(2, slots, members, first, pairs, nullptr, __LINE__));
        CHECK(check_layout(2, slots, members, then, pairs, nullptr, __LINE__));
    }
}

// ---- the switch handshake (JSTARS_NETPLAY_PICK on one PC only must not leave it in a prompt) ----
static void test_hello_wire()
{
    Hello h; h.session = 0x12345678u; h.heard = 0x5; h.player = 2; h.declined = 0x1234;
    uint8_t b[kHelloLen]; hello_encode(h, b);
    Hello o; CHECK(hello_decode(b, kHelloLen, &o) && o.session == h.session && o.heard == 5 && o.player == 2 && o.declined == 0x1234);
    for (size_t i = 0; i < kHelloLen; i++) for (int bit = 0; bit < 8; bit++) { uint8_t c[kHelloLen]; std::memcpy(c, b, sizeof c); c[i] ^= (uint8_t)(1u << bit); CHECK(!hello_decode(c, kHelloLen, &o)); }
    CHECK(!hello_decode(b, kHelloLen - 1, &o) && !hello_decode(nullptr, kHelloLen, &o));
    Hello z; z.session = 0; uint8_t zb[kHelloLen]; hello_encode(z, zb); CHECK(!hello_decode(zb, kHelloLen, &o));   // session tag 0 never
    // a hello is never a choice message, and the choice messages are never hellos (length and magic)
    PostgameRule::Msg pm; CHECK(!PostgameRule::decode(b, kHelloLen, &pm));
    GroupMsg gm; CHECK(!group_decode(b, kHelloLen, &gm));
    uint8_t p8[PostgameRule::kMsgLen]; pm.seq = 1; pm.rev = 2; PostgameRule::encode(pm, p8); CHECK(!hello_decode(p8, PostgameRule::kMsgLen, &o));
    uint8_t g14[kGroupMsgLen]; gm.session = 7; group_encode(gm, g14); CHECK(!hello_decode(g14, kGroupMsgLen, &o));
}
// a and b are players 0 and 1 of one link; a_to_b / b_to_a: whether this tick's messages arrive
static void pump2(Flow& a, Flow& b, uint64_t t, bool a_to_b = true, bool b_to_a = true)
{
    a.pump(t, [&](const uint8_t* d, size_t n) { if (a_to_b) b.route(0, d, n, t); });
    b.pump(t, [&](const uint8_t* d, size_t n) { if (b_to_a) a.route(1, d, n, t); });
}
static void test_switch()
{
    uint8_t slots[2] = { 0, 1 };
    PostgameRule::Config pc; PickRule::Config kc;   // the shipped timeouts (prompt idle 180 s)
    {   // only A has JSTARS_NETPLAY_PICK=1: B's Flow stays closed (the glue opens it only with the switch on)
        Flow a, b; CHECK(a.open(900, 0, 2, slots)); a.set_config(pc, kc);
        for (uint64_t t = 0; t < 30000; t += 100) pump2(a, b, t);
        CHECK(!a.agreed() && !b.is_open() && b.off_hellos() >= 25);   // B saw A's hellos (logged once there) and sent nothing
        CHECK(!a.match_end(1, 30000) && a.decline_why() == 1);           // no prompt on A: both behave as off
        CHECK(!a.hold() && !a.postgame().on() && a.poll(30000) == Act::None && !a.active());
        for (uint64_t t = 30000; t < 300000; t += 100) { pump2(a, b, t); CHECK(a.poll(t) == Act::None); }
        CHECK(!a.hold());
        // before the fix the same match end opened the prompt on A and held it for the idle timeout (the stall): the link is alive (B's other
        // traffic), so only idle_ms ends it
        Flow old; CHECK(old.open(900, 0, 2, slots)); old.set_config(pc, kc);
        old.match_over(1, 0);
        const uint8_t hs[] = { 'J', 'S', 'H', '1', 0 };
        uint64_t left_at = 0;
        for (uint64_t t = 0; t < 300000 && !left_at; t += 100) { old.route(1, hs, sizeof hs, t); old.pump(t, [](const uint8_t*, size_t) {}); if (old.poll(t) != Act::None) left_at = t; }
        CHECK(left_at >= 179000);
    }
    {   // both on, a clean link: agreed within 2 s, the prompt opens on both
        Flow a, b; CHECK(a.open(901, 0, 2, slots) && b.open(901, 1, 2, slots)); a.set_config(pc, kc); b.set_config(pc, kc);
        uint64_t t = 0;
        for (; t < 10000 && !(a.agreed() && b.agreed()); t += 100) pump2(a, b, t);
        CHECK(a.agreed() && b.agreed() && t <= 2000);
        CHECK(a.match_end(1, t) && b.match_end(1, t) && a.hold() && b.hold());
        CHECK(a.choose(PostgameRule::REMATCH, t) && b.choose(PostgameRule::REMATCH, t));
        Act aa = Act::None, ab = Act::None;
        for (uint64_t e = t + 2000; t < e; t += 100) { pump2(a, b, t); const Act x = a.poll(t), y = b.poll(t); if (x != Act::None && aa == Act::None) aa = x; if (y != Act::None && ab == Act::None) ab = y; }
        CHECK(aa == Act::Rematch && ab == Act::Rematch);
    }
    {   // both on, but B never got A's hello that says A heard B (lost at the end of the match): A agreed, B did not
        Flow a, b; CHECK(a.open(902, 0, 2, slots) && b.open(902, 1, 2, slots)); a.set_config(pc, kc); b.set_config(pc, kc);
        pump2(a, b, 0, true, false);   // A's first hello (heard nothing) reaches B; B's first reaches nobody
        for (uint64_t t = 100; t < 5000; t += 100) pump2(a, b, t, false, true);   // from here only B -> A
        CHECK(a.agreed() && !b.agreed());
        CHECK(a.match_end(1, 5000) && a.hold());                                  // A opens its prompt ...
        CHECK(!b.match_end(1, 5000) && b.decline_why() == 1 && !b.hold());        // ... B declines it (its next hello says so at once)
        uint64_t off_at = 0;
        for (uint64_t t = 5000; t < 8000 && !off_at; t += 100) { pump2(a, b, t); if (a.poll(t) == Act::PeerOff) off_at = t; b.poll(t); }
        CHECK(off_at && off_at <= 5200 && !a.hold() && !a.postgame().on());       // A's prompt closed within one hello
        for (uint64_t t = 8000; t < 9000; t += 100) { pump2(a, b, t); CHECK(a.poll(t) == Act::None); }   // once
        CHECK(a.agreed() && b.agreed());                                          // the next match has the menu on both
        CHECK(a.match_end(2, 9000) && b.match_end(2, 9000) && a.hold() && b.hold());
    }
    {   // B's decline reaches A before A's own match end: A does not open its prompt at all
        Flow a, b; CHECK(a.open(903, 0, 2, slots) && b.open(903, 1, 2, slots)); a.set_config(pc, kc); b.set_config(pc, kc);
        pump2(a, b, 0, true, false);
        for (uint64_t t = 100; t < 5000; t += 100) pump2(a, b, t, false, true);
        CHECK(!b.match_end(4, 5000));
        for (uint64_t t = 5000; t < 5300; t += 100) pump2(a, b, t, false, true);
        CHECK(!a.match_end(4, 5300) && a.decline_why() == 2 && !a.hold() && a.poll(5300) == Act::None);
    }
    {   // an older link's hello and a forged sender change nothing
        Flow a, b, old; CHECK(a.open(904, 0, 2, slots) && b.open(904, 1, 2, slots) && old.open(903, 1, 2, slots));
        for (uint64_t t = 0; t < 5000; t += 100) old.pump(t, [&](const uint8_t* d, size_t n) { a.route(1, d, n, t); });
        CHECK(!a.agreed());
        Hello h; h.session = PickRule::session_tag(904); h.player = 0; h.heard = 3; uint8_t hb[1 + kHelloLen]; hb[0] = kTagPostgame; hello_encode(h, hb + 1);
        const uint64_t sp = a.spoofed();
        CHECK(a.route(1, hb, sizeof hb, 10) && a.spoofed() == sp + 1 && !a.agreed());   // claims player 0 from peer 1
    }
}

// ---- the freeze owner while the menu is up ----
// the menu's freeze deadline equals the frame clock's stall deadline (60 s); that clock is not part of this port, so the value is pinned here
static_assert(kFreezeMs == 60000, "the menu's freeze deadline is the frame clock's");
// Two agreed PCs at the prompt of match seq; both games flip until `froze_at` (A only stops flipping then). Returns the time B got its act.
struct FreezeRun { Act a = Act::None, b = Act::None; uint64_t b_at = 0, a_froze_at = 0; bool a_hold = true, b_hold = true, b_block = true; };
static FreezeRun freeze_run(int stage, uint64_t froze_at, uint64_t end)
{
    // stage 0: nobody chose; 1: A chose Fight again, B not yet; 2: Select character, both picking; 3: READY, B (the host) in the room, A (joiner) not
    FreezeRun r; uint8_t slots[2] = { 0, 1 };
    Flow b, a;   // b = player 0 (host), a = player 1 (joiner): the joiner's game freezes
    PostgameRule::Config pc; PickRule::Config kc;   // shipped timeouts: prompt idle 180 s, pick idle 120 s + wait 60 s
    CHECK(b.open(950, 0, 2, slots) && a.open(950, 1, 2, slots)); b.set_config(pc, kc); a.set_config(pc, kc);
    uint64_t t = 0;
    auto tick = [&](bool a_main) {
        if (t < froze_at) a.game_alive(t);
        b.game_alive(t);
        b.pump(t, [&](const uint8_t* d, size_t n) { a.route(0, d, n, t); });
        a.pump(t, [&](const uint8_t* d, size_t n) { b.route(1, d, n, t); });   // the pump thread runs on, frozen game or not
        if (a.take_froze() && !r.a_froze_at) r.a_froze_at = t;
        const Act y = b.poll(t); if (y != Act::None && y != Act::CharSelect && y != Act::Rematch && y != Act::Ready && r.b == Act::None) { r.b = y; r.b_at = t; }   // the first leave-like act
        if (a_main) a.poll(t);
        t += 100;
    };
    for (; t < 3000;) tick(true);
    CHECK(a.agreed() && b.agreed() && a.match_end(1, t) && b.match_end(1, t));
    if (stage == 1) CHECK(a.choose(PostgameRule::REMATCH, t));
    if (stage >= 2) { CHECK(a.choose(PostgameRule::CHARSELECT, t) && b.choose(PostgameRule::CHARSELECT, t)); for (int k = 0; k < 10; k++) tick(true); }
    if (stage == 3) {
        PickRule::Pick p; p.fighter = 7;
        CHECK(a.submit(p, true) && b.submit(p, true));
        for (int k = 0; k < 20; k++) tick(true);
        b.in_room(true);
        for (int k = 0; k < 10; k++) tick(true);
        CHECK(b.round().state() == PickRule::READY && !b.start_ok() && b.block_start());   // the host waits for the joiner's room flag
    }
    while (t < end) tick(t < froze_at);   // A's main thread is stuck too (no poll) once its game froze
    r.a = a.poll(t); r.a_hold = a.hold(); r.b_hold = b.hold(); r.b_block = b.block_start();
    return r;
}
static void test_freeze()
{
    for (int stage = 0; stage <= 3; stage++) {
        const FreezeRun r = freeze_run(stage, 10000, 120000);
        CHECK(r.a_froze_at >= 10000 + kFreezeMs - 100 && r.a_froze_at <= 10000 + kFreezeMs + 200);   // found by the pump thread, on time
        CHECK(r.b == Act::PeerFroze || (stage == 0 && r.b == Act::LeaveClose));                    // the other PC closes at once ...
        CHECK(r.b_at >= r.a_froze_at && r.b_at <= r.a_froze_at + 300);                              // ... not after the idle timeout
        CHECK(!r.b_hold && !r.b_block);                                                             // no hold, the host's Cross is free
        CHECK(r.a == Act::Froze && !r.a_hold);                                                      // the frozen PC's main thread, back
        if (r.b == Act::None) std::printf("  freeze stage %d: no act on the other PC\n", stage);
    }
    {   // a game that runs (flips) never trips it: the prompt left alone ends by the idle timeout (180 s) as before
        const FreezeRun r = freeze_run(0, 1000000, 200000);
        CHECK(r.a_froze_at == 0 && (r.b == Act::LeaveGiveUp || r.b == Act::LeaveClose) && r.b_at >= 180000);
    }
    {   // no flip while the match ran is not counted: the deadline starts at the match end (the prompt), not at the last flip before it
        Flow a; uint8_t slots[2] = { 0, 1 }; CHECK(a.open(951, 0, 2, slots));
        a.game_alive(1000);
        a.match_over(1, 500000);
        for (uint64_t t = 500000; t < 500000 + kFreezeMs - 100; t += 100) { a.pump(t, [](const uint8_t*, size_t) {}); CHECK(!a.frozen()); }
        // and a declined match (no menu) is never watched
        Flow c; CHECK(c.open(952, 0, 2, slots)); c.game_alive(1); CHECK(!c.match_end(1, 1000));
        for (uint64_t t = 1000; t < 200000; t += 100) { c.pump(t, [](const uint8_t*, size_t) {}); CHECK(!c.frozen() && !c.take_froze()); }
    }
    {   // the gone bit on the wire
        Hello h; h.session = 9; h.gone = true; h.heard = 0xF; uint8_t b[kHelloLen]; hello_encode(h, b);
        Hello o; CHECK(hello_decode(b, kHelloLen, &o) && o.gone && o.heard == 0xF);
        b[6] |= 0x20; CHECK(!hello_decode(b, kHelloLen, &o));
    }
}

// ---- the 3-4 player glue (menu4.h) on N PCs ----
// Each PC builds its menu from ITS OWN plan, as the glue does (Menu4::menu_seats: player index = peer id, slots[peer] = that peer's
// first slot), and sends every menu message to the peers menu_seats names (menu_send), each one queued on its own with a small delay. The
// battle slots are NOT the peer ids (the field's "slot 2 peer 1"). Nothing here knows the other PCs' plans: if the glue mapped a player to
// the wrong slot or left a peer out of the send, the checks below see it.
struct TRemote { uint8_t peer = 0, first_slot = 0, count = 1; };
struct TPlan { bool host = false; uint8_t total_players = 0, local_peer = 0, local_first = 0, local_count = 1; std::vector<TRemote> remotes; };
static TPlan plan_of(int n, int me, const uint8_t* slot_of)
{
    TPlan p; p.host = me == 0; p.total_players = (uint8_t)n; p.local_peer = (uint8_t)me; p.local_first = slot_of[me];
    for (int j = 0; j < n; j++) if (j != me) { TRemote r; r.peer = (uint8_t)j; r.first_slot = slot_of[j]; p.remotes.push_back(r); }
    return p;
}
struct MPc {
    Flow f; Menu4::Seats s; bool alive = true; uint64_t dead_at = ~0ull, choose_at = ~0ull, room_at = 0, pick_at = 0;
    PostgameRule::Choice want = PostgameRule::NONE; PickRule::Pick pick; Act act = Act::None; PostgameRule::Reason why = PostgameRule::R_NONE; uint64_t act_at = 0; bool ready = false;
    bool submit = true;   // false: this PC never locks (the pick round's idle lock does it)
    uint64_t freeze_from = ~0ull, freeze_to = 0;   // this PC's game makes no flip in [from, to) (its pump thread runs on)
};
struct MNet {
    struct Pkt { uint64_t t; int to, from; std::vector<uint8_t> d; };
    std::deque<Pkt> q; std::mt19937 r; uint64_t sent_to[4] = {}; bool cut[4][4] = {};   // cut[a][b]: nothing from a reaches b
    explicit MNet(uint32_t s) : r(s) {}
    void send(MPc* pc, int from, const uint8_t* b, size_t len, uint64_t t)
    {
        for (int k = 0; k < pc[from].s.nto; k++) {
            const int to = pc[from].s.to[k]; sent_to[to]++;
            if (!cut[from][to]) q.push_back({ t + 5 + r() % 60, to, from, std::vector<uint8_t>(b, b + len) });
        }
    }
    void deliver(MPc* pc, uint64_t t)
    {
        std::deque<Pkt> rest;
        for (Pkt& p : q) {
            if (p.t > t) { rest.push_back(std::move(p)); continue; }
            if (pc[p.to].alive) pc[p.to].f.route(p.from, p.d.data(), p.d.size(), t);
        }
        q.swap(rest);
    }
};
struct MRun {
    int n = 3; uint8_t slot_of[4] = { 0xFF, 0xFF, 0xFF, 0xFF };   // unset: open() puts peer 0 on record 2, peer 1 on record 0, ... (peer != slot)
    MPc pc[4]; MNet net{ 77 }; uint64_t t = 0; PostgameRule::Config pcf; PickRule::Config kcf;
    bool open(uint64_t sid)
    {
        if (slot_of[0] == 0xFF) {
            static const uint8_t d2[4] = { 0, 1 }, d3[4] = { 2, 0, 1 }, d4[4] = { 2, 0, 3, 1 };
            std::memcpy(slot_of, n == 2 ? d2 : n == 3 ? d3 : d4, sizeof slot_of);
        }
        for (int i = 0; i < n; i++) {
            const TPlan p = plan_of(n, i, slot_of);
            pc[i].s = Menu4::menu_seats(p, true);
            if (!pc[i].s.ok || pc[i].s.me != i || pc[i].s.n != n || pc[i].s.nto != n - 1) return false;
            if (!pc[i].f.open(sid, pc[i].s.me, pc[i].s.n, pc[i].s.slots)) return false;
            pc[i].f.set_config(pcf, kcf);
        }
        for (; t < 10000; t += 10) step();
        for (int i = 0; i < n; i++) if (!pc[i].f.agreed()) return false;
        return true;
    }
    void step()
    {
        net.deliver(pc, t);
        for (int i = 0; i < n; i++) {
            MPc& p = pc[i];
            if (t >= p.dead_at) p.alive = false;
            if (!p.alive) continue;
            if (t < p.freeze_from || t >= p.freeze_to) p.f.game_alive(t);
            if (t % 100 == 0) p.f.pump(t, [&](const uint8_t* b, size_t len) { net.send(pc, i, b, len, t); });   // pump_tick: every 100 ms
            if (t >= p.choose_at) { p.choose_at = ~0ull; p.f.choose(p.want, t); }
            const Act a = p.f.poll(t);   // the game thread: every frame
            if (a == Act::Rematch || a == Act::CharSelect) { if (p.act == Act::None) { p.act = a; p.act_at = t; } p.room_at = t + 300 + 200 * (uint64_t)i; if (a == Act::CharSelect && p.submit) p.pick_at = t + 500 + 300 * (uint64_t)i; }
            else if (a == Act::Ready) p.ready = true;
            else if (a != Act::None && (p.act == Act::None || p.act == Act::Rematch || p.act == Act::CharSelect)) { p.act = a; p.why = p.f.postgame().reason(); p.act_at = t; }
            if (p.room_at && t >= p.room_at) { p.f.in_room(true); p.room_at = 0; }
            if (p.pick_at && t >= p.pick_at) { p.f.submit(p.pick, true); p.pick_at = 0; }
        }
    }
    void match_end(uint16_t seq) { for (int i = 0; i < n; i++) { pc[i].act = Act::None; pc[i].ready = false; pc[i].why = PostgameRule::R_NONE; if (pc[i].alive) CHECK(pc[i].f.match_end(seq, t)); } }
    void run_for(uint64_t ms) { const uint64_t e = t + ms; for (; t < e; t += 10) step(); }
};

static void test_multi_seats()
{
    // 2 players: the 2-player mapping, whatever the switch and the peer fields say (they were never read for 2 players)
    for (int host = 0; host < 2; host++)
        for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++) for (int pr = 0; pr < 4; pr++) {
            TPlan p; p.host = host != 0; p.total_players = 2; p.local_first = (uint8_t)a; p.local_peer = (uint8_t)pr; p.local_count = (uint8_t)(1 + pr % 2);
            TRemote r; r.first_slot = (uint8_t)b; r.peer = (uint8_t)(3 - pr); r.count = (uint8_t)(1 + pr / 2); p.remotes.push_back(r);
            const int me = host ? 0 : 1;   // the old code, line for line
            uint8_t slots[PickRule::kMaxPlayers] = {}; slots[me] = (uint8_t)a; slots[me ^ 1] = (uint8_t)b;
            const bool ok = Ownership::seats_ok(slots, 2, 2);
            for (int multi = 0; multi < 2; multi++) {
                const Menu4::Seats s = Menu4::menu_seats(p, multi != 0);
                CHECK(s.ok == ok && s.me == me && s.n == 2 && !std::memcmp(s.slots, slots, sizeof slots) && s.nto == 1 && s.to[0] == (host ? 1 : 0));
                CHECK(s.why == (ok ? Menu4::Why::Ok : Menu4::Why::NotTwo));
            }
        }
    {   // a 2-player plan that is not one remote: as before, no menu
        TPlan p; p.total_players = 2; p.host = true;
        CHECK(!Menu4::menu_seats(p, true).ok && Menu4::menu_seats(p, true).why == Menu4::Why::NotTwo);
    }
    // 3-4 players: off without the switch; with it, me = local_peer and slots[peer] = first_slot on every PC alike
    const uint8_t perm[4][4] = { { 0, 1, 2, 3 }, { 2, 0, 3, 1 }, { 3, 2, 1, 0 }, { 1, 3, 0, 2 } };
    for (int n = 3; n <= 4; n++)
        for (const auto& pm : perm) {
            uint8_t slot_of[4]; int k = 0;
            for (int i = 0; i < 4 && k < n; i++) if (pm[i] < n) slot_of[k++] = pm[i];   // a permutation of 0..n-1: exactly the planned seats
            for (int me = 0; me < n; me++) {
                const TPlan p = plan_of(n, me, slot_of);
                CHECK(!Menu4::menu_seats(p, false).ok && Menu4::menu_seats(p, false).why == Menu4::Why::MultiOff);
                const Menu4::Seats s = Menu4::menu_seats(p, true);
                CHECK(s.ok && s.why == Menu4::Why::Ok && s.me == me && s.n == n && s.nto == n - 1);
                for (int i = 0; i < n; i++) CHECK(s.slots[i] == slot_of[i]);
                uint32_t to = 0; for (int i = 0; i < s.nto; i++) to |= 1u << s.to[i];
                CHECK(to == (((1u << n) - 1u) & ~(1u << me)));   // every other peer, never this one
            }
        }
    {   // refusals: a peer id twice / out of range, host not peer 0, two players on one PC, a missing remote, a slot off the planned seats
        const uint8_t so[4] = { 2, 0, 3, 1 };
        TPlan p = plan_of(4, 1, so);
        TPlan q = p; q.remotes[1].peer = 0; CHECK(Menu4::menu_seats(q, true).why == Menu4::Why::PeerIds);
        q = p; q.remotes[2].peer = 4; CHECK(Menu4::menu_seats(q, true).why == Menu4::Why::PeerIds);
        q = p; q.host = true; CHECK(Menu4::menu_seats(q, true).why == Menu4::Why::PeerIds);
        q = p; q.local_count = 2; CHECK(Menu4::menu_seats(q, true).why == Menu4::Why::Shape);
        q = p; q.remotes[0].count = 2; CHECK(Menu4::menu_seats(q, true).why == Menu4::Why::Shape);
        q = p; q.remotes.pop_back(); CHECK(Menu4::menu_seats(q, true).why == Menu4::Why::Shape);
        q = p; q.remotes[0].first_slot = 0; CHECK(Menu4::menu_seats(q, true).why == Menu4::Why::Seats);   // two players on record 0
        const uint8_t s3[3] = { 0, 1, 3 };
        CHECK(Menu4::menu_seats(plan_of(3, 0, s3), true).why == Menu4::Why::Seats);                    // record 3 is not a seat of 3 players
        q = p; q.total_players = 5; CHECK(!Menu4::menu_seats(q, true).ok);
    }
    CHECK(Menu4::key_on("1") && !Menu4::key_on("0") && !Menu4::key_on("") && !Menu4::key_on(nullptr) && !Menu4::key_on("11") && !Menu4::key_on("yes"));
}

static void test_multi_flow()
{
    for (int n = 3; n <= 4; n++) {
        {   // everyone chooses Fight again: Fight again on every PC, no pair (the native roster stands), the host's start waits for every "in the room"
            MRun m; m.n = n; CHECK(m.open(5000u + (uint64_t)n));
            m.match_end(1);
            for (int i = 0; i < n; i++) { m.pc[i].want = PostgameRule::REMATCH; m.pc[i].choose_at = m.t + 100 + 400 * (uint64_t)i; }
            bool early_start = false;
            for (uint64_t e = m.t + 6000; m.t < e; m.t += 10) {
                m.step();
                bool all_in = true; for (int i = 1; i < n; i++) all_in = all_in && m.pc[i].room_at == 0 && m.pc[i].act == Act::Rematch;
                if (m.pc[0].f.start_ok() && !all_in) early_start = true;
            }
            CHECK(!early_start);
            for (int i = 0; i < n; i++) { CHECK(m.pc[i].act == Act::Rematch && m.pc[i].ready); PickFlow::PairOut po; CHECK(!m.pc[i].f.pair(&po)); }
            CHECK(m.pc[0].f.start_ok() && m.pc[0].f.host() && !m.pc[1].f.host());
            for (int i = 0; i < n; i++) CHECK(m.net.sent_to[i] > 0);   // every peer got the menu's messages
        }
        for (int cs = 0; cs < n; cs++) {   // one player chooses Select character (the others Fight again): Select character everywhere, one pair
            MRun m; m.n = n; CHECK(m.open(6000u + (uint64_t)(n * 10 + cs)));
            m.match_end(1);
            for (int i = 0; i < n; i++) { m.pc[i].want = i == cs ? PostgameRule::CHARSELECT : PostgameRule::REMATCH; m.pc[i].choose_at = m.t + 200 + 300 * (uint64_t)((i + cs) % n); m.pc[i].pick.fighter = (uint16_t)(0x20 + i); }
            m.run_for(10000);
            PickFlow::PairOut p0; CHECK(m.pc[0].f.pair(&p0));
            for (int i = 0; i < n; i++) {
                CHECK(m.pc[i].act == Act::CharSelect && m.pc[i].ready);
                PickFlow::PairOut po; CHECK(m.pc[i].f.pair(&po));
                CHECK(po.n == n && po.self_slot == m.slot_of[i]);   // this PC's own battle slot, not its peer id
                for (int j = 0; j < n; j++) CHECK(po.slot[j] == m.slot_of[j] && po.pick[j] == p0.pick[j] && po.pick[j].fighter == 0x20 + j);
            }
            CHECK(m.pc[0].f.start_ok());
            // the fight runs; the next Fight again (everyone) keeps that pair
            for (int i = 0; i < n; i++) m.pc[i].f.fight_running();
            m.run_for(1000); m.match_end(2);
            for (int i = 0; i < n; i++) { m.pc[i].want = PostgameRule::REMATCH; m.pc[i].choose_at = m.t + 100; }
            m.run_for(6000);
            for (int i = 0; i < n; i++) { CHECK(m.pc[i].act == Act::Rematch && m.pc[i].ready); PickFlow::PairOut po; CHECK(m.pc[i].f.pair(&po) && po.pick[i] == p0.pick[i]); }
        }
        for (int lv = 0; lv < n; lv++) {   // one player leaves (the host too): it gives the room up; every other PC closes the link and waits for it to go
            MRun m; m.n = n; CHECK(m.open(7000u + (uint64_t)(n * 10 + lv)));
            m.match_end(1);
            for (int i = 0; i < n; i++) if (i != lv) { m.pc[i].want = PostgameRule::REMATCH; m.pc[i].choose_at = m.t + 100; }   // the others chose first: Leave still wins
            m.pc[lv].want = PostgameRule::LEAVE; m.pc[lv].choose_at = m.t + 1500;
            const uint64_t at = m.t + 1500;
            m.run_for(5000);
            CHECK(m.pc[lv].act == Act::LeaveGiveUp && m.pc[lv].why == PostgameRule::R_SELF && !Menu4::leave_wait_applies(n, m.pc[lv].act, m.pc[lv].why));
            for (int i = 0; i < n; i++) if (i != lv) {
                CHECK(m.pc[i].act == Act::LeaveClose && m.pc[i].why == PostgameRule::R_PEER_LEFT && m.pc[i].act_at <= at + 400);
                CHECK(Menu4::leave_wait_applies(n, m.pc[i].act, m.pc[i].why));
                CHECK(!m.pc[i].f.hold() && std::string(m.pc[i].f.postgame().outcome_text()) == "A player left: back to the room");
            }
        }
        {   // mixed: Fight again, Select character, Fight again (, Select character): Select character everywhere
            MRun m; m.n = n; CHECK(m.open(8000u + (uint64_t)n));
            m.match_end(1);
            for (int i = 0; i < n; i++) { m.pc[i].want = i % 2 ? PostgameRule::CHARSELECT : PostgameRule::REMATCH; m.pc[i].choose_at = m.t + 100 + 700 * (uint64_t)(n - i); }
            m.run_for(10000);
            for (int i = 0; i < n; i++) CHECK(m.pc[i].act == Act::CharSelect && m.pc[i].ready);
        }
        {   // a link goes silent at the prompt (PC n-1 stops): the others close after the silence, and do NOT wait (nobody chose to leave)
            MRun m; m.n = n; CHECK(m.open(9000u + (uint64_t)n));
            m.match_end(1);
            m.pc[n - 1].dead_at = m.t + 50;
            for (int i = 0; i < n - 1; i++) { m.pc[i].want = PostgameRule::REMATCH; m.pc[i].choose_at = m.t + 100; }
            const uint64_t at = m.t;
            m.run_for(15000);
            for (int i = 0; i < n - 1; i++) {
                CHECK(m.pc[i].act == Act::LeaveClose && m.pc[i].why == PostgameRule::R_LINK_LOST && m.pc[i].act_at >= at + 7000 && m.pc[i].act_at <= at + 9000);
                CHECK(!Menu4::leave_wait_applies(n, m.pc[i].act, m.pc[i].why));
            }
        }
        {   // nobody has chosen and ONE path is cut (PC0 <-> PC1; PC 2.. hear both): every PC decides "link lost" and none holds
            for (int cut_b = 1; cut_b < n; cut_b++) {
                MRun m; m.n = n; CHECK(m.open(9050u + (uint64_t)(n * 10 + cut_b)));
                m.match_end(1);
                m.run_for(1000);
                m.net.cut[0][cut_b] = m.net.cut[cut_b][0] = true;
                m.run_for(30000);
                bool hold0 = false;
                for (int i = 0; i < n; i++) {
                    CHECK(m.pc[i].act == Act::LeaveClose && m.pc[i].why == PostgameRule::R_LINK_LOST);
                    const bool h = Menu4::leave_wait_applies(n, m.pc[i].act, m.pc[i].why);
                    if (!i) hold0 = h;
                    CHECK(h == hold0 && !h);   // the same hold decision on every PC
                    CHECK(m.pc[i].f.postgame().mine() == PostgameRule::NONE);   // no LEAVE was written for a silence
                }
            }
        }
        {   // PC 1's game makes no flip for 60 s at the prompt and then comes back: it gets Froze, the others hear its gone
            // hello (+ its Leave: LeaveClose, or PeerFroze); every PC holds the same way
            MRun m; m.n = n; CHECK(m.open(9070u + (uint64_t)n));
            m.match_end(1);
            m.pc[1].freeze_from = m.t; m.pc[1].freeze_to = m.t + PickFlow::kFreezeMs + 5000;
            for (int i = 0; i < n; i++) if (i != 1) { m.pc[i].want = PostgameRule::REMATCH; m.pc[i].choose_at = m.t + 100; }
            m.run_for(PickFlow::kFreezeMs + 10000);
            CHECK(m.pc[1].act == Act::Froze && Menu4::leave_wait_applies(n, m.pc[1].act, m.pc[1].why));
            for (int i = 0; i < n; i++) if (i != 1) {
                CHECK(m.pc[i].act == Act::LeaveClose || m.pc[i].act == Act::PeerFroze);
                CHECK(Menu4::leave_wait_applies(n, m.pc[i].act, m.pc[i].why));
            }
        }
        {   // idle: PC 1 never chooses (prompt idle 20 s): it leaves for itself (gives the room up), the others hear its Leave and wait for it to go
            MRun m; m.n = n; m.pcf.idle_ms = 20000; CHECK(m.open(9100u + (uint64_t)n));
            m.match_end(1);
            const uint64_t at = m.t;
            for (int i = 0; i < n; i++) if (i != 1) { m.pc[i].want = PostgameRule::REMATCH; m.pc[i].choose_at = m.t + 100; }
            m.run_for(25000);
            CHECK(m.pc[1].act == Act::LeaveGiveUp && m.pc[1].why == PostgameRule::R_IDLE && m.pc[1].act_at >= at + 20000 && m.pc[1].act_at <= at + 20100);
            for (int i = 0; i < n; i++) if (i != 1) { CHECK(m.pc[i].act == Act::LeaveClose && m.pc[i].why == PostgameRule::R_PEER_LEFT && m.pc[i].act_at <= at + 20500); CHECK(Menu4::leave_wait_applies(n, m.pc[i].act, m.pc[i].why)); }
        }
        {   // the pick round's idle lock: PC 2 never locks its pick: after the pick idle (30 s) its pick is locked as it is and the round gets READY
            MRun m; m.n = n; m.kcf.idle_ms = 30000; CHECK(m.open(9200u + (uint64_t)n));
            m.match_end(1);
            for (int i = 0; i < n; i++) { m.pc[i].want = PostgameRule::CHARSELECT; m.pc[i].choose_at = m.t + 100; }
            m.pc[2].submit = false;
            m.run_for(20000);
            for (int i = 0; i < n; i++) CHECK(m.pc[i].act == Act::CharSelect && !m.pc[i].ready);
            CHECK(!m.pc[0].f.start_ok() && m.pc[0].f.block_start());   // the host's Cross stays blocked meanwhile
            m.run_for(15000);
            for (int i = 0; i < n; i++) CHECK(m.pc[i].ready);
            CHECK(m.pc[0].f.start_ok());
        }
        {   // the pick round loses a player (PC n-1 stops while picking): Lost on the others, no wait
            MRun m; m.n = n; CHECK(m.open(9300u + (uint64_t)n));
            m.match_end(1);
            for (int i = 0; i < n; i++) { m.pc[i].want = PostgameRule::CHARSELECT; m.pc[i].choose_at = m.t + 100; }
            m.pc[n - 1].submit = false;
            m.run_for(2000);
            m.pc[n - 1].dead_at = m.t;
            m.run_for(20000);
            for (int i = 0; i < n - 1; i++) { CHECK(m.pc[i].act == Act::Lost && !m.pc[i].f.hold()); CHECK(!Menu4::leave_wait_applies(n, m.pc[i].act, m.pc[i].why)); }
        }
    }
}

// A's window closes at the after-match menu. The game thread polls A
// at every step (10 ms) and the pump thread ticks every 100 ms, as in the game: the quit hook's own pump must have sent the Leave and the
// gone hello before anything on A can close the link, and A's poll stays inert. B (and every other PC) must leave within ~300 ms, not after
// 8 s of silence. stage 0: nobody chose; 1: A chose Fight again; 2: Select character, all picking; 3: READY.
static void test_quitting()
{
    for (int n = 2; n <= 4; n++)
        for (int stage = 0; stage <= 3; stage++)
            for (int quitter = 0; quitter < n; quitter += n - 1) {   // the host and the last joiner
                MRun m; m.n = n;
                if (n == 2) { m.slot_of[0] = 0; m.slot_of[1] = 1; }
                CHECK(m.open(9600u + (uint64_t)(n * 100 + stage * 10 + quitter)));
                MPc& a = m.pc[quitter];
                CHECK(!a.f.quitting(m.t));   // no menu yet: nothing to tell
                m.match_end(1);
                if (stage == 1) { a.want = PostgameRule::REMATCH; a.choose_at = m.t; }
                if (stage >= 2) for (int i = 0; i < n; i++) { m.pc[i].want = PostgameRule::CHARSELECT; m.pc[i].choose_at = m.t; m.pc[i].submit = stage == 3; }
                m.run_for(stage == 3 ? 4000 : 1000);
                if (stage == 3) for (int i = 0; i < n; i++) CHECK(m.pc[i].ready);
                for (int i = 0; i < n; i++) if (i != quitter) CHECK(m.pc[i].act == Act::None || m.pc[i].act == Act::CharSelect);
                const uint64_t quit_at = m.t + 30;   // between two pump ticks (the game thread polls in between)
                m.t = quit_at;
                std::vector<int> got_to; bool gone = false, leave = false;
                CHECK(a.f.quitting(m.t));
                a.f.pump(m.t, [&](const uint8_t* b, size_t len) {   // the quit hook: at once, under the same lock, to every peer of the menu
                    for (int k = 0; k < a.s.nto; k++) got_to.push_back(a.s.to[k]);
                    Hello h; if (b[0] == kTagPostgame && hello_decode(b + 1, len - 1, &h) && h.gone) gone = true;
                    if (b[0] == kTagPostgame && len == 1 + PostgameRule::kMsgLen) { PostgameRule::Msg pm; if (PostgameRule::decode(b + 1, len - 1, &pm) && pm.pick == PostgameRule::LEAVE) leave = true; }
                    if (b[0] == kTagPostgame && len == 1 + kGroupMsgLen) { GroupMsg gm; if (group_decode(b + 1, len - 1, &gm) && gm.pick == PostgameRule::LEAVE) leave = true; }
                    m.net.send(m.pc, quitter, b, len, m.t);
                });
                CHECK(gone && (int)got_to.size() >= n - 1);
                if (stage == 0) CHECK(leave);
                CHECK(!a.f.quitting(m.t));   // told once
                for (int k = 0; k < 30; k++) CHECK(a.f.poll(m.t + (uint64_t)k) == Act::None);   // inert, nothing closes the link
                for (int i = 0; i < n; i++) if (i != quitter) m.pc[i].act = Act::None;
                a.dead_at = quit_at + 3000;   // the host quit hook's grace
                m.t = quit_at;
                m.run_for(10000);
                for (int i = 0; i < n; i++) if (i != quitter) {
                    const Act y = m.pc[i].act;
                    CHECK(y == Act::PeerFroze || y == Act::LeaveClose);
                    CHECK(m.pc[i].act_at >= quit_at && m.pc[i].act_at <= quit_at + 300);
                    if (n > 2) CHECK(Menu4::leave_wait_applies(n, y, m.pc[i].why));
                    if (y == Act::None || m.pc[i].act_at > quit_at + 300)
                        std::printf("  quitting n=%d stage %d quitter %d: PC %d %s after %llu ms\n", n, stage, quitter, i, act_name(y), (unsigned long long)(m.pc[i].act_at - quit_at));
                }
            }
}

// The 2-player menu is byte for byte what it was: the same scenario with the menu built by menu_seats with the switch on and off, and by the
// old code's own mapping, sends the same datagrams to the same peers at the same times.
static void test_two_unchanged()
{
    std::vector<std::string> logs[3];
    for (int mode = 0; mode < 3; mode++) {
        Flow f[2]; Menu4::Seats s[2];
        for (int i = 0; i < 2; i++) {
            TPlan p; p.host = i == 0; p.total_players = 2; p.local_first = (uint8_t)i; p.local_peer = (uint8_t)i;
            TRemote r; r.first_slot = (uint8_t)(i ^ 1); r.peer = (uint8_t)(i ^ 1); p.remotes.push_back(r);
            if (mode < 2) s[i] = Menu4::menu_seats(p, mode == 1);
            else { s[i].ok = true; s[i].me = i; s[i].n = 2; s[i].slots[i] = (uint8_t)i; s[i].slots[i ^ 1] = (uint8_t)(i ^ 1); s[i].nto = 1; s[i].to[0] = (uint8_t)(i == 0 ? 1 : 0); }
            CHECK(s[i].ok && f[i].open(424242, s[i].me, s[i].n, s[i].slots));
        }
        std::string& lg = logs[mode].emplace_back();
        auto tick = [&](uint64_t t) {
            for (int i = 0; i < 2; i++)
                f[i].pump(t, [&](const uint8_t* b, size_t len) {
                    for (int k = 0; k < s[i].nto; k++) {
                        char h[32]; std::snprintf(h, sizeof h, "%llu %d>%d:", (unsigned long long)t, i, s[i].to[k]); lg += h;
                        for (size_t j = 0; j < len; j++) { std::snprintf(h, sizeof h, "%02x", b[j]); lg += h; }
                        lg += '\n';
                        f[s[i].to[k]].route(i, b, len, t);
                    }
                });
            for (int i = 0; i < 2; i++) { const Act a = f[i].poll(t); if (a != Act::None) { lg += act_name(a); lg += '\n'; } }
        };
        uint64_t t = 0;
        for (; t < 5000; t += 100) tick(t);
        CHECK(f[0].match_end(1, t) && f[1].match_end(1, t));
        CHECK(f[0].choose(PostgameRule::CHARSELECT, t) && f[1].choose(PostgameRule::REMATCH, t));
        for (uint64_t e = t + 3000; t < e; t += 100) tick(t);
        PickRule::Pick p; p.fighter = 9; CHECK(f[0].submit(p, true) && f[1].submit(p, true));
        f[0].in_room(true); f[1].in_room(true);
        for (uint64_t e = t + 3000; t < e; t += 100) tick(t);
        CHECK(f[0].start_ok());
        f[0].fight_running(); f[1].fight_running();
        CHECK(f[0].match_end(2, t) && f[1].match_end(2, t));
        CHECK(f[1].choose(PostgameRule::LEAVE, t));
        for (uint64_t e = t + 3000; t < e; t += 100) tick(t);
    }
    CHECK(!logs[0].empty() && logs[0] == logs[1] && logs[1] == logs[2]);
}

// one PC's match ends abnormally (a refused restore, the NULL-call guard, a desync)
// while the other PCs ended it normally and opened their prompt. The abnormal PC declines (Flow::decline): every open prompt closes at once
// with "the other PC's menu is off" (Act::PeerOff) and no hold; a PC that ends the match normally only after the decline opens none (why 2).
// The committed pair stays for the next fight's builder, but an explicit Together from the last round goes back to the room's teams, the same
// on every PC. n = 2..4; the abnormal PC is the host and a joiner.
static void test_abnormal_end()
{
    for (int n = 2; n <= 4; n++)
        for (int bad = 0; bad < n; bad += n - 1) {
            MRun m; m.n = n;
            CHECK(m.open(9900u + (uint64_t)(n * 10 + bad)));
            // match 1: Select character with the host's explicit Together; committed on every PC
            m.match_end(1);
            for (int i = 0; i < n; i++) { m.pc[i].want = PostgameRule::CHARSELECT; m.pc[i].choose_at = m.t + 100; m.pc[i].pick.fighter = (uint16_t)(0x20 + i); }
            m.pc[0].pick.mode = PickRule::TOGETHER; m.pc[0].pick.room = false;
            m.run_for(10000);
            for (int i = 0; i < n; i++) { CHECK(m.pc[i].ready); PickFlow::PairOut po; CHECK(m.pc[i].f.pair(&po) && po.mode() == PickRule::TOGETHER); }
            for (int i = 0; i < n; i++) m.pc[i].f.fight_running();
            m.run_for(1000);
            // match 2: PC `bad` ends abnormally, the others (but the last one, if n > 2) end normally first and open their prompt
            const int late = n > 2 ? (bad == n - 1 ? 1 : n - 1) : -1;
            for (int i = 0; i < n; i++) { m.pc[i].act = Act::None; if (i != bad && i != late) CHECK(m.pc[i].f.match_end(2, m.t) && m.pc[i].f.hold()); }
            m.run_for(500);
            const uint64_t at = m.t;
            m.pc[bad].f.decline(2);
            CHECK(!m.pc[bad].f.hold() && m.pc[bad].f.poll(m.t) == Act::None);
            m.run_for(1500);
            if (late >= 0) { CHECK(!m.pc[late].f.match_end(2, m.t) && m.pc[late].f.decline_why() == 2 && !m.pc[late].f.hold()); }
            m.run_for(2000);
            PickFlow::PairOut p0; CHECK(m.pc[0].f.pair(&p0));
            for (int i = 0; i < n; i++) {
                if (i != bad && i != late) {
                    CHECK(m.pc[i].act == Act::PeerOff && m.pc[i].act_at <= at + 300);
                    if (m.pc[i].act != Act::PeerOff || m.pc[i].act_at > at + 300)
                        std::printf("  abnormal end n=%d bad %d: PC %d %s after %llu ms\n", n, bad, i, act_name(m.pc[i].act), (unsigned long long)(m.pc[i].act_at - at));
                } else CHECK(m.pc[i].act == Act::None);
                CHECK(!m.pc[i].f.hold() && !m.pc[i].f.postgame().on());
                PickFlow::PairOut po; CHECK(m.pc[i].f.pair(&po));
                CHECK(po.mode() == PickRule::ROOM && PickRule::choice_of(po.pick[0]) == PickRule::CHOICE_ROOM);   // the explicit Together does not carry on
                for (int j = 0; j < n; j++) CHECK(po.pick[j] == p0.pick[j] && po.pick[j].fighter == 0x20 + j);   // same pair on every PC, fighters kept
            }
            // the link goes on: match 3 ends normally on every PC and the menu opens again
            for (int i = 0; i < n; i++) m.pc[i].f.fight_running();
            m.run_for(1000);
            m.match_end(3);
            for (int i = 0; i < n; i++) CHECK(m.pc[i].f.hold() && m.pc[i].f.postgame().on());
        }
    // without the decline (the bug): the prompt of a PC that ended normally stays open (2 players: until the idle timeout)
    {
        MRun m; m.n = 2;
        CHECK(m.open(9990u));
        CHECK(m.pc[1].f.match_end(1, m.t));
        m.run_for(30000);
        CHECK(m.pc[1].act == Act::None && m.pc[1].f.hold());
    }
}

int main()
{
    test_hello_wire();
    test_switch();
    test_freeze();
    test_quitting();
    test_multi_seats();
    test_multi_flow();
    test_two_unchanged();
    test_abnormal_end();
    test_group_wire();
    test_group_states();
    int bad = 0;
    for (int n = 2; n <= 4; n++) for (uint32_t s = 1; s <= 300; s++) if (!group_random(s * 104729u + (uint32_t)n, n)) { if (bad++ < 3) std::printf("FAIL group random n=%d seed %u\n", n, s); fails++; }
    test_postgame_two();
    test_routing();
    test_members();
    test_texts();
    test_late_lock();
    test_spoofed();
    test_apply_teams();
    test_room_teams();
    test_team_choice_per_round();
    test_open_env();
    test_flow_leave();
    int fbad = 0, runs = 0;
    for (int n = 2; n <= 4; n++) for (uint32_t s = 1; s <= 60; s++, runs++) if (!flow_random(s * 7919u + (uint32_t)n * 13u, n)) { if (fbad++ < 3) std::printf("FAIL flow run n=%d seed %u\n", n, s); fails++; }
    std::printf("net pick flow: switch handshake (one PC on, a lost last hello, an early decline, old link, forged sender), freeze owner (prompt, chosen, picking, READY; no false trip), group choice (900 random runs), 2-player path, routing, spoofed senders, late lock vs the host's start, member map, team bytes, room teams (2..4 players, every 2 + 2, after Select character, own pad -> own fighter; team choice per round, not sticky; Flow::open reads the switch), picker texts, leave / silence / idle / lost, %d flow runs of 8 post-games (n = 2..4); window close at the menu (n = 2..4, 4 stages, inert poll, sent at once), 3-4 player glue (seats from each PC's own plan, peer != slot, send to every peer, refusals), 3-4 players: all Fight again, one Select character, one leaves (+ leave rule), mixed, silence, one cut path with no choice made (same outcome and hold on every PC), a 60 s freeze that comes back (every PC holds), prompt idle, pick idle lock, lost pick round; 2-player menu byte for byte as before ok\n", runs);
    std::printf("pick_flow_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
